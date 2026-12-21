#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE

#include <app.h>
#include <esp_timer.h>

#include <algorithm>

Variables vars;

static bool heatingEnabled = false;
static unsigned long heatingDisabledTime = 0;
static PumpStartReason extPumpStartReason = PumpStartReason::NONE;
static unsigned long externalPumpStartTime = 0;
static bool emergencyDetected = false;
static unsigned long emergencyFlipTime = 0;

#ifdef UMDU_BYPASS_RELAY_GPIO
static void updateBypassRelay() {
  auto& relay = vars.bypassRelay;
  const bool active = relay.enabled && !(vars.emergency.state && settings.emergency.disableBypassRelay);
  if (relay.supported && active != relay.state) {
    // U6 is active low. Releasing it hands the line back to THERM.
    digitalWrite(UMDU_BYPASS_RELAY_GPIO, active ? LOW : HIGH);
    relay.state = active;
    ESP_LOGI(L_BYPASS, "State changed to %s", active ? S_ON : S_OFF);
  }
}

static Task bypassTask("Bypass relay", [](void*) {
  updateBypassRelay();
});
#endif

static bool isDryContactGpio(uint8_t gpio) {
  #ifdef UMDU_DRY_CONTACT_GPIO
    return gpio == UMDU_DRY_CONTACT_GPIO;
  #else
    return false;
  #endif
}

#ifdef UMDU_DRY_CONTACT_GPIO
DryContactSource dryContactSource(const Settings& config) {
  if (config.externalPump.use && isDryContactGpio(config.externalPump.gpio)) {
    return DryContactSource::PUMP;
  }

  if (config.cascadeControl.output.enabled && isDryContactGpio(config.cascadeControl.output.gpio)) {
    return DryContactSource::CASCADE;
  }

  return DryContactSource::MANUAL;
}

const char* dryContactSourceName(DryContactSource source) {
  switch (source) {
    case DryContactSource::PUMP:
      return "pump";
    case DryContactSource::CASCADE:
      return "cascade";
    default:
      return "manual";
  }
}

// Only this driver writes K1. The pump and cascade tasks compute their logical states first.
static Task dryContactTask("Dry contact", [](void*) {
  auto& relay = vars.dryContact;
  if (!relay.supported) {
    return;
  }

  const auto source = dryContactSource(settings);
  if (source == DryContactSource::PUMP) {
    relay.enabled = vars.externalPump.state ^ settings.externalPump.invertState;

  } else if (source == DryContactSource::CASCADE) {
    relay.enabled = vars.cascadeControl.output ^ settings.cascadeControl.output.invertState;

  } else if (relay.source != DryContactSource::MANUAL) {
    // Never replay the last automatic state as a manual command.
    relay.enabled = false;
  }

  const bool active = relay.enabled;
  if (active != relay.state || source != relay.source) {
    digitalWrite(UMDU_DRY_CONTACT_GPIO, active ? HIGH : LOW);
    relay.state = active;
    relay.source = source;
    ESP_LOGI(L_DRY_CONTACT, "State changed to %s (%s)", active ? S_ON : S_OFF, dryContactSourceName(source));
  }
});
#endif

static Task freezeProtectionTask("Freeze protection", [](void*) {
  const float heatingTemp = Sensors::meanByPurpose(
    Sensors::Purpose::HEATING_TEMP,
    Sensors::ValueType::TEMPERATURE
  );

  const float returnTemp = Sensors::meanByPurpose(
    Sensors::Purpose::HEATING_RETURN_TEMP,
    Sensors::ValueType::TEMPERATURE
  );

  const float indoorTemp = Sensors::meanByPurpose(
    Sensors::Purpose::INDOOR_TEMP,
    Sensors::ValueType::TEMPERATURE,
    settings.heating.indoorTempAvgType
  );

  const float lowTemp = fminf(indoorTemp, fminf(heatingTemp, returnTemp));

  if (std::isfinite(lowTemp)) {
    if (vars.master.heating.freezing) {
      if (lowTemp - static_cast<float>(settings.heating.freezeProtection.highTemp) + 0.0001f >= 0.0f) {
        vars.master.heating.freezing = false;

        ESP_LOGI(
          L_MAIN,
          "No freezing detected. Current low temp: %.2f, threshold (high): %hhu",
          lowTemp, settings.heating.freezeProtection.highTemp
        );
      }

    } else {
      if (static_cast<float>(settings.heating.freezeProtection.lowTemp) - lowTemp + 0.0001f >= 0.0f) {
        vars.master.heating.freezing = true;

        if (!settings.heating.enabled) {
          settings.heating.enabled = true;
          requestSaveSettings();
        }

        ESP_LOGI(
          L_MAIN,
          "Freezing detected! Current low temp: %.2f, threshold (low): %hhu",
          lowTemp, settings.heating.freezeProtection.lowTemp
        );
      }
    }

  } else if (vars.master.heating.freezing) {
    vars.master.heating.freezing = false;

    ESP_LOGI(L_MAIN, "No sensors available, freeze protection unavailable!");
  }
});

