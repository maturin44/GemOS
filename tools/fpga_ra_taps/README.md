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
- **Chisel elaboration:** Both `HandheldGameboy` and `HandheldGba` elaborate cleanly (`85/85 SUCCESS`).
- **Cycle-accurate Verilator simulation:** Both cores verified for capability magic (`0x52414742` / `0x52414741`), RAM tap readback across all regions, and `0x600F_FFF8` haptic pulse asserting `io_input_rumble`.
- **GB / GBC (`system_data/gameboy.bit.hs`) — SHIPPED (openXC7 + UG470 `MFWR`):**
  - Built cleanly with open-source openXC7 (`build_gb_gba_openxc7.py --core gameboy`) + Xilinx UG470 `MFWR` frame compression (`compress_xc7_bit.py`, verified 100% identical via `bitread` + hardware CRC32-C) + Heatshrink (`W=9, L=6`) -> **`622,051 B`**, fitting inside the fixed 2 MiB `system_data` FAT partition alongside stock `gba.bit.hs` with ~88 KiB headroom.
  - All 7 clock domains pass post-route static timing (`clockOutSpi` 135.72 MHz vs 134.23 MHz, `clk_sys` 32.48 MHz vs 8.39 MHz, `clk_mem` 92.06 MHz vs 33.56 MHz, `clk_hdmi` 93.34 MHz vs 27.03 MHz, `clk_av` 43.11 MHz vs 26.10 MHz) with **0 hold violations**.
  - Supports full RetroAchievements (WRAM, HRAM, VRAM, OAM, and cart RAM where applicable) for both SD ROMs and physical GB/GBC cartridges.
- **GBA (`system_data/gba.bit.hs`) — STOCK (Vivado recommended for RA build):**
  - Kept 100% stock in `system_data/gba.bit.hs` for maximum stability while `nextpnr-xilinx`'s `router2` stalls on GBA's ~1M-wire netlist.
  - Anyone with AMD Vivado Standard Edition (free for Artix-7 `xc7a100t`) can compile `gba.bit.hs` in ~5 minutes using the patch below.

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
