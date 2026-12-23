# P1M5 Dongle Firmware

DSMR P1 dongle firmware: reads smart meter via P1 port, serves Web UI + REST API, optional MQTT client.

Built with **PlatformIO + Arduino** (ESP32), not ESPHome.

## Features

- **P1**: Serial2 GPIO 16/17, 115200 8N1, DSMR telegram parsing
- **Web**: Async HTTP server, WebSocket live stream, REST API
- **MQTT**: Optional TLS publish to a configurable broker
- **OTA**: Optional over-the-air updates

## Quick Start

```bash
# Test Web UI locally (no hardware)
cd web_simulator && python3 server.py

# Run unit tests
pio test -e test

# Build firmware
pio run

# Flash to device
./build-and-flash.sh
```

## Build with Docker

No local PlatformIO/toolchain needed:

```bash
docker compose run --rm build    # build firmware
docker compose run --rm shell    # interactive shell in the build env
```

Note: the unit tests (`pio test -e test`) run on real hardware, so they
require a connected ESP32 and are not run in Docker/CI.

Built binaries land in `.pio/build/<env>/` on the host.

## Soliseco mDNS discovery

The Soliseco build advertises an additional `_solisecoreader._tcp` service on
port 80 with the instance name `SolisecoReader`. Clients can browse that
service to discover the dongle hostname/IP and port. On the local Wi-Fi network,
open [SolisecoReader.local](http://SolisecoReader.local/) on a client that supports
mDNS. This alias follows the DHCP address. The serial hostname and existing
discovery services remain available.

After saving Wi-Fi settings over the setup network, the page displays the result
and the assigned IP address. On success it opens that address after the setup
network shuts down and the client returns to the local Wi-Fi network.

## HomeWizard P1 local API

The firmware advertises `_hwenergy._tcp` on port 80 and serves the HomeWizard
P1 local API v1 discovery document at `GET /api`. Meter measurements remain
available at `GET /api/v1/data`. This allows HomeWizard-compatible clients,
including supported Marstek configurations that accept a HomeWizard P1 meter,
to discover and read the dongle. The existing hostname and other mDNS services
are unchanged.

## Optional Marstek CT003 UDP meter

The Soliseco build can emulate a Marstek CT003 meter over UDP port 12345. It is
**disabled by default** and can be enabled from the dongle settings page (or
`PATCH /api/ct003?enabled=1`; disable with `enabled=0`). The setting is stored
in NVS. `GET /api/ct003` reports support, enabled/listening state, meter
identity and active battery count.

This implementation uses no Bluetooth/NimBLE stack and keeps the standard
partition table. Grid values come from the merged P1 snapshot and replies stop
when the P1 grid is stale. Because no Bluetooth provisioning is advertised,
verify that the target Marstek app/firmware supports CT003 onboarding without
Bluetooth before relying on it for a new installation.

## User Documentation

See **[docs/](docs/)** for user-facing guides:

- [User Manual](docs/USER_MANUAL.md) — what it does and how to install it
- [LED Indicator](docs/LED_INDICATOR.md) — LED colour/blink meanings
- [Hardware](docs/HARDWARE.md) — pinout, meter connection, buttons & reset

## Developer Documentation

See **[DEV.md](DEV.md)** for the development & testing workflow (stable boot →
WiFi → P1 → meter test) and NVS/WiFi troubleshooting.

## Configuration

Edit `src/config.h`:

```cpp
#define FIRMWARE_VERSION_BASE "v1.0.47"
#define ENABLE_P1_READER 1    // P1 meter reading
#define ENABLE_MQTT 1         // MQTT client
#define ENABLE_OTA 1          // OTA updates
```

WiFi/MQTT settings via Web UI at `http://<device-ip>/settings`

## Project Structure

```
├── src/              # Source code
├── test/             # Unit tests & P1 simulator
├── web_simulator/    # Local web UI testing
├── scripts/          # Build, flash & release scripts
├── docs/             # User & developer documentation
└── DEV.md            # Development guide
```

## Credits

The P1M5 dongle hardware was originally developed by **Re.alto** (an Elia
subsidiary, since closed). The project draws inspiration from the open-source
[plan-d-io P1-dongle](https://github.com/plan-d-io/P1-dongle) project.

## License

This project is licensed under the **Mozilla Public License 2.0 (MPL-2.0)** —
see [LICENSE](LICENSE). Third-party library licenses are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Copyright © 2026 OpenWatt srl.
