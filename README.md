# OpenGND S1 Firmware

> **Hardware**: [OpenGND S1 Product Page](https://opengnd.com/s1) · [Buy OpenGND S1 (US Store)](https://opengnd.com/s1/buy) · [Docs](https://docs.opengnd.com)

Open-source ESP32-S3 firmware and community board support for **OpenGND S1** (Apache-2.0).

## Firmwares & Community Board Support

| Firmware | Directory | Version | Description |
| :--- | :--- | :--- | :--- |
| **AI Buddy (`convoai-clock`)** | `firmware/convoai-clock` | `v1.1.0` | Voice AI companion with BYOK / LAN chat, NVS alarms & timers, Hardware Function Tools RPC, and local recording sync. |
| **PocketNote (`offline-recorder`)** | `firmware/offline-recorder` | `v2.0.0` | 100% standalone ESP32-S3 AI voice recorder with 3 visual modes (`SPEC`/`TAPE`/`ASR`), LAN Whisper live subtitles, TF storage, and low-battery Wi-Fi auto-off. |
| **Muse Gadget SDK Community Port (`muse-gadget-bsp`)** | `firmware/muse-gadget-bsp` | `v1.0.3` | Independent community OpenGND S1 board support for the open-source `facebookincubator/muse-gadget-sdk` (synced with upstream `main` `6a1630e`; multilingual CJK/Latin subtitles, BLE pairing with the Muse iOS/Android app + 5-point battery safety; not affiliated with or endorsed by Meta). |

## Shared Components (`components/`)

- `opengnd_board_power` — Hardware power supervisor (`ognd_pwr_sup`), dual-stage RWDT, physical power cut-off, and UVLO battery protection.
- `opengnd_lcd_hil`, `opengnd_utf8_font`, `opengnd_fw_switcher`, `opengnd_webota`, `opengnd_skin_runtime` — Display, typography, and update runtime components.

## Build (ESP-IDF)

```bash
cd firmware/convoai-clock   # or firmware/offline-recorder
idf.py set-target esp32s3
idf.py build
```

## Flashing & Switching

Prebuilt signed binaries and one-click firmware switching are available via **OpenGND Hub** at https://opengnd.com/studio.

- Documentation: https://docs.opengnd.com
- Community: https://discord.gg/8Gx47wz7r
