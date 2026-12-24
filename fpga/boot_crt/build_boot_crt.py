#!/usr/bin/env python3
"""Open-source Xilinx 7-Series (openXC7) build script for GemOS's custom
Pip-Boy CRT menu bitstream (`main/assets/boot_crt.bit.hs`) targeting Game Bub
Rev 4 (`xc7a100tcsg324-1`).

Preserves 100% of upstream `HandheldBoot` (full-depth 16-bit ARGB1555 overlay,
ILI9806E rotated LCD, HDMI video + 48 kHz audio, Logo, PicoRV32 + 64 KiB RAM +
TX/RX FIFOs + Cartridge/Link/PMOD ports) and adds `CrtAudioSynth` at 0x0700_0000.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

BOOT_CRT_DIR = Path(__file__).resolve().parent
GEMOS_ROOT = BOOT_CRT_DIR.parent.parent
DEFAULT_FRAMEWORK = Path(
    os.environ.get(
        "GAMEBUB_FRAMEWORK",
        str(GEMOS_ROOT.parent / "Gamebub-MegaDrive-Core" / "framework"),
    )
)
DEFAULT_BUILD_DIR = GEMOS_ROOT / "build" / "boot_crt"
DEFAULT_OUTPUT_HS = GEMOS_ROOT / "main" / "assets" / "boot_crt.bit.hs"

PART = "xc7a100tcsg324-1"
CORE_CLASS = "net.gamebub.core.boot.HandheldBootCrt"
TOP_MODULE = "top_handheld"
BITSTREAM_NAME = "boot_crt.bit"

FRAMEWORK_RTL_FILES = [
    "verilog/handheld/top.sv",
    "verilog/handheld/pll_reset_generator.sv",
    "verilog/handheld/clk_wiz_hdmi.v",
    "verilog/picorv32.v",
    "verilog/hdmi/src/audio_clock_regeneration_packet.sv",
    "verilog/hdmi/src/audio_info_frame.sv",
    "verilog/hdmi/src/audio_sample_packet.sv",
    "verilog/hdmi/src/auxiliary_video_information_info_frame.sv",
    "verilog/hdmi/src/hdmi.sv",
    "verilog/hdmi/src/packet_assembler.sv",
    "verilog/hdmi/src/packet_picker.sv",
    "verilog/hdmi/src/serializer.sv",
    "verilog/hdmi/src/source_product_description_info_frame.sv",
    "verilog/hdmi/src/tmds_channel.sv",
]

BTN_PORTS = [
    "btn_a", "btn_b", "btn_x", "btn_y",
    "btn_up", "btn_down", "btn_left", "btn_right",
    "btn_l", "btn_r", "btn_start", "btn_select",
]


def run(cmd: list[str], cwd: Path, log_path: Path | None = None) -> None:
    print(f"+ {' '.join(cmd)}", flush=True)
    if log_path is None:
        subprocess.run(cmd, cwd=cwd, check=True)
        return
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with log_path.open("w", encoding="utf-8") as lf:
        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        assert proc.stdout is not None
        for line in proc.stdout:
            lf.write(line)
            lf.flush()
            if any(
                k in line
                for k in (
                    "ERROR", "Error", "Warning", "WARNING",
                    "Number of cells", "RAMB", "DSP48", "MMCME2",
                    "Max frequency", "Info: ",
                )
            ):
                try:
                    sys.stdout.write(line)
                    sys.stdout.flush()
                except BrokenPipeError:
                    pass
        rc = proc.wait()
        if rc != 0:
            raise subprocess.CalledProcessError(rc, cmd)


def get_git_revision() -> str:
    try:
        return subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=GEMOS_ROOT, text=True
        ).strip()[:12]
    except Exception:
        return ""


def generate_openxc7_xdc(framework_root: Path, dst_xdc: Path) -> None:
    src_xdc = framework_root / "verilog" / "handheld" / "rev_4.xdc"
    out_lines: list[str] = [
        "# Auto-generated nextpnr-xilinx constraints for Game Bub Rev 4 (xc7a100tcsg324-1)",
        "",
        "create_clock -period 20.00 [get_ports { clk_50mhz }]",
        "",
    ]
    for raw in src_xdc.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "BITSTREAM." in line or "current_design" in line:
            continue
        if "PULLTYPE PULLUP" in line and "btn_*" in line:
            for btn in BTN_PORTS:
                out_lines.append(
                    f"set_property PULLTYPE PULLUP [get_ports {{ {btn} }}]"
                )
            continue
        out_lines.append(line.rstrip(";"))

    # Match stock Vivado bottom-right clock tree so both MMCMs sit in column X0
    # and all primary/HDMI BUFGs share CLK_BUFG_BOT_R_X78Y100. Placing clk_dpi
    # at BUFGCTRL_X0Y0 and clk_hdmi at BUFGCTRL_X0Y2 feeds bufgmux_av (X0Y1) via
    # dedicated silicon FBG cascade paths with minimal clock skew.
    out_lines.extend([
        "",
        "# Dedicated bottom-right MMCM + BUFGCTRL clock placement",
        "set_property LOC MMCME2_ADV_X0Y0 [get_cells handheld_top.core.mmcm.mmcm]",
        "set_property LOC MMCME2_ADV_X0Y1 [get_cells clk_wiz_hdmi.mmcm_adv_inst]",
        "set_property LOC BUFGCTRL_X0Y0 [get_cells handheld_top.core.mmcm.buf_1]",
        "set_property LOC BUFGCTRL_X0Y1 [get_cells bufgmux_av]",
        "set_property LOC BUFGCTRL_X0Y2 [get_cells clk_wiz_hdmi.clkout1_buf]",
        "set_property LOC BUFGCTRL_X0Y3 [get_cells clk_wiz_hdmi.clkout2_buf]",
        "set_property LOC BUFGCTRL_X0Y4 [get_cells clk_wiz_hdmi.clkf_buf]",
        "set_property LOC BUFGCTRL_X0Y5 [get_cells handheld_top.core.mmcm.buf_0]",
        "set_property LOC BUFGCTRL_X0Y6 [get_cells handheld_top.core.mmcm.buf_2]",
        "set_property LOC BUFGCTRL_X0Y7 [get_cells handheld_top.core.mmcm.fbBuf]",
    ])
    dst_xdc.write_text("\n".join(out_lines) + "\n", encoding="utf-8")


def insert_bitstream_metadata(bitstream: bytearray, extra: str) -> None:
    header = b"\x00\x09\x0f\xf0\x0f\xf0\x0f\xf0\x0f\xf0\x00\x00\x01a"
    if bitstream[: len(header)] != header:
        raise RuntimeError(
            f"Unexpected Xilinx .bit header prefix: {bitstream[:len(header)].hex()}"
        )
    idx = len(header)
    (length,) = struct.unpack(">H", bitstream[idx : idx + 2])
    tag_start = idx + 2
    tag = bitstream[tag_start : tag_start + length]
    if tag.endswith(b"\x00"):
        new_tag = tag[:-1] + extra.encode("utf-8") + b"\x00"
    else:
        new_tag = tag + extra.encode("utf-8") + b"\x00"
    bitstream[tag_start : tag_start + length] = new_tag
    bitstream[idx : idx + 2] = struct.pack(">H", len(new_tag))


def verify_bitstream(bit_path: Path, hs_path: Path) -> None:
    raw = bit_path.read_bytes()
    pos = 0

    def read_be16() -> int:
        nonlocal pos
        val = struct.unpack(">H", raw[pos : pos + 2])[0]
        pos += 2
        return val

    def read_be32() -> int:
        nonlocal pos
        val = struct.unpack(">I", raw[pos : pos + 4])[0]
        pos += 4
        return val

    hdr_len = read_be16()
    if hdr_len != 9:
        raise RuntimeError(f"Invalid .bit hdr_len={hdr_len}")
    pos += hdr_len
    ver = read_be16()
    if ver != 1:
        raise RuntimeError(f"Invalid .bit ver={ver}")

    tags: dict[str, bytes] = {}
    payload_len = 0
    while pos < len(raw):
        tag = chr(raw[pos])
        pos += 1
        if tag == "e":
            payload_len = read_be32()
            break
        tlen = read_be16()
        tags[tag] = raw[pos : pos + tlen]
        pos += tlen

    remaining = len(raw) - pos
    if payload_len == 0 or payload_len != remaining:
        raise RuntimeError(f"Payload length mismatch: header={payload_len}, actual={remaining}")

    payload = raw[pos:]
    sync_off = payload[:256].find(b"\xaa\x99\x55\x66")
    if sync_off < 0:
        raise RuntimeError("Xilinx sync word 0xAA995566 not found")
    if struct.pack(">I", 0x03631093) not in payload[:512]:
        raise RuntimeError("XC7A100T IDCODE 0x03631093 not found")

    import heatshrink2
    hs_data = hs_path.read_bytes()
    decoded = heatshrink2.decode(hs_data, window_sz2=9, lookahead_sz2=6)
    if decoded != raw:
        raise RuntimeError(f"Heatshrink round-trip mismatch for {hs_path}")

    ratio = 100.0 * len(hs_data) / len(raw)
    print(
        f"Verified {bit_path.name}: {len(raw):,} B, sync@{sync_off}, "
        f"tag_a={tags.get('a', b'').decode('utf-8', 'replace').rstrip(chr(0))}"
    )
    print(
        f"Verified {hs_path.name}: {len(hs_data):,} B ({ratio:.1f}% of raw, lossless W=9/L=6)"
    )


def patch_chisel_sram(src: Path, dst: Path) -> bool:
    """Replace Chisel framebuffers_sram_NxM with clean TDP BRAM wrapper so Yosys
    maps R0 + RW0 onto a single RAMB36E1 array without duplicating BRAMs."""
    m = re.match(r"framebuffers_sram_(\d+)x(\d+)\.sv$", src.name)
    if not m:
        return False
    depth = int(m.group(1))
    width = int(m.group(2))
    addr_w = (depth - 1).bit_length()
    dst.write_text(
        f"""// Clean registered-output TDP BRAM replacement for openXC7/Yosys
