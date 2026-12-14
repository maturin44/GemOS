# GEM OS v1.2.3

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

## Highlights (New in v1.2.3)

- **13 Built-In UI Themes & Live-Preview Theme Picker:** Customize GEM OS across both Modern and Classic views with **13 handcrafted themes**—**Synthwave** (default), **Gem Mascot** (starring *Bub*), **Minimal Light**, **Minimal Dark**, **DMG Classic**, **Super Famicom**, **Atomic Purple**, **GBA Indigo**, **Pip-Boy CRT**, **Amber CRT**, **8-Bit Quest**, **Sakura Twilight**, and **Arcade Cabinet**—each with custom pixel-art Home banners, instant live preview as you scroll, and one-press `X: Reset Default`.
- **Curved 3D Pip-Boy CRT Theme:** Experience a retro phosphor terminal right on your handheld with real-time 2D barrel-curved glass, brushed gunmetal bezel & corner screws, dome specular glare, scanlines, silky-smooth 60 FPS organic phosphor scanline sweeps, vintage tube collapse/warm-up sleep & wake animations, and a dedicated cold-boot teletype terminal + **"GemBoy, by Vault-Tec"** splash.
- **Deep Pip-Boy Customization (5 Phosphor Colors, 7 Hero Banners & Box-Art Filter):** Open **Pip-Boy CRT Options** to pick **Green, Amber, Blue, Red, or Purple** phosphor; preview and switch between **7 Hero Banners** (**Vault-Tec STAT**, **GemBoy STAT**, **Vault Boy**, **Vault Door** with customizable `0–999` vault numbers via presets, `L1`/`R1`, or on-screen keyboard, **Radio Scope**, **V.A.T.S. Armor**, and **Radar Compass**); and toggle a zero-RAM phosphor box-art palette filter.
- **Hardware-Synthesized Pip-Boy CRT Sound Effects:** Optional retro CRT power-on/off, fast boot teletype keypresses, and Pip-Boy dial SFX generated directly on the FPGA in 48 kHz stereo via an embedded menu bitstream (`boot_crt.bit.hs`) that respects your system volume and loads only when Pip-Boy CRT audio is enabled—leaving all other themes and game cores untouched.
- **Zero-Double-Tap Input Debouncing & 60 FPS Menu Responsiveness:** New tactile switch debouncing eliminates accidental double-inputs when scrolling menus across all themes, while 20 MHz overlay QSPI transfers, partial-band CRT sweep rendering, and zero-idle-SRAM buffer management keep UI navigation crisp alongside Wi-Fi box-art scraping and PNG screenshots.

---

## Features