static Task emergencyTask("Emergency mode", [](void*) {
  // flags
  uint8_t emergencyFlags = 0b00000000;

  // set outdoor sensor flag
  if (settings.equitherm.enabled) {
    if (!Sensors::hasValueByPurpose(Sensors::Purpose::OUTDOOR_TEMP, Sensors::ValueType::TEMPERATURE)) {
      emergencyFlags |= 0b00000001;
    }
  }

  // set indoor sensor flags
  if (!Sensors::hasValueByPurpose(Sensors::Purpose::INDOOR_TEMP, Sensors::ValueType::TEMPERATURE)) {
    if (!settings.equitherm.enabled && settings.pid.enabled) {
      emergencyFlags |= 0b00000010;
    }

    if (settings.opentherm.options.nativeOTC) {
      emergencyFlags |= 0b00000100;
    }
  }

  // if any flags is true
  if ((emergencyFlags & 0b00001111) != 0) {
    if (!emergencyDetected) {
      // flip flag
      emergencyDetected = true;
      emergencyFlipTime = millis();

    } else if (emergencyDetected && !vars.emergency.state) {
      // enable emergency
      if (millis() - emergencyFlipTime > (settings.emergency.thresholdTime * 1000)) {
        vars.emergency.state = true;
        ESP_LOGI(L_MAIN, "Emergency mode enabled (%hhu)", emergencyFlags);
      }
    }

  } else {
    if (emergencyDetected) {
      // flip flag
      emergencyDetected = false;
      emergencyFlipTime = millis();

    } else if (!emergencyDetected && vars.emergency.state) {
      // disable emergency
      if (millis() - emergencyFlipTime > (settings.emergency.thresholdTime * 1000)) {
        vars.emergency.state = false;
        ESP_LOGI(L_MAIN, "Emergency mode disabled");
      }
    }
  }
});

