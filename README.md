# GEM OS v1.2.8

Custom C++20 / ESP-IDF firmware for the **Game Bub (Rev 4)** open-source FPGA handheld (ESP32-S3 + Xilinx XC7A35T).

---

## Screenshots

| Pip-Boy CRT (Animated Scanline Sweep) | Pip-Boy CRT Options & Hero Banners |
| :---: | :---: |
| <img src="docs/screenshots/pipboy_crt_scanline.gif" width="360" height="240" alt="GEM OS Pip-Boy CRT Animated Scanline Sweep" /> | <img src="docs/screenshots/pipboy_options.png" width="360" height="240" alt="GEM OS Pip-Boy CRT Options and Live Hero Banner Preview" /> |
| **Live-Preview Theme Picker (13 Themes)** | **Gem Mascot Theme** |
| <img src="docs/screenshots/theme_picker.png" width="360" height="240" alt="GEM OS Live-Preview Theme Picker" /> | <img src="docs/screenshots/theme_mascot.png" width="360" height="240" alt="GEM OS Gem Mascot Theme" /> |
| **Pip-Boy Amber CRT (Custom Vault # Door)** | **Modern Synthwave Home Screen** |
| <img src="docs/screenshots/pipboy_amber_door.png" width="360" height="240" alt="GEM OS Pip-Boy Amber CRT with Custom Vault Door" /> | <img src="docs/screenshots/home_screen.png" width="360" height="240" alt="GEM OS Modern Synthwave Home Screen" /> |
| **Boot Splash** | **Physical Cartridge Info & Cheats** |
| <img src="docs/screenshots/boot_splash.png" width="360" height="240" alt="GEM OS Boot Splash Screen" /> | <img src="docs/screenshots/cart_info_cheats.png" width="360" height="240" alt="GEM OS Physical Cartridge Info and Cheats" /> |

---

## Highlights (New in v1.2.8)

- **Large GBA ROMs Like Tactics Ogre Load Reliably:** GEM OS now frees the menu's themed-screen and box-art memory right before launching any GB / GBC / GBA game or external core, so big ROMs (such as the 8 MiB *Tactics Ogre*) no longer start with a nearly full, fragmented RAM. ROM loading also adapts to whatever memory is available instead of silently falling back to a slower mode. Every core benefits, not just GBA.

---

## Features

- **Built-In Handhelds & External FPGA Cores (`/sdcard/cores/`):** Native `.gb`, `.gbc`, and `.gba` ROM and physical cartridge execution (including GBA **Game Boy Player** and GB/GBC/GBA Link Cable compatibility), plus full stock v1.1.0 external core auto-discovery (including **PlayStation / `jeremy.PSX`**, **NES**, **SNES**, **Mega Drive**, **N64**, and more), **Launch Core** multi-slot setup, per-folder core memory, live multi-disc swapping, and 2–4 GiB on-demand streaming.
- **Softcore RetroAchievements (`rcheevos` v12.5.0):** On-console login, pre-launch achievement set loading, SD-paged metadata and compact 20-byte triggers supporting huge 96–250+ achievement sets on 512 KiB ESP32-S3 SRAM, full 5-second unlock banners, optional challenge/progress HUD pills, haptic unlock buzz, offline unlock queue, and automatic sync on exit, sleep, and clean power-off.
- **10-Language UI & Unicode Font Engine:** Full localization in English, German, Spanish, French, Italian, Portuguese, Simplified Chinese, Japanese, Korean, and Hindi with native-script picker and pixel-width-verified layouts across all themes.
- **Official Game Bub Dock Support:** Plug-and-play HDMI TV output with live hot-dock/undock switching (plus an optional **Dock Display** setting to keep the built-in LCD active while docked), up to 4 USB/Bluetooth controllers, and automatic USB HID mouse/keyboard/lightgun routing when supported by dock firmware.
- **13 Built-In UI Themes & Curved Pip-Boy CRT Mode:** Live-preview **Theme Picker** spanning Modern and Classic modes with custom Home hero artwork, plus a dedicated **Pip-Boy CRT** experience offering 5 phosphor colors, 7 selectable hero banners (including customizable Vault Door numbers), 60 FPS animated scanline sweeps even while displaying ROM box art, optional monochrome phosphor box-art filtering, tube sleep/wake animations, and optional FPGA-synthesized CRT menu sound effects.
- **Pre-Launch & Live Cheat Engine (6 Systems + Physical Cartridges):** Download and configure GameShark, Action Replay, and Game Genie cheats from **ROM / Cartridge Options** for **GB, GBC, GBA, NES, SNES, and Mega Drive / Genesis**—plus physical GBA and opt-in GB/GBC cartridges—backed by full-ROM CRC32/No-Intro matching, a **Cheat Source Picker**, on-screen manual search, persistent zero-rewrite SD catalog caching, and strictly offline in-game toggling (auto-hidden when no `.cht` exists).
- **Modern Home Dashboard (+ Classic Mode):** Clean 5-tile dashboard (**Play Games**, **Launch Core**, **File Manager**, **Settings**, **Power & Cartridge**), categorized Settings submenus, floating **Power Menu**, smooth ping-pong marquee + smart truncation, debounced controls, and a **Classic Mode** toggle to boot straight into the ROM browser.
- **Fast ROM Indexing & Built-In SD File Manager:** Single-pass in-RAM indexing with instant session folder caching, quick folder/ROM hiding with live `HID` mode indicators, plus on-device **Move**, **Copy**, **Rename**, **Delete**, and **New Folder** tools.
- **Smart Dual-Source Box Art (`GB`, `GBC`, `GBA`, `NES`, `SNES`, `MD`):** Automatically wakes parked Wi-Fi when browsing titles missing box art, scrapes `libretro-thumbnails` with an indexed **LaunchBox Games DB** fallback for ROM hacks, homebrews, and ModRetro titles, and supports per-ROM refresh, batch scraping, paged-window PNG decoding, and optional Pip-Boy phosphor color-matching.
- **Customizable In-Game Performance & Power HUD:** Minimal toggleable 2-bit monochrome overlay displaying real-time **FPS**, **Power Draw (mA)**, **Battery %**, **CPU %**, **Free SRAM**, **FPGA Stall %**, and **Clock** in your chosen corner, style, and refresh rate—cleanly composited with RetroAchievements unlock toasts, challenge/progress pills, and Volume/Brightness bars.
- **Display, Audio & Hardware Utilities:** mGBA DMG palettes & Pokefan531/hunterk color correction profiles (live-adjustable in-game), exact 5%-snapped volume & brightness, zero-buffer PNG screenshots (`SELECT` or docked `Capture`), built-in **FlashGBX** USB cartridge dump/flash utility, USB SD Mass Storage, per-ROM RTC overrides, auto-timezone + SNTP clock sync, mechanical 5V/3.3V cartridge interlocks, BQ27427 battery thermal/voltage protection, and **System Diagnostics**.
- **All-Day Battery & Smart 3-State Wi-Fi:** Color-coded **`NET`** (active) / **`NET-IDLE`** (0 mA parked) / **`NET-OFF`** (disabled) power manager that sleeps automatically when idle and remains parked at 0 mA throughout active gameplay (waking mid-game only to submit a RetroAchievements unlock).
- **Standalone All-in-One UF2:** One `gem_os_v<VERSION>.uf2` image flashes both GEM OS and the complete `system_data` partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, FlashGBX cartridge firmware, and open-source DMG/CGB/GBA BIOSes)—no stock firmware flash needed first.