- **Built-In Handhelds & External FPGA Cores (`/sdcard/cores/`):** Native `.gb`, `.gbc`, and `.gba` ROM and physical cartridge execution (including GBA **Game Boy Player** and GB/GBC/GBA Link Cable compatibility), plus full stock v1.1.0 external core auto-discovery, **Launch Core** multi-slot setup, per-folder core memory, live disk swapping, and 2–4 GiB on-demand streaming.
- **Official Game Bub Dock Support:** Plug-and-play HDMI TV output with live hot-dock/undock switching (plus an optional **Dock Display** setting to keep the built-in LCD active while docked), up to 4 USB/Bluetooth controllers, and automatic USB HID mouse/keyboard/lightgun routing when supported by dock firmware.
- **13 Built-In UI Themes & Curved Pip-Boy CRT Mode:** Live-preview **Theme Picker** spanning Modern and Classic modes with custom Home hero artwork, plus a dedicated **Pip-Boy CRT** experience offering 5 phosphor colors, 7 selectable hero banners (including customizable Vault Door numbers), optional monochrome phosphor box-art filtering, tube sleep/wake animations, and optional FPGA-synthesized CRT menu sound effects.
- **Unified Live Cheat Engine (6 Systems + Physical Cartridges):** Download and toggle GameShark, Action Replay, and Game Genie cheats before launch or live in-game via the **HOME** menu for **GB, GBC, GBA, NES, SNES, and Mega Drive / Genesis**—plus physical GBA and opt-in GB/GBC cartridges—backed by full-ROM CRC32/No-Intro matching, a **Cheat Source Picker**, and on-screen manual search.
- **Modern Home Dashboard (+ Classic Mode):** Clean 5-tile dashboard (**Play Games**, **Launch Core**, **File Manager**, **Settings**, **Power & Cartridge**), 5 categorized Settings submenus, floating **Power Menu**, smooth ping-pong marquee + smart truncation, debounced controls, and a **Classic Mode** toggle to boot straight into the ROM browser.
- **Fast ROM Indexing & Built-In SD File Manager:** Single-pass in-RAM indexing with instant session folder caching, plus on-device **Move**, **Copy**, **Rename**, **Delete**, and **New Folder** tools.
- **Smart Dual-Source Box Art (`GB`, `GBC`, `GBA`, `NES`, `SNES`, `MD`):** Automatically wakes parked Wi-Fi when browsing titles missing box art, scrapes `libretro-thumbnails` with an indexed **LaunchBox Games DB** fallback for ROM hacks, homebrews, and ModRetro titles, and supports per-ROM refresh, batch scraping, and optional Pip-Boy phosphor color-matching.
- **Customizable In-Game Performance & Power HUD:** Minimal toggleable 2-bit monochrome overlay displaying real-time **FPS**, **Power Draw (mA)**, **Battery %**, **CPU %**, **Free SRAM**, **FPGA Stall %**, and **Clock** in your chosen corner, style, and refresh rate.
- **Display, Audio & Hardware Utilities:** mGBA DMG palettes & Pokefan531/hunterk color correction profiles (live-adjustable in-game), exact 5%-snapped volume & brightness, zero-buffer PNG screenshots (`SELECT` or docked `Capture`), built-in **FlashGBX** USB cartridge dump/flash utility, USB SD Mass Storage, per-ROM RTC overrides, auto-timezone + SNTP clock sync, mechanical 5V/3.3V cartridge interlocks, BQ27427 battery thermal/voltage protection, and **System Diagnostics**.
- **All-Day Battery & Smart 3-State Wi-Fi:** Color-coded **`NET`** (active) / **`NET-IDLE`** (0 mA parked) / **`NET-OFF`** (disabled) power manager that sleeps automatically when idle and remains parked throughout active gameplay.
- **Standalone All-in-One UF2:** One `gem_os.uf2` image flashes both GEM OS and the complete `system_data` partition (`boot.bit.hs`, `gameboy.bit.hs`, `gba.bit.hs`, FlashGBX cartridge firmware, and open-source DMG/CGB/GBA BIOSes)—no stock firmware flash needed first.

---

## What's New in v1.2.3 (Technical Recap vs. v1.2.2)

### 13-Theme Palette Engine, Custom Pixel Art & Safe NVS Persistence
- **Unified Theme Architecture (`ui_theme.hpp`, `theme_art.hpp`, `mascot_art.hpp`):** Refactors the entire 16-bit OS renderer onto semantic `ThemePalette` tokens across 13 curated themes (`Synthwave`, `Gem Mascot`, `Minimal Light`, `Minimal Dark`, `DMG Classic`, `Super Famicom`, `Atomic Purple`, `GBA Indigo`, `Pip-Boy CRT`, `Amber CRT`, `8-Bit Quest`, `Sakura Twilight`, and `Arcade Cabinet`), keeping 2-bit monochrome in-game overlays completely untouched.
- **Live-Preview Theme Picker:** Scrollable modal organized into **GEM**, **MIN**, **HW**, and **MOOD** groups with 4-swatch palette previews, live full-screen theme switching while browsing, and one-press `X: Reset Default` back to Synthwave.
- **Non-Breaking NVS Storage:** Persists theme preferences (`ui_thm`, `pb_col`, `pb_ban`, `pb_vnum`, `pb_art`, `crt_snd`) in the isolated `"gemos"` NVS namespace with explicit range validation—fully safe across firmware downgrades or reflashing stock Game Bub firmware.

