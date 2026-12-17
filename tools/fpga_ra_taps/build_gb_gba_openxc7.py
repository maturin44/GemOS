#!/usr/bin/env python3
"""Open-source Xilinx 7-Series (openXC7) build & verification script for
GemOS RetroAchievements-enabled Game Boy / Color (`gameboy.bit.hs`) and
Game Boy Advance (`gba.bit.hs`) bitstreams targeting Game Bub Rev 4 (xc7a100tcsg324-1).

Adapted from Gamebub-MegaDrive-Core's silicon-verified openXC7 pipeline.
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
PART = "xc7a100tcsg324-1"
TOP_MODULE = "top_handheld"

BTN_PORTS = [
    "btn_a", "btn_b", "btn_x", "btn_y",
    "btn_up", "btn_down", "btn_left", "btn_right",
    "btn_l", "btn_r", "btn_start", "btn_select",
]

CORE_CONFIGS = {
    "gameboy": {
        "gen_subdir": "gb_gen",
        "bit_name": "gameboy.bit",
        "clk_sys_ns": 119.20,   # 8.389 MHz
        "clk_mem_ns": 29.80,    # 33.557 MHz
        "clk_dpi_ns": 38.31,    # 26.100 MHz
        "clk_spi_ns": 5.32,     # 187.917 MHz
    },
    "gba": {
        "gen_subdir": "gba_gen",
        "bit_name": "gba.bit",
        "clk_sys_ns": 59.60,    # 16.778 MHz
        "clk_mem_ns": 14.90,    # 67.113 MHz
        "clk_dpi_ns": 38.31,    # 26.100 MHz
        "clk_spi_ns": 5.32,     # 187.917 MHz
    },
}

HDMI_SRCS = [
    "audio_clock_regeneration_packet.sv",
    "audio_info_frame.sv",
    "audio_sample_packet.sv",
    "auxiliary_video_information_info_frame.sv",
    "hdmi.sv",
    "packet_assembler.sv",
    "packet_picker.sv",
    "serializer.sv",
    "source_product_description_info_frame.sv",
    "tmds_channel.sv",
]


def run(cmd: list[str], cwd: Path, log_path: Path | None = None) -> None:
    print(f"+ {' '.join(cmd)}", flush=True)
    if log_path is None:
        subprocess.run(cmd, cwd=cwd, check=True)
        return
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with log_path.open("w", encoding="utf-8") as lf:
        proc = subprocess.Popen(
            cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1
        )
        assert proc.stdout is not None
        for line in proc.stdout:
            lf.write(line)
            lf.flush()
            if any(k in line for k in (
                "ERROR", "Error", "Warning", "WARNING", "Number of cells",
                "RAMB", "DSP48", "MMCME2", "LUT", "Max frequency", "Info: ",
            )):
                sys.stdout.write(line)
                sys.stdout.flush()
        rc = proc.wait()
        if rc != 0:
            raise subprocess.CalledProcessError(rc, cmd)


def generate_openxc7_xdc(src_xdc: Path, dst_xdc: Path) -> None:
    out_lines = [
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
                out_lines.append(f"set_property PULLTYPE PULLUP [get_ports {{ {btn} }}]")
            continue
        out_lines.append(line.rstrip(";"))
    dst_xdc.write_text("\n".join(out_lines) + "\n", encoding="utf-8")


def insert_bitstream_metadata(bitstream: bytearray, extra: str) -> None:
    header = b"\x00\x09\x0f\xf0\x0f\xf0\x0f\xf0\x0f\xf0\x00\x00\x01a"
    if bitstream[: len(header)] != header:
        raise RuntimeError(f"Unexpected .bit header prefix: {bitstream[:len(header)].hex()}")
    idx = len(header)
    (length,) = struct.unpack(">H", bitstream[idx : idx + 2])
    tag_start = idx + 2
    tag = bitstream[tag_start : tag_start + length]
    new_tag = (tag[:-1] if tag.endswith(b"\x00") else tag) + extra.encode("utf-8") + b"\x00"
    bitstream[tag_start : tag_start + length] = new_tag
    bitstream[idx : idx + 2] = struct.pack(">H", len(new_tag))


def verify_bitstream(bit_path: Path, hs_path: Path) -> None:
    raw = bit_path.read_bytes()
    pos = 0
    hdr_len = struct.unpack(">H", raw[pos : pos + 2])[0]; pos += 2
    assert hdr_len == 9
    pos += hdr_len
    ver = struct.unpack(">H", raw[pos : pos + 2])[0]; pos += 2
    assert ver == 1
    tags: dict[str, bytes] = {}
    payload_len = 0
    while pos < len(raw):
        tag = chr(raw[pos]); pos += 1
        if tag == "e":
            payload_len = struct.unpack(">I", raw[pos : pos + 4])[0]; pos += 4
            break
        tlen = struct.unpack(">H", raw[pos : pos + 2])[0]; pos += 2
        tags[tag] = raw[pos : pos + tlen]; pos += tlen
    assert payload_len == len(raw) - pos
    payload = raw[pos:]
    sync_off = payload[:256].find(b"\xaa\x99\x55\x66")
    assert sync_off >= 0, "Missing Xilinx sync word"
    assert struct.pack(">I", 0x03631093) in payload[:512], "Missing XC7A100T IDCODE"

    import heatshrink2
    hs_data = hs_path.read_bytes()
    decoded = heatshrink2.decode(hs_data, window_sz2=9, lookahead_sz2=6)
    assert decoded == raw, "Heatshrink round-trip mismatch!"
    print(
        f"VERIFIED {bit_path.name}: raw={len(raw):,} B, hs={len(hs_data):,} B "
        f"({100.0*len(hs_data)/len(raw):.1f}%), tag_a={tags.get('a', b'').decode('utf-8','replace').rstrip(chr(0))}"
    )


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--core", choices=["gameboy", "gba"], required=True)
    ap.add_argument("--upstream", type=Path, required=True, help="Path to patched gamebub repo")
    ap.add_argument("--hdmi-src", type=Path, required=True, help="Path to hdl-util/hdmi/src")
    ap.add_argument("--build-dir", type=Path, required=True)
    ap.add_argument("--synth-only", action="store_true")
    ap.add_argument("--skip-synth", action="store_true")
    ap.add_argument("--place-only", action="store_true")
    ap.add_argument("--route-only", action="store_true")
    ap.add_argument("--threads", type=int, default=max(1, os.cpu_count() or 2))
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()

    cfg = CORE_CONFIGS[args.core]
    upstream_fpga = args.upstream.resolve() / "fpga"
    gen_dir = upstream_fpga / "build" / cfg["gen_subdir"]
    build_dir = args.build_dir.resolve()
    build_dir.mkdir(parents=True, exist_ok=True)

    prjxray_db = os.environ.get("PRJXRAY_DB_DIR") or str(
        Path.home() / "fpga-tools/openxc7/share/nextpnr/external/prjxray-db"
    )
    db_path = Path(prjxray_db)
    if (db_path / "part.yaml").exists():
        artix7_db_root, part_yaml = db_path.parent, db_path / "part.yaml"
    elif (db_path / PART / "part.yaml").exists():
        artix7_db_root, part_yaml = db_path, db_path / PART / "part.yaml"
    else:
        artix7_db_root, part_yaml = db_path / "artix7", db_path / "artix7" / PART / "part.yaml"

    filelist_path = gen_dir / "filelist.f"
    chisel_files = [
        (gen_dir / line.strip()).resolve()
        for line in filelist_path.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.strip().endswith(".xdc") and "/verification/" not in line and not line.startswith("verification/")
    ]

    # Stage minimal yosys-slang fixes in build_dir/patched/
    patched_dir = build_dir / "patched"
    patched_dir.mkdir(parents=True, exist_ok=True)

    # Replace Chisel framebuffer SRAMs with registered-output TDP BRAMs so Yosys
    # maps R0 + RW0 onto a single RAMB36E1 array instead of duplicating BRAMs 2x.
    fb_specs = {
        "framebuffers_sram_23040x15.sv": (15, 23040, 15),
        "framebuffers_sram_38400x15.sv": (16, 38400, 15),
    }
    patched_chisel: list[Path] = []
    for p in chisel_files:
        if p.name in fb_specs:
            aw, depth, dw = fb_specs[p.name]
            mod = p.stem
            dst = patched_dir / p.name
            dst.write_text(
                f"""// Clean registered-output TDP BRAM replacement for openXC7/Yosys