module framebuffers_sram_{depth}x{width}(
  input  [{addr_w - 1}:0] R0_addr,
  input         R0_en,
  input         R0_clk,
  output reg [{width - 1}:0] R0_data,
  input  [{addr_w - 1}:0] RW0_addr,
  input         RW0_en,
  input         RW0_clk,
  input         RW0_wmode,
  input  [{width - 1}:0] RW0_wdata,
  output reg [{width - 1}:0] RW0_rdata
);
  (* ram_style = "block" *) reg [{width - 1}:0] Memory[0:{depth - 1}];
  always @(posedge R0_clk) begin
    if (R0_en)
      R0_data <= Memory[R0_addr];
  end
  always @(posedge RW0_clk) begin
    if (RW0_en) begin
      if (RW0_wmode)
        Memory[RW0_addr] <= RW0_wdata;
      RW0_rdata <= Memory[RW0_addr];
    end
  end
endmodule
""",
        encoding="utf-8",
    )
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description="Build GemOS boot_crt.bit.hs via openXC7")
    parser.add_argument("--framework", type=Path, default=DEFAULT_FRAMEWORK)
    parser.add_argument("--build-dir", type=Path, default=DEFAULT_BUILD_DIR)
    parser.add_argument("--output-hs", type=Path, default=DEFAULT_OUTPUT_HS)
    parser.add_argument("--skip-chisel", action="store_true")
    parser.add_argument("--skip-synth", action="store_true")
    parser.add_argument("--synth-only", action="store_true")
    parser.add_argument("--skip-pnr", action="store_true")
    parser.add_argument("--place-only", action="store_true")
    parser.add_argument("--route-only", action="store_true")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--threads", type=int, default=max(1, (os.cpu_count() or 2)))
    args = parser.parse_args()

    framework_root = args.framework.resolve()
    if not (framework_root / "mill").is_file():
        raise SystemExit(f"Game Bub framework not found at {framework_root}")

    build_dir = args.build_dir.resolve()
    gen_dir = build_dir / "generated"
    mill_ws = build_dir / "mill_ws"
    build_dir.mkdir(parents=True, exist_ok=True)

    # Locate prjxray-db for XC7A100T
    prjxray_db = os.environ.get(
        "PRJXRAY_DB_DIR",
        str(Path.home() / "fpga-tools/openxc7/share/nextpnr/external/prjxray-db"),
    )
    db_path = Path(prjxray_db)
    if (db_path / "part.yaml").exists():
        artix7_db_root, part_yaml = db_path.parent, db_path / "part.yaml"
    elif (db_path / PART / "part.yaml").exists():
        artix7_db_root, part_yaml = db_path, db_path / PART / "part.yaml"
    elif (db_path / "artix7" / PART / "part.yaml").exists():
        artix7_db_root, part_yaml = db_path / "artix7", db_path / "artix7" / PART / "part.yaml"
    else:
        raise SystemExit(f"prjxray part.yaml for {PART} not found under {db_path}")

    # 1. Chisel elaboration of HandheldTop + HandheldBootCrt (Rev 4)
    if not args.skip_chisel:
        mill_ws.mkdir(parents=True, exist_ok=True)
        for name, target in [
            ("build.mill", BOOT_CRT_DIR / "build.mill"),
            ("chisel", BOOT_CRT_DIR / "chisel"),
            ("rtl", BOOT_CRT_DIR / "rtl"),
            ("framework", framework_root),
        ]:
            link = mill_ws / name
            if link.is_symlink() or link.exists():
                if link.is_dir() and not link.is_symlink():
                    shutil.rmtree(link)
                else:
                    link.unlink()
            link.symlink_to(target)

        if gen_dir.exists():
            shutil.rmtree(gen_dir)
        run(
            [
                str(framework_root / "mill"),
                "-i",
                "--no-build-lock",
                "root.runMain",
                "platform.handheld.HandheldTop",
                CORE_CLASS,
                "4",
                f"--target-dir={gen_dir}",
            ],
            cwd=mill_ws,
        )

    filelist_path = gen_dir / "filelist.f"
    if not filelist_path.exists():
        raise SystemExit(f"Missing Chisel filelist: {filelist_path}")

    chisel_files = [
        (gen_dir / line.strip()).resolve()
        for line in filelist_path.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.strip().endswith(".xdc")
    ]

    patched_dir = build_dir / "patched_rtl"
    patched_dir.mkdir(parents=True, exist_ok=True)
    patched_chisel: list[Path] = []
    for p in chisel_files:
        dst = patched_dir / p.name
        if patch_chisel_sram(p, dst):
            print(f"Patched TDP BRAM wrapper: {p.name}")
            patched_chisel.append(dst.resolve())
        else:
            patched_chisel.append(p)
    chisel_files = patched_chisel

    # Minimal yosys-slang fixes for upstream framework HDMI/top files (in build_dir only)
    patched_hdmi_dir = build_dir / "patched_hdmi"
    patched_hdmi_dir.mkdir(parents=True, exist_ok=True)
    framework_files: list[Path] = []
    for rel in FRAMEWORK_RTL_FILES:
        src = (framework_root / rel).resolve()
        if rel.endswith("handheld/top.sv"):
            dst = patched_hdmi_dir / "top.sv"
            txt = src.read_text(encoding="utf-8")
            old_bufh = (
                "    BUFH bufh_av_hdmi (\n"
                "        .O(clk_hdmi_bufh),\n"
                "        .I(clk_hdmi)\n"
                "    );"
            )
            assert old_bufh in txt
            txt = txt.replace(old_bufh, "    assign clk_hdmi_bufh = clk_hdmi;", 1)

            # Capture HDMI pixel coordinates on negedge clk_hdmi before crossing to
            # clk_av (which lags clk_hdmi through bufgmux_av). This preserves exact
            # 0-pixel alignment while providing ~half-period (~18.5 ns minus skew)
            # hold and setup margin on overlayReadAddress / framebufferReadAddress.
            old_cx_decl = (
                "    logic [9:0] hdmi_cx;\n"
                "    logic [9:0] hdmi_cy;"
            )
            new_cx_decl = (
                "    logic [9:0] hdmi_cx_raw;\n"
                "    logic [9:0] hdmi_cy_raw;\n"
                "    logic [9:0] hdmi_cx = 10'd0;\n"
                "    logic [9:0] hdmi_cy = 10'd0;\n"
                "    always_ff @(negedge clk_hdmi) begin\n"
                "        hdmi_cx <= hdmi_cx_raw;\n"
                "        hdmi_cy <= hdmi_cy_raw;\n"
                "    end"
            )
            assert old_cx_decl in txt
            txt = txt.replace(old_cx_decl, new_cx_decl, 1)

            old_hdmi_conn = (
                "        .cx(hdmi_cx),\n"
                "        .cy(hdmi_cy)"
            )
            new_hdmi_conn = (
                "        .cx(hdmi_cx_raw),\n"
                "        .cy(hdmi_cy_raw)"
            )
            assert old_hdmi_conn in txt
            txt = txt.replace(old_hdmi_conn, new_hdmi_conn, 1)

            dst.write_text(txt, encoding="utf-8")
            framework_files.append(dst.resolve())
        elif rel.endswith("hdmi/src/hdmi.sv"):
            dst = patched_hdmi_dir / "hdmi.sv"
            txt = src.read_text(encoding="utf-8")
            dst.write_text(txt.replace("                control_data = 6'd0;", "                control_data <= 6'd0;", 1), encoding="utf-8")
            framework_files.append(dst.resolve())
        elif rel.endswith("hdmi/src/packet_picker.sv"):
            dst = patched_hdmi_dir / "packet_picker.sv"
            txt = src.read_text(encoding="utf-8").replace("\r\n", "\n")
            old_blk = (
                "        frame_counter = frame_counter + 8'd4;\n"
                "        if (frame_counter >= 8'd192)\n"
                "            frame_counter = frame_counter - 8'd192;"
            )
            new_blk = (
                "        if (frame_counter + 8'd4 >= 8'd192)\n"
                "            frame_counter <= frame_counter + 8'd4 - 8'd192;\n"
                "        else\n"
                "            frame_counter <= frame_counter + 8'd4;"
            )
            assert old_blk in txt
            dst.write_text(txt.replace(old_blk, new_blk, 1), encoding="utf-8")
            framework_files.append(dst.resolve())
        elif rel.endswith("hdmi/src/serializer.sv"):
            dst = patched_hdmi_dir / "serializer.sv"
            txt = src.read_text(encoding="utf-8")
            old_assign = "assign tmds_plus_clock = '{tmds_clock, tmds[2], tmds[1], tmds[0]};"
            new_assign = "assign {tmds_clock, tmds[2], tmds[1], tmds[0]} = {tmds_plus_clock[3], tmds_plus_clock[2], tmds_plus_clock[1], tmds_plus_clock[0]};"
            assert old_assign in txt
            dst.write_text(txt.replace(old_assign, new_assign, 1), encoding="utf-8")
            framework_files.append(dst.resolve())
        else:
            framework_files.append(src)

    xpm_shim = (BOOT_CRT_DIR / "rtl" / "xpm_shims.sv").resolve()
    crt_synth = (BOOT_CRT_DIR / "rtl" / "CrtAudioSynth.sv").resolve()

    mmcm_verilog_files = [
        p for p in (chisel_files + framework_files)
        if p.name in ("Mmcm.sv", "clk_wiz_hdmi.v")
    ]
    slang_hdl = [
        p for p in (chisel_files + framework_files)
        if p.name not in ("Mmcm.sv", "clk_wiz_hdmi.v")
    ] + [xpm_shim, crt_synth]

    json_path = build_dir / f"{TOP_MODULE}.json"
    if not args.skip_synth:
        yosys_datdir = Path(
            subprocess.check_output(["yosys-config", "--datdir"], text=True).strip()
        )
        cells_sim = yosys_datdir / "xilinx" / "cells_sim.v"
        cells_xtra = yosys_datdir / "xilinx" / "cells_xtra.v"
        synth_ys = build_dir / "synth.ys"
        mmcm_str = " ".join(str(p) for p in mmcm_verilog_files)
        file_list_str = " \\\n    ".join(str(p) for p in slang_hdl)
        synth_ys.write_text(
            f"""# Auto-generated Yosys + slang synthesis script for {TOP_MODULE} ({PART})
