# GEM OS v1.2.4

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

## Highlights (New in v1.2.4)

- **Docked Pip-Boy CRT HDMI Fix & Stability Hardening:** Fixed garbled/unreadable text while docked on HDMI in the **Pip-Boy CRT** theme by eliminating a cross-clock hold violation in the custom CRT menu bitstream (`boot_crt.bit.hs`), raising the FPGA SPI read clock margin, pausing background Wi-Fi box-art scraping before live bitstream swaps, and falling back cleanly to the stock menu bitstream whenever Pip-Boy CRT Sound SFX is muted.
- **13 Built-In UI Themes & Live-Preview Theme Picker:** Customize GEM OS across both Modern and Classic views with **13 handcrafted themes**—**Synthwave** (default), **Gem Mascot** (starring *Bub*), **Minimal Light**, **Minimal Dark**, **DMG Classic**, **Super Famicom**, **Atomic Purple**, **GBA Indigo**, **Pip-Boy CRT**, **Amber CRT**, **8-Bit Quest**, **Sakura Twilight**, and **Arcade Cabinet**—each with custom pixel-art Home banners, instant live preview as you scroll, and one-press `X: Reset Default`.
- **Curved 3D Pip-Boy CRT Theme & Deep Customization:** Real-time 2D barrel-curved glass, brushed gunmetal bezel & corner screws, 60 FPS organic phosphor scanline sweeps, tube sleep/wake animations, cold-boot teletype splash, **5 phosphor colors** (Green, Amber, Blue, Red, Purple), **7 selectable Hero Banners** (including customizable `0–999` Vault Door numbers), zero-RAM phosphor box-art filter, and optional hardware-synthesized 48 kHz stereo CRT sound effects.
- **Zero-Double-Tap Input Debouncing & 60 FPS Menu Responsiveness:** Tactile switch debouncing eliminates accidental double-inputs when scrolling menus across all themes, paired with 20 MHz overlay QSPI transfers and partial-band CRT sweep rendering.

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

## What's New in v1.2.4 (Technical Recap vs. v1.2.3)

### Docked Pip-Boy CRT HDMI Timing & Clock-Tree Fix (`boot_crt.bit.hs`)
- **Fixed Docked HDMI Text Corruption (`fpga/boot_crt/build_boot_crt.py`):** Registered `hdmi_cx`/`hdmi_cy` on `negedge clk_hdmi` (`20× FDRE_1`, zero pixel shift) before crossing into the `clk_av` overlay/framebuffer address path, providing `~8.5 ns` setup slack and `~17 ns` hold margin and eliminating the paired-pixel `overlayReadAddress[0]` hold violation while docked.
- **Stock-Matched Bottom-Right Clock Placement:** Locked both MMCMs to the right CMT column (`MMCME2_ADV_X0Y0` / `MMCME2_ADV_X0Y1`) and all primary/HDMI `BUFGCTRL`s into `CLK_BUFG_BOT_R_X78Y100` (with `bufgmux_av` at `BUFGCTRL_X0Y1` fed via dedicated `CK_MUXED` lines, matching stock `boot.bit.hs`).
- **Higher SPI Read Margin & Strict Timing Closure (`HandheldBootCrt.scala`, `xpm_shims.sv`):** Raised the FPGA SPI clock from `/8` (`117.45 MHz`) to `/6` (`156.60 MHz`, `~15.7×` the 10 MHz host SPI read clock), decoupled `xpm_fifo_async` BRAM read enable from combinational `rd_en`, registered `rd_rst_active` (`clockOutSpi` achieves `188.04 MHz`), aligned `clk_av`/`clk_hdmi` to `36.994 ns` in `route_clocks.sdc`, and added a hard post-route setup/hold timing check (`+1.07 ns` minimum slack across all 6 clock domains, 0 hold violations).

### Firmware Bitstream Switching Hardening (`main/main.cpp`)
- **Stock Bitstream When CRT SFX Is Muted (`want_crt_boot_bitstream()`):** Loads `boot_crt.bit.hs` only when **Pip-Boy CRT** and **CRT Sound SFX** are both enabled; muting SFX in **Pip-Boy CRT Options** or cold-booting muted now uses the stock `boot.bit.hs` bitstream while retaining all Pip-Boy visual effects.
- **Scraper Sync Before Live FPGA Reprogramming (`sync_theme_boot_bitstream()`):** Calls `g_scraper.disconnect_and_wait(1200)` before reprogramming the FPGA so background Wi-Fi/TLS scraping pauses cleanly before allocating the 64 KiB DMA buffer.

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
