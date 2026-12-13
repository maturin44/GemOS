# GEM OS v1.2.2

Custom C++20 / ESP-IDF firmware for the **Game Bub (Rev 4)** open-source FPGA handheld (ESP32-S3 + Xilinx XC7A35T).

---

## Screenshots

| Boot Splash | Synthwave Home Screen |
| :---: | :---: |
| <img src="docs/screenshots/boot_splash.png" width="360" height="240" alt="GEM OS Boot Splash Screen" /> | <img src="docs/screenshots/home_screen.png" width="360" height="240" alt="GEM OS Modern Synthwave Home Screen" /> |
| **Power & Cartridge Menu** | **Physical Cartridge Info & Cheats** |
| <img src="docs/screenshots/power_cart_menu.png" width="360" height="240" alt="GEM OS Power and Cartridge Menu" /> | <img src="docs/screenshots/cart_info_cheats.png" width="360" height="240" alt="GEM OS Physical Cartridge Info and Cheats" /> |

---

## Highlights (New in v1.2.2)

- **Full Stock v1.1.0 External Core Framework & Launch Core Screen:** Drop in advanced community FPGA cores from `cores.gamebub.net` (such as **Minimig / Amiga**) with multi-slot file setup (Kickstart ROMs, multi-disk floppies, `.hdf` hard disks), persistent per-core slots and settings, and live in-game disk swapping.
- **2–4 GiB Hard Disk & Disc Image Support:** Native FatFs on-demand I/O with FastSeek cleanly handles 2–4 GiB FAT32 images (like *AmigaVision* `.hdf`) with zero 32-bit offset overflow issues.
- **Sega Mega Drive / Genesis Cheats (Pre-Launch & Live In-Game):** Full Game Genie ROM patching and live 68000 VBlank Action Replay WRAM cheats for `.md`/`.gen`/`.smd`/`.bin` titles, joining GB, GBC, GBA, NES, and SNES—without ever modifying your ROM files.
- **5×–15× Faster ROM Browsing & Instant Folder Re-Entry:** Compact in-RAM single-pass indexing dramatically speeds up cold scans of large folders, while session-validated caching makes re-entering visited folders nearly instantaneous (`<5 ms`) and refreshes automatically after boot, USB Mass Storage, or File Manager edits.
- **Smooth Ping-Pong Marquee & Smart Filename Truncation:** Highlighted long filenames and cheat titles scroll smoothly ping-pong style across all selection screens, while unselected filenames use smart middle-truncation (`..`) so regional tags, revisions, disk numbers, and file extensions stay readable.
- **Retro Synthwave Power Menu:** Pressing the `POWER` button anywhere (in OS menus or paused in-game) opens a floating modal with **Sleep Mode**, **Reboot System**, **Power Off**, and **Cancel**—eliminating accidental one-tap sleeps and cleanly flushing saves (including physical cartridge save-sync prompts) before shutdown.
- **Graceful Dock HID & Core QoL:** Automatically detects and forwards USB mouse, keyboard, and lightgun input on custom dock firmware while falling back seamlessly on stock dock firmware, alongside core action triggers and reliable multi-slot save persistence.

---

## Features