read_verilog -sv {mmcm_str}
read_slang --top {TOP_MODULE} \\
    -DBOARD_REV_4 \\
    -DXILINX \\
    --ignore-timing \\
    --ignore-assertions \\
    -Wno-unconnected-output-port \\
    --blackboxed-module OSERDESE2 \\
    --blackboxed-module ODDR \\
    --blackboxed-module OBUFDS \\
    --blackboxed-module IBUF \\
    --blackboxed-module OBUF \\
    --blackboxed-module IOBUF \\
    --blackboxed-module BUFG \\
    --blackboxed-module BUFH \\
    --blackboxed-module BUFGMUX_CTRL \\
    -j {args.threads} \\
    -v {cells_sim} \\
    -v {cells_xtra} \\
    {file_list_str}
synth_xilinx -flatten -nodsp -family xc7 -top {TOP_MODULE}
delete t:$scopeinfo
stat -tech xilinx
write_json {json_path}
""",
            encoding="utf-8",
        )
        run(
            ["yosys", "-m", "slang", "-s", str(synth_ys)],
            cwd=build_dir,
            log_path=build_dir / "yosys.log",
        )

    if args.synth_only:
        print(f"Synthesis complete: {json_path}")
        return 0

    xdc_path = build_dir / "gamebub_rev4.xdc"
    generate_openxc7_xdc(framework_root, xdc_path)

    placed_json = build_dir / f"{TOP_MODULE}_placed.json"
    fasm_path = build_dir / f"{TOP_MODULE}.fasm"
    report_path = build_dir / "pnr_report.json"
    delay_cache = build_dir / "delay_matrix.cache"

    if not args.skip_pnr:
        # Constrain exact MMCM clock domains for HandheldBootCrt during both placement and routing.
        # clk_av is constrained at the faster HDMI pixel clock (36.994 ns = 27.031 MHz,
        # which is also tighter than clk_dpi 38.314 ns) so clk_hdmi <-> clk_av paths
        # are analyzed synchronously with hold-fix active.
        route_sdc = build_dir / "route_clocks.sdc"
        route_sdc.write_text(
            "\n".join([
                "create_clock -period 20.000 [get_nets clk_in_50mhz]",
                "create_clock -period 59.601 [get_nets clk_sys]",
                "create_clock -period  6.386 [get_nets handheld_top._core_io_clocks_clockOutSpi]",
                "create_clock -period 38.314 [get_nets clk_dpi]",
                "create_clock -period 36.994 [get_nets clk_av]",
                "create_clock -period 36.994 [get_nets clk_hdmi]",
                "create_clock -period  7.399 [get_nets clk_hdmi_x5]",
                "",
            ]),
            encoding="utf-8",
        )
        if not args.route_only:
            run(
                [
                    "nextpnr-xilinx",
                    "--device", PART,
                    "--json", str(json_path),
                    "--top", TOP_MODULE,
                    "--seed", str(args.seed),
                    "--threads", str(args.threads),
                    "--sdc", str(route_sdc),
                    "--placer-heap-alpha", "0.70",
                    "--placer-heap-beta", "0.75",
                    "--parallel-refine",
                    "--timing-allow-fail",
                    "--no-route",
                    "--write", str(placed_json),
                    "--vopt", f"xdc={xdc_path}",
                    "--vopt", f"delay-matrix={delay_cache}",
                ],
                cwd=build_dir,
                log_path=build_dir / "nextpnr_place.log",
            )
        if args.place_only:
            print(f"Placement complete: {placed_json}")
            return 0

        run(
            [
                "nextpnr-xilinx",
                "--device", PART,
                "--json", str(placed_json),
                "--top", "top",
                "--seed", str(args.seed),
                "--threads", str(args.threads),
                "--no-pack",
                "--no-place",
                "--sdc", str(route_sdc),
                "--router2-cong-mult", "1.4",
                "--vopt", f"xdc={xdc_path}",
                "--vopt", f"fasm={fasm_path}",
                "--vopt", f"delay-matrix={delay_cache}",
                "--vopt", "hold-fix=8",
                "--report", str(report_path),
                "--detailed-timing-report",
            ],
            cwd=build_dir,
            log_path=build_dir / "nextpnr_route.log",
        )

        # Strictly verify setup & hold timing closure across all clock domains
        import json as _json
        pnr_rep = _json.loads(report_path.read_text(encoding="utf-8"))
        failed_clks = []
        for clk_name, info in sorted(pnr_rep.get("fmax", {}).items()):
            ach = float(info.get("achieved", 0.0))
            con = float(info.get("constraint", 0.0))
            status = "PASS" if ach >= con else "FAIL"
            print(f"Timing [{status}] {clk_name}: {ach:.2f} MHz (constraint {con:.2f} MHz)")
            if ach < con:
                failed_clks.append((clk_name, ach, con))
        route_log_txt = (build_dir / "nextpnr_route.log").read_text(encoding="utf-8")
        if "hold violations remaining" in route_log_txt.lower():
            raise RuntimeError("Hold timing violations remain after nextpnr-xilinx routing")
        if failed_clks:
            detail = ", ".join(f"{c} ({a:.2f} < {t:.2f} MHz)" for c, a, t in failed_clks)
            raise RuntimeError(f"Setup timing failed for clock(s): {detail}")

    # FASM -> frames -> Xilinx .bit (with silicon-verified RIOI3_TBYTESRC OSERDES overlay)
    overlay_db = build_dir / "prjxray-artix7"
    if overlay_db.exists():
        shutil.rmtree(overlay_db)
    overlay_db.mkdir(parents=True)
    for entry in artix7_db_root.iterdir():
        dst_entry = overlay_db / entry.name
        if entry.name == "segbits_rioi3_tbytesrc.db":
            txt = entry.read_text(encoding="utf-8")
            extra_lines = [
                "RIOI3_TBYTESRC.OLOGIC_Y0.OSERDES.DATA_WIDTH.DDR.W10 !30_121 !30_123 !30_127 !30_95 !31_100 !31_116 !31_120 !31_124 !31_126 30_115 30_99 31_98 33_73",
                "RIOI3_TBYTESRC.OLOGIC_Y0.OSERDES.DATA_WIDTH.DDR.W14 !30_121 !30_123 !30_127 !30_95 !30_99 !31_116 !31_120 !31_124 !31_126 30_101 31_100 31_98 33_73",
                "RIOI3_TBYTESRC.OLOGIC_Y1.OSERDES.DATA_WIDTH.DDR.W10 !30_01 !30_03 !30_07 !30_11 !30_27 !31_00 !31_04 !31_06 !31_32 30_29 31_12 31_28 32_54",
                "RIOI3_TBYTESRC.OLOGIC_Y1.OSERDES.DATA_WIDTH.DDR.W14 !30_01 !30_03 !30_07 !30_11 !31_00 !31_04 !31_06 !31_28 !31_32 30_27 30_29 31_26 32_54",
            ]
            for line in extra_lines:
                if line.split()[0] not in txt:
                    txt += ("\n" if not txt.endswith("\n") else "") + line + "\n"
            dst_entry.write_text(txt, encoding="utf-8")
        else:
            dst_entry.symlink_to(entry)

    frm_path = build_dir / f"{TOP_MODULE}.frames"
    raw_bit_path = build_dir / f"{BITSTREAM_NAME}.raw"
    bit_path = build_dir / BITSTREAM_NAME
    run(
        ["fasm2frames", "--db-root", str(overlay_db), "--part", PART, str(fasm_path), str(frm_path)],
        cwd=build_dir,
    )
    run(
        [
            "xc7frames2bit",
            f"--part_file={part_yaml}",
            f"--part_name={PART}",
            f"--frm_file={frm_path.name}",
            f"--output_file={raw_bit_path.name}",
        ],
        cwd=build_dir,
    )

    # Inject Game Bub Rev 4 metadata into tag 'a'
    bitstream = bytearray(raw_bit_path.read_bytes())
    git_rev = get_git_revision()
    extra = ";UserID=B0100004;CrtAudio=CRT1;PcmAudio=PCM1"
    if git_rev:
        extra += f";GitRev={git_rev}"
    insert_bitstream_metadata(bitstream, extra)
    raw_bit_path.write_bytes(bitstream)

    # Compress with Xilinx 7-series UG470 MFWR + hardware CRC32-C + Heatshrink (W=9, L=6)
    # and verify 100% bitread identity against the uncompressed bitstream
    sys.path.insert(0, str(GEMOS_ROOT / "tools" / "fpga_ra_taps"))
    from compress_xc7_bit import compress_bitstream

    out_hs = args.output_hs.resolve()
    out_hs.parent.mkdir(parents=True, exist_ok=True)
    part_json = part_yaml.with_suffix(".json")
    stats = compress_bitstream(
        raw_bit_path, bit_path, part_json, out_hs=out_hs, verify_bitread=True
    )
    print(
        f"MFWR {bit_path.name}: {stats['raw_in']:,} B -> {stats['raw_out']:,} B "
        f"(hs={stats['hs_out']:,} B, MFW={stats['mfw_frames']} fr, "
        f"CRC1={stats['crc1']:#010x}, CRC2={stats['crc2']:#010x}) [bitread OK]"
    )

    verify_bitstream(bit_path, out_hs)
    print(f"Installed unified CRT1+PCM1 launcher bitstream -> {out_hs}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
