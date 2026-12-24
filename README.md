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

- **[GHogan42] Display Tuning (Beta Test Branch):** New **Settings › Display & Audio › Display Tuning [GHogan42]** submenu with panel **Color Temperature** (Normal / Warm / Cool via Rev 4 ILI9806E gamma tables), live **White-Point Color Fix** (None / D75 / Custom 1 / Custom 2 / D65) composed directly into the GB/GBC/GBA hardware `ColorCorrection` 3×3 matrix on shipped bitstreams (LCD-only, neutral on HDMI, stacking cleanly on top of all existing color profiles — live-adjustable in the in-game menu!), plus GB/GBC/GBA **Pixel FX** when running bitstreams built with [`fpga/ghogan42_display/`](fpga/ghogan42_display/). Display tuning by [ghogan42](https://github.com/ghogan42/gamebub).
- **Unified Audio-Enabled Launcher Bitstream & Custom Drop-In Boot Screens (Beta Test Branch):** Rebuilt `system_data/boot.bit.hs` (openXC7, UG470 MFWR compressed, timing-closed & `bitread`-verified) now includes **both** the Pip-Boy `CRT1` synthesizer and a new 4096-word hardware `PCM1` audio FIFO (48/24/16/12 kHz mono/stereo) so every theme has sound at boot. Drop `.gbs` animations (see [`tools/make_bootscreen.py`](tools/make_bootscreen.py)), `.png` + `.wav` pairs, or folders into `/sdcard/bootscreens/` and pick or live-preview them under **Settings › Display & Audio › Boot Screen...** — including the built-in **GemOS Advance [Sample]** GBA-style startup animation & landing chime!
- **Fixed Crash / Reboot When Launching Big Games (e.g. Tactics Ogre):** Launching large-memory games with RetroAchievements enabled could crash and reboot the console (USB disconnect). The root cause was a toolchain quirk where "allocate or return null" requests aborted the firmware instead of failing gracefully; every system and external core benefits from the fix.
- **Bally Midway MCR Arcade Cores Now Load:** MCR3 and MCR3 Mono games (Tapper, Timber, Journey, Discs of Tron, Rampage, Power Drive, Star Guards, Sarge, Max RPM, Demolition Derby…) previously failed with *Failed loading MCR ROM*. GEM OS now detects a rejected upload, automatically retries at a lower transfer speed, and remembers the speed that worked for that core—no core-author changes required.
- **New "Minimal" Home Style:** **Settings › Display & Audio › Home UI Style** now cycles **Modern → Classic → Minimal**. Minimal keeps the Modern Home dashboard, but **Play Game** opens a plain full-width, old-school ROM list with no box art and no art downloads. Themes and all 10 languages still apply.
- **Achievements Load After the Game Boots:** Large RetroAchievements sets are downloaded before launch but only parsed once the core is running, leaving roughly 100 KB more memory free while the ROM loads. Cheats are never skipped: the cheat catalog is built before the core loads.
- **Friendlier Diagnostics:** The boot banner and Monitor now report the last launch phase, the reset reason, and the PC/backtrace of any crash, and expected low-memory probes no longer spam the log.

---

## Features

- **Built-In Handhelds & External FPGA Cores (`/sdcard/cores/`):** Native `.gb`, `.gbc`, and `.gba` ROM and physical cartridge execution (including GBA **Game Boy Player** and GB/GBC/GBA Link Cable compatibility), plus full stock v1.1.0 external core auto-discovery (including **PlayStation / `jeremy.PSX`**, **NES**, **SNES**, **Mega Drive**, **N64**, and more), **Launch Core** multi-slot setup, per-folder core memory, live multi-disc swapping, and 2–4 GiB on-demand streaming.
- **Softcore RetroAchievements (`rcheevos` v12.5.0):** On-console login, pre-launch achievement set loading, SD-paged metadata and compact 20-byte triggers supporting huge 96–250+ achievement sets on 512 KiB ESP32-S3 SRAM, full 5-second unlock banners, optional challenge/progress HUD pills, haptic unlock buzz, offline unlock queue, and automatic sync on exit, sleep, and clean power-off.
- **10-Language UI & Unicode Font Engine:** Full localization in English, German, Spanish, French, Italian, Portuguese, Simplified Chinese, Japanese, Korean, and Hindi with native-script picker and pixel-width-verified layouts across all themes.
- **Official Game Bub Dock Support:** Plug-and-play HDMI TV output with live hot-dock/undock switching (plus an optional **Dock Display** setting to keep the built-in LCD active while docked), up to 4 USB/Bluetooth controllers, and automatic USB HID mouse/keyboard/lightgun routing when supported by dock firmware.
- **13 Built-In UI Themes, Curved Pip-Boy CRT Mode & Custom Boot Screens:** Live-preview **Theme Picker** spanning Modern and Classic modes with custom Home hero artwork, dedicated **Pip-Boy CRT** mode with hardware FPGA CRT audio, and **Custom Boot Screens** (`/sdcard/bootscreens/`) with hardware `PCM1` boot audio, live preview, and the built-in **GemOS Advance** GBA-style startup animation.
- **Pre-Launch & Live Cheat Engine (6 Systems + Physical Cartridges):** Download and configure GameShark, Action Replay, and Game Genie cheats from **ROM / Cartridge Options** for **GB, GBC, GBA, NES, SNES, and Mega Drive / Genesis**—plus physical GBA and opt-in GB/GBC cartridges—backed by full-ROM CRC32/No-Intro matching, a **Cheat Source Picker**, on-screen manual search, persistent zero-rewrite SD catalog caching, and strictly offline in-game toggling (auto-hidden when no `.cht` exists).
- **Modern Home Dashboard (+ Classic & Minimal Styles):** Clean 5-tile dashboard (**Play Games**, **Launch Core**, **File Manager**, **Settings**, **Power & Cartridge**), categorized Settings submenus, floating **Power Menu**, smooth ping-pong marquee + smart truncation, debounced controls, a **Classic** style that boots straight into the ROM browser, and a **Minimal** style with a plain full-width ROM list (no box art).
- **Fast ROM Indexing & Built-In SD File Manager:** Single-pass in-RAM indexing with instant session folder caching, quick folder/ROM hiding with live `HID` mode indicators, plus on-device **Move**, **Copy**, **Rename**, **Delete**, and **New Folder** tools.
- **Smart Dual-Source Box Art (`GB`, `GBC`, `GBA`, `NES`, `SNES`, `MD`):** Automatically wakes parked Wi-Fi when browsing titles missing box art, scrapes `libretro-thumbnails` with an indexed **LaunchBox Games DB** fallback for ROM hacks, homebrews, and ModRetro titles, and supports per-ROM refresh, batch scraping, paged-window PNG decoding, and optional Pip-Boy phosphor color-matching.
- **Customizable In-Game Performance & Power HUD:** Minimal toggleable 2-bit monochrome overlay displaying real-time **FPS**, **Power Draw (mA)**, **Battery %**, **CPU %**, **Free SRAM**, **FPGA Stall %**, and **Clock** in your chosen corner, style, and refresh rate—cleanly composited with RetroAchievements unlock toasts, challenge/progress pills, and Volume/Brightness bars.
- **[GHogan42] Display Tuning:** Optional Rev 4 panel color temperature, live GB/GBC/GBA white-point Color Fix (D75 / Custom 1 / Custom 2 / D65, stacking cleanly with existing color profiles), and optional FPGA pixel effects (credit: ghogan42), selectable from Settings and live in the in-game menu.
- **Display, Audio & Hardware Utilities:** mGBA DMG palettes & Pokefan531/hunterk color correction profiles (live-adjustable in-game), exact 5%-snapped volume & brightness, zero-buffer PNG screenshots (`SELECT` or docked `Capture`), built-in **FlashGBX** USB cartridge dump/flash utility, USB SD Mass Storage, per-ROM RTC overrides, auto-timezone + SNTP clock sync, mechanical 5V/3.3V cartridge interlocks, BQ27427 battery thermal/voltage protection, and **System Diagnostics**.
- **All-Day Battery & Smart 3-State Wi-Fi:** Color-coded **`NET`** (active) / **`NET-IDLE`** (0 mA parked) / **`NET-OFF`** (disabled) power manager that sleeps automatically when idle and remains parked at 0 mA throughout active gameplay (waking mid-game only to submit a RetroAchievements unlock).
- **Standalone All-in-One UF2:** One `gem_os_v<VERSION>.uf2` image flashes both GEM OS and the complete `system_data` partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, FlashGBX cartridge firmware, and open-source DMG/CGB/GBA BIOSes)—no stock firmware flash needed first.