static Task overheatProtectionTask("Overheat protection", [](void*) {
  // Heating overheat control
  if (settings.heating.overheatProtection.highTemp > 0 && settings.heating.overheatProtection.lowTemp > 0) {
    const float highTemp = std::max({
      vars.slave.heating.currentTemp,
      vars.slave.heating.returnTemp,
      vars.slave.heatExchangerTemp
    });

    if (vars.master.heating.overheat) {
      if (static_cast<float>(settings.heating.overheatProtection.lowTemp) - highTemp + 0.0001f >= 0.0f) {
        vars.master.heating.overheat = false;

        ESP_LOGI(
          L_OT_HEATING, "Overheating not detected. Current high temp: %.2f, threshold (low): %hhu",
          highTemp, settings.heating.overheatProtection.lowTemp
        );
      }

    } else if (vars.slave.heating.active) {
      if (highTemp - static_cast<float>(settings.heating.overheatProtection.highTemp) + 0.0001f >= 0.0f) {
        vars.master.heating.overheat = true;

        ESP_LOGW(
          L_OT_HEATING, "Overheating detected! Current high temp: %.2f, threshold (high): %hhu",
          highTemp, settings.heating.overheatProtection.highTemp
        );
      }
    }

  } else if (vars.master.heating.overheat) {
    vars.master.heating.overheat = false;
  }

  // DHW overheat control
  if (settings.dhw.overheatProtection.highTemp > 0 && settings.dhw.overheatProtection.lowTemp > 0) {
    const float highTemp = std::max({
      vars.slave.heating.currentTemp,
      vars.slave.heating.returnTemp,
      vars.slave.heatExchangerTemp,
      vars.slave.dhw.currentTemp,
      vars.slave.dhw.currentTemp2,
      vars.slave.dhw.returnTemp
    });

    if (vars.master.dhw.overheat) {
      if (static_cast<float>(settings.dhw.overheatProtection.lowTemp) - highTemp + 0.0001f >= 0.0f) {
        vars.master.dhw.overheat = false;

        ESP_LOGI(
          L_OT_DHW, "Overheating not detected. Current high temp: %.2f, threshold (low): %hhu",
          highTemp, settings.dhw.overheatProtection.lowTemp
        );
      }

    } else if (vars.slave.dhw.active) {
      if (highTemp - static_cast<float>(settings.dhw.overheatProtection.highTemp) + 0.0001f >= 0.0f) {
        vars.master.dhw.overheat = true;

        ESP_LOGW(
          L_OT_DHW, "Overheating detected! Current high temp: %.2f, threshold (high): %hhu",
          highTemp, settings.dhw.overheatProtection.highTemp
        );
      }
    }

  } else if (vars.master.dhw.overheat) {
    vars.master.dhw.overheat = false;
  }
});

