# Gadget3000

Keyboard-first cyberdeck & field multi-tool firmware for **M5Stack Tab5** (`ESP32-P4` + `ESP32-C6`, 1280×720 MIPI-DSI, 16 MB Flash, 32 MB PSRAM), built with **ESP-IDF v5.5.6** and **LVGL 9.6.1**.

## Previews

| Gray Theme (Default) | Aqua Theme |
| :---: | :---: |
| ![Gadget3000 Gray theme interface contact sheet](docs/previews/ui-gray.png) | ![Gadget3000 Aqua theme interface contact sheet](docs/previews/ui-aqua.png) |

Regenerate both contact sheets directly from the LVGL C UI sources and embedded TrueType fonts with `python3 tools/gen_ui_contact_sheets.py`.

## Implemented Features

- **Markdown & Tables**: Live Markdown editor + spreadsheet/table editor with offline Chinese IME (Pinyin / Wubi86) and 9 recent files (`1`–`9`).
- **Serial Console**: Dedicated USB Serial (CDC-ACM / CH34x / CP210x / FTDI) and BLE Serial (`FFE1` / `FFF6` / Nordic NUS), Line (with Zsh-style history prefix search) & Live (minicom) modes, real-time timestamped session logging.
- **Secure Shell (SSH)**: VT100/dumb/xterm client with password & SD-card SSH key auth, Line & Live modes, reorderable host list (`Ctrl+[/]`).
- **Telnet**: Standalone RFC 854/1073/1091 Telnet client with VT100/dumb/xterm terminal, `ECHO`/`SGA`/`TTYPE`/`NAWS` negotiation, Line & Live modes, and reorderable host list (`Ctrl+[/]`).
- **UVC Capture**: USB Video Class camera viewer with fullscreen and JPEG snapshot capture to `/sdcard/Gadget3000/dcim`.
- **File Manager**: 2-column browser defaulting to `/sdcard/Gadget3000` (with `/` toggle to SD root), text/JPEG/PNG image preview, file ops.
- **Global Screenshot**: Press `Alt+P` or `PrintScreen` anywhere (including modals, KVM, and ELF apps) to save a lossless 1280×720 PNG to `/sdcard/Gadget3000/dcim/` (auto-synced to Nextcloud).
- **Media Streaming**: Low-latency MJPEG / JPEG / H.264 stream viewer with PPA acceleration, fullscreen, snapshot, and reorderable streams (`Ctrl+[/]`).
- **ToDo (Nextcloud Tasks)**: CalDAV (`VTODO`) task manager with selectable task list (auto-selects the 1st list if multiple exist), direct home-screen preview, offline SD cache, and CTag delta sync.
- **Utility**:
  - **Dictionary**: Offline multi-dictionary lookup (English, Simplified Chinese, Idioms, Thesaurus, Chinese-Japanese / Japanese-Chinese, English-Japanese / Japanese-English) from `/sdcard/dict/*.g3kdict` using ROM zlib block decompression. The screen opens before SD loading begins and shows progress for each dictionary. You can type a query while the indexes load or press Esc to clear it and Esc again to leave.
  - **Calculator**: Scientific expression evaluator (DEG/RAD, trig/log/factorial, memory, history, HEX/BIN16 preview).
  - **Weather**: Open-Meteo current + 24h hourly + 7-day forecast with city search & local cache.
  - **Calendar**: Gregorian month grid with Nextcloud CalDAV (`VEVENT`) agenda.
  - **NetDiag**: Interface/link telemetry, ICMP Ping, RFC 1035 DNS NSLookup (`A`/`AAAA`/`CNAME`/`MX`/`NS`/`TXT`/`PTR`), ICMP Traceroute, parallel TCP Port Scan with banner grab, HTTP/TLS Probe, and `/24` LAN ICMP sweep.
