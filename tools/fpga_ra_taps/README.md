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

## Verification Status
- **Chisel elaboration:** Both `HandheldGameboy` and `HandheldGba` elaborate cleanly (`85/85 SUCCESS`).
- **Cycle-accurate Verilator simulation:** Both cores verified for capability magic (`0x52414742` / `0x52414741`), RAM tap readback across all regions, and `0x600F_FFF8` haptic pulse asserting `io_input_rumble`.
- **Bitstream size & timing note:** Vivado is required to build production `gameboy.bit.hs` and `gba.bit.hs` for the 2 MiB `system_data` flash partition because Vivado enables Xilinx `BITSTREAM.GENERAL.COMPRESS TRUE` (~455 KB / ~985 KB after Heatshrink) and closes the 188 MHz `clockOutSpi` XPM FIFO path. Open-source `xc7frames2bit` emits uncompressed 3.8 MB frames (~779 KB after Heatshrink for GB alone), which exceeds the fixed 2 MiB `system_data` partition.

## Building Production Bitstreams with Vivado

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
- **Drop directly onto microSD** at `/sdcard/system/gameboy.bit.hs` and `/sdcard/system/gba.bit.hs` (GEM OS automatically prioritizes `/sdcard/system/` over internal flash — no firmware rebuild required!), or
- **Replace** `system_data/gameboy.bit.hs` and `system_data/gba.bit.hs` in `GemOS` and run `python3 pack_uf2.py`.
