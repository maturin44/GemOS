#!/usr/bin/env python3
"""
Builds the two tiny FPGA cartridge-CRC32 probes and generates main/core/cart_crc_probes.hpp:
  1) kPicoGbCartProbe  (RV32IMC, runs on boot.bit.hs PicoRV32 for physical GB/GBC carts)
  2) kGbaCartCrcProbe  (ARMv4T,  runs on gba.bit.hs  ARM7TDMI for physical GBA carts)
"""
import os
import struct
import subprocess
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RV_PREFIX = "/home/antigravity/.espressif/tools/riscv32-esp-elf/esp-15.2.0_20251204/riscv32-esp-elf/bin/riscv32-esp-elf-"


def build_pico_gb_probe(tmp):
    elf = os.path.join(tmp, "pico_gb_crc.elf")
    raw = os.path.join(tmp, "pico_gb_crc.bin")
    subprocess.check_call([
        RV_PREFIX + "gcc",
        "-march=rv32imc", "-mabi=ilp32", "-O2",
        "-ffreestanding", "-nostdlib", "-Wall", "-Wextra",
        "-T", os.path.join(ROOT, "tools/pico_gb_crc/linker.ld"),
        os.path.join(ROOT, "tools/pico_gb_crc/start.S"),
        os.path.join(ROOT, "tools/pico_gb_crc/main.c"),
        "-o", elf,
    ])
    subprocess.check_call([RV_PREFIX + "objcopy", "-O", "binary", elf, raw])
    data = open(raw, "rb").read()
    assert len(data) > 0 and len(data) <= 6144 and (len(data) % 4) == 0, f"Bad size: {len(data)}"
    return struct.unpack(f"<{len(data)//4}I", data)


def build_gba_arm_probe(tmp):
    obj = os.path.join(tmp, "gba_cart_crc.o")
    subprocess.check_call([
        "clang",
        "--target=armv4t-none-eabi", "-marm", "-mcpu=arm7tdmi", "-O2",
        "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
        "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
        "-Wall", "-Wextra", "-c",
        os.path.join(ROOT, "tools/gba_cart_crc/main.c"),
        "-o", obj,
    ])

    blob = open(obj, "rb").read()
    # Minimal ELF32 little-endian section + symbol + reloc parser
    assert blob[:4] == b"\x7fELF" and blob[4] == 1 and blob[5] == 1
    e_shoff, _, _, _, _, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<IIHHHHHH", blob, 32)
    sections = []
    for i in range(e_shnum):
        sh = struct.unpack_from("<IIIIIIIIII", blob, e_shoff + i * e_shentsize)
        sections.append(sh)
    shstr_off = sections[e_shstrndx][4]

    def sname(sh):
        off = shstr_off + sh[0]
        end = blob.index(b"\x00", off)
        return blob[off:end].decode()

    by_name = {sname(sh): (idx, sh) for idx, sh in enumerate(sections)}
    text_idx, text_sh = by_name[".text"]
    text = bytearray(blob[text_sh[4]:text_sh[4] + text_sh[5]])
    assert len(text) > 0 and len(text) <= 8192 and (len(text) % 4) == 0

    # Parse symtab
    _, sym_sh = by_name[".symtab"]
    _, str_sh = by_name[".strtab"]
    str_off = str_sh[4]
    syms = []
    for off in range(sym_sh[4], sym_sh[4] + sym_sh[5], sym_sh[9]):
        st_name, st_val, st_size, st_info, st_other, st_shndx = struct.unpack_from("<IIIBBH", blob, off)
        end = blob.index(b"\x00", str_off + st_name)
        syms.append((blob[str_off + st_name:end].decode(), st_val, st_shndx))

    # Verify _start is at offset 0 of .text
    start_syms = [s for s in syms if s[0] == "_start"]
    assert len(start_syms) == 1 and start_syms[0][1] == 0 and start_syms[0][2] == text_idx, start_syms

    # Apply any R_ARM_CALL relocations strictly inside .text; reject everything else
    if ".rel.text" in by_name:
        _, rel_sh = by_name[".rel.text"]
        for off in range(rel_sh[4], rel_sh[4] + rel_sh[5], 8):
            r_offset, r_info = struct.unpack_from("<II", blob, off)
            r_type = r_info & 0xFF
            r_sym = r_info >> 8
            sym_name, sym_val, sym_shndx = syms[r_sym]
            assert r_type == 28, f"Unsupported reloc type {r_type} for {sym_name}"
            assert sym_shndx == text_idx, f"External symbol {sym_name} in shndx {sym_shndx}"
            insn, = struct.unpack_from("<I", text, r_offset)
            assert (insn & 0xFF000000) == 0xEB000000, f"Expected BL at {r_offset:#x}, got {insn:#x}"
            # ARM PC = r_offset + 8; target = sym_val
            disp = (sym_val - (r_offset + 8)) >> 2
            patched = (insn & 0xFF000000) | (disp & 0x00FFFFFF)
            struct.pack_into("<I", text, r_offset, patched)
            print(f"Patched R_ARM_CALL at {r_offset:#x} -> {sym_name}@{sym_val:#x}: {insn:#010x} -> {patched:#010x}")

    return struct.unpack(f"<{len(text)//4}I", text)


def format_u32_array(name, words):
    lines = [f"static constexpr uint32_t {name}[{len(words)}] = {{"]
    for i in range(0, len(words), 6):
        chunk = ", ".join(f"0x{w:08X}u" for w in words[i:i + 6])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def main():
    # Verify our CRC32 polynomial matches IEEE 802.3 ("123456789" -> 0xCBF43926)
    tbl = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (0xEDB88320 ^ (c >> 1)) if (c & 1) else (c >> 1)
        tbl.append(c)
    crc = 0xFFFFFFFF
    for b in b"123456789":
        crc = (crc >> 8) ^ tbl[(crc ^ b) & 0xFF]
    assert (~crc & 0xFFFFFFFF) == 0xCBF43926 == (zlib.crc32(b"123456789") & 0xFFFFFFFF)

    with tempfile.TemporaryDirectory() as tmp:
        gb_words = build_pico_gb_probe(tmp)
        gba_words = build_gba_arm_probe(tmp)

    out_path = os.path.join(ROOT, "main/core/cart_crc_probes.hpp")
    content = (
        "#pragma once\n"
        "// Auto-generated by tools/gen_cart_probes.py -- do not edit manually.\n"
        "// Sources: tools/pico_gb_crc/main.c (RV32IMC) and tools/gba_cart_crc/main.c (ARMv4T).\n\n"
        "#include <cstdint>\n\n"
        "namespace gamebub::core::cart_probes {\n\n"
        + format_u32_array("kPicoGbCartProbe", gb_words) + "\n\n"
        + format_u32_array("kGbaCartCrcProbe", gba_words) + "\n\n"
        "} // namespace gamebub::core::cart_probes\n"
    )
    with open(out_path, "w") as f:
        f.write(content)
    print(f"Wrote {out_path} (GB probe: {len(gb_words)*4} B, GBA probe: {len(gba_words)*4} B)")


if __name__ == "__main__":
    main()
