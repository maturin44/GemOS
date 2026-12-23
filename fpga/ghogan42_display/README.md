# [GHogan42] Display Tuning — FPGA Framework Patch

Adds three framework registers that GEM OS drives from **Settings → Display & Audio → Display Tuning [GHogan42]**
and from the in-game menu. Without a bitstream containing this patch, GEM OS detects that the registers are absent
(write/read-back probe at core start) and leaves them alone, so the options simply have no effect on stock bitstreams.

| Address (`0xF100_xxxx`) | Register | Values |
|---|---|---|
| `1020` | Extra Color Fix (white point) | 0 None, 1 D75, 2 Custom 1, 3 Custom 2 |
| `1024` | Pixel Effect | 0 None, 1 Grid, 2 Stripe, 3 RGB Grid (M/Y/C), 4 Scanlines Light, 5 Scanlines Dark, 6-8 DMG Shadow 1-3, 9-11 CGB Shadow 1-3 |
| `1028` | DMG Shadow background | `0x00RRGGBB` (palette background colour) |

Pixel effects key off the pixel's position inside its integer-scaled block, and are written for the **3x** scale
used by GB (160x144) and GBA (240x160) on the rev4 panel. GEM OS only enables them for GB/GBC/GBA. They would
need 2-cell variants for 2x cores such as Mega Drive. Extra Color Fix is plain per-channel gain and works for any
core. It is rev4-LCD only (HDMI output is not corrected).

## Contents

- `framework-handheldtop.patch` — patch for `gamebub/framework` v1.1.0 `HandheldTop.scala`
  (registers, pixel effect `switch`, white-point stage, `Revision.whitePointFix`).
- `WhitePointFix.scala` — new module, copied verbatim from the fork.
- `apply.sh` — applies both to a framework checkout.

Verified: applies cleanly to framework v1.1.0 (`ea5a519`), compiles (`./framework/mill root.compile`) and elaborates
(`root.runMain platform.handheld.HandheldTop <core> 4`). **Not built into a bitstream or tested on hardware**
(Vivado is not available in the cloud VM).

## Building patched GB / GBA bitstreams

```bash
git clone --recurse-submodules https://github.com/elipsitz/gamebub && cd gamebub
/path/to/GemOS-beta/fpga/ghogan42_display/apply.sh framework   # patch the framework checkout
./framework/mill root.buildCore --target gamebub_rev4 --core-class net.gamebub.core.gameboy.HandheldGameboy
./framework/mill root.buildCore --target gamebub_rev4 --core-class net.gamebub.core.gba.HandheldGba
```

Then compress to `gameboy.bit.hs` / `gba.bit.hs` (heatshrink, `window_sz2=9, lookahead_sz2=6`) and replace the files
in `system_data/` before packing the UF2. The exact core-class names depend on the upstream layout; check
`fpga/build.mill` of the gamebub checkout you use.

## Notes from upstream

- The white-point gains (D75 `256/196/180`, Custom 1 `256/208/184`, Custom 2 `256/203/191`) are *deliberately not the
  most accurate values*: a secant-solved set measured closer but a GBA build with it failed to load SD ROMs. See the
  comment block in `WhitePointFix.scala`. Do not re-derive them from a gamma.
- Register addresses `0x1020-0x1028` do not collide with framework v1.1.0 (`0x101C` is the last used), but upstream
  could claim them later; re-check when bumping the framework.

## Credits

All FPGA logic and the panel-gamma color temperature research are by **ghogan42**
(<https://github.com/ghogan42/gamebub>, branch `v1.0.3-beta2-all-features`), derived from Eli Lipsitz's Game Bub
(<https://github.com/elipsitz/gamebub>, CERN-OHL-S-2.0 / GPL-3.0-or-later).