---

## What's New in v1.2.8 (Technical Recap vs. v1.2.7)

- **Root-Cause Fix for the Tactics Ogre Panic (`main/nothrow_new.cpp`, `main/CMakeLists.txt`, `main/core/cheats.cpp`):**
  - With `CONFIG_COMPILER_CXX_EXCEPTIONS=n` the toolchain's `operator new(size_t, std::nothrow_t)` calls the throwing `operator new`, which `abort()`s on out-of-memory. Every `new (std::nothrow)` guard in the firmware (~60 sites in 10 files) was therefore dead code. Decoded from the new panic banner: `abort ← operator new[](nothrow) ← CheatEngine::inspect_gba_bios (16 KiB BIOS buffer)`.
  - Replaced the nothrow `operator new` / `new[]` with `malloc`-backed versions that return `nullptr`, and made `inspect_gba_bios` stream the BIOS through a 256 B stack buffer.
  - Why that ROM: RetroAchievements keeps the parsed set in internal SRAM (no PSRAM). Tactics Ogre's set is ~110 KB, which left ~62 KB free (largest block ~24 KB) at launch.
- **Launch-Time RAM (`main/net/ra_client.*`, `main/main.cpp`, `main/core/core_launcher.cpp`):**
  - **Deferred set parse:** a spilled `r=achievementsets` response is parked on SD (`hold_game_set_` / `held_set_`) during pre-launch and parsed by `poll_responses()` after `on_game_launched` attaches the bus reader. Skipping with **B**, ending the session, or a failed launch discards it; Wi-Fi and the HTTP worker stay up while it is held. A Metroid Fusion trace shows the ROM loading with ~182 KB free before the parse.
  - Transient UI RAM (marquee, UI strip, index file) is released before core launch; ROM DMA buffers step down 32 → 16 → 8 KiB (sync path floors at 4 KiB) instead of failing; expected allocation probes (`AllocProbeScope`) no longer log warnings.
  - `CoreLauncher::prewarm_cheat_catalog` builds the cheat catalog before the bitstream/ROM load (GB/GBC/GBA/NES/SNES/external cores) so cheats are never skipped; a last-resort low-RAM gate remains only to prevent crashes.