static Task cascadeTask("Cascade", [](void*) {
  static uint8_t configuredInputGpio = GPIO_IS_NOT_CONFIGURED;
  static uint8_t configuredOutputGpio = GPIO_IS_NOT_CONFIGURED;
  static bool pendingInputState = false;
  static unsigned long inputChangedTime = 0;
  static bool pendingOutputState = false;
  static unsigned long outputChangedTime = 0;

  // input
  if (settings.cascadeControl.input.enabled) {
    if (settings.cascadeControl.input.gpio != configuredInputGpio) {
      if (configuredInputGpio != GPIO_IS_NOT_CONFIGURED) {
        // Keep the old input high-impedance, including input-only GPIOs.
        pinMode(configuredInputGpio, INPUT);

        ESP_LOGI(L_CASCADE_INPUT, "Deinitialized on GPIO %hhu", configuredInputGpio);
      }

      if (GPIO_IS_VALID_INPUT(settings.cascadeControl.input.gpio)) {
        configuredInputGpio = settings.cascadeControl.input.gpio;
        pinMode(configuredInputGpio, INPUT);

        ESP_LOGI(L_CASCADE_INPUT, "Initialized on GPIO %hhu", configuredInputGpio);

      } else if (configuredInputGpio != GPIO_IS_NOT_CONFIGURED) {
        configuredInputGpio = GPIO_IS_NOT_CONFIGURED;

        ESP_LOGW(L_CASCADE_INPUT, "Failed initialize: GPIO %hhu is not valid!", configuredInputGpio);
      }
    }

    if (configuredInputGpio != GPIO_IS_NOT_CONFIGURED) {
      bool value = (digitalRead(configuredInputGpio) == HIGH) ^ settings.cascadeControl.input.invertState;

      if (value != vars.cascadeControl.input) {
        if (value != pendingInputState) {
          pendingInputState = value;
          inputChangedTime = millis();

        } else if (millis() - inputChangedTime >= settings.cascadeControl.input.thresholdTime * 1000u) {
          vars.cascadeControl.input = value;

          ESP_LOGI(
            L_CASCADE_INPUT,
            "State changed to %s",
            value ? "TRUE" : "FALSE"
          );
        }

      } else if (value != pendingInputState) {
        pendingInputState = value;
      }
    }
  }

  if (!settings.cascadeControl.input.enabled || configuredInputGpio == GPIO_IS_NOT_CONFIGURED) {
    if (!vars.cascadeControl.input) {
      vars.cascadeControl.input = true;

      ESP_LOGI(
        L_CASCADE_INPUT,
        "Disabled, state changed to %s",
        vars.cascadeControl.input ? "TRUE" : "FALSE"
      );
    }
  }


  // output
  if (settings.cascadeControl.output.gpio != configuredOutputGpio) {
    if (configuredOutputGpio != GPIO_IS_NOT_CONFIGURED && !isDryContactGpio(configuredOutputGpio)) {
      digitalWrite(configuredOutputGpio, LOW);
      pinMode(configuredOutputGpio, DISABLED);

      ESP_LOGI(L_CASCADE_OUTPUT, "Deinitialized on GPIO %hhu", configuredOutputGpio);
    }

    if (GPIO_IS_VALID_OUTPUT(settings.cascadeControl.output.gpio)) {
      configuredOutputGpio = settings.cascadeControl.output.gpio;
      if (!isDryContactGpio(configuredOutputGpio)) {
        pinMode(configuredOutputGpio, OUTPUT);
      }

      ESP_LOGI(L_CASCADE_OUTPUT, "Initialized on GPIO %hhu", configuredOutputGpio);

    } else if (configuredOutputGpio != GPIO_IS_NOT_CONFIGURED) {
      configuredOutputGpio = GPIO_IS_NOT_CONFIGURED;

      ESP_LOGW(L_CASCADE_OUTPUT, "Failed initialize: GPIO %hhu is not valid!", configuredOutputGpio);
    }
  }

  if (settings.cascadeControl.output.enabled) {
    if (configuredOutputGpio != GPIO_IS_NOT_CONFIGURED) {
      bool value = false;
      if (settings.cascadeControl.output.onFault && vars.slave.fault.active) {
        value = true;

      } else if (settings.cascadeControl.output.onLossConnection && !vars.slave.connected) {
        value = true;

      } else if (settings.cascadeControl.output.onEnabledHeating && settings.heating.enabled && vars.cascadeControl.input) {
        value = true;
      }

      if (value != vars.cascadeControl.output) {
        if (value != pendingOutputState) {
          pendingOutputState = value;
          outputChangedTime = millis();

        } else if (millis() - outputChangedTime >= settings.cascadeControl.output.thresholdTime * 1000u) {
          vars.cascadeControl.output = value;

          ESP_LOGI(
            L_CASCADE_OUTPUT,
            "State changed to %s",
            value ? "TRUE" : "FALSE"
          );
        }

      } else if (value != pendingOutputState) {
        pendingOutputState = value;
      }
    }
  }

  if (!settings.cascadeControl.output.enabled || configuredOutputGpio == GPIO_IS_NOT_CONFIGURED) {
    if (vars.cascadeControl.output) {
      vars.cascadeControl.output = false;

      ESP_LOGI(
        L_CASCADE_OUTPUT,
        "Disabled, state changed to %s",
        vars.cascadeControl.output ? "TRUE" : "FALSE"
      );
    }
  }

  if (configuredOutputGpio != GPIO_IS_NOT_CONFIGURED && !isDryContactGpio(configuredOutputGpio)) {
    digitalWrite(
      configuredOutputGpio,
      (vars.cascadeControl.output ^ settings.cascadeControl.output.invertState) ? HIGH : LOW
    );
  }
});

