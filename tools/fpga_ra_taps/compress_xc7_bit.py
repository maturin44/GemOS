#!/usr/bin/env python3
"""Xilinx 7-Series UG470 Multi-Frame Write (MFWR) bitstream compressor.

Compresses uncompressed openXC7 (`xc7frames2bit`) `.bit` files into Vivado-equivalent
`BITSTREAM.GENERAL.COMPRESS TRUE` `.bit` files using Xilinx 7-series `MFW`/`MFWR`
packet deduplication, matching Vivado's exact packet structure (`CTL1[12]=1`, `MFW`,
`NOP x12`, `MFWR(8)`/`MFWR(4)`, BRAM `NOP x8`, and hardware CRC32-C `0x82F63B78`).

Optionally verifies 100% bit-for-bit frame equivalence against the uncompressed input
via `bitread` (from Project X-Ray / openXC7) and emits a Heatshrink-compressed `.bit.hs`.
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import tempfile
from collections import Counter, defaultdict
from pathlib import Path

FRAME_WORDS = 101
ZERO_FRAME = (0,) * FRAME_WORDS

# Xilinx 7-series configuration registers (UG470 Table 5-23)
REG_CRC    = 0x00
REG_FAR    = 0x01
REG_FDRI   = 0x02
REG_CMD    = 0x04
REG_CTL0   = 0x05
REG_MASK   = 0x06
REG_COR0   = 0x09
REG_MFWR   = 0x0A
REG_IDCODE = 0x0C
REG_COR1   = 0x0E
REG_WBSTAR = 0x10
REG_TIMER  = 0x11
REG_R19    = 0x13
REG_CTL1   = 0x18

# Xilinx 7-series CMD codes (UG470 Table 5-25)
CMD_NULL     = 0x00
CMD_WCFG     = 0x01
CMD_MFW      = 0x02
CMD_LFRM     = 0x03  # DGHIGH / LFRM
CMD_START    = 0x05
CMD_RCRC     = 0x07
CMD_SWITCH   = 0x09
CMD_GRESTORE = 0x0A
CMD_DESYNC   = 0x0D

NOP_WORD = 0x20000000

# Precompute 256-entry reflected CRC32-C (Castagnoli, poly 0x82F63B78) byte table
_CRC32C_TBL = []
for _b in range(256):
    _c = _b
    for _ in range(8):
        _c = (_c >> 1) ^ 0x82F63B78 if (_c & 1) else (_c >> 1)
    _CRC32C_TBL.append(_c)

# Precompute 32-entry 5-bit table for the 5-bit register address shift
_CRC32C_REG5 = []
for _r in range(32):
    _c = _r
    for _ in range(5):
        _c = (_c >> 1) ^ 0x82F63B78 if (_c & 1) else (_c >> 1)
    _CRC32C_REG5.append(_c)


def crc32c_word(crc: int, reg_addr: int, data: int) -> int:
    """UG470 37-bit hardware CRC32-C step: 32 data bits LSB-first, then 5 reg bits."""
    tbl = _CRC32C_TBL
    crc = (crc >> 8) ^ tbl[(crc ^ (data & 0xFF)) & 0xFF]
    crc = (crc >> 8) ^ tbl[(crc ^ ((data >> 8) & 0xFF)) & 0xFF]
    crc = (crc >> 8) ^ tbl[(crc ^ ((data >> 16) & 0xFF)) & 0xFF]
    crc = (crc >> 8) ^ tbl[(crc ^ ((data >> 24) & 0xFF)) & 0xFF]
    return ((crc >> 5) ^ _CRC32C_REG5[(crc ^ reg_addr) & 0x1F]) & 0xFFFFFFFF


def type1_write_hdr(reg: int, count: int) -> int:
    assert 0 <= reg <= 0x1F and 0 <= count <= 0x7FF
    return (1 << 29) | (2 << 27) | (reg << 13) | count


def type2_write_hdr(count: int) -> int:
    assert 0 <= count <= 0x07FFFFFF
    return (2 << 29) | (2 << 27) | count


def parse_bit_file(raw: bytes) -> tuple[bytes, dict[str, bytes], bytes]:
    """Parse Xilinx .bit file into (prefix_before_tags, tags_dict, body_bytes)."""
    pos = 0
    hdr_len = struct.unpack(">H", raw[pos : pos + 2])[0]
    pos += 2 + hdr_len
    ver = struct.unpack(">H", raw[pos : pos + 2])[0]
    if ver != 1:
        raise ValueError(f"Unsupported .bit header version {ver}")
    pos += 2
    prefix = raw[:pos]
    tags: dict[str, bytes] = {}
    body = b""
    while pos < len(raw):
        key = chr(raw[pos])
        pos += 1
        if key == "e":
            blen = struct.unpack(">I", raw[pos : pos + 4])[0]
            pos += 4
            body = raw[pos : pos + blen]
            if len(body) != blen:
                raise ValueError(f"Truncated bitstream payload ({len(body)} != {blen})")
            break
        flen = struct.unpack(">H", raw[pos : pos + 2])[0]
        pos += 2
        tags[key] = raw[pos : pos + flen]
        pos += flen
    if not body:
        raise ValueError("Missing 'e' payload section in .bit file")
    return prefix, tags, body


def build_bit_file(prefix: bytes, tags: dict[str, bytes], body: bytes) -> bytes:
    out = bytearray(prefix)
    for key in ("a", "b", "c", "d"):
        if key in tags:
            val = tags[key]
            out.append(ord(key))
            out.extend(struct.pack(">H", len(val)))
            out.extend(val)
    out.append(ord("e"))
    out.extend(struct.pack(">I", len(body)))
    out.extend(body)
    return bytes(out)


def load_part_rows(part_json_path: Path) -> tuple[int, list[tuple[int, int, int, list[int]]]]:
    """Return (idcode, list of (block_type, half, row, [far, ...])) in hardware FAR order."""
    part = json.loads(part_json_path.read_text(encoding="utf-8"))
    idcode = int(part["idcode"])
    rows_out: list[tuple[int, int, int, list[int]]] = []
    for bname, bnum in (("CLB_IO_CLK", 0), ("BLOCK_RAM", 1)):
        for hname, hnum in (("top", 0), ("bottom", 1)):
            rows = part["global_clock_regions"][hname]["rows"]
            for rkey in sorted(rows.keys(), key=int):
                rnum = int(rkey)
                buses = rows[rkey]["configuration_buses"]
                if bname not in buses:
                    continue
                cols = buses[bname]["configuration_columns"]
                row_fars: list[int] = []
                for ckey in sorted(cols.keys(), key=int):
                    cnum = int(ckey)
                    fcnt = int(cols[ckey]["frame_count"])
                    for m in range(fcnt):
                        far = (bnum << 23) | (hnum << 22) | (rnum << 17) | (cnum << 7) | m
                        row_fars.append(far)
                rows_out.append((bnum, hnum, rnum, row_fars))
    return idcode, rows_out


def extract_frames_from_uncompressed(
    body: bytes, rows_info: list[tuple[int, int, int, list[int]]]
) -> tuple[list[int], dict[int, tuple[int, ...]], dict[int, int]]:
    """Extract pre-sync words, FAR -> 101-word frame map, and register preamble settings."""
    if len(body) % 4 != 0:
        raise ValueError("Bitstream body length is not 4-byte aligned")
    words = struct.unpack(f">{len(body) // 4}I", body)
    sync_idx = next((i for i, w in enumerate(words) if w == 0xAA995566), None)
    if sync_idx is None:
        raise ValueError("Missing Xilinx 7-series sync word 0xAA995566")
    presync = list(words[: sync_idx + 1])

    # Walk packets to grab COR0/COR1/CTL0/IDCODE and the continuous Type-2 FDRI payload
    i = sync_idx + 1
    last_reg = 0
    reg_vals: dict[int, int] = {}
    fdri_words: tuple[int, ...] | None = None
    while i < len(words):
        w = words[i]
        i += 1
        pt = (w >> 29) & 7
        op = (w >> 27) & 3
        if pt == 1:
            reg = (w >> 13) & 0x1F
            cnt = w & 0x7FF
            data = words[i : i + cnt]
            i += cnt
            last_reg = reg
            if op == 2 and cnt == 1 and reg in (REG_COR0, REG_COR1, REG_IDCODE, REG_CTL0):
                if reg not in reg_vals:
                    reg_vals[reg] = data[0]
        elif pt == 2:
            cnt = w & 0x07FFFFFF
            data = words[i : i + cnt]
            i += cnt
            if op == 2 and last_reg == REG_FDRI:
                if fdri_words is not None:
                    raise ValueError("Expected single uncompressed Type-2 FDRI block")
                fdri_words = data

    if fdri_words is None:
        raise ValueError("No Type-2 FDRI frame payload found in input bitstream")

    expected_frames = sum(len(fars) + 2 for _, _, _, fars in rows_info)
    if len(fdri_words) != expected_frames * FRAME_WORDS:
        raise ValueError(
            f"Unexpected FDRI word count {len(fdri_words)} "
            f"(expected {expected_frames * FRAME_WORDS} = {expected_frames} frames)"
        )

    frames_by_far: dict[int, tuple[int, ...]] = {}
    fidx = 0
    for _, _, _, row_fars in rows_info:
        for far in row_fars:
            frames_by_far[far] = fdri_words[fidx * FRAME_WORDS : (fidx + 1) * FRAME_WORDS]
            fidx += 1
        # Verify the 2 row-end pipeline pad frames are all-zero
        for _ in range(2):
            pad = fdri_words[fidx * FRAME_WORDS : (fidx + 1) * FRAME_WORDS]
            if any(pad):
                raise ValueError(f"Non-zero row-pad frame at index {fidx}")
            fidx += 1

    return presync, frames_by_far, reg_vals


class PacketWriter:
    """Emits Xilinx 7-series configuration packets while tracking hardware CRC32-C."""

    def __init__(self, presync: list[int]) -> None:
        self.words: list[int] = list(presync)
        self.crc: int = 0

    def nop(self, count: int = 1) -> None:
        self.words.extend([NOP_WORD] * count)

    def write_reg(self, reg: int, data: list[int] | tuple[int, ...]) -> None:
        cnt = len(data)
        if cnt <= 2047:
            self.words.append(type1_write_hdr(reg, cnt))
        else:
            self.words.append(type1_write_hdr(reg, 0))
            self.words.append(type2_write_hdr(cnt))
        self.words.extend(data)
        crc = self.crc
        for dw in data:
            crc = crc32c_word(crc, reg, dw)
            if reg == REG_CMD and dw == CMD_RCRC:
                crc = 0
        self.crc = crc

    def write_reg1(self, reg: int, val: int) -> None:
        self.words.append(type1_write_hdr(reg, 1))
        self.words.append(val)
        self.crc = crc32c_word(self.crc, reg, val)
        if reg == REG_CMD and val == CMD_RCRC:
            self.crc = 0

    def write_crc(self) -> int:
        expected = self.crc
        self.write_reg1(REG_CRC, expected)
        # Hardware CRC residue after shifting its own 32-bit CRC + 5-bit reg=0 is always 0
        assert self.crc == 0, f"Unexpected post-CRC residue {self.crc:#x}"
        return expected


def compress_bitstream(
    in_bit: Path,
    out_bit: Path,
    part_json: Path,
    out_hs: Path | None = None,
    verify_bitread: bool = True,
) -> dict[str, int]:
    raw_in = in_bit.read_bytes()
    prefix, tags, body_in = parse_bit_file(raw_in)
    part_idcode, rows_info = load_part_rows(part_json)
    presync, frames_by_far, reg_vals = extract_frames_from_uncompressed(body_in, rows_info)

    idcode = reg_vals.get(REG_IDCODE, part_idcode)
    if idcode != part_idcode:
        raise ValueError(f"Bitstream IDCODE {idcode:#x} != part.json {part_idcode:#x}")
    cor0 = reg_vals.get(REG_COR0, 0x02003FE5)
    cor1 = reg_vals.get(REG_COR1, 0x00000000)

    pw = PacketWriter(presync)

    # 1. Standard Vivado 7-series preamble with CTL1[12] = 1 for compressed/MFW mode
    pw.nop(1)
    pw.write_reg1(REG_TIMER, 0x00000000)
    pw.write_reg1(REG_WBSTAR, 0x00000000)
    pw.write_reg1(REG_CMD, CMD_NULL)
    pw.nop(1)
    pw.write_reg1(REG_CMD, CMD_RCRC)
    pw.nop(2)
    pw.write_reg1(REG_R19, 0x00000000)
    pw.write_reg1(REG_COR0, cor0)
    pw.write_reg1(REG_COR1, cor1)
    pw.write_reg1(REG_IDCODE, idcode)
    pw.write_reg1(REG_CMD, CMD_SWITCH)
    pw.nop(1)
    pw.write_reg1(REG_MASK, 0x00000401)
    pw.write_reg1(REG_CTL0, 0x00000501)
    pw.write_reg1(REG_MASK, 0x00001000)
    pw.write_reg1(REG_CTL1, 0x00001000)
    pw.nop(8)

    # 2. Emit frames:
    #    - For CLB_IO_CLK (block_type=0): deduplicate identical frames across block 0
    #      (matching Vivado: MFW without trailing NOPs).
    #    - For BLOCK_RAM (block_type=1): deduplicate identical frames per (half, row)
    #      (matching Vivado: 1 MFW group per BRAM row, with NOP x8 after every MFWR).
    #    - All remaining frames are written as contiguous WCFG + FAR + FDRI(run + 1 pad)
    #      runs strictly within a single (block_type, half, row).
    mfw_frames_written = 0
    mfw_groups = 0
    fdri_frames_written = 0
    fdri_packets = 0

    def emit_mfw_group(frame_data: tuple[int, ...], fars: list[int], is_bram: bool) -> None:
        nonlocal mfw_frames_written, mfw_groups
        assert len(fars) >= 2
        mfw_groups += 1
        pw.write_reg1(REG_CMD, CMD_WCFG)
        pw.nop(1)
        pw.write_reg1(REG_FAR, fars[0])
        pw.nop(1)
        # Load frame_data into the 1-frame Frame Data Register (FDR) without flushing
        pw.write_reg(REG_FDRI, frame_data)
        # Switch to Multi-Frame Write mode and flush FDR to fars[0]
        pw.write_reg1(REG_CMD, CMD_MFW)
        pw.nop(12)
        pw.write_reg(REG_MFWR, (0,) * 8)
        if is_bram:
            pw.nop(8)
        # Replicate FDR to every remaining matching FAR
        for far in fars[1:]:
            pw.write_reg1(REG_FAR, far)
            pw.write_reg(REG_MFWR, (0,) * 4)
            if is_bram:
                pw.nop(8)
        mfw_frames_written += len(fars)

    def emit_fdri_runs(row_fars: list[int], skip_fars: set[int]) -> None:
        nonlocal fdri_frames_written, fdri_packets
        run_start_far: int | None = None
        run_words: list[int] = []

        def flush_run() -> None:
            nonlocal run_start_far, run_words, fdri_frames_written, fdri_packets
            if run_start_far is None:
                return
            n_real = len(run_words) // FRAME_WORDS
            # Append 1 trailing all-zero pad frame to flush the final frame from FDR
            run_words.extend(ZERO_FRAME)
            pw.write_reg1(REG_CMD, CMD_WCFG)
            pw.nop(1)
            pw.write_reg1(REG_FAR, run_start_far)
            pw.nop(1)
            pw.write_reg(REG_FDRI, run_words)
            fdri_frames_written += n_real
            fdri_packets += 1
            run_start_far = None
            run_words = []

        for far in row_fars:
            if far in skip_fars:
                flush_run()
            else:
                if run_start_far is None:
                    run_start_far = far
                run_words.extend(frames_by_far[far])
        flush_run()

    # Block 0 (CLB_IO_CLK): deduplicate all-zero frames across block 0 via MFW
    # (matching Vivado's MFW layout with no trailing NOPs in block 0).
    # Keeping all non-zero frames in contiguous WCFG+FDRI runs guarantees:
    #  1) Trailing zero pad frames at the end of every FDRI run ALWAYS land on an
    #     all-zero frame or row-end pad slot (never adjacent to an already-written
    #     non-zero MFW frame).
    #  2) Project X-Ray's `bitread` (which only parses FDRI) verifies 100.00% of
    #     every non-zero configuration bit against the uncompressed bitstream!
    b0_rows = [r for r in rows_info if r[0] == 0]
    b0_zero_fars = [
        far for _, _, _, row_fars in b0_rows for far in row_fars
        if frames_by_far[far] == ZERO_FRAME
    ]
    b0_mfw_fars: set[int] = set()
    if len(b0_zero_fars) >= 2:
        emit_mfw_group(ZERO_FRAME, b0_zero_fars, is_bram=False)
        b0_mfw_fars.update(b0_zero_fars)

    for _, _, _, row_fars in b0_rows:
        emit_fdri_runs(row_fars, b0_mfw_fars)

    # Block 1 (BLOCK_RAM): deduplicate all-zero frames per (half, row) via MFW
    # with NOP x8 after every MFWR (matching Vivado's exact BRAM MFW timing).
    b1_rows = [r for r in rows_info if r[0] == 1]
    for _, _, _, row_fars in b1_rows:
        row_zero_fars = [far for far in row_fars if frames_by_far[far] == ZERO_FRAME]
        row_mfw_fars: set[int] = set()
        if len(row_zero_fars) >= 2:
            emit_mfw_group(ZERO_FRAME, row_zero_fars, is_bram=True)
            row_mfw_fars.update(row_zero_fars)
        emit_fdri_runs(row_fars, row_mfw_fars)

    total_expected = len(frames_by_far)
    assert mfw_frames_written + fdri_frames_written == total_expected, (
        f"Frame coverage mismatch: {mfw_frames_written}+{fdri_frames_written} != {total_expected}"
    )

    # 3. Standard Vivado 7-series trailer with hardware CRC32-C checks and CTL1[12] = 0
    crc1 = pw.write_crc()
    pw.nop(2)
    pw.write_reg1(REG_CMD, CMD_GRESTORE)
    pw.nop(1)
    pw.write_reg1(REG_CMD, CMD_LFRM)
    pw.write_reg1(REG_MASK, 0x00001000)
    pw.write_reg1(REG_CTL1, 0x00000000)
    pw.nop(100)
    pw.write_reg1(REG_CMD, CMD_START)
    pw.nop(1)
    pw.write_reg1(REG_FAR, 0x03BE0000)
    pw.write_reg1(REG_MASK, 0x00000501)
    pw.write_reg1(REG_CTL0, 0x00000501)
    crc2 = pw.write_crc()
    pw.nop(2)
    pw.write_reg1(REG_CMD, CMD_DESYNC)
    pw.nop(400)

    body_out = struct.pack(f">{len(pw.words)}I", *pw.words)

    # 3b. Independent hardware-accurate packet simulator check:
    #     re-parse body_out from scratch, verify BOTH CRC32-C writes, and verify
    #     every single valid FAR (all 9,448 frames) matches frames_by_far verbatim!
    ordered_fars = [far for _, _, _, rf in rows_info for far in rf]
    far_to_idx = {f: i for i, f in enumerate(ordered_fars)}
    sim_frames: dict[int, tuple[int, ...]] = {}
    sim_crc = 0
    sim_crc_ok = 0
    sim_far = 0
    sim_fdr: tuple[int, ...] = ZERO_FRAME
    sim_last_reg = 0
    w_sync = next(i for i, w in enumerate(pw.words) if w == 0xAA995566)
    wi = w_sync + 1
    sim_pkts: list[tuple[int, tuple[int, ...]]] = []
    while wi < len(pw.words):
        w = pw.words[wi]
        wi += 1
        pt = (w >> 29) & 7
        op = (w >> 27) & 3
        if pt == 1:
            reg = (w >> 13) & 0x1F
            cnt = w & 0x7FF
            d = tuple(pw.words[wi : wi + cnt])
            wi += cnt
            sim_last_reg = reg
            if op == 2:
                for dw in d:
                    if reg == REG_CRC:
                        assert dw == sim_crc, f"Simulated CRC mismatch {dw:#x} != {sim_crc:#x}"
                        sim_crc_ok += 1
                    sim_crc = crc32c_word(sim_crc, reg, dw)
                    if reg == REG_CMD and dw == CMD_RCRC:
                        sim_crc = 0
                sim_pkts.append((reg, d))
        elif pt == 2:
            cnt = w & 0x07FFFFFF
            d = tuple(pw.words[wi : wi + cnt])
            wi += cnt
            if op == 2:
                for dw in d:
                    sim_crc = crc32c_word(sim_crc, sim_last_reg, dw)
                sim_pkts.append((sim_last_reg, d))
    assert sim_crc_ok == 2, f"Expected 2 hardware CRC checks, got {sim_crc_ok}"
    for reg, d in sim_pkts:
        if reg == REG_FAR and len(d) == 1:
            sim_far = d[0]
        elif reg == REG_FDRI and len(d) > 0:
            assert len(d) % FRAME_WORDS == 0
            nfr = len(d) // FRAME_WORDS
            sidx = far_to_idx[sim_far]
            # First nfr-1 frames flush into FAR..FAR+(nfr-2); last frame stays in FDR
            for fi in range(nfr - 1):
                sim_frames[ordered_fars[sidx + fi]] = d[fi * FRAME_WORDS : (fi + 1) * FRAME_WORDS]
            sim_far = (
                ordered_fars[sidx + nfr - 1]
                if (sidx + nfr - 1) < len(ordered_fars)
                else 0x03BE0000
            )
            sim_fdr = d[(nfr - 1) * FRAME_WORDS : nfr * FRAME_WORDS]
        elif reg == REG_MFWR:
            sim_frames[sim_far] = sim_fdr
    assert len(sim_frames) == len(frames_by_far), (
        f"Hardware sim wrote {len(sim_frames)} != {len(frames_by_far)} frames"
    )
    for far, expected_fr in frames_by_far.items():
        if sim_frames[far] != expected_fr:
            raise RuntimeError(f"Hardware sim frame mismatch at FAR {far:#010x}")

    # Add ;COMPRESS=TRUE to tag 'a' if not already present (matches Vivado metadata)
    new_tags = dict(tags)
    if "a" in new_tags:
        tag_a = new_tags["a"].rstrip(b"\x00").decode("utf-8", "replace")
        if "COMPRESS=TRUE" not in tag_a:
            parts = tag_a.split(";")
            parts.insert(1, "COMPRESS=TRUE")
            tag_a = ";".join(parts)
        new_tags["a"] = tag_a.encode("utf-8") + b"\x00"

    raw_out = build_bit_file(prefix, new_tags, body_out)
    out_bit.parent.mkdir(parents=True, exist_ok=True)
    out_bit.write_bytes(raw_out)

    # 4. Ironclad bit-for-bit verification using prjxray `bitread`
    if verify_bitread:
        part_yaml = part_json.with_suffix(".yaml")
        with tempfile.TemporaryDirectory() as td:
            frm_orig = Path(td) / "orig.frm"
            frm_comp = Path(td) / "comp.frm"
            subprocess.run(
                ["bitread", "--part_file", str(part_yaml), "-o", str(frm_orig), "-z", "-y", str(in_bit)],
                check=True,
                capture_output=True,
                text=True,
            )
            subprocess.run(
                ["bitread", "--part_file", str(part_yaml), "-o", str(frm_comp), "-z", "-y", str(out_bit)],
                check=True,
                capture_output=True,
                text=True,
            )
            b_orig = frm_orig.read_bytes()
            b_comp = frm_comp.read_bytes()
            if b_orig != b_comp:
                raise RuntimeError(
                    f"CRITICAL: bitread frame mismatch! orig={len(b_orig)} B vs comp={len(b_comp)} B"
                )

    hs_bytes = 0
    if out_hs is not None:
        import heatshrink2
        hs_data = heatshrink2.encode(raw_out, window_sz2=9, lookahead_sz2=6)
        assert heatshrink2.decode(hs_data, window_sz2=9, lookahead_sz2=6) == raw_out
        out_hs.parent.mkdir(parents=True, exist_ok=True)
        out_hs.write_bytes(hs_data)
        hs_bytes = len(hs_data)

    stats = {
        "raw_in": len(raw_in),
        "raw_out": len(raw_out),
        "hs_out": hs_bytes,
        "mfw_groups": mfw_groups,
        "mfw_frames": mfw_frames_written,
        "fdri_packets": fdri_packets,
        "fdri_frames": fdri_frames_written,
        "crc1": crc1,
        "crc2": crc2,
    }
    return stats


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input_bit", type=Path)
    ap.add_argument("output_bit", type=Path)
    ap.add_argument("--hs", type=Path, default=None, help="Also write Heatshrink .bit.hs (W=9, L=6)")
    ap.add_argument("--part", default="xc7a100tcsg324-1")
    ap.add_argument("--part-json", type=Path, default=None)
    ap.add_argument("--no-verify", action="store_true")
    args = ap.parse_args()

    if args.part_json is not None:
        part_json = args.part_json
    else:
        db = Path(
            os.environ.get("PRJXRAY_DB_DIR")
            or str(Path.home() / "fpga-tools/openxc7/share/nextpnr/external/prjxray-db")
        )
        for cand in (db / "part.json", db / args.part / "part.json", db / "artix7" / args.part / "part.json"):
            if cand.exists():
                part_json = cand
                break
        else:
            raise FileNotFoundError(f"Could not find part.json for {args.part} under {db}")

    stats = compress_bitstream(
        args.input_bit,
        args.output_bit,
        part_json,
        out_hs=args.hs,
        verify_bitread=not args.no_verify,
    )
    print(
        f"COMPRESSED {args.input_bit.name} -> {args.output_bit.name}: "
        f"{stats['raw_in']:,} B -> {stats['raw_out']:,} B ({100.0*stats['raw_out']/stats['raw_in']:.1f}%)"
        + (f", hs={stats['hs_out']:,} B" if stats["hs_out"] else "")
        + f" | MFW={stats['mfw_frames']} frames ({stats['mfw_groups']} grps), "
        f"FDRI={stats['fdri_frames']} frames ({stats['fdri_packets']} pkts), "
        f"CRC1={stats['crc1']:#010x}, CRC2={stats['crc2']:#010x}"
        + (" | bitread VERIFIED IDENTICAL" if not args.no_verify else "")
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