### Zero-Idle-SRAM Streaming 2D CRT Filter, 60 FPS Sweeps & Tube Animations
- **Fixed-Point Barrel Warp & Glass Shading (`crt_warp_lut.hpp`):** Streams a 2D curved CRT projection, rounded brushed-metal bezel with corner screws, top-left dome glare, scanlines, and phosphor vignette directly through transient per-frame 8-row strip buffers (`0 B` held idle between renders so TLS box-art scraping and streaming PNG screenshots retain full internal SRAM headroom).
- **Organic 60 FPS Phosphor Sweeps & Partial-Band QSPI:** Animates rolling phosphor refresh bands at 60 FPS over randomized calm intervals (`2.5–7.5 s` with occasional brief double-rolls) using dirty-band `20 MHz` Quad-SPI overlay writes so only the moving sweep region transfers over SPI.
- **Tube Sleep/Wake & Cold-Boot Sequence:** Adds CRT horizontal/vertical beam collapse and warm-up bloom animations for sleep/wake, plus an abbreviated Pip-Boy cold-boot terminal sequence with rapid teletype output and a phosphor **"GemBoy, by Vault-Tec"** mascot splash.
- **Zero-RAM Box-Art Phosphor Filter:** Maps decoded box-art pixels on the fly through a 32-entry phosphor ramp matching the active `PipBoyColor` with zero extra framebuffer or SRAM allocation.

### Pip-Boy Options Sub-Menu & 7 Selectable Hero Banners
- **Dedicated Options Flow:** Selecting **Pip-Boy CRT** opens a testing notice on first activation and provides a dedicated **Pip-Boy CRT Options** sub-menu (Phosphor Color, Hero Banner with live CRT preview, Vault Number, CRT Sound SFX, and Box-Art Filter).
- **5 Phosphor Color Ramps & 7 Hero Banners:** Supports **Green**, **Amber**, **Blue**, **Red**, and **Purple** phosphor tints across UI surfaces, CRT glare/sweep tinting, and box-art filtering, alongside **7 4bpp/integer-LUT Hero Banners**:
  1. **Vault-Tec STAT:** Wide `84×28` Vault-Tec corporate wordmark emblem + `32×32` Pip-Boy 3000 mini-CRT EKG terminal monitor.
  2. **GemBoy STAT:** Phosphor *Bub* mascot (`0 B` extra flash) with Fallout limb condition bars and HP/AP gauges.
  3. **Vault Boy:** Close-up `30×36` two-tone winking Vault Boy portrait + clean `S.P.E.C.I.A.L.` gauge deck.
  4. **Vault Door:** Precomputed `35×35` 8-tooth Fallout blast door cog stamping any custom `0–999` vault number (presets `4`, `8`, `13`, `21`, `33`, `76`, `101`, `111`, `L1`/`R1` stepping, or on-screen keyboard).
  5. **Radio Scope:** Pip-Boy phosphor horizon with `GNR 107.7` oscilloscope waveform, sliced atomic sun, and broadcast tower.
  6. **V.A.T.S. Armor:** Custom `32×32` T-51b Power Armor helmet locked in V.A.T.S. corner reticle brackets with `95% HEAD` callout.
  7. **Radar Compass:** Precomputed `33×33` circular CRT radar sweep with target blips, compass bar (`W·N·E`), and `S.P.E.C.I.A.L.` equalizer.

### FPGA-Synthesized CRT Menu Audio (`boot_crt.bit.hs`)
- **Open-Source Chisel + SystemVerilog Synth (`fpga/boot_crt/`):** Built with Yosys + openXC7 (`xc7a35tcsg324-1`, `+2.48 ns` min slack, 0 hold violations) and embedded as a compressed `420 KiB` bitstream (`main/assets/boot_crt.bit.hs`) loaded **only** when Pip-Boy CRT Sound SFX is enabled (`system_data/boot.bit.hs` remains stock and unmodified for all other themes).
- **48 kHz Stereo Fixed-Point SFX Engine (`CrtAudioSynth.sv`):** Exposes memory-mapped control registers (`0x0700_0000`, magic `CRT1`) synthesizing CRT power-on relay/degauss/flyback bloom, power-off collapse discharge, fast boot teletype clacks, and Pip-Boy dial navigation/confirm/back clicks calibrated cleanly alongside in-game audio levels and respecting system volume.

### Tactile Switch Debouncing & Menu Polish
- **Zero-Latency Eager-Press / Sustained-Release Debouncer (`hal/input.cpp`):** Filters mechanical contact bounce on raw FPGA `STATUS_BUTTON` snapshots across all OS menus and themes—eliminating accidental double-step taps when scrolling lists while keeping initial button response instantaneous.
- **20 MHz Overlay QSPI & IRQ Wake:** Raises FPGA overlay QSPI transfers to `20 MHz` when running at `>= 16 MHz` system clock and improves IRQ-driven input responsiveness across all menu screens.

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