- **ELF Apps**: Dynamic RISC-V ELF app loader (`/sdcard/Gadget3000/apps/*.elf`) with embedded `.g3k_meta` name/version headers, a grayscale pause menu and on-device configuration for running apps. Bundled apps in `elf_apps/`: **Apotris**, **Dr. Mario**, and **MPD Remote**.
- **Nextcloud Sync**: Power-aware 3-way bidirectional WebDAV sync for `/sdcard/Gadget3000` (deletion propagation, newer-wins conflict resolution, OCS User ID resolution for email logins, `notify_push` WebSocket real-time updates, TLS keep-alive session reuse, sleep-paused, exponential backoff; static `/sdcard/dict` and `/sdcard/fonts` stay local).
- **Peripherals & Power**: USB HID keyboard/mouse, USB game controllers (XInput / Switch / HID), Tab5 I2C Keyboard, Ugoos UR02 BLE HID remote (dual-link HOGP + SMP bonding, Air Mouse, long-press Back for `Alt+Q`, Ch+/Ch- paging, Vol/Mute passthrough to ELF apps), adaptive keyboard/gamepad/remote keybar icons, touch enable/disable toggle, auto-dim (monochrome contrast compression below 50% backlight), auto-sleep, and auto turn-off.

## Configure a running ELF app

Press **Alt+Z** or the controller menu button and choose **App Config**. This entry appears when the running app registers settings with the ELF SDK. The app stays paused while you edit.

- Use **Up/Down** to select a setting. **Left/Right** or **[ / ]** adjust values and cycle choices.
- Press **Enter** to toggle a switch, edit a number or text field, or review an action. Press **Enter** again to save an edit or confirm an action. You can also tap the rows and controls.
- Press **Esc** to cancel an edit or return to the system menu. Choose **Resume** to continue the app. Each app controls how its settings are saved.

The HTTP portal on port 80 is disabled by default. Copy ELF files to `/sdcard/Gadget3000/apps/` and launch them from **ELF Apps**. The optional portal is controlled at build time by `CONFIG_G3K_WEB_PORTAL`.

## Embedded Fonts

TrueType fonts from `assets/fonts/` are embedded directly into firmware (`.rodata` XIP in PSRAM, zero SD card I/O at boot):

- `Inter-Regular.ttf`
- `Inter-SemiBold.ttf`
- `JetBrainsMono-Regular.ttf`
- `NotoSansSC-Subset.ttf`

## Converting macOS Apple Dictionaries

Generate offline `.g3kdict` files directly from your installed macOS system dictionaries (enable any dictionaries you want in macOS **Dictionary.app → Settings**), then copy the generated `build/dict_sd/*.g3kdict` files to `/sdcard/dict/`:

```bash
python3 tools/convert_apple_dict.py --list   # Inspect discovered system dictionaries
python3 tools/convert_apple_dict.py          # Convert all to build/dict_sd/
```

## Roadmap / Planned Features

- [ ] **Serial Console Enhancements**
  - Hex TX/RX view, saved command macros (AT / router / Linux quick-send presets), and XMODEM/YMODEM file transfer for embedded recovery.
- [ ] **USB Serial Scanner Input**
  - Barcode / QR code scanner support over USB Serial (CDC-ACM / VCP), routing scanned payloads into focused inputs, Markdown/Sheet cells, or search fields.
- [ ] **Morse Code Straight Key & Iambic Key Support**
  - Straight key and dual-paddle iambic keyer (Mode A / Mode B) input with adjustable WPM, audio sidetone, and live Morse decoding / text entry.
- [ ] **KeePass Manager** (`.kdbx` Password Vault)
  - Offline KeePass KDBX 3.1 / 4.x vault reader & manager on SD card (Nextcloud WebDAV sync compatible), Argon2d/id + AES-256 / ChaCha20 decryption, TOTP (`otpauth://`) live code generator, auto-lock on sleep/idle, and optional USB HID / NanoKVM-USB auto-type.

## Build & Deploy

Gadget3000 uses a 16 MB Flash layout with a 1.5 MB `factory` Wi-Fi OTA recovery stub (`ota_stub/`) and a 14.3 MB `ota_0` main app partition (`partitions.csv`).

```bash
# Build both firmware images
(cd ota_stub && idf.py build)
idf.py build

# Initial USB flash (bootloader + partition table + ota_stub + gadget3000)
python3 tools/ota_flash.py --usb /dev/cu.usbmodem*

# Subsequent Wi-Fi OTA updates (enter Settings -> About -> Wi-Fi OTA Update on Tab5)
python3 tools/ota_flash.py --host <tab5-ip-or-hostname.local>
# or via curl / Web UI at http://<tab5-ip>/
curl -X POST --data-binary @build/gadget3000.bin http://<tab5-ip>/ota
```