---

## What's New in v1.2.8 (Technical Recap vs. v1.2.7)

- **Pre-Launch UI RAM Reclaim (`main/main.cpp`):** Added `reclaim_ui_ram_for_launch()`, called right after the static "LOADING GAME..." / "LOADING CORE..." message in `launch_rom_unified` (GB/GBC/GBA) and `launch_external_with_slots` (all external cores). It releases the CRT frame buffers, box-art cache and 28.8 KiB DMA strip (`MenuRenderer::release_strip()`), the marquee text and the open index file handle. Previously these were only freed after launch, which left ~43 KiB internal SRAM with a 12.8 KiB largest block during an 8 MiB GBA load. The loading progress bar re-allocates the strip on demand.
- **Adaptive ROM DMA Buffers (`main/core/core_launcher.cpp`):** `load_file_to_fpga()` now steps the async ping-pong chunk size 32 -> 16 -> 8 KiB until both buffers fit (instead of 32/16 then the sync path), adds a 4 KiB floor to the sync path, and logs the chosen chunk size plus free / largest-block sizes when a buffer cannot be allocated.
- **Launch Heap Diagnostics:** `launch_rom()` and `launch_external_core()` log internal free / largest block and DMA largest block, and the reclaim logs before/after sizes, to make future memory reports easy to diagnose.

