# AGENTS.md — P1M5 Firmware

> See `openwatt-infra/AGENTS.md` for the global OpenWatt v2 agent playbook.
> This file covers firmware-specific conventions.

---

## Repo

`openwatt-firmware-p1m5` — P1M5 dongle firmware (ESP32 / PlatformIO / Arduino).

---

## Build System

- `platformio.ini` — environments: `openwatt` (default) and `soliseco` for the
  ESP32, `openwatt-esp32s3` and `soliseco-esp32s3` for the ESP32-S3 + W5500
  Ethernet board (see `src/board.h`)
- `src/customer_config.py` — generates `src/customer_config.h` from
  `src/customers/<customer>.json` (run as PlatformIO pre-script, or standalone:
  `python3 src/customer_config.py src/customers/openwatt.json`)
- `scripts/build_templates.py` — compiles HTML/CSS templates into C++ headers
- `scripts/rename_firmware.py` — renames output to `p1m5_v<version>-<chip>-<variant>.bin`
- `scripts/build_secrets.py` — injects secrets at build time (see §Secrets)

## Customer Config

Each customer has a JSON file in `src/customers/`:

```json
{
  "customer": "openwatt",
  "display_name": "OpenWatt",
  "version_suffix": "ow",
  "ap_ssid_prefix": "OpenWatt",
  "salt_string": "CHANGE_ME_SALT",
  "mqtt": { "broker_host": "mqtt.openwatt.eu", "broker_port": 8883 },
  "ota": { "firmware_url": "https://api.openwatt.eu/api/p1m5/firmware" },
  "features": { "json_api_enabled": true, "mqtt_settings_ui": false },
  "theme": { "primary": "#2563eb", ... }
}
```

The `ota.firmware_url` field defaults to `https://api.openwatt.eu/api/p1m5/firmware` if omitted.

An optional `mdns` object advertises an additional DNS-SD service on port 80:

```json
"mdns": { "service": "solisecoreader", "instance": "SolisecoReader" }
```

It is currently present only in `soliseco.json`. The generator emits
`MDNS_SERVICE_NAME` and `MDNS_INSTANCE_NAME` only when both fields are set;
other builds compile without the extra service. This does not replace the
existing device hostname or other mDNS services.

## Coding Conventions

- Indentation: 4 spaces
- Quotes: single quotes (C++), double quotes (JSON/Python strings)
- Line length: 88 characters
- C++: use `#ifndef` guards for build-time-overridable defines

## Secrets

- `SALT_STRING`, `MQTT_BROKER_HOST`, and `OTA_FIRMWARE_URL` are injected at
  build time via customer JSON or CI secrets.
- The repo ships with `CHANGE_ME_SALT` / `mqtt.example.com` /
  `https://api.openwatt.eu/api/p1m5/firmware` as defaults.
- **Never commit real credentials.**

## Branching

- `main` is the only long-lived branch and must build for every board. A board
  is a build target (`platformio.ini` + `src/board.h`), never a branch.
- Work on short-lived `feat/…` and `fix/…` branches, merged into `main` by PR.
- Create `release/X.Y` only to patch a shipped version while `main` moves on.
  Fixes land in `main` first and are cherry-picked.

## Firmware names

`p1m5_v<version>-<chip>-<variant>.bin`, for example
`p1m5_v1.1.0-rc7-esp32s3-ow.bin`. The dongle reports the same string, without
`p1m5_` and `.bin`, as its version. The chip comes from the board definition and
the variant from `version_suffix` in the customer JSON.

| | `ow` | `soliseco` |
|---|---|---|
| `esp32` | `openwatt` | `soliseco` |
| `esp32s3` | `openwatt-esp32s3` | `soliseco-esp32s3` |

Versions up to v1.1.0-rc6 have no chip in the name; they are all ESP32.

## Releasing

1. Bump `FIRMWARE_VERSION_BASE` in `src/config.h` in a PR to `main`
2. Follow `docs/PRE_RELEASE_REVIEW.md` checklist
3. Tag the merge commit on `main` as `vX.Y.Z-rcN` or `vX.Y.Z` and push the tag.
   `.github/workflows/release.yml` builds, checks and publishes every image
