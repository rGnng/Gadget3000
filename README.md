# Gadget3000

Keyboard-first cyberdeck & field multi-tool firmware for **M5Stack Tab5** (`ESP32-P4` + `ESP32-C6`, 1280×720 MIPI-DSI, 16 MB Flash, 32 MB PSRAM), built with **ESP-IDF v5.5.6** and **LVGL 9.6.1**.

## Implemented Features

- **Markdown & Tables**: Live Markdown editor + spreadsheet/table editor with offline Chinese IME (Pinyin / Wubi86) and 9 recent files (`1`–`9`).
- **Serial Console**: Dedicated USB Serial (CDC-ACM / CH34x / CP210x / FTDI) and BLE Serial (`FFE1` / `FFF6` / Nordic NUS), Line (with Zsh-style history prefix search) & Live (minicom) modes, real-time timestamped session logging.
- **Secure Shell (SSH)**: VT100/dumb/xterm client with password & SD-card SSH key auth, Line & Live modes, reorderable host list (`Ctrl+[/]`).
- **UVC Capture**: USB Video Class camera viewer with fullscreen and JPEG snapshot capture to `/sdcard/Gadget3000/dcim`.
- **File Manager**: 2-column browser defaulting to `/sdcard/Gadget3000` (with `/` toggle to SD root), text/image preview, file ops.
- **Media Streaming**: Low-latency MJPEG / JPEG / H.264 stream viewer with PPA acceleration, fullscreen, snapshot, and reorderable streams (`Ctrl+[/]`).
- **ToDo (Nextcloud Tasks)**: CalDAV (`VTODO`) task manager with selectable task list (auto-selects the 1st list if multiple exist), direct home-screen preview, offline SD cache, and CTag delta sync.
- **Utility**:
  - **Dictionary**: Offline multi-dictionary lookup (English, Simplified Chinese, Idioms, Thesaurus, Chinese-Japanese / Japanese-Chinese) from `/sdcard/Gadget3000/dict/*.g3kdict` using ROM zlib block decompression.
  - **Calculator**: Scientific expression evaluator (DEG/RAD, trig/log/factorial, memory, history, HEX/BIN16 preview).
  - **Weather**: Open-Meteo current + 24h hourly + 7-day forecast with city search & local cache.
  - **Calendar**: Gregorian month grid with Nextcloud CalDAV (`VEVENT`) agenda.
  - **NetDiag**: Interface/link telemetry, ICMP Ping, RFC 1035 DNS NSLookup (`A`/`AAAA`/`CNAME`/`MX`/`NS`/`TXT`/`PTR`), ICMP Traceroute, parallel TCP Port Scan with banner grab, HTTP/TLS Probe, and `/24` LAN ICMP sweep.
- **Nextcloud Sync**: Power-aware automatic WebDAV sync for `/sdcard/Gadget3000` (TLS keep-alive session reuse, sleep-paused, exponential backoff, skips `/dict` and `/fonts`).
- **Peripherals & Power**: USB HID keyboard/mouse, Tab5 I2C Keyboard, Ugoos UR02 BLE HID remote (dual-link HOGP + SMP bonding + Air Mouse), auto-dim (monochrome darkened), auto-sleep, and auto turn-off.

## SD Card Fonts

TrueType fonts are loaded once from `/sdcard/fonts/` into PSRAM at boot (with automatic fallback to built-in LVGL Montserrat if missing). Copy the 4 files from `assets/fonts/` to `/sdcard/fonts/`:

- `Inter-Regular.ttf`
- `Inter-SemiBold.ttf`
- `JetBrainsMono-Regular.ttf`
- `NotoSansSC-Subset.ttf`

## Converting macOS Apple Dictionaries

Generate offline `.g3kdict` files on macOS from Apple Dictionaries (via LookItUp indexes or raw `Body.data` bundles), then copy the generated `build/dict_sd/*.g3kdict` files to `/sdcard/Gadget3000/dict/`:

```bash
python3 tools/convert_apple_dict.py
```

## Roadmap / Planned Features

- [ ] **APRS** (Automatic Packet Reporting System)
  - 1200 baud Bell 202 AFSK / AX.25 packet decode & encode (via 3.5mm audio jack / ES8388 or external TNC / KISS over USB/BLE Serial), APRS-IS over Wi-Fi, station list / messages / beacon log.
- [ ] **POCSAG** (Pager Protocol)
  - 512 / 1200 / 2400 bps POCSAG numeric & alphanumeric message decoding/encoding (via Sub-GHz RF module on Ext.Port1 such as CC1101/SX1278/Si4463, discriminator audio, or RTL-SDR/USB serial), RIC filter & message archive.
- [ ] **KeePass Manager** (`.kdbx` Password Vault)
  - Offline KeePass KDBX 3.1 / 4.x vault reader & manager on SD card (Nextcloud WebDAV sync compatible), Argon2d/id + AES-256 / ChaCha20 decryption, TOTP (`otpauth://`) live code generator, auto-lock on sleep/idle, and optional USB HID / NanoKVM-USB auto-type.

## Build & Deploy

```bash
idf.py build
python tools/deploy_tab5.py -p /dev/cu.usbmodem*
```