module {mod}(
  input  [{aw-1}:0] R0_addr,
  input         R0_en,
  input         R0_clk,
  output reg [{dw-1}:0] R0_data,
  input  [{aw-1}:0] RW0_addr,
  input         RW0_en,
  input         RW0_clk,
  input         RW0_wmode,
  input  [{dw-1}:0] RW0_wdata,
  output reg [{dw-1}:0] RW0_rdata
);
  (* ram_style = "block" *) reg [{dw-1}:0] Memory[0:{depth-1}];
  always @(posedge R0_clk) begin
    if (R0_en) R0_data <= Memory[R0_addr];
  end
  always @(posedge RW0_clk) begin
    if (RW0_en) begin
      if (RW0_wmode) Memory[RW0_addr] <= RW0_wdata;
      RW0_rdata <= Memory[RW0_addr];
    end
  end
endmodule
""",
                encoding="utf-8",
            )
            patched_chisel.append(dst.resolve())
        elif p.name == "ODDRWrapper.sv":
            # nextpnr-xilinx maps both ODDR .R and .S onto the single OLOGIC .SR pin and
            # aborts if .R(0) and .S(reset) are both wired. Fold synchronous reset into D2
            # (D1 is already 1 and INIT=1), preserving 100% identical weN=1 during reset.
            dst = patched_dir / p.name
            dst.write_text(
                """// openXC7-safe ODDRWrapper (avoids simultaneous .R/.S connection onto OLOGIC.SR)
