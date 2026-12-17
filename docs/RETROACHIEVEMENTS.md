# RetroAchievements in GEM OS (Softcore Mode)

GEM OS includes built-in **softcore (casual) RetroAchievements** powered by the official [`rcheevos` v12.5.0](https://github.com/RetroAchievements/rcheevos) library (MIT License).

> **Softcore-only compliance:** GEM OS intentionally runs strictly in **Softcore / Casual Mode** (`hardcore=0`, `unofficial=0`, `encore=0`, no leaderboard submissions) in full compliance with RetroAchievements' rules for unapproved / community clients.

---

## Quick Start (Linking Your Account)

Connect your Game Bub to Wi-Fi (**Settings › Network & Storage › Scan Wi-Fi Networks...**), then open **Settings › Network & Storage › RetroAchievements...**:

### Method 1: On-Console Keyboard
1. Turn **Enable Achievements** to **[ ON ]**.
2. Select **Sign In (Keyboard)...**
3. Enter your RetroAchievements **username** and press **Submit**.
4. Enter your RetroAchievements **password** (masked on-screen with `*`) and press **Submit**.
5. GEM OS exchanges your credentials with `retroachievements.org` for a login token and stores **only your username and token** in encrypted ESP32 NVS — your plaintext password is never saved.

### Method 2: Fast SD Card Import (`/sdcard/ra_login.txt`)
1. On your computer, create a plain text file at the root of your microSD card named `ra_login.txt` with two lines:
   ```text
   YourUsername
   YourPassword
   ```
2. Insert the microSD card into Game Bub and open **Settings › Network & Storage › RetroAchievements...**.
3. Select **Import /sdcard/ra_login.txt**.
4. GEM OS reads your credentials, **immediately deletes `/sdcard/ra_login.txt`** so your password never remains on the SD card, and signs in.

### Settings & Controls
- **Enable Achievements:** Master toggle. When **OFF**, Wi-Fi stays parked at 0 mA during gameplay and zero RA code runs.
- **Toast Position:** Choose **Top** or **Bottom** for in-game unlock banners (progress/challenge pills automatically appear in the opposite corner).
- **Progress Indicator:** Show live measured progress (e.g. `RA 32/50`) and active challenge (`RA [!]`) pills on the 2-bit in-game overlay.
- **Unlock Vibration:** Brief tactile vibration pulse on cores that expose the RA haptic register (`GB`/`GBC`/`GBA`).
- **In-Game Viewer:** Press **HOME** during gameplay and open **Achievements...** to inspect every core achievement, unlock status (`[X]` / `[%]` / `[ ]`), missable (`[M]`) tag, points, rich presence, and full description.
- **Offline Queue:** If Wi-Fi drops mid-session, softcore unlocks are automatically persisted to `/sdcard/system/ra_queue.dat` and replayed once you are back online.

---

## Supported Cores

### Stock Unmodified Cores (Work Out of the Box)
These cores already expose their main RAM over the FPGA HostV0 bus with zero FPGA bitstream changes required:

| System | Core ID | RA Console ID | Mapped RAM Regions | Notes |
|---|---|---|---|---|
| **NES / Famicom** | `jeremy.NES` | `7` | 2 KiB CPU RAM (`0x3038_0000`, mirrored `$0800–$1FFF`) + 8 KiB Cart SRAM (`0x303C_0000`) | Prefetched cleanly each frame |
| **Super Nintendo** | `jeremy.SNES` | `3` | 128 KiB WRAM (`0x4004_0000`) + 256 KiB BSRAM (`0x4000_0000`) | Direct uncached SRAM reads |
| **PlayStation** | `jeremy.PSX` | `12` | 2 MiB Main RAM (`0x3020_0000`) | Supports multi-disc swaps |
| **Nintendo 64** | `elipsitz.N64` | `2` | 8 MiB RDRAM (`0x0380_0000`, `xor3` byte swap) | Direct SDRAM reads |

### RA-Tap Upgraded Cores (Zero-Stall Port B BRAM Tap)
These cores store main CPU RAM inside internal FPGA BRAM and expose a zero-stall read-only Port B window at `0x6000_0000` with a capability magic register at `0x600F_FFFC`:

| System | Core | Magic (`0x600F_FFFC`) | Mapped RAM Regions |
|---|---|---|---|
| **Mega Drive / Genesis** | `Maturin44.MegaDrive` v0.1.1+ | `0x52414D44` (`"RAMD"`) | 64 KiB 68K WRAM (`0x6000_0000`, RA LE word order) + 64 KiB Cart SRAM (`0x4000_0000`, `xor1`) — **built & packaged in `Gamebub-MegaDrive-Core-beta`** |
| **Game Boy / Color** | `gameboy.bit.hs` (RA tap) | `0x52414742` (`"RAGB"`) | 32 KiB WRAM (`0x6000_0000`), HRAM (`0x6000_8000`), VRAM (`0x6000_A000`), OAM (`0x6000_E000`), Cart RAM (`0x4000_0000`), ROM0 (`0x3000_0000`) + Haptic (`0x600F_FFF8`) |
| **Game Boy Advance** | `gba.bit.hs` (RA tap) | `0x52414741` (`"RAGA"`) | 32 KiB IWRAM (`0x6000_0000`), 256 KiB EWRAM (`0x4004_0000`), 64 KiB Save RAM (`0x4000_0000`) + Haptic (`0x600F_FFF8`) |

> **GB / GBC & GBA Bitstream Note:** The Chisel RA-tap patch (`tools/fpga_ra_taps/gamebub_gb_gba_ra_taps.patch`) is Verilator-verified, and GEM OS keeps the stock Vivado `gameboy.bit.hs` / `gba.bit.hs` safely intact inside the 2 MiB `system_data` flash partition until Vivado-compressed RA-tap bitstreams are built (see `tools/fpga_ra_taps/README.md`). Dropping Vivado-built RA-tap `gameboy.bit.hs` / `gba.bit.hs` into `/sdcard/system/` activates GB/GBC & GBA achievements and unlock vibration automatically with no firmware rebuild. On stock GB/GBA bitstreams without the tap, GEM OS safely detects the missing magic register and leaves gameplay unaffected.

> **Physical Cartridges:** Physical GB/GBC/GBA cartridges cannot be hashed from an SD ROM file; RetroAchievements activates automatically for SD card ROMs and disc images.

---

## Adding Support to Any Existing or Future Core (`ra_map.json`)

GEM OS supports **any** external core without firmware updates. Place a `ra_map.json` file in `/sdcard/cores/<CoreID>/ra_map.json` (or embed a `"retroachievements"` object inside `core.json`):

```json
{
  "console": "mega_drive",
  "core_name": "Maturin44.MegaDrive",
  "core_version": "0.1.1",
  "probe_addr": "0x600FFFFC",
  "probe_magic": "0x52414D44",
  "regions": [
    {
      "ra_addr": "0x000000",
      "size": "0x010000",
      "fpga_addr": "0x60000000",
      "swap": "none"
    },
    {
      "ra_addr": "0x010000",
      "size": "0x010000",
      "fpga_addr": "0x40000000",
      "swap": "xor1"
    }
  ]
}
```

### Schema Fields
| Field | Required | Description |
|---|---|---|
| `console` or `console_id` | Yes | Numeric `RC_CONSOLE_*` ID (e.g. `1` = Mega Drive, `8` = PC Engine) or name string (`mega_drive`, `nes`, `snes`, `gb`, `gbc`, `gba`, `psx`, `n64`, `pc_engine`, `sms`, `game_gear`, `atari_2600`, `lynx`, `ngp`, `wonderswan`, etc.). |
| `core_name` | Optional | Client identifier segment used in `User-Agent` (defaults to core ID). |
| `core_version` | Optional | Core version string used in `User-Agent` (defaults to `core.json` metadata version). |
| `probe_addr` / `probe_magic` | Optional | 32-bit HostV0 address & expected magic value to verify the bitstream exposes the RAM tap. |
| `prefetch_small_ram` | Optional | `true` to prefetch the first `<= 4 KiB` FpgaBus region once per frame (useful for tiny WRAM systems like NES). |
| `regions` | Yes | Array of memory regions: `ra_addr`, `size`, and either `fpga_addr` (+ optional `swap`: `"none"`, `"xor1"`, `"xor3"`) or `mirror_to` (+ optional `mirror_mask`). |

---

## Registering GEM OS with RetroAchievements (`RAdmin`)

By default, unapproved third-party clients work normally in softcore mode, and player profiles may show an **"Unknown Emulator"** notice until the `User-Agent` prefix is registered in the RetroAchievements server allowlist.

### GEM OS User-Agent Format
```text
GemOS/<gem_os_version> (ESP32-S3) <core_name>/<core_version> rcheevos/12.5
```
Example:
```text
GemOS/1.2.5 (ESP32-S3) jeremy.NES/0.5.0 rcheevos/12.5
```

### How to Request User-Agent Registration
Send a private message to **`RAdmin`** on [retroachievements.org](https://retroachievements.org) (or via the official RetroAchievements Discord `#emulator-dev` channel) with the details below:

> **Subject:** User-Agent Registration Request — GEM OS (Game Bub FPGA Handheld, Softcore-Only)
>
> Hi RAdmin!
>
> I'm requesting User-Agent registration for **GEM OS**, open-source firmware for the **Game Bub** open-source Artix-7 FPGA handheld (ESP32-S3 host MCU):
> - **Project / Source:** https://github.com/maturin44/GemOS
> - **Integration:** Official `rcheevos` v12.5.0 (`rc_client` + `rc_hash`)
> - **Mode:** **Softcore-only** (`rc_client_set_hardcore_enabled(client, 0)`, `unofficial=0`, no leaderboard submissions, no hardcore toggle)
> - **User-Agent format:** `GemOS/<version> (ESP32-S3) <core>/<core_version> rcheevos/12.5`
> - **Supported Systems:** NES, SNES, PlayStation, N64, Mega Drive, Game Boy, Game Boy Color, Game Boy Advance (plus extensible `ra_map.json` for future FPGA cores)
>
> Please let us know if you need any additional details or test logs. Thank you!

---

## Attribution & Licensing

- **Powered by RetroAchievements** (https://retroachievements.org)
- **`rcheevos` v12.5.0** — Copyright (c) 2019–2026 RetroAchievements contributors, licensed under the MIT License (full license text included at `components/rcheevos/LICENSE`).
