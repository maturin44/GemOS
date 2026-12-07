# GEM OS v1.0

Custom C++20 / ESP-IDF firmware for the **Game Bub (Rev 4)** open-source FPGA handheld (ESP32-S3 + Xilinx XC7A35T).

## Highlights
- **Embedded 8-Bit Splash Logo:** Zero-heap streaming Heatshrink + RLE boot splash.
- **Built-In Handhelds:** Native support for `.gb`, `.gbc`, and `.gba` ROMs (plus physical cartridges) using the stock internal `/system/gameboy.bit.hs` and `/system/gba.bit.hs` cores.
- **Dynamic External Core Discovery (`/sdcard/cores/`):** Drop any community core folder containing `core.json`, `files.json`, and its `gamebub_rev4` `.bit`/`.bit.hs` bitstream into `/sdcard/cores/`. GEM OS automatically indexes supported ROM extensions, auto-launches single-match cores, and offers a **Select Core** menu with per-folder memory (`/sdcard/system/folder_cores.cfg`) when multiple cores share an extension.
- **GB / GBC / GBA Color & Palettes:** Stock mGBA DMG palettes (**Grayscale**, **DMG Green**, **GB Pocket**) and Pokefan531/hunterk color correction profiles (**Off**, **GBC / GBA**, **GBA AGS-101**, **Nintendo DS**, **DS Lite**, **NSO GBA**) persisted in NVS.
- **Battery & Power Optimizations:** BQ27427 fuel gauge telemetry (voltage, %, live mA/mW draw), Wi-Fi `WIFI_PS_MIN_MODEM` power save, adaptive idle UI polling, and explicit LSM6DS3TRC IMU power-down on game exit.
- **Full Utility Suite:** Volume/brightness/timezone NVS persistence, Wi-Fi scanner + OSK, physical cartridge boot, box-art scraping, USB SD mass storage, Factory Reset with 4-digit PIN confirmation, **About & Credits**, and hidden **Diagnostics** (`L + R + START`) with per-core CPU %, SRAM, live mA/mW draw, and **Reboot to DFU** (`X`).

## Build & Flash (ESP-IDF v5.3+ / v6.x)
```powershell
idf.py set-target esp32s3
idf.py build
python pack_uf2.py
```
Copy `build/gem_os.uf2` onto the Game Bub TinyUF2 DFU drive.

## Attribution & Licenses
- **Game Bub Hardware & Stock Firmware:** Eli Lipsitz (`https://github.com/elipsitz/gamebub`).
- **Libraries:** ESP-IDF (Apache-2.0), Heatshrink by Scott Vokes (ISC License).
- **Co-Development & Branding:** Created with Gemini (Google).
- **Release License:** `GPL-3.0-or-later`.

> [!TIP]
> **Optional Companion Tool — [GemOSUpdater](https://github.com/maturin44/GemOSUpdater)**
> Want an easier way to manage community cores? Drop **GemOSUpdater** onto your SD card to browse, install, update, and remove cores from `cores.gamebub.net` directly into `/sdcard/cores/`—no manual downloading or unzipping required.
