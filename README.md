# GEM OS v1.2.0

Custom C++20 / ESP-IDF firmware for the **Game Bub (Rev 4)** open-source FPGA handheld (ESP32-S3 + Xilinx XC7A35T).

---

## Screenshots

| Boot Splash | Synthwave Home Screen |
| :---: | :---: |
| <img src="docs/screenshots/boot_splash.png" width="360" height="240" alt="GEM OS Boot Splash Screen" /> | <img src="docs/screenshots/home_screen.png" width="360" height="240" alt="GEM OS Modern Synthwave Home Screen" /> |
| **Power & Cartridge Menu** | **Physical Cartridge Info & Cheats** |
| <img src="docs/screenshots/power_cart_menu.png" width="360" height="240" alt="GEM OS Power and Cartridge Menu" /> | <img src="docs/screenshots/cart_info_cheats.png" width="360" height="240" alt="GEM OS Physical Cartridge Info and Cheats" /> |

---

## Highlights

- **Official Game Bub Dock Support (Stock Dock Firmware):** Plug right into the official Game Bub Dock with zero dock firmware changes—automatic HDMI TV output (with live hot-dock/undock switching or optional built-in screen while docked) and USB/Bluetooth controller support out of the box.
- **GameShark, Action Replay & Game Genie Cheats (ROMs & Cartridges):** Download and toggle cheats straight on the handheld—either before launching or live in-game via the **HOME** menu—for **GB, GBC, GBA, NES, and SNES**, including physical GBA and GB/GBC cartridges, without ever modifying your ROM files.
- **Redesigned Synthwave Home Screen (+ Classic Mode):** Start from a clean 4-tile retro synthwave dashboard (**Play Games**, **File Manager**, **Settings**, **Power & Cart**) with categorized Settings—or switch to **Classic Mode** in Settings to boot straight into the ROM browser.
- **Built-In SD File Manager:** Move, copy, rename, delete, and create folders directly on your Game Bub without pulling out the SD card.
- **Customizable In-Game Performance & Power HUD:** Minimal toggleable in-game overlay showing real-time **FPS**, **Power Draw (mA)**, **Battery %**, **CPU %**, **Free SRAM**, **FPGA Stall %**, and **Clock** in your choice of corner, style, and refresh rate.
- **Built-In FlashGBX Cartridge Utility:** Dump and flash physical GB, GBC, and GBA cartridges over USB with FlashGBX directly from the **Power & Cart** menu.
- **Automatic Smart Box Art (Libretro + LaunchBox Fallback):** Automatically wakes Wi-Fi when browsing titles missing box art, matches ROM hacks, homebrews, and ModRetro releases via LaunchBox fallback, and supports per-ROM refresh or batch scraping.
- **All-Day Battery & Smart 3-State Wi-Fi:** Wi-Fi automatically sleeps at 0 mA (`NET-IDLE`) when idle or in-game, wakes on demand for box art or cheats, and immediately returns to sleep once in-game downloads finish.
- **Standalone All-in-One UF2:** One `gem_os.uf2` image flashes both GEM OS and the complete `system_data` partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, FlashGBX cartridge firmware, and open-source DMG/CGB/GBA BIOSes)—no stock firmware flash needed first.

---

## What's New in v1.2.0 (Technical Recap vs. v1.1.x)

### Official Game Bub Dock & Stock v1.1.0 Parity
- **Stock-Compatible Dock Protocol:** Implements the official Game Bub Dock USB vendor protocol over TinyUSB alongside live VBUS hot-dock/undock detection and seamless HDMI / built-in LCD display switching (plus a **Dock Display** setting to keep the built-in LCD active while docked).
- **Docked Controller Support:** Supports up to 4 USB/Bluetooth controllers through the dock with unified menu and FPGA core input routing, `Home` and `Capture` (screenshot) button mapping, and a **Dock Swap A/B & X/Y** toggle.
- **Official v1.1.0 Hardware & Core Features:** Adopts GBA **Game Boy Player** support (enabled by default, live-toggleable in-game), optional **1-Second Power-On Hold** deep-sleep wake protection, hardware USB serial number reporting, stock-faithful direct hardware execution for physical cartridges, and GB/GBC/GBA Link Cable compatibility.
- **Hardware & Battery Safety Parity:** Adds mechanical 5V/3.3V cartridge slot switch stability interlocks prior to powering cartridge pins, plus BQ27427 battery thermal/voltage protection (cold-charge warnings, over-temperature and critical-battery auto-shutdown with status LED alerts).