static Task externalPumpTask("External pump", [](void*) {
  static uint8_t configuredGpio = GPIO_IS_NOT_CONFIGURED;
  const uint32_t now = esp_timer_get_time() / 1000000;

  if (settings.externalPump.gpio != configuredGpio) {
    if (configuredGpio != GPIO_IS_NOT_CONFIGURED && !isDryContactGpio(configuredGpio)) {
      digitalWrite(configuredGpio, LOW);
      pinMode(configuredGpio, DISABLED);
    }

    if (GPIO_IS_VALID_OUTPUT(settings.externalPump.gpio)) {
      configuredGpio = settings.externalPump.gpio;
      if (!isDryContactGpio(configuredGpio)) {
        pinMode(configuredGpio, OUTPUT);
      }

    } else if (configuredGpio != GPIO_IS_NOT_CONFIGURED) {
      configuredGpio = GPIO_IS_NOT_CONFIGURED;
    }
  }

  if (configuredGpio == GPIO_IS_NOT_CONFIGURED) {
    if (vars.externalPump.state) {
      vars.externalPump.state = false;
      vars.externalPump.lastEnabledTime = now;

      ESP_LOGI(L_EXTPUMP, "Disabled: use = off");
    }

    return;
  }

  if (!vars.master.heating.enabled && heatingEnabled) {
    heatingEnabled = false;
    heatingDisabledTime = millis();

  } else if (vars.master.heating.enabled && !heatingEnabled) {
    heatingEnabled = true;
  }

  if (!settings.externalPump.use) {
    if (vars.externalPump.state) {
      vars.externalPump.state = false;
      vars.externalPump.lastEnabledTime = now;

      ESP_LOGI(L_EXTPUMP, "Disabled: use = off");
    }

  } else if (vars.externalPump.state && !heatingEnabled) {
    if (extPumpStartReason == PumpStartReason::HEATING && millis() - heatingDisabledTime > (settings.externalPump.postCirculationTime * 1000u)) {
      vars.externalPump.state = false;
      vars.externalPump.lastEnabledTime = now;

      ESP_LOGI(L_EXTPUMP, "Disabled: expired post circulation time");

    } else if (extPumpStartReason == PumpStartReason::ANTISTUCK && millis() - externalPumpStartTime >= (settings.externalPump.antiStuckTime * 1000u)) {
      vars.externalPump.state = false;
      vars.externalPump.lastEnabledTime = now;

      ESP_LOGI(L_EXTPUMP, "Disabled: expired anti stuck time");
    }

  } else if (vars.externalPump.state && heatingEnabled && extPumpStartReason == PumpStartReason::ANTISTUCK) {
    extPumpStartReason = PumpStartReason::HEATING;

  } else if (!vars.externalPump.state && heatingEnabled) {
    vars.externalPump.state = true;
    externalPumpStartTime = millis();
    extPumpStartReason = PumpStartReason::HEATING;

    ESP_LOGI(L_EXTPUMP, "Enabled: heating on");

  } else if (!vars.externalPump.state && (vars.externalPump.lastEnabledTime == 0 || now - vars.externalPump.lastEnabledTime >= settings.externalPump.antiStuckInterval)) {
    vars.externalPump.state = true;
    externalPumpStartTime = millis();
    extPumpStartReason = PumpStartReason::ANTISTUCK;

    ESP_LOGI(L_EXTPUMP, "Enabled: anti stuck");
  }

  if (!isDryContactGpio(configuredGpio)) {
    digitalWrite(
      configuredGpio,
      (vars.externalPump.state ^ settings.externalPump.invertState) ? HIGH : LOW
    );
  }
});

void initControl() {
  #ifdef UMDU_BYPASS_RELAY_GPIO
    if (GPIO_IS_VALID_OUTPUT(UMDU_BYPASS_RELAY_GPIO)) {
      pinMode(UMDU_BYPASS_RELAY_GPIO, OUTPUT);
      vars.bypassRelay.supported = true;
      updateBypassRelay();
    }
  #endif

  #ifdef UMDU_DRY_CONTACT_GPIO
    if (GPIO_IS_VALID_OUTPUT(UMDU_DRY_CONTACT_GPIO)) {
      pinMode(UMDU_DRY_CONTACT_GPIO, OUTPUT);
      digitalWrite(UMDU_DRY_CONTACT_GPIO, LOW);
      vars.dryContact.supported = true;
    }
  #endif

  overheatProtectionTask.setEnabledWhen([] {
    return vars.slave.connected;
  });

  appTaskManager.addTask(freezeProtectionTask.setInterval(1000));
  appTaskManager.addTask(emergencyTask.setInterval(1000));
  appTaskManager.addTask(overheatProtectionTask.setInterval(1000));
  appTaskManager.addTask(cascadeTask.setInterval(1000));
  appTaskManager.addTask(externalPumpTask.setInterval(1000));
  #ifdef UMDU_DRY_CONTACT_GPIO
    appTaskManager.addTask(dryContactTask.setInterval(1000));
  #endif
  #ifdef UMDU_BYPASS_RELAY_GPIO
    appTaskManager.addTask(bypassTask.setInterval(100));
  #endif
}