---

### Previous Release Summaries

- **v1.2.7:** Fixed the `Y` Show Hidden toggle in fully-hidden folders, added context-aware Hide / Unhide / Show Hidden footer hints with a `HID` badge and empty-folder prompt (10 languages, 13 themes), and instant `.gbhidden` sync from the File Manager.
- **v1.2.6:** Unified in-game overlay compositor so RetroAchievements 5-second unlock banners never collide with or get dismissed early by the **Overlay HUD** (including multi-line **Compact Box** layouts) or **Volume / Brightness OSD** bars, exact post-render toast timing with OOM retry, and a 306-assertion pixel overlay test suite.
- **v1.2.5:** Softcore **RetroAchievements** (`rcheevos` v12.5.0 with SD-paged metadata, compact 20-byte conditions, pre-launch set loading, 0 mA gameplay Wi-Fi park, and RA-enabled `gameboy.bit.hs`/`gba.bit.hs`), **10-language Unicode UI**, **PlayStation (`jeremy.PSX`)** optional-slot parity, paged-window PNG box-art scraping with Cloudflare `1.1.1.1` fallback DNS, 60 FPS Pip-Boy browsing, and persistent zero-wear SD cheat caches.

---

## Build & Flash (ESP-IDF v6.1.1)

```bash
idf.py set-target esp32s3
idf.py build
python3 pack_uf2.py
```

Copy `gem_os_v1.2.8.uf2` (standalone prebuilt UF2 at the repository root, attached to each [GitHub Release](../../releases), and also written to `build/gem_os_v<VERSION>.uf2`) onto the Game Bub `GAME BUB` DFU UF2 drive.

---

## Attribution & Licenses

- **Game Bub Hardware, Gateware & Stock Firmware:** Eli Lipsitz ([elipsitz/gamebub](https://github.com/elipsitz/gamebub), [gamebub/dock-firmware](https://github.com/gamebub/dock-firmware)).
- **RetroAchievements Client Library:** [rcheevos](https://github.com/RetroAchievements/rcheevos) (MIT License) & [RetroAchievements.org](https://retroachievements.org/).
- **Cartridge Backup / FlashGBX Firmware:** Lesserkuma (`fw_cart_backup.bin`, FlashGBX).
- **Open-Source Boot ROMs / BIOSes:** SameBoy DMG/CGB boot ROMs (MIT) and Cult-of-GBA-BIOS (MIT).
- **Cheats & Artwork Metadata:** [libretro-database](https://github.com/libretro/libretro-database), [libretro-thumbnails](https://github.com/libretro/libretro-thumbnails), and LaunchBox Games DB bulk metadata.
- **Libraries:** ESP-IDF (Apache-2.0), Heatshrink by Scott Vokes (ISC License).
- **Co-Development & Branding:** Created with Gemini (Google).
- **Release License:** `GPL-3.0-or-later`.

> [!TIP]
> **Optional Companion Tool — [GemOSUpdater](https://github.com/maturin44/GemOSUpdater)**
> Want an easier way to manage community cores? Drop **GemOSUpdater** onto your SD card to browse, install, update, and remove cores from `cores.gamebub.net` directly into `/sdcard/cores/`—no manual downloading or unzipping required.