### Unified Live Cheat Engine (`GB`, `GBC`, `GBA`, `NES`, `SNES`)
- **Consistent Pre-Launch & In-Game Sessions:** Cheats behave identically whether enabled from **ROM Options / Cart Info** before launch or toggled live via **HOME → Cheats**, with in-game cheat search and downloading built right into the overlay. Original ROM files on SD are never patched or modified.
- **CRC32 Identification, Source Picker & Manual Search:** Uses `libretro-database` as a single fast, consistent cheat source backed by full-ROM **CRC32 / No-Intro DAT** matching (including extensionless filenames and physical carts), a **Cheat Source Picker** when multiple regional revisions exist, and an on-screen keyboard **Manual Cheat Search** for ROM hacks and edge cases.
- **System-Specific Patch & RAM Engines:**
  - **GBA:** Action Replay v3 and GameShark v1–v3 decryption, ROM patching, live EWRAM/keypad-conditional cheats, and an IWRAM VBlank BIOS hook.
  - **GB / GBC:** Game Genie ROM patches and a high-capacity compressed multi-chunk SM83 WRAM hook with CGB `SVBK` bank safety.
  - **NES & SNES:** NES Game Genie / Pro Action Replay; SNES Game Genie ROM patches plus zero-allocation live WRAM writes (`jeremy.SNES`).
  - Unsupported cheat code types are filtered cleanly at cache time, and **Master** codes auto-enable only when another cheat is active.
