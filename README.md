# GEM OS v1.2.5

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

## Highlights (New in v1.2.5)

- **Softcore RetroAchievements Support (`rcheevos` v12.5.0):** Sign in directly on-device (or via `/sdcard/ra_login.txt`), automatically hash ROMs and physical cartridges, and track softcore achievements across **GB, GBC, GBA** (both SD ROMs and physical cartridges via RA-enabled built-in bitstreams), **NES, SNES, Mega Drive / Genesis, PlayStation (PSX), and N64**. Achievements preload cleanly before launching the core, park Wi-Fi at 0 mA during gameplay, wake Wi-Fi automatically only when an achievement unlocks (with 5-second unlock banners, haptic buzz, optional `RA [!]` / `RA X/Y` challenge & progress indicators, and an in-game Achievements viewer), and sync any pending unlocks on game exit, sleep, or clean power-off.
- **10-Language Localized UI with Native Scripts:** Switch GEM OS's interface language on the fly across **English**, **Deutsch** (German), **Español** (Spanish), **Français** (French), **Italiano** (Italian), **Português** (Portuguese), **简体中文** (Simplified Chinese), **日本語** (Japanese), **한국어** (Korean), and **हिन्दी** (Hindi)—displayed in their native scripts across all built-in menus and all 13 themes (including Pip-Boy CRT).
- **PlayStation (PSX) Core Compatibility:** Full firmware parity for `jeremy.PSX` (`files.json` optional-slot defaults matching stock firmware, fixing `"Cannot open State 1"`), including multi-disc switching and on-demand disc streaming.
- **Global Box-Art Scraper Reliability & 60 FPS Pip-Boy Browser:** Resolved regional DNS/TLS and low-SRAM scraping failures (Cloudflare `1.1.1.1` fallback DNS, 4×8 KiB paged-window PNG decompression eliminating `zlib -4` errors, transient retry handling, and dock/undock Wi-Fi hardening), plus zero-SD-I/O art caching so the **Pip-Boy CRT** scanline stays smooth at 60 FPS while browsing ROMs.
- **Pre-Launch Cheats & Zero-Wear Persistent Cheat Cache:** Download, search, and manage cheats before launch from **ROM / Cartridge Options** (right alongside manual box art scraping). In-game **Cheats...** automatically hides when no `.cht` file is present, keeps Wi-Fi strictly off during gameplay, stores only enabled cheats in RAM, and caches indexed cheat catalogs on SD with **0 bytes written** on repeat launches.

---

## Features