module ODDRWrapper(
  input  clock,
  input  reset,
  output io_Q,
  input  io_D2
);
  ODDR #(
    .DDR_CLK_EDGE("SAME_EDGE"),
    .INIT(1'b1),
    .SRTYPE("SYNC")
  ) inner (
    .Q  (io_Q),
    .C  (clock),
    .CE (1'b1),
    .D1 (1'b1),
    .D2 (io_D2 | reset),
    .R  (1'b0),
    .S  ()
  );
endmodule
""",
                encoding="utf-8",
            )
            patched_chisel.append(dst.resolve())
        else:
            patched_chisel.append(p)
    chisel_files = patched_chisel

    # Fix top.sv BUFH + HDMI slang fixes
    top_sv_src = upstream_fpga / "verilog/handheld/top.sv"
    top_sv_txt = top_sv_src.read_text(encoding="utf-8")
    old_bufh = "    BUFH bufh_av_hdmi (\n        .O(clk_hdmi_bufh),\n        .I(clk_hdmi)\n    );"
    assert old_bufh in top_sv_txt
    top_sv_dst = patched_dir / "top.sv"
    top_sv_dst.write_text(top_sv_txt.replace(old_bufh, "    assign clk_hdmi_bufh = clk_hdmi;", 1), encoding="utf-8")

    framework_files: list[Path] = [
        top_sv_dst,
        upstream_fpga / "verilog/handheld/pll_reset_generator.sv",
        upstream_fpga / "verilog/handheld/clk_wiz_hdmi.v",
        upstream_fpga / "verilog/picorv32.v",
    ]
    for name in HDMI_SRCS:
        src = (args.hdmi_src.resolve() / name)
        if name == "hdmi.sv":
            dst = patched_dir / name
            txt = src.read_text(encoding="utf-8")
            dst.write_text(txt.replace("                control_data = 6'd0;", "                control_data <= 6'd0;", 1), encoding="utf-8")
            framework_files.append(dst)
        elif name == "packet_picker.sv":
            dst = patched_dir / name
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
            dst.write_text(txt.replace(old_blk, new_blk, 1), encoding="utf-8")
            framework_files.append(dst)
        elif name == "serializer.sv":
            dst = patched_dir / name
            txt = src.read_text(encoding="utf-8")
            old_a = "assign tmds_plus_clock = '{tmds_clock, tmds[2], tmds[1], tmds[0]};"
            new_a = "assign {tmds_clock, tmds[2], tmds[1], tmds[0]} = {tmds_plus_clock[3], tmds_plus_clock[2], tmds_plus_clock[1], tmds_plus_clock[0]};"
            dst.write_text(txt.replace(old_a, new_a, 1), encoding="utf-8")
            framework_files.append(dst)
        else:
            framework_files.append(src)

    xpm_shim = (SCRIPT_DIR / "xpm_shims.sv").resolve()
    mmcm_files = [p for p in (chisel_files + framework_files) if p.name in ("MMCM.sv", "Mmcm.sv", "clk_wiz_hdmi.v")]
    slang_hdl = [p for p in (chisel_files + framework_files) if p.name not in ("MMCM.sv", "Mmcm.sv", "clk_wiz_hdmi.v")] + [xpm_shim]

    json_path = build_dir / f"{TOP_MODULE}.json"
    if not args.skip_synth:
        yosys_datdir = Path(subprocess.check_output(["yosys-config", "--datdir"], text=True).strip())
        cells_sim = yosys_datdir / "xilinx" / "cells_sim.v"
        cells_xtra = yosys_datdir / "xilinx" / "cells_xtra.v"
        synth_ys = build_dir / "synth.ys"
        mmcm_str = " ".join(str(p) for p in mmcm_files)
        file_list_str = " \\\n    ".join(str(p) for p in slang_hdl)
        synth_ys.write_text(
            f"""read_verilog -sv {mmcm_str}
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
        run(["yosys", "-m", "slang", "-s", str(synth_ys)], cwd=build_dir, log_path=build_dir / "yosys.log")

    if args.synth_only:
        print(f"Synth complete: {json_path}")
        return 0

    xdc_path = build_dir / "gamebub_rev4.xdc"
    generate_openxc7_xdc(upstream_fpga / "verilog/handheld/rev_4.xdc", xdc_path)

    placed_json = build_dir / f"{TOP_MODULE}_placed.json"
    fasm_path = build_dir / f"{TOP_MODULE}.fasm"
    report_path = build_dir / "pnr_report.json"
    delay_cache = build_dir / "delay_matrix.cache"

    if not args.route_only:
        run(
            [
                "nextpnr-xilinx", "--device", PART, "--json", str(json_path), "--top", TOP_MODULE,
                "--seed", str(args.seed), "--threads", str(args.threads),
                "--placer-heap-alpha", "0.55", "--placer-heap-beta", "0.80",
                "--parallel-refine", "--timing-allow-fail", "--no-route",
                "--write", str(placed_json),
                "--vopt", f"xdc={xdc_path}",
                "--vopt", f"delay-matrix={delay_cache}",
                "--vopt", "bram-place=off",
            ],
            cwd=build_dir,
            log_path=build_dir / "nextpnr_place.log",
        )
    if args.place_only:
        print(f"Placement complete: {placed_json}")
        return 0

    route_sdc = build_dir / "route_clocks.sdc"
    route_sdc.write_text(
        "\n".join([
            "create_clock -period 20.000 [get_nets clk_in_50mhz]",
            f"create_clock -period {cfg['clk_sys_ns']:.3f} [get_nets clk_sys]",
            f"create_clock -period {cfg['clk_mem_ns']:.3f} [get_nets {{handheld_top.core._mmcm_io_clockOuts[1]}}]",
            f"create_clock -period {cfg['clk_spi_ns']:.3f} [get_nets handheld_top._core_io_clocks_clockOutSpi]",
            f"create_clock -period {cfg['clk_dpi_ns']:.3f} [get_nets clk_dpi]",
            f"create_clock -period {cfg['clk_dpi_ns']:.3f} [get_nets clk_av]",
            "create_clock -period 36.994 [get_nets clk_hdmi]",
            "create_clock -period  7.399 [get_nets clk_hdmi_x5]",
            "",
        ]),
        encoding="utf-8",
    )
    run(
        [
            "nextpnr-xilinx", "--device", PART, "--json", str(placed_json), "--top", "top",
            "--seed", str(args.seed), "--threads", str(args.threads),
            "--no-pack", "--no-place", "--sdc", str(route_sdc),
            "--router2-cong-mult", "1.4", "--timing-allow-fail",
            "--vopt", f"xdc={xdc_path}", "--vopt", f"fasm={fasm_path}",
            "--vopt", f"delay-matrix={delay_cache}", "--vopt", "hold-fix=8",
            "--report", str(report_path), "--detailed-timing-report",
        ],
        cwd=build_dir,
        log_path=build_dir / "nextpnr_route.log",
    )

    overlay_db = build_dir / "prjxray-artix7"
    if overlay_db.exists():
        shutil.rmtree(overlay_db)
    overlay_db.mkdir(parents=True)
    for entry in artix7_db_root.iterdir():
        dst_entry = overlay_db / entry.name
        if entry.name == "segbits_rioi3_tbytesrc.db":
            txt = entry.read_text(encoding="utf-8")
            for line in [
                "RIOI3_TBYTESRC.OLOGIC_Y0.OSERDES.DATA_WIDTH.DDR.W10 !30_121 !30_123 !30_127 !30_95 !31_100 !31_116 !31_120 !31_124 !31_126 30_115 30_99 31_98 33_73",
                "RIOI3_TBYTESRC.OLOGIC_Y0.OSERDES.DATA_WIDTH.DDR.W14 !30_121 !30_123 !30_127 !30_95 !30_99 !31_116 !31_120 !31_124 !31_126 30_101 31_100 31_98 33_73",
                "RIOI3_TBYTESRC.OLOGIC_Y1.OSERDES.DATA_WIDTH.DDR.W10 !30_01 !30_03 !30_07 !30_11 !30_27 !31_00 !31_04 !31_06 !31_32 30_29 31_12 31_28 32_54",
                "RIOI3_TBYTESRC.OLOGIC_Y1.OSERDES.DATA_WIDTH.DDR.W14 !30_01 !30_03 !30_07 !30_11 !31_00 !31_04 !31_06 !31_28 !31_32 30_27 30_29 31_26 32_54",
            ]:
                if line.split()[0] not in txt:
                    txt += ("\n" if not txt.endswith("\n") else "") + line + "\n"
            dst_entry.write_text(txt, encoding="utf-8")
        else:
            dst_entry.symlink_to(entry)

    frm_path = build_dir / f"{TOP_MODULE}.frames"
    bit_path = build_dir / cfg["bit_name"]
    run(["fasm2frames", "--db-root", str(overlay_db), "--part", PART, str(fasm_path), str(frm_path)], cwd=build_dir)
    run(
        [
            "xc7frames2bit", f"--part_file={part_yaml}", f"--part_name={PART}",
            f"--frm_file={frm_path.name}", f"--output_file={bit_path.name}",
        ],
        cwd=build_dir,
    )

    bitstream = bytearray(bit_path.read_bytes())
    git_rev = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=args.upstream, text=True).strip()[:12]
    insert_bitstream_metadata(bitstream, f";UserID=B0100004;GitRev={git_rev}-ra")
    bit_path.write_bytes(bitstream)

    import heatshrink2
    hs_path = build_dir / f"{cfg['bit_name']}.hs"
    hs_path.write_bytes(heatshrink2.encode(bytes(bitstream), window_sz2=9, lookahead_sz2=6))
    verify_bitstream(bit_path, hs_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
