import struct
from pathlib import Path

UF2_FAMILY_ESP32S3 = 0xC47E5767
UF2_EXT_DEVICE_TYPE = 0xC8A729
UF2_EXT_COMMIT = 0x8A4E54

def parse_num(s: str) -> int:
    s = s.strip()
    if s.endswith("M"): return int(s[:-1], 0) * 1024 * 1024
    if s.endswith("K"): return int(s[:-1], 0) * 1024
    return int(s, 0)

def pad(data: bytes, mult: int) -> bytes:
    return data.ljust(((len(data) + mult - 1) // mult) * mult, b"\0")

def get_factory_partition(csv_path: Path):
    for line in csv_path.read_text().splitlines():
        if not line.strip() or line.strip().startswith("#"):
            continue
        name, _, _, off, size, *_ = [x.strip() for x in line.split(",")]
        if name == "factory":
            return parse_num(off), parse_num(size)
    raise SystemExit(f"No 'factory' partition found in {csv_path}")

def get_version() -> str:
    ver_path = Path(__file__).resolve().parent / "VERSION"
    if ver_path.is_file():
        ver = ver_path.read_text(encoding="utf-8").strip()
        if ver:
            return ver
    return "1.1"


def build_uf2(bin_path: Path, csv_path: Path, out_path: Path, hw_rev: int = 4):
    offset, max_size = get_factory_partition(csv_path)
    fw = bin_path.read_bytes()
    if len(fw) > max_size:
        raise SystemExit(f"Firmware ({len(fw)} B) exceeds factory partition ({max_size} B)")

    fw = pad(fw, 4096)
    version = get_version()
    ext = bytearray()
    for tag, data in [
        (UF2_EXT_DEVICE_TYPE, b"bub!" + bytes([0, 0, hw_rev, 1])),
        (UF2_EXT_COMMIT, f"gem-os-v{version}".encode("ascii")),
    ]:
        ext.extend(struct.pack("<I", (tag << 8) | (4 + len(data))))
        ext.extend(pad(data, 4))

    num_blocks = len(fw) // 256
    flags = 0x00002000 | 0x00008000
    out = bytearray()
    for idx in range(num_blocks):
        payload = bytearray(fw[idx * 256 : (idx + 1) * 256])
        payload.extend(ext)
        payload = payload.ljust(476, b"\0")
        out.extend(struct.pack(
            "<IIIIIIII476sI",
            0x0A324655, 0x9E5D5157, flags, offset + idx * 256,
            256, idx, num_blocks, UF2_FAMILY_ESP32S3, payload, 0x0AB16F30
        ))
    out_path.write_bytes(out)
    print(f"Wrote {out_path} ({len(out)} bytes, offset=0x{offset:X}, blocks={num_blocks})")

if __name__ == "__main__":
    build_uf2(Path("build/gem_os.bin"), Path("partitions.csv"), Path("build/gem_os.uf2"))
    root_uf2 = Path("gem_os.uf2")
    root_uf2.write_bytes(Path("build/gem_os.uf2").read_bytes())
    print(f"Copied build/gem_os.uf2 -> {root_uf2}")