- **Built-In Handhelds & External FPGA Cores (`/sdcard/cores/`):** Native `.gb`, `.gbc`, and `.gba` ROM and physical cartridge execution (including GBA **Game Boy Player** and GB/GBC/GBA Link Cable compatibility), plus full stock v1.1.0 external core auto-discovery (including **PlayStation / `jeremy.PSX`**, **NES**, **SNES**, **Mega Drive**, **N64**, and more), **Launch Core** multi-slot setup, per-folder core memory, live multi-disc swapping, and 2–4 GiB on-demand streaming.
- **Softcore RetroAchievements (`rcheevos` v12.5.0):** On-console login, pre-launch achievement set loading, SD-paged metadata and compact 20-byte triggers supporting huge 96–250+ achievement sets on 512 KiB ESP32-S3 SRAM, 5-second unlock banners, optional challenge/progress HUD pills, haptic unlock buzz, offline unlock queue, and automatic sync on exit, sleep, and clean power-off.
- **10-Language UI & Unicode Font Engine:** Full localization in English, German, Spanish, French, Italian, Portuguese, Simplified Chinese, Japanese, Korean, and Hindi with native-script picker and pixel-width-verified layouts across all themes.
- **Official Game Bub Dock Support:** Plug-and-play HDMI TV output with live hot-dock/undock switching (plus an optional **Dock Display** setting to keep the built-in LCD active while docked), up to 4 USB/Bluetooth controllers, and automatic USB HID mouse/keyboard/lightgun routing when supported by dock firmware.
- **13 Built-In UI Themes & Curved Pip-Boy CRT Mode:** Live-preview **Theme Picker** spanning Modern and Classic modes with custom Home hero artwork, plus a dedicated **Pip-Boy CRT** experience offering 5 phosphor colors, 7 selectable hero banners (including customizable Vault Door numbers), 60 FPS animated scanline sweeps even while displaying ROM box art, optional monochrome phosphor box-art filtering, tube sleep/wake animations, and optional FPGA-synthesized CRT menu sound effects.
- **Pre-Launch & Live Cheat Engine (6 Systems + Physical Cartridges):** Download and configure GameShark, Action Replay, and Game Genie cheats from **ROM / Cartridge Options** for **GB, GBC, GBA, NES, SNES, and Mega Drive / Genesis**—plus physical GBA and opt-in GB/GBC cartridges—backed by full-ROM CRC32/No-Intro matching, a **Cheat Source Picker**, on-screen manual search, persistent zero-rewrite SD catalog caching, and strictly offline in-game toggling (auto-hidden when no `.cht` exists).
- **Modern Home Dashboard (+ Classic Mode):** Clean 5-tile dashboard (**Play Games**, **Launch Core**, **File Manager**, **Settings**, **Power & Cartridge**), categorized Settings submenus, floating **Power Menu**, smooth ping-pong marquee + smart truncation, debounced controls, and a **Classic Mode** toggle to boot straight into the ROM browser.
- **Fast ROM Indexing & Built-In SD File Manager:** Single-pass in-RAM indexing with instant session folder caching, plus on-device **Move**, **Copy**, **Rename**, **Delete**, and **New Folder** tools.
- **Smart Dual-Source Box Art (`GB`, `GBC`, `GBA`, `NES`, `SNES`, `MD`):** Automatically wakes parked Wi-Fi when browsing titles missing box art, scrapes `libretro-thumbnails` with an indexed **LaunchBox Games DB** fallback for ROM hacks, homebrews, and ModRetro titles, and supports per-ROM refresh, batch scraping, paged-window PNG decoding, and optional Pip-Boy phosphor color-matching.
- **Customizable In-Game Performance & Power HUD:** Minimal toggleable 2-bit monochrome overlay displaying real-time **FPS**, **Power Draw (mA)**, **Battery %**, **CPU %**, **Free SRAM**, **FPGA Stall %**, and **Clock** in your chosen corner, style, and refresh rate—cleanly composited with RetroAchievements unlock toasts and challenge/progress pills.
- **Display, Audio & Hardware Utilities:** mGBA DMG palettes & Pokefan531/hunterk color correction profiles (live-adjustable in-game), exact 5%-snapped volume & brightness, zero-buffer PNG screenshots (`SELECT` or docked `Capture`), built-in **FlashGBX** USB cartridge dump/flash utility, USB SD Mass Storage, per-ROM RTC overrides, auto-timezone + SNTP clock sync, mechanical 5V/3.3V cartridge interlocks, BQ27427 battery thermal/voltage protection, and **System Diagnostics**.
- **All-Day Battery & Smart 3-State Wi-Fi:** Color-coded **`NET`** (active) / **`NET-IDLE`** (0 mA parked) / **`NET-OFF`** (disabled) power manager that sleeps automatically when idle and remains parked at 0 mA throughout active gameplay (waking mid-game only to submit a RetroAchievements unlock).
- **Standalone All-in-One UF2:** One `gem_os.uf2` image flashes both GEM OS and the complete `system_data` partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, FlashGBX cartridge firmware, and open-source DMG/CGB/GBA BIOSes)—no stock firmware flash needed first.

---

## What's New in v1.2.5 (Technical Recap vs. v1.2.4)