- **Built-In Handhelds & External FPGA Cores (`/sdcard/cores/`):** Native `.gb`, `.gbc`, and `.gba` ROM and physical cartridge execution (including GBA **Game Boy Player** and GB/GBC/GBA Link Cable compatibility), plus full stock v1.1.0 external core auto-discovery, **Launch Core** multi-slot setup, per-folder core memory, live disk swapping, and 2–4 GiB on-demand streaming.
- **Official Game Bub Dock Support:** Plug-and-play HDMI TV output with live hot-dock/undock switching (plus an optional **Dock Display** setting to keep the built-in LCD active while docked), up to 4 USB/Bluetooth controllers, and automatic USB HID mouse/keyboard/lightgun routing when supported by dock firmware.
- **Unified Live Cheat Engine (6 Systems + Physical Cartridges):** Download and toggle GameShark, Action Replay, and Game Genie cheats before launch or live in-game via the **HOME** menu for **GB, GBC, GBA, NES, SNES, and Mega Drive / Genesis**—plus physical GBA and opt-in GB/GBC cartridges—backed by full-ROM CRC32/No-Intro matching, a **Cheat Source Picker**, and on-screen manual search.
- **Modern Synthwave Home (+ Classic Mode):** Clean 4-tile dashboard (**Play Games**, **File Manager**, **Settings**, **Power & Cart**), 5 categorized Settings submenus, floating **Power Menu**, smooth ping-pong marquee + smart truncation, and a **Classic Mode** toggle to boot straight into the ROM browser.
- **Fast ROM Indexing & Built-In SD File Manager:** Single-pass in-RAM indexing with instant session folder caching, plus on-device **Move**, **Copy**, **Rename**, **Delete**, and **New Folder** tools.
- **Smart Dual-Source Box Art (`GB`, `GBC`, `GBA`, `NES`, `SNES`, `MD`):** Automatically wakes parked Wi-Fi when browsing titles missing box art, scrapes `libretro-thumbnails` with an indexed **LaunchBox Games DB** fallback for ROM hacks, homebrews, and ModRetro titles, and supports per-ROM refresh or batch scraping.
- **Customizable In-Game Performance & Power HUD:** Minimal toggleable 2-bit monochrome overlay displaying real-time **FPS**, **Power Draw (mA)**, **Battery %**, **CPU %**, **Free SRAM**, **FPGA Stall %**, and **Clock** in your chosen corner, style, and refresh rate.
- **Display, Audio & Hardware Utilities:** mGBA DMG palettes & Pokefan531/hunterk color correction profiles (live-adjustable in-game), exact 5%-snapped volume & brightness, zero-buffer PNG screenshots (`SELECT` or docked `Capture`), built-in **FlashGBX** USB cartridge dump/flash utility, USB SD Mass Storage, per-ROM RTC overrides, auto-timezone + SNTP clock sync, mechanical 5V/3.3V cartridge interlocks, BQ27427 battery thermal/voltage protection, and **System Diagnostics**.
- **All-Day Battery & Smart 3-State Wi-Fi:** Color-coded **`NET`** (active) / **`NET-IDLE`** (0 mA parked) / **`NET-OFF`** (disabled) power manager that sleeps automatically when idle and remains parked throughout active gameplay.
- **Standalone All-in-One UF2:** One `gem_os.uf2` image flashes both GEM OS and the complete `system_data` partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, FlashGBX cartridge firmware, and open-source DMG/CGB/GBA BIOSes)—no stock firmware flash needed first.

---

## What's New in v1.2.2 (Technical Recap vs. v1.2.1)

### Mega Drive / Genesis Cheat Engine
- **Game Genie & Live 68000 WRAM Action Replay:** Decodes standard 8-character Mega Drive Game Genie codes (including full `X`/`Y`/`Z` alphabet mapping) with automatic ROM header checksum recalculation, plus a live 68000 VBlank WRAM hook with exception-vector safety for Action Replay RAM cheats.
- **Pre-Launch & Live In-Game Parity:** Supports `.md`, `.gen`, `.smd`, and auto-detected `.bin` ROMs with `libretro-database` CRC32/No-Intro matching, Source Picker, manual search, and live toggling via **HOME → Cheats** without altering original ROM files.

### Stock v1.1.0 External Core Framework, Launch Core & 2–4 GiB Native FatFs I/O
- **Full v1.1.0 Core Schema Parity:** Implements the complete `core.json`, `files.json`, and `settings.json` v1.1.0 specification, including multi-slot file mounting (required BIOS/Kickstarts, optional floppies, writable hard disks), persistent per-core slot/setting storage, core `action` triggers, `save_on_pause`, and live in-game disk swapping.
- **Dedicated Launch Core Screen:** Allows configuring all core slots and core-specific settings cleanly before booting multi-file systems like Minimig/Amiga without forcing a single-ROM launch flow.
- **Native FatFs On-Demand Streaming (2–4 GiB FAT32):** Routes `/sdcard` on-demand core file requests (`FILE_GET_SIZE`, `FILE_SET_SIZE`, `FILE_READ`, `FILE_WRITE`, `FILE_FLUSH`) directly through FatFs `FIL` (`uint32_t FSIZE_t`) with up to 2048-entry FastSeek CLMT tables, a 4-slot LRU handle cache, dynamic drive resolution via `SdCard::to_fatfs_path()`, EOF guards before `f_lseek`, dirty `.hdf` flushes on pause/restart, and unsigned 32-bit size formatting in GB—eliminating ESP32-S3 signed 32-bit `off_t` overflows on 2–4 GiB images.
- **Streaming FPGA `UserID` & Bus Hardening:** Parses Xilinx bitstream `UserID` headers cleanly in streaming mode, adds SPI overflow/underflow retries, and recovers cleanly from FatFs `FIL.err` states.

