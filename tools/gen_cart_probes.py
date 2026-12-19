#!/usr/bin/env python3
"""
Builds the tiny FPGA GBA cartridge-CRC32 probe and generates main/core/cart_crc_probes.hpp:
  kGbaCartCrcProbe (ARMv4T, runs on gba.bit.hs ARM7TDMI for physical GBA carts)
"""
import os
import struct
import subprocess
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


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


def verify_md5_on_host(tmp):
    import hashlib
    harness = os.path.join(tmp, "md5_test.c")
    exe = os.path.join(tmp, "md5_test")
    main_c = os.path.join(ROOT, "tools/gba_cart_crc/main.c")
    with open(harness, "w") as f:
        f.write(
            '#define GBA_PROBE_HOST_TEST 1\n'
            f'#include "{main_c}"\n'
            '#include <stdio.h>\n'
            '#include <stdlib.h>\n'
            'int main(void) {\n'
            '    uint32_t sz = 1048576u;\n'
            '    uint8_t *buf = (uint8_t *)malloc(sz);\n'
            '    for (uint32_t i = 0; i < sz; ++i) buf[i] = (uint8_t)((i * 73u + (i >> 8) * 19u + 0xA5u) & 0xFFu);\n'
            '    uint32_t st[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};\n'
            '    for (uint32_t off = 0; off < sz; off += 64u) md5_compress(st, (const uint32_t *)(buf + off));\n'
            '    uint32_t out[4];\n'
            '    md5_finalize_aligned64(st, sz, out);\n'
            '    const uint8_t *b = (const uint8_t *)out;\n'
            '    for (int i = 0; i < 16; ++i) printf("%02x", b[i]);\n'
            '    printf("\\n");\n'
            '    free(buf);\n'
            '    return 0;\n'
            '}\n'
        )
    subprocess.check_call(["clang", "-O2", "-Wall", "-Wextra", harness, "-o", exe])
    got = subprocess.check_output([exe], text=True).strip()
    buf = bytes(((i * 73 + (i >> 8) * 19 + 0xA5) & 0xFF) for i in range(1048576))
    exp = hashlib.md5(buf).hexdigest()
    assert got == exp, f"MD5 mismatch! got={got} expected={exp}"
    print(f"Verified GBA probe MD5 on 1 MiB vector: {got}")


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
        verify_md5_on_host(tmp)
        gba_words = build_gba_arm_probe(tmp)

    out_path = os.path.join(ROOT, "main/core/cart_crc_probes.hpp")
    content = (
        "#pragma once\n"
        "// Auto-generated by tools/gen_cart_probes.py -- do not edit manually.\n"
        "// Source: tools/gba_cart_crc/main.c (ARMv4T).\n\n"
        "#include <cstdint>\n\n"
        "namespace gamebub::core::cart_probes {\n\n"
        + format_u32_array("kGbaCartCrcProbe", gba_words) + "\n\n"
        "} // namespace gamebub::core::cart_probes\n"
    )
    with open(out_path, "w") as f:
        f.write(content)
    print(f"Wrote {out_path} (GBA probe: {len(gba_words)*4} B)")


if __name__ == "__main__":
    main()