- **Crash & Boot Diagnostics (`main/panic_capture.*`, `main/main.cpp`):** `-Wl,--wrap=esp_panic_handler` stores the panic reason, PC, exception cause, fault address, task and a 12-frame backtrace in RTC memory, and the boot banner prints `Boot: reset=… last_phase=… free= largest= stack_hwm=` plus the previous panic. Crash breadcrumbs record launch phases and the last failed allocation.
- **Adaptive External-Core File Upload (`main/core/core_launcher.cpp`):**
  - MCR3/MCR3 Mono ROMs (232–512 KB) were rejected by the core at `FILE_WRITE_END` (CRC/size mismatch, SPI response-underflow flag) at the default 10 MHz QSPI clock, although the ROM on SD was byte-exact. The loader now checks the FPGA SPI flags before `FILE_WRITE_END` and, if the core rejects the upload, restarts it at ½ then ¼ speed (START resets the core's state).
  - The speed that worked is saved per core/file slot in `/sdcard/.gemos/xfer_speed.txt` and used on later launches (delete the file to reset).
  - External cores only use the overlapped SD-read pipeline for files ≥ 512 KiB, matching stock Game Bub firmware (`core/files.rs`); built-in cores keep the 128 KiB threshold.
- **Minimal Home Style (`main/main.cpp`, `main/ui/menu_renderer.*`, `tools/i18n/*.json`, `tools/ui_harness/harness_main.cpp`):** new `ui_min` NVS flag, three-way Modern → Classic → Minimal cycle, `show_art_panel` forced off with all art scraping/prefetch skipped in Minimal, and Minimal labels/toasts/hints translated in all 9 non-English catalogs (`960/960` ok in `gen_i18n.py --check`); two new UI-harness screens verify the Minimal labels in all 10 languages (0 layout, truncation, overlap or glyph issues).

---

### Previous Release Summaries

- **v1.2.7:** Fixed Hidden Folders getting stuck invisible (`Y` now works in fully hidden directories), context-aware `X:Hide` / `X:Unhide` / `Y:ShowHid` footer prompts with a persistent `HID` badge and empty-folder guidance across 10 languages, and instant `.gbhidden` sync from the File Manager.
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
- **Display Tuning (Color Temperature, White-Point Fix, Pixel Effects):** [ghogan42](https://github.com/ghogan42/gamebub) (branch `v1.0.3-beta2-all-features`), itself derived from Eli Lipsitz's Game Bub (CERN-OHL-S-2.0 / GPL-3.0-or-later). The `WhitePointFix` gateware and register design are reused with attribution; see [`fpga/ghogan42_display/`](fpga/ghogan42_display/).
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
