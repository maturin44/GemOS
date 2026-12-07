# GEM OS v1.0 for Game Bub (Rev 4)

**GEM OS** is a custom, lightweight C++20 / ESP-IDF firmware and operating system for the **Game Bub (Rev 4)** open-source FPGA handheld (ESP32-S3 + Xilinx XC7A35T). Designed for speed, modularity, and low power draw, it replaces the stock menu with an auto-launching ROM browser, dynamic community core discovery, and built-in hardware diagnostics.

## Key Features & Changes
- **Built-In Handheld Support:** Native `.gb`, `.gbc`, and `.gba` ROM launching—plus physical cartridge boot—using the stock internal `/system/` bitstreams.
- **Dynamic Community Core Discovery (`/sdcard/cores/`):** Community cores are unbundled to keep the `.uf2` lean. Drop any core folder containing `core.json`, `files.json`, and its `gamebub_rev4` `.bit`/`.bit.hs` bitstream into `/sdcard/cores/` and GEM OS will automatically discover it and index its supported ROM extensions.
  - **Smart Auto-Launch & Folder Memory:** Single-match cores launch immediately with no extra menus. When multiple cores share a file extension, GEM OS opens a **Select Core** prompt with an option to remember your choice per folder (`/sdcard/system/folder_cores.cfg`).
- **Fast ROM Browser & Box Art:** Cached `.gbidx` directory indexing (auto-refreshed when new cores are added), dedicated system badges (`GB`, `GBC`, `GBA`, `NES`, `SFC`, `N64`, plus automatic uppercase extension badges for other systems), hidden file support, and on-device Wi-Fi box-art scraping.
- **GB / GBC / GBA Palettes & Color Correction:** Includes stock mGBA DMG palettes (**Grayscale**, **DMG Green**, **GB Pocket**) and Pokefan531/hunterk color correction profiles (**Off**, **GBC / GBA**, **GBA AGS-101**, **Nintendo DS**, **DS Lite**, **NSO GBA**), all persisted in NVS.
- **Power & Memory Optimizations:** Zero-heap streaming 8-bit boot splash, Wi-Fi `WIFI_PS_MIN_MODEM` power save, adaptive idle UI polling, and explicit LSM6DS3TRC IMU power-down on game exit.
- **Full Utility Suite:** USB SD card mass storage, Wi-Fi scanner with on-screen keyboard, NVS-persisted volume/brightness/timezone, and Factory Reset with 4-digit PIN confirmation.
- **Hidden Diagnostics (`L + R + START`):** Live per-core CPU load %, internal SRAM usage, BQ27427 real-time battery voltage and mA/mW power draw, Wi-Fi IP, and one-button **Reboot to DFU** (`X`).

## Installation
1. Put your Game Bub (Rev 4) into TinyUF2 DFU mode (hold **Power + Volume Down** while powering on, or use **Diagnostics → X** if already running GEM OS).
2. Copy `gem_os.uf2` onto the mounted DFU drive.
3. *(Optional)* Drop any community core folders into `/sdcard/cores/` on your SD card.

## License & Attribution
Released under **GPL-3.0-or-later**. Built for Eli Lipsitz's open-source [Game Bub](https://github.com/elipsitz/gamebub) hardware using ESP-IDF (Apache-2.0) and Heatshrink (ISC).
