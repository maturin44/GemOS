# GB / GBC & GBA RetroAchievements FPGA RAM Tap Patch

`gamebub_gb_gba_ra_taps.patch` adds zero-stall, read-only RetroAchievements RAM taps and an unlock haptic trigger register to the upstream [`elipsitz/gamebub`](https://github.com/elipsitz/gamebub) (`handheld` branch) Game Boy / Color (`HandheldGameboy`) and Game Boy Advance (`HandheldGba`) cores.

## Register Map (`0x6000_0000` Window)

### `HandheldGameboy` (`gameboy.bit.hs`)
- `0x6000_0000–0x6000_7FFF`: 32 KiB WRAM (banks 0–7, Port B tap on `workRam`, zero CPU stalls)
- `0x6000_8000–0x6000_807F`: 128 B HRAM (`$FF80–$FFFE`, Port B tap on `highRam`)
- `0x6000_A000–0x6000_DFFF`: 16 KiB VRAM (banks 0–1, Port B tap on `videoRam`)
- `0x6000_E000–0x6000_E09F`: 160 B OAM (`$FE00–$FE9F`, Port B tap on `oam`)
- `0x600F_FFF8` (write bit 0): ~119 ms handheld haptic pulse (`io.input.rumble`)
- `0x600F_FFFC` (read): Capability magic `0x52414742` (`"RAGB"`)

### `HandheldGba` (`gba.bit.hs`)
- `0x6000_0000–0x6000_7FFF`: 32 KiB IWRAM (passive write-mirror BRAM tap in `SimpleRam`, zero CPU read path impact)
- `0x600F_FFF8` (write bit 0): ~119 ms handheld haptic pulse (`io.input.rumble`)
- `0x600F_FFFC` (read): Capability magic `0x52414741` (`"RAGA"`)

*(GBA's 256 KiB EWRAM at `0x4004_0000` and 64 KiB Save RAM at `0x4000_0000` are already exposed on the HostV0 bus.)*

## Verification & Packaging Status
- **Chisel elaboration:** Both `HandheldGameboy` and `HandheldGba` elaborate cleanly (`80/80 SUCCESS` on upstream `elipsitz/gamebub` `handheld` @ `db5a26e99411`, `FwHash=89b5054c4777`) with stock `MMCM.ClockOut(5)` (~187.9 MHz Host SPI clock) restored for Vivado.
- **Cycle-accurate Verilator simulation:** Both cores verified for capability magic (`0x52414742` / `0x52414741`), RAM tap readback across all regions, and `0x600F_FFF8` haptic pulse asserting `io_input_rumble`.
- **GB / GBC (`system_data/gameboy.bit.hs`) — SHIPPED (AMD Vivado 2025.2 ML Standard):**
  - Built cleanly with Vivado v2025.2 (`BITSTREAM.GENERAL.COMPRESS TRUE`, `XC7A100T` IDCODE `0x03631093` verified) + Heatshrink (`W=9, L=6`, byte-for-byte lossless round-trip verified): `1,904,581 B` compressed `.bit` -> **`455,683 B`** `.bit.hs`.
  - Post-route static timing (stock `MMCM.ClockOut(5)` ~187.9 MHz SPI clock): **WNS `+0.593 ns`**, **WHS `+0.025 ns`**, **WPWS `+2.161 ns`**, **TPWS `0.000 ns`** (0 failing endpoints across all 21,064 setup / 20,889 hold / 7,520 pulse-width endpoints), **0 DRC errors**.
  - Utilization: 9,051 LUTs (14.28%), 7,173 FFs (5.66%), 45 BRAM Tiles (33.33%), 22 DSPs (9.17%), 2 MMCMs (33.33%).
  - Supports full RetroAchievements (WRAM, HRAM, VRAM, OAM, and cart RAM where applicable) for both SD ROMs and physical GB/GBC cartridges.
- **GBA (`system_data/gba.bit.hs`) — SHIPPED (AMD Vivado 2025.2 ML Standard):**
  - Built cleanly with Vivado v2025.2 (`BITSTREAM.GENERAL.COMPRESS TRUE`, `XC7A100T` IDCODE `0x03631093` verified) + Heatshrink (`W=9, L=6`, byte-for-byte lossless round-trip verified): `2,684,721 B` compressed `.bit` -> **`988,974 B`** `.bit.hs`.
  - Post-route static timing (stock `MMCM.ClockOut(5)` ~187.9 MHz SPI clock): **WNS `+0.349 ns`**, **WHS `+0.018 ns`**, **WPWS `+2.161 ns`**, **TPWS `0.000 ns`** (0 failing endpoints across all 53,793 setup / 53,618 hold / 18,953 pulse-width endpoints), **0 DRC errors**.
  - Utilization: 21,334 LUTs (33.65%), 18,449 FFs (14.55%), 91 BRAM Tiles (67.41%), 42 DSPs (17.50%), 2 MMCMs (33.33%).
  - Supports full RetroAchievements (32 KiB IWRAM passive mirror tap at `0x6000_0000`, 256 KiB EWRAM at `0x4004_0000`, 64 KiB Save RAM at `0x4000_0000`, and unlock haptic pulse at `0x600F_FFF8`).
- **`system_data` FAT partition fit:** All 7 files (`1,837,574 B` raw / `1,851,392 B` across 452 × 4 KiB clusters) fit cleanly inside the fixed 2 MiB (`2,097,152 B`) `system_data` FAT partition with ~228 KiB headroom.

## Building Bitstreams

### Open-Source openXC7 (`gameboy.bit.hs`)
```bash
fpga-python tools/fpga_ra_taps/build_gb_gba_openxc7.py \
  --core gameboy \
  --upstream /path/to/patched/gamebub \
  --hdmi-src /path/to/hdl-util/hdmi/src \
  --build-dir /tmp/build_gb
```

### AMD Vivado (`gba.bit.hs` or `gameboy.bit.hs`)
```bash
git clone --recursive -b handheld https://github.com/elipsitz/gamebub.git
cd gamebub
git apply /path/to/GemOS/tools/fpga_ra_taps/gamebub_gb_gba_ra_taps.patch

# Build Rev 4 compressed bitstreams via upstream Vivado flow:
cd fpga
./mill root.runMain platform.handheld.HandheldTop net.gamebub.core.gameboy.HandheldGameboy 4 --target-dir=build/gb_gen
./mill root.runMain platform.handheld.HandheldTop net.gamebub.core.gba.HandheldGba 4 --target-dir=build/gba_gen
# Run upstream Vivado build script (generates BITSTREAM.GENERAL.COMPRESS TRUE .bit + Heatshrink W=9,L=6 .bit.hs)
```

Once built, either:
- **Drop directly onto microSD** at `/sdcard/system/gba.bit.hs` (GEM OS automatically prioritizes `/sdcard/system/` over internal flash — no firmware rebuild required!), or
- **Replace** `system_data/gba.bit.hs` in `GemOS` and run `idf.py build && python3 pack_uf2.py`.
