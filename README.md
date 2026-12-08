# GEM OS v1.1.8

Custom C++20 / ESP-IDF firmware for the **Game Bub (Rev 4)** open-source FPGA handheld (ESP32-S3 + Xilinx XC7A35T).

## Screenshots
<img width="360" height="240" alt="gemos_20261207_211747" src="https://github.com/user-attachments/assets/dd170b4c-5c66-43ec-81bc-35bc3c95b6ea" />
<img width="360" height="240" alt="gemos_20261207_211757" src="https://github.com/user-attachments/assets/0e504f0f-0eab-42ff-b6f3-4e588aec0aae" />
<img width="360" height="240" alt="gemos_20261207_211811" src="https://github.com/user-attachments/assets/4fb9168b-5172-4ceb-acc4-6eafa38b110d" />


## Highlights
- **Standalone Distribution:** `gem_os.uf2` bundles both the GEM OS firmware (`factory` partition) and the complete `system_data` FAT partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, and open-source DMG/CGB/GBA replacement BIOSes)—no stock firmware flash required beforehand.
- **Embedded 8-Bit Splash Logo:** Zero-heap streaming Heatshrink + RLE boot splash.
- **Built-In Handhelds:** Native support for `.gb`, `.gbc`, and `.gba` ROMs (plus physical cartridges) using the bundled `/system/gameboy.bit.hs` and `/system/gba.bit.hs` cores.
- **In-Game Home Menu Overlay:** Press `HOME` while playing to pause the core over a darkened live frame with **Resume Game**, **Restart Core** (in-place reset without reloading from SD), live **DMG Palette** and **Color Profile** (GB/GBC/GBA), persistent per-ROM **RTC Override** (`Auto` / `Force On` / `Force Off` saved in `/sdcard/system/rom_overrides.cfg`), and **Save & Exit**.
- **Dynamic External Core Discovery (`/sdcard/cores/`):** Drop any community core folder containing `core.json`, `files.json`, and its `gamebub_rev4` `.bit`/`.bit.hs` bitstream into `/sdcard/cores/`. GEM OS automatically indexes supported ROM extensions, auto-launches single-match cores, and offers a **Select Core** menu with per-folder memory (`/sdcard/system/folder_cores.cfg`) when multiple cores share an extension.
- **GB / GBC / GBA Color & Palettes:** Stock mGBA DMG palettes (**Grayscale**, **DMG Green**, **GB Pocket**) and Pokefan531/hunterk color correction profiles (**Off**, **GBC / GBA**, **GBA AGS-101**, **Nintendo DS**, **DS Lite**, **NSO GBA**) persisted in NVS and adjustable live in-game.
- **Battery & Power Optimizations:** BQ27427 fuel gauge telemetry (voltage, %, live mA/mW draw), Wi-Fi `WIFI_PS_MIN_MODEM` power save (temporarily lifted during active box-art downloads), adaptive idle UI polling, and explicit LSM6DS3TRC IMU power-down on game exit.
- **Full Utility Suite:** Volume/brightness/timezone NVS persistence, Wi-Fi scanner + OSK, physical cartridge boot, fast gzip-indexed smart fuzzy box-art scraping (N64, NES, SNES, GB, GBC, GBA) with clean full-width browsing for unsupported systems, OS menu screenshots (`SELECT` -> `/sdcard/screenshots/` with toast notification), USB SD mass storage, Factory Reset with 4-digit PIN confirmation, **About & Credits**, and **System Diagnostics** in Settings (with safety prompt) showing per-core CPU %, SRAM, live mA/mW draw, uptime, and Wi-Fi IP.

## Build & Flash (ESP-IDF v6.x)
```powershell
idf.py set-target esp32s3
idf.py build
python pack_uf2.py
```
Copy `gem_os.uf2` (standalone prebuilt UF2 at the repository root, attached to each [GitHub Release](../../releases), and also written to `build/gem_os.uf2`) onto the Game Bub `GAME BUB` DFU UF2 drive.

## Attribution & Licenses
- **Game Bub Hardware, Gateware & Stock Firmware:** Eli Lipsitz (`https://github.com/elipsitz/gamebub`).
- **Open-Source Boot ROMs / BIOSes:** SameBoy DMG/CGB boot ROMs (MIT) and Cult-of-GBA-BIOS (MIT).
- **Libraries:** ESP-IDF (Apache-2.0), Heatshrink by Scott Vokes (ISC License).
- **Co-Development & Branding:** Created with Gemini (Google).
- **Release License:** `GPL-3.0-or-later`.

> [!TIP]
> **Optional Companion Tool — [GemOSUpdater](https://github.com/maturin44/GemOSUpdater)**
> Want an easier way to manage community cores? Drop **GemOSUpdater** onto your SD card to browse, install, update, and remove cores from `cores.gamebub.net` directly into `/sdcard/cores/`—no manual downloading or unzipping required.