### Retro Synthwave Power Menu & Cartridge Safety
- **Unified Power Modal:** Replaces single-press instant sleep with a floating **Power Menu** (**Sleep Mode**, **Reboot System**, **Power Off**, **Cancel**) rendered in full 16-bit synthwave neon inside OS menus and high-contrast 2-bit monochrome when paused in-game, while keeping `Home+Vol` brightness control and disabling the dialog during active FlashGBX or USB Mass Storage transfers.
- **Save Flush & Cartridge Protection:** Flushes active saves before reboot/shutdown, presents the physical GB/GBC shadow save-sync confirmation and retry prompt if Reboot or Power Off is chosen during Cartridge Cheat Mode, wakes cleanly via `PIN_BTN_POWER` IRQ with 500 ms sleep backoff, and cuts `enter_sleep()` stack frame usage from ~768 B down to 96 B.

### Ping-Pong Marquee Scrolling & Smart Truncation
- **Pixel-Clipped Ping-Pong Marquee:** Smoothly scrolls overflowing highlighted entries back and forth across all 10 selection screens (ROM Browser, File Manager, Core Selector, Core Slot Setup, Core File Picker, Core Options, Pre-Launch & In-Game Cheats, and Cheat Source Pickers) using strip-only 8-scanline partial QSPI transfers, automatic 3-cycle idle settle, and automatic pause under active OSD/Toast overlays.
- **Smart Middle-Truncation (`..`):** Unselected filenames in File Manager, Core File Picker, and Core Slot Setup preserve both the leading title and trailing region/revision/disk tag and extension (e.g., `AmigaVision..A1200.hdf`), while list entries elsewhere use clean end-truncation.

### Fast Compact-Arena ROM Indexer & O(N) Directory Loaders
- **Single-Pass Compact-Arena Indexer:** Replaces multi-file chunked `.part` sorting with a contiguous in-SRAM arena holding ~1,000–1,400 ROMs in RAM with zero temporary files (spilling cleanly to `/sdcard/.gemos/tmp/` only for mega-folders) and 8 KiB buffered `.gbidx` writes.
- **Session-Validated Instant Re-Entry & `GBIDX_VERSION = 4`:** Caches validated folders in memory for `<5 ms` re-entry all session, automatically re-validating after boot, USB Mass Storage disconnect, or targeted File Manager modifications; hashes only ROM/subdirectory metadata (ignoring `.sav`/`.cht` sidecars) and keeps the active `.gbidx` file handle cached across scroll pages.
- **O(N) Native FatFs Directory Loaders:** Switches File Manager and Core File Picker to direct `f_opendir`/`f_readdir` enumeration (eliminating redundant per-entry `stat()` calls and raising the Core File Picker limit to 512 entries).

### Dock HID, Polish & Automation Hardening
- **Graceful Dock HID Negotiation:** Supports USB mouse, keyboard, and lightgun forwarding when paired with custom dock firmware while gracefully degrading to standard controller/HDMI operation on stock dock firmware.
- **Code Review & Workflow Polish:** Fixes 2-bit monochrome on-screen keyboard contrast, eliminates per-frame heap allocations in the In-Game Home Menu loop, and updates `.github/workflows/update-boxart-index.yml` to open PRs safely against protected `main`.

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
- **Cheats & Artwork Metadata:** [libretro-database](https://github.com/libretro/libretro-database), [libretro-thumbnails](https://github.com/libretro/libretro-thumbnails), and LaunchBox Games DB bulk metadata.
- **Libraries:** ESP-IDF (Apache-2.0), Heatshrink by Scott Vokes (ISC License).
- **Co-Development & Branding:** Created with Gemini (Google).
- **Release License:** `GPL-3.0-or-later`.

> [!TIP]
> **Optional Companion Tool — [GemOSUpdater](https://github.com/maturin44/GemOSUpdater)**
> Want an easier way to manage community cores? Drop **GemOSUpdater** onto your SD card to browse, install, update, and remove cores from `cores.gamebub.net` directly into `/sdcard/cores/`—no manual downloading or unzipping required.
