# OpenTherm Gateway by umdu

**[Инструкция на русском языке](README.RU.md)** · [umdu documentation](https://docs.umdu.ru/) · [Fork releases](https://github.com/umduru/OTGateway/releases)

The `umdu_ot` branch adapts [Laxilef/OTGateway v2.0.4](https://github.com/Laxilef/OTGateway/releases/tag/v2.0.4)
to the umdu_ot board with an ESP32-S3-WROOM-1 N16R8. It keeps the 16 MB
partition layout, BLE, USB CDC, two 1-Wire connectors, a Russian web
interface and Russian MQTT Discovery labels.

* U6 switches the boiler between the gateway and an external thermostat on
  THERM. Emergency mode can temporarily release U6.
* K1 provides one dry contact for manual control, the external pump or the
  cascade output. Disable the active automatic mode before selecting the other.
* The board uses GPIO14/13 for OpenTherm RX/TX, GPIO10 for the RX indicator,
  GPIO5/4 for sensors, GPIO8 for active-low U6 and GPIO7 for active-high K1.

## Upgrading from 1.6.0

Export the JSON backup before updating. Use the matching application and
LittleFS images from the same **umdu_ot** build. Replacing LittleFS clears
settings. Be prepared to reconnect to the access point. Restore the backup
in the new web interface and check the network, sensors and relay modes
before returning the controller to service.

Version 2 uses section-specific HTTP endpoints and scalar MQTT topics.
The two relay commands at `POST /api/vars` and the `bypassRelay` and
`dryContact` MQTT subtopics retain their 1.6 names and ON/OFF payloads.
See the [migration guide](README.RU.md) for the API, Discovery and flashing details.
For the underlying control algorithms, see the [upstream wiki](https://github.com/Laxilef/OTGateway/wiki).

## Build

Use PlatformIO Core 6.2+, Python 3.13, intelhex, Git and Node.js 24.15+ with npm.
Run the following command at the root of this fork.

```sh
platformio run --environment umdu_ot
```

The `build/` directory contains the application, factory image, ELF and
LittleFS image. The factory image starts at 0x0 and LittleFS at 0xC90000.
The upstream Web Flasher does not support this board.

[GNU GPL v3.0](LICENSE) · [Original project by Laxilef](https://github.com/Laxilef/OTGateway)