- **Physical Cartridge Support:**
  - **GBA Cartridges:** Full-ROM CRC32 identification and native live EWRAM/BIOS cheats directly on hardware.
  - **GB / GBC Cartridges:** Boot directly on hardware exactly like stock by default, or opt into **Cartridge Cheat Mode** (powered by Lesserkuma's `fw_cart_backup.bin` over the FPGA bus) with an explicit exit confirmation prompt to write and verify SRAM save changes back to the physical cartridge (or exit cleanly untouched, including during the boot BIOS).

### UI, Navigation & Utility Upgrades
- **Modern Synthwave Home & Categorized Settings:** Replaces the flat Settings list with 5 organized categories (**Display & Audio**, **Emulation**, **Dock & Input**, **Network & Storage**, **System**), hides Home-duplicated actions in Modern mode, and preserves a **Classic Mode** option for direct-to-ROM-browser booting.
- **Physical Cartridge Info & Cheats Screen:** Reads cartridge header metadata (title, mapper, ROM/save size, full CRC32), resolves the No-Intro title, fetches box art on demand, and provides one-click Direct Boot, Cheat Mode, and GB/GBC Mode controls.
- **SD File Manager:** Full directory browser with **Open / Play ROM**, **Move (Cut)**, **Copy**, **Rename**, **Delete** (with confirmation), and **New Folder**.
- **Customizable In-Game Performance HUD:** Renders a lightweight 2-bit monochrome overlay directly onto game core framebuffers with selectable corner placement, compact/labeled style, refresh rate, and individual metric toggles (**FPS**, **CPU %**, **Free SRAM**, **Battery**, **Power Draw mA**, **Clock**, **FPGA Stall %**).
- **FlashGBX Cart Utility:** Dedicated low-latency FPGA FIFO ↔ USB CDC1 bridge allowing PC FlashGBX to dump and flash GB, GBC, and GBA cartridges without leaving GEM OS.
- **USB Composite Console, Diagnostics & SD Mass Storage:** Simultaneous Dock + USB CDC serial monitor (with early boot-log ring replay), DMA-mode TinyUSB Mass Storage tuned for ESP32-S3's 7-bit DWC2 `PktCnt` limit (4 KiB transfers) and clean cross-core teardown, plus a Diagnostics toggle for USB Serial/JTAG debugging.
- **Quality-of-Life Polish:** Volume (`0–100%`) and Brightness (`10–100%`) snap cleanly to exact **5%** increments everywhere; switching GB/GBC mode while in-game prompts for confirmation before rebooting unsaved progress.

### Smarter Box Art Scraping
- **On-Demand Auto-Wake & First-Title Check:** Entering the ROM browser or any subfolder automatically checks the first title, wakes parked Wi-Fi (`NET-IDLE`) when missing artwork is selected, and displays live **`WAKING...`** / **`LOADING...`** status badges (while never waking Wi-Fi for cached titles or folders).
- **Dual-Source Matching (Libretro + LaunchBox Fallback):** Follows Git symlinks on `libretro-thumbnails`, strips version/ModRetro/homebrew filename suffixes cleanly, and falls back to a pre-indexed **LaunchBox Games DB** catalog (`data/launchbox_index/`) decoded via ESP32-S3's ROM TJpgDec JPEG decoder and streaming libpng for ROM hacks and homebrews (e.g., *Pokémon Unbound*, *Apotris*). Includes per-ROM **Refresh Box Art** in ROM Options.

### Battery Life, Performance & Memory Hardening
- **3-State Wi-Fi Power Manager:** Color-coded status pill (**`NET`** green active / **`NET-IDLE`** yellow parked at 0 mA / **`NET-OFF`** red disabled) with 3-second modem sleep, 20-second full radio stop (`esp_wifi_stop`), 3-minute unreachable-AP auto-wake cooldown, inline enable/setup prompts when offline, and strict 0 mA radio parking throughout active gameplay and immediately after in-game cheat downloads.
- **Release Optimization & Efficiency:** Built with `-O2`, `CONFIG_TINYUSB_DEBUG_LEVEL=0`, STA-only Wi-Fi (removing SoftAP/Enterprise overhead), 500 ms headphone-detect polling, and adaptive 40 ms in-game loop wakeups when IMU and live RAM cheats are inactive.
- **512 KB Internal SRAM Reliability:** Non-throwing adaptive `RomIndex` chunking (`16 / 8 / 4 KiB`) with 2-byte index sorting (cutting sort recursion stack frames 7×), automatic Core 0 scraper pause before uncached `.gbidx` rebuilds or low-RAM screenshots, and Core 0 SRAM headroom guards prior to mbedTLS/image-decode allocations.

---

## Core Capabilities

- **Built-In Handhelds:** Native `.gb`, `.gbc`, and `.gba` ROM and physical cartridge support via bundled `/system/gameboy.bit.hs` and `/system/gba.bit.hs`.
- **Dynamic External Core Discovery (`/sdcard/cores/`):** Drop community cores (`core.json`, `files.json`, and `gamebub_rev4` `.bit`/`.bit.hs`) into `/sdcard/cores/` for automatic extension indexing, single-core auto-launch, and per-folder core selection memory (`/sdcard/system/folder_cores.cfg`).
- **Color Correction & Palettes:** mGBA DMG palettes (**Grayscale**, **DMG Green**, **GB Pocket**) and Pokefan531/hunterk color correction profiles (**Off**, **GBC / GBA**, **AGS-101**, **NDS**, **DS Lite**, **NSO GBA**) live-adjustable in-game and persisted in NVS.
- **Per-ROM Overrides & Utilities:** Persistent per-ROM RTC overrides (`Auto` / `Force On` / `Force Off`), streaming zero-buffer PNG screenshots (`SELECT` or docked `Capture` → `/sdcard/screenshots/`), auto-timezone + SNTP RTC sync, Factory Reset with 4-digit PIN, and **System Diagnostics**.

---

## Build & Flash (ESP-IDF v6.1.1)

```bash
idf.py set-target esp32s3
idf.py build
python3 pack_uf2.py
```

Copy `gem_os.uf2` (standalone prebuilt UF2 at the repository root, attached to each [GitHub Release](../../releases), and also written to `build/gem_os.uf2`) onto the Game Bub `GAME BUB` DFU UF2 drive.

---

## Attribution & Licenses

- **Game Bub Hardware, Gateware & Stock Firmware:** Eli Lipsitz ([elipsitz/gamebub](https://github.com/elipsitz/gamebub), [gamebub/dock-firmware](https://github.com/gamebub/dock-firmware)).
- **Cartridge Backup / FlashGBX Firmware:** Lesserkuma (`fw_cart_backup.bin`, FlashGBX).
- **Open-Source Boot ROMs / BIOSes:** SameBoy DMG/CGB boot ROMs (MIT) and Cult-of-GBA-BIOS (MIT).
- **Cheats & Artwork Metadata:** [libretro-database](https://github.com/libretro/libretro-database), [libretro-thumbnails](https://github.com/libretro-thumbnails), and LaunchBox Games DB bulk metadata.
- **Libraries:** ESP-IDF (Apache-2.0), Heatshrink by Scott Vokes (ISC License).
- **Co-Development & Branding:** Created with Gemini (Google).
- **Release License:** `GPL-3.0-or-later`.

> [!TIP]
> **Optional Companion Tool — [GemOSUpdater](https://github.com/maturin44/GemOSUpdater)**
> Want an easier way to manage community cores? Drop **GemOSUpdater** onto your SD card to browse, install, update, and remove cores from `cores.gamebub.net` directly into `/sdcard/cores/`—no manual downloading or unzipping required.
