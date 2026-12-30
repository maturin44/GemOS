# GEM OS v1.3.2

Custom C++20 / ESP-IDF firmware for the **Game Bub (Rev 4)** open-source FPGA handheld (ESP32-S3 + Xilinx XC7A100T).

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

## Highlights (New in v1.3.2)

- **Fixed PC Engine CD & On-Demand CD/HDD Core Freezes:** Resolved the `HostV0` `CORE_REQUEST` / shared `PIN_IRQ` deadlock and 40 ms poll latency stall that caused the **PC Engine CD** (`ToadyM.PcEngineCD`) core to freeze right after the BIOS screen. CD-ROM and on-demand streaming cores now boot and stream smoothly without missed IRQ edges, while non-CD cores keep full battery-saving sleep intervals.
- **Community Testing Credits in About Screen:** Added a **Special Thanks for Testing** section to **Settings › System › About** recognizing **Humanoide70**, **tcr716**, **powkakashi**, and everyone in the Game Bub community who has contributed testing and suggestions.
- **Wall-Clock Synced `.gbs` Boot Playback (Up to 30 FPS Zero-Drop Cap, Exact Runtime Lock):** Upgraded the `GBS1` boot screen engine with a 16 KiB streaming buffer, fast-path full-screen 32-bit RAW/RLE16 strip decoding, and a wall-clock master timer tuned to Game Bub Rev 4's sustained **30 FPS** QSPI + SD hardware budget—so custom `.gbs` boot screens exported from **[GemOS-BootCreator](https://github.com/maturin44/GemOS-BootCreator/releases/latest)** play every frame smoothly without drops, always match their exact preview runtime, and stay locked to hardware `PCM1` audio with zero slow-motion drift.
- **FX / White Balance (Vivado 2025.2 Hardware Bitstreams Built In!):** New **Settings › Emulation & Cores › FX / White Balance...** submenu and live in-game **Pause Menu › FX / White Balance...** page offering Rev 4 panel **Color Temperature** (Normal / Warm / Cool via ILI9806E gamma tables), live **White Balance** (None / D75 / Custom 1 / Custom 2 in FPGA hardware + true D65 via 3×3 matrix, automatically neutral on HDMI and stacking cleanly with all existing color profiles), and native FPGA **GB/GBC & GBA Pixel FX** (Grid, Stripe, RGB Grid, DMG/CGB Shadow 1–3, and GBA Scanlines Light/Dark). Huge thanks to **[ghogan42](https://github.com/ghogan42/gamebub)** for the panel gamma research, `WhitePointFix`, and `PixelEffects` gateware!
- **Custom Drop-In `.gbs` Boot Screens + 4 Built-In Retro Demos with Hardware Boot Audio:** Unified Vivado 2025.2 `system_data/boot.bit.hs` integrates both the Pip-Boy `CRT1` synth and a 4096-word hardware `PCM1` audio FIFO (48/24/16/12 kHz mono/stereo), saving ~385 KiB of app flash by eliminating the duplicate embedded bitstream. Choose or live-preview (`X`) in **Settings › Display & Audio › Boot Screen...** from 4 built-in retro demos — **GemOS Advance (GBA)** (`GAME BUB / By Gem OS` + chime), **Mega Drive (Game Bub!)** (chrome logo + 3-voice bright neural human choir singing `"GAAAAME — BUUUUB!"`), **Game Boy Classic** (DMG dot-matrix drop + `"ba-DING!"`), and **PlayStation Prism** (2-stage White SCE diamond → Black 4-color 3D emblem + lush brass-organ & glass-bell audio) — or drop your own `.gbs` files straight into `/bootscreens/` on your SD card!
  - **Tip:** Download our free all-in-one visual editor **[GemOS-BootCreator](https://github.com/maturin44/GemOS-BootCreator/releases/latest)** (standalone Linux AppImage & Windows `.exe`, zero installs!) to crop, trim, preview, and convert any `.mp4`, `.avi`, `.mkv`, `.gif`, or `.png` into a ready-to-share `.gbs` boot screen with audio.
- **Improved GB / GBA Flashcart Compatibility & Auto-Boot Cart:** Physical cartridge boot now gives EverDrive GB/GBA, EZ-Flash Omega/DE/Jr, and insideGadgets flashcarts proper rail settle (220 ms) and discharge (100 ms) timing, retries slow-waking flashcart FPGAs automatically, accepts blank-title/custom-header flashcart OS bootloaders instead of refusing to boot, and skips invasive 32 MiB RetroAchievements scans across flashcart OS control registers. Plus, enable **Settings › Emulation & Cores › Auto-Boot Cart** to power straight into an inserted physical cartridge like original hardware (falls back to GemOS if the slot is empty; hold **B**/**SELECT**/**HOME** on boot or use the in-game Pause Menu to return to GemOS anytime).

---

## Features

- **Built-In Handhelds & External FPGA Cores (`/sdcard/cores/`):** Native `.gb`, `.gbc`, and `.gba` ROM and physical cartridge execution (including EverDrive / insideGadgets / EZ-Flash flashcart support, optional **Auto-Boot Cart** on power-on, GBA **Game Boy Player**, and GB/GBC/GBA Link Cable compatibility), plus full stock v1.1.0 external core auto-discovery (including **PlayStation / `jeremy.PSX`**, **PC Engine CD / `ToadyM.PcEngineCD`**, **NES**, **SNES**, **Mega Drive**, **N64**, **MCR**, and more), **Launch Core** multi-slot setup, per-folder core memory, live multi-disc swapping, and 2–4 GiB on-demand streaming.
- **Softcore RetroAchievements (`rcheevos` v12.5.0):** On-console login, pre-launch achievement set loading, SD-paged metadata and compact 20-byte triggers supporting huge 96–250+ achievement sets on 512 KiB ESP32-S3 SRAM, full 5-second unlock banners, optional challenge/progress HUD pills, haptic unlock buzz, offline unlock queue, and automatic sync on exit, sleep, and clean power-off.
- **10-Language UI & Unicode Font Engine:** Full localization in English, German, Spanish, French, Italian, Portuguese, Simplified Chinese, Japanese, Korean, and Hindi with native-script picker and pixel-width-verified layouts across all themes.
- **Official Game Bub Dock Support:** Plug-and-play HDMI TV output with live hot-dock/undock switching (plus an optional **Dock Display** setting to keep the built-in LCD active while docked), up to 4 USB/Bluetooth controllers, and automatic USB HID mouse/keyboard/lightgun routing when supported by dock firmware.
- **13 Built-In UI Themes, Curved Pip-Boy CRT Mode & Custom `.gbs` Boot Screens:** Live-preview **Theme Picker** spanning Modern and Classic modes with custom Home hero artwork, dedicated **Pip-Boy CRT** mode with hardware FPGA CRT audio, and drop-in **`.gbs` Boot Screens** (`/bootscreens/`) with hardware `PCM1` audio, live preview, 4 built-in retro demos, and our companion **[GemOS-BootCreator](https://github.com/maturin44/GemOS-BootCreator)** desktop app.
- **Pre-Launch & Live Cheat Engine (6 Systems + Physical Cartridges):** Download and configure GameShark, Action Replay, and Game Genie cheats from **ROM / Cartridge Options** for **GB, GBC, GBA, NES, SNES, and Mega Drive / Genesis**—plus physical GBA and opt-in GB/GBC cartridges—backed by full-ROM CRC32/No-Intro matching, a **Cheat Source Picker**, on-screen manual search, persistent zero-rewrite SD catalog caching, and strictly offline in-game toggling (auto-hidden when no `.cht` exists).
- **Modern Home Dashboard (+ Classic & Minimal Styles):** Clean 5-tile dashboard (**Play Games**, **Launch Core**, **File Manager**, **Settings**, **Power & Cartridge**), categorized Settings submenus, floating **Power Menu**, smooth ping-pong marquee + smart truncation, debounced controls, a **Classic** style that boots straight into the ROM browser, and a **Minimal** style with a plain full-width ROM list (no box art).
- **Fast ROM Indexing & Built-In SD File Manager:** Single-pass in-RAM indexing with instant session folder caching, quick folder/ROM hiding with live `HID` mode indicators, plus on-device **Move**, **Copy**, **Rename**, **Delete**, and **New Folder** tools.
- **Smart Dual-Source Box Art (`GB`, `GBC`, `GBA`, `NES`, `SNES`, `MD`):** Automatically wakes parked Wi-Fi when browsing titles missing box art, scrapes `libretro-thumbnails` with an indexed **LaunchBox Games DB** fallback for ROM hacks, homebrews, and ModRetro titles, and supports per-ROM refresh, batch scraping, paged-window PNG decoding, and optional Pip-Boy phosphor color-matching.
- **Customizable In-Game Performance & Power HUD:** Minimal toggleable 2-bit monochrome overlay displaying real-time **FPS**, **Power Draw (mA)**, **Battery %**, **CPU %**, **Free SRAM**, **FPGA Stall %**, and **Clock** in your chosen corner, style, and refresh rate—cleanly composited with RetroAchievements unlock toasts, challenge/progress pills, and Volume/Brightness bars.
- **FX / White Balance:** Rev 4 panel **Color Temperature**, live GB/GBC/GBA **White Balance** (D75 / Custom 1 / Custom 2 / D65, stacking cleanly with existing color profiles), and hardware FPGA **Pixel FX** (credit: [ghogan42](https://github.com/ghogan42/gamebub)), adjustable in **Settings › Emulation & Cores** and live in the Pause Menu.
- **Display, Audio & Hardware Utilities:** mGBA DMG palettes & Pokefan531/hunterk color correction profiles (live-adjustable in-game), exact 5%-snapped volume & brightness, zero-buffer PNG screenshots (`SELECT` or docked `Capture`), built-in **FlashGBX** USB cartridge dump/flash utility, USB SD Mass Storage, per-ROM RTC overrides, auto-timezone + SNTP clock sync, mechanical 5V/3.3V cartridge interlocks, BQ27427 battery thermal/voltage protection, and **System Diagnostics**.
- **All-Day Battery & Smart 3-State Wi-Fi:** Color-coded **`NET`** (active) / **`NET-IDLE`** (0 mA parked) / **`NET-OFF`** (disabled) power manager that sleeps automatically when idle and remains parked at 0 mA throughout active gameplay (waking mid-game only to submit a RetroAchievements unlock).
- **Standalone All-in-One UF2:** One `gem_os_v<VERSION>.uf2` image flashes both GEM OS and the complete `system_data` partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, FlashGBX cartridge firmware, and open-source DMG/CGB/GBA BIOSes)—no stock firmware flash needed first.

---

## What's New in v1.3.2 (Technical Recap vs. v1.3.1)

- **PC Engine CD / On-Demand `HostV0` `CORE_REQUEST` Reliability (`main/core/core_launcher.cpp`, `main/core/core_launcher.hpp`):**
  - Stopped clearing `reg::irq::CORE_REQUEST` in `CoreLauncher::start_core_execution()` before `SETUP_COMPLETE` (matching stock `CoreManager::finish_loading()`), preserving `HandheldTop`'s rising-edge-triggered `controlInterruptPending.coreRequest` latch.
  - Hardened `CoreLauncher::poll_core_requests()` and `CoreLauncher::poll_status()` so shared-line `PIN_IRQ` activity (`BUTTON`, `CORE_VBLANK`, or DAC `INT1`) never causes an early break while `PIN_IRQ` remains low, and added direct `CTRL_CMD_CORE` fallback probing for on-demand cores so a missed or coalesced falling edge can never deadlock CD-ROM / HDD streaming.
  - Drained immediate boot-time on-demand requests right after `CORE_RUN` / `NOTIFY_FOCUS` and `on_game_launched()`, and added diagnostic `ESP_LOGW` reporting when any `FILE_*` core request returns an error.
- **Shared `PIN_IRQ` DAC Status Clear & Low-Latency CD Polling (`main/hal/dac.hpp`, `main/hal/dac.cpp`, `main/main.cpp`):**
  - Added `DacTlv320::read_interrupt_status()` (TLV320DAC3101 Page 0, Reg `0x2C`, matching stock `dac.rs::get_interrupt_status()`) called during `configure_interrupts()` and whenever `PIN_IRQ` is low with no FPGA IRQ pending.
  - Capped the in-game `ulTaskNotifyTake()` wait timeout to **4 ms** when `has_on_demand_files()` is active (matching stock's 5 ms `CORE_POLL_INTERVAL` and staying well under 1× CD-ROM's 13.3 ms sector cadence), while leaving non-on-demand cores at 16/40 ms.
- **About & Credits Dialog (`main/ui/menu_renderer.cpp`):**
  - Added a **SPECIAL THANKS FOR TESTING** section to `MenuRenderer::render_about()` recognizing **Humanoide70**, **tcr716**, **powkakashi**, and everyone in the community who contributed testing or suggestions.

---

### Previous Release Summaries

- **v1.3.1:** Wall-clock synced `GBS1` `.gbs` boot playback (16 KiB streaming buffer, 32-bit RAW/RLE16 strip decode, 30 FPS zero-drop hardware cap matching GemOS-BootCreator), Vivado 2025.2 timing-closed `boot.bit.hs` / `gameboy.bit.hs` / `gba.bit.hs` with FX / White Balance (credit: [ghogan42](https://github.com/ghogan42/gamebub)), 4 built-in retro boot demos with hardware `PCM1` audio, improved EverDrive / EZ-Flash / insideGadgets flashcart compatibility, **Auto-Boot Cart**, and repo-wide stability/code-quality fixes.
- **v1.2.8:** Root-cause C++ `operator new(nothrow)` fix for Tactics Ogre / large-set launches, deferred RetroAchievements set parsing (+100 KB free RAM at launch), crash panic backtrace capture (`-Wl,--wrap=esp_panic_handler`), adaptive MCR QSPI speed fallback, and Minimal Home style.
- **v1.2.7:** Fixed Hidden Folders getting stuck invisible (`Y` now works in fully hidden directories), context-aware `X:Hide` / `X:Unhide` / `Y:ShowHid` footer prompts with a persistent `HID` badge and empty-folder guidance across 10 languages, and instant `.gbhidden` sync from the File Manager.
- **v1.2.6:** Unified in-game overlay compositor so RetroAchievements 5-second unlock banners never collide with or get dismissed early by the **Overlay HUD** (including multi-line **Compact Box** layouts) or **Volume / Brightness OSD** bars, exact post-render toast timing with OOM retry, and a 306-assertion pixel overlay test suite.
- **v1.2.5:** Softcore **RetroAchievements** (`rcheevos` v12.5.0 with SD-paged metadata, compact 20-byte conditions, pre-launch set loading, 0 mA gameplay Wi-Fi park, and RA-enabled `gameboy.bit.hs`/`gba.bit.hs`), **10-language Unicode UI**, **PlayStation (`jeremy.PSX`)** optional-slot parity, paged-window PNG box-art scraping with Cloudflare `1.1.1.1` fallback DNS, 60 FPS Pip-Boy browsing, and persistent zero-wear SD cheat caches.

---

## Custom Boot Screens (`.gbs`)

Drop self-contained **`.gbs`** boot screen files directly into **`/bootscreens/`** at the root of your Game Bub SD card (`/sdcard/bootscreens/` on device), then choose or live-preview (`X`) them under **Settings › Display & Audio › Boot Screen...**. Press **A** or **START** during boot anytime to skip.

> **Tip — Create & Share Boot Screens Easily with [GemOS-BootCreator](https://github.com/maturin44/GemOS-BootCreator/releases/latest)!**
> Download our free all-in-one visual editor (**`GemOSBootCreator-x86_64.AppImage`** on Linux, **`GemOSBootCreator.exe`** on Windows, or **`gemos-bootcreator.py`** on macOS—zero installs required on Linux & Windows!). Drop in **any `.mp4`, `.avi`, `.mkv`, `.mov`, `.webm`, `.gif`, or `.png`**, visually crop to the Game Bub's exact 3:2 ratio, trim up to 5 seconds, preview the exact `360×240` `ARGB1555` video + `PCM1` audio, and export a single `.gbs` file ready to share or drop straight into `/bootscreens/`.

### How to Create a Custom `.gbs` Boot Screen
1. Download **[GemOS-BootCreator](https://github.com/maturin44/GemOS-BootCreator/releases/latest)** (`GemOSBootCreator-x86_64.AppImage` for Linux, `GemOSBootCreator.exe` for Windows, or `gemos-bootcreator.py` for macOS).
2. Drag-and-drop any video, GIF, image, or PNG folder onto the editor (or click **Open Video / Image...**).
3. **Crop & Frame:** Drag inside the **3:2 Game Bub crop box** to pan or drag any corner handle to zoom/crop (or click **Full Frame** to letterbox).
4. **Trim:** Drag the timeline handles to select up to **5.0 seconds**.
5. **Exact Game Bub Preview & Export:** Click **▶ Play Game Bub Preview** to verify the exact `360×240` 15-bit video and normalized `PCM1` audio, then click **Export `.gbs` Boot Screen...**.
6. Drop the `.gbs` file into **`/bootscreens/`** on your SD card—GEM OS automatically names it from your filename (without `.gbs`, with zero embedded title/EXIF metadata).

*(Command-line users can also use `gemos-bootcreator.py --cli` or [`tools/make_bootscreen.py`](tools/make_bootscreen.py) to generate `.gbs` files.)*

### `.gbs` (`GBS1`) Format & Specs
| Setting | Spec / Recommendation |
| :--- | :--- |
| **Format** | Single self-contained **`.gbs`** (`GBS1`) file—easy to share and drop straight into **`/bootscreens/`** |
| **Resolution & Ratio** | **360×240** native (**3:2**), `ARGB1555` (15-bit color, `RLE16` compressed) |
| **Length & FPS** | **Up to 5.0 seconds** in GemOS-BootCreator (up to **30 FPS** zero-drop hardware cap—auto-matches native `24`/`25`/`30` FPS clips with exact wall-clock audio/video sync; hardware `GBS1` max `1,200` frames) |
| **Embedded Audio (`PCM1`)** | 16-bit signed PCM at **48 / 24 / 16 / 12 kHz**, mono (recommended) or stereo (BootCreator auto-normalizes to `-1 dBFS` with pop-free fades at **24 kHz mono**) |
| **Display Name** | Taken directly from your SD card filename (`.gbs` extension hidden; zero embedded metadata) |

---

## Build & Flash (ESP-IDF v6.1.1)

```bash
idf.py set-target esp32s3
idf.py build
python3 pack_uf2.py
```

Copy `gem_os_v1.3.2.uf2` (standalone prebuilt UF2 at the repository root, attached to each [GitHub Release](../../releases), and also written to `build/gem_os_v<VERSION>.uf2`) onto the Game Bub `GAME BUB` DFU UF2 drive.

---

## Attribution & Licenses

- **Game Bub Hardware, Gateware & Stock Firmware:** Eli Lipsitz ([elipsitz/gamebub](https://github.com/elipsitz/gamebub), [gamebub/dock-firmware](https://github.com/gamebub/dock-firmware)).
- **Special Thanks for Testing:** **Humanoide70**, **tcr716**, **powkakashi**, and everyone in the community who contributed to testing or suggestions!
- **FX / White Balance (Color Temperature, White Balance, Pixel Effects):** [ghogan42](https://github.com/ghogan42/gamebub), itself derived from Eli Lipsitz's Game Bub (CERN-OHL-S-2.0 / GPL-3.0-or-later). Panel gamma tables, `WhitePointFix`, and `PixelEffects` gateware/register designs are integrated with full attribution; see [`fpga/ghogan42_display/`](fpga/ghogan42_display/).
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