### Softcore RetroAchievements Architecture (`components/rcheevos`, `main/net/ra_client.*`, `main/net/ra_mem.*`)
- **SD-Paged Achievement Metadata (`RC_CLIENT_SLIM`):** Streams achievement titles and descriptions to `/sdcard/system/.gemos_ra_meta.bin` during pre-launch load, shrinking `rc_client_achievement_info_t` from `152 B` to `52 B` (`0 B` of achievement text in RAM during gameplay). Only the 7 visible rows hydrate on demand in the in-game Achievements viewer (freed immediately on exit), and single unlock toasts hydrate one 196-byte record on trigger.
- **Compact 20-Byte Conditions (`RC_COMPACT_CONDITIONS`):** Packs `rc_condition_t` (`32 B → 20 B`) and `rc_condset_t` (`24 B → 20 B`) on 32-bit ESP32-S3, drops unused indirect `rc_condition_t` slots (`-100%` on `AddAddress`/`AddSource` chains), and preserves full 32-bit hit counts (`rc_cond_ext_hits_t`) and `PauseIf`/`Remember`/`Recall` semantics—verified **100.0% bit-for-bit identical** against stock `rcheevos` across 212 differential trigger traces (`tools/ra_test/test_diff_triggers.cpp`).
- **Pre-Launch Loading, Idle Stack Reclaim & Wi-Fi Park/Sync:** Preloads RA (`login2` + `gameid` + `achievementsets` + `startsession`) before FPGA boot while ~215–235 KiB SRAM is free (releasing menu RAM and the 28.8 KiB UI strip), tears down the 10 KiB `ra_http` worker stack after 4 s idle, parks Wi-Fi at 0 mA during gameplay (suppressing 2-minute `r=ping` heartbeats and background offline-queue timers while parked), wakes Wi-Fi exclusively on live achievement unlocks, and flushes pending/offline unlocks on clean ROM Exit, Sleep (pausing FPGA first), Clean Power-Off, and Reboot.
- **Vivado 2025.2 RA-Enabled GB/GBC & GBA Bitstreams (`system_data/`):** Rebuilt `gameboy.bit.hs` and `gba.bit.hs` with RetroAchievements bus-readable RAM taps and fixed GB QSPI read underflow & 16-bit SRAM reads, plus 8 KiB chunked streaming ROM hashers (SNES/NES/N64/GB/headered) and suppression of synthetic `101000001` Unknown Emulator warnings.
- **Overlay Compositing & Toast Protection (`main/ui/menu_renderer.cpp`):** Protected active RA unlock toast strips from Overlay HUD and Volume/Brightness OSD overwrites so 5-second unlock banners never flash off prematurely, and composited same-edge Overlay HUD + `RA [!]` / `RA X/Y` pills without flicker.

### 10-Language UI & Unicode Font System (`main/ui/i18n.*`, `main/ui/font_unicode.*`)
- Added static flash-backed translations (`TR`/`TRF`/`TRW`) for 10 languages including CJK (Simplified Chinese, Japanese, Korean) and pre-shaped Devanagari (Hindi) with pixel-width budget enforcement across every built-in screen and all 13 themes.

### PlayStation (PSX) Core Support & Global Scraper / SRAM Hardening
- **PSX Core Parity (`main/core/core_registry.cpp`):** Defaulted `files.json` `"optional"` to `true` matching stock v1.1.0 firmware, resolving `jeremy.PSX`'s `"Cannot open State 1"` launch failure.
- **4×8 KiB Paged-Window PNG/DEFLATE Decoder (`main/net/paged_inflate.*`):** Eliminated `zlib Z_MEM_ERROR (-4)` contiguous-32 KiB allocation failures under fragmented ESP32-S3 DIRAM; switched lwIP fallback DNS explicitly to Cloudflare `1.1.1.1`; hardened HTTP/TLS buffer sizes (`2 KiB`), transient retry handling, and Wi-Fi park/wake synchronization across handheld and docked modes.
- **Zero-Wear Persistent SD Cheat Cache (`main/core/cheats.*`):** Moved cheat downloading/searching exclusively to pre-launch **ROM / Cartridge Options**, hid in-game **Cheats...** when no `.cht` exists, kept only enabled cheats in RAM (`0 B` for disabled cheats), and replaced throwaway per-launch index files with a validated persistent cache in `/sdcard/system/cht_cache/` (`0 B` written on repeat opens/launches; automatically invalidated on edit/download/delete).
- **Smooth 60 FPS Pip-Boy Browser & Host Verification (`tools/ra_test/`):** Added an auto-reclaimed selected-art pixel cache eliminating SD reads during Pip-Boy scanline animation, plus a 153 KiB capped ESP32-S3 SRAM heap simulator, ASAN/UBSAN test coverage, and an 88-byte upstream `rc_client_destroy` scheduled-retry leak fix.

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
