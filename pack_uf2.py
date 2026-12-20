import os
import struct
import subprocess
import sys
from pathlib import Path

UF2_FAMILY_ESP32S3 = 0xC47E5767
UF2_EXT_DEVICE_TYPE = 0xC8A729
UF2_EXT_COMMIT = 0x8A4E54
FLASH_SECTOR_ALIGN = 4096
UF2_PAGE_SIZE = 256


def parse_num(s: str) -> int:
    s = s.strip()
    if s.endswith("M"):
        return int(s[:-1], 0) * 1024 * 1024
    if s.endswith("K"):
        return int(s[:-1], 0) * 1024
    return int(s, 0)


def pad(data: bytes, mult: int) -> bytes:
    return data.ljust(((len(data) + mult - 1) // mult) * mult, b"\0")


def get_partition(csv_path: Path, target_name: str) -> tuple[int, int]:
    for line in csv_path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        name, _, _, off, size, *_ = [x.strip() for x in line.split(",")]
        if name == target_name:
            return parse_num(off), parse_num(size)
    raise SystemExit(f"No '{target_name}' partition found in {csv_path}")


def get_version() -> str:
    ver_path = Path(__file__).resolve().parent / "VERSION"
    if ver_path.is_file():
        ver = ver_path.read_text(encoding="utf-8").strip()
        if ver:
            return ver
    return "1.1.9"


def build_system_data_image(sys_dir: Path, part_size: int, out_fat_path: Path) -> bytes:
    if not sys_dir.is_dir():
        raise SystemExit(f"Missing standalone system_data directory: {sys_dir}")
    idf_path = os.environ.get("IDF_PATH")
    if not idf_path:
        raise SystemExit("IDF_PATH is not set; source ESP-IDF export.sh before running pack_uf2.py")
    fatfsgen = Path(idf_path) / "components" / "fatfs" / "fatfsgen.py"
    if not fatfsgen.is_file():
        raise SystemExit(f"ESP-IDF fatfsgen.py not found at {fatfsgen}")

    out_fat_path.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            sys.executable,
            str(fatfsgen),
            "--output",
            str(out_fat_path),
            "--partition_size",
            str(part_size),
            "--fat_count",
            "1",
            "--long_name_support",
            str(sys_dir),
        ],
        check=True,
    )
    fat_bytes = out_fat_path.read_bytes()
    if len(fat_bytes) > part_size:
        raise SystemExit(f"system_data image ({len(fat_bytes)} B) exceeds partition ({part_size} B)")
    return fat_bytes


def build_uf2(
    bin_path: Path,
    csv_path: Path,
    out_path: Path,
    sys_dir: Path = Path("system_data"),
    hw_rev: int = 4,
) -> None:
    app_offset, app_max_size = get_partition(csv_path, "factory")
    fw = bin_path.read_bytes()
    if len(fw) > app_max_size:
        raise SystemExit(f"Firmware ({len(fw)} B) exceeds factory partition ({app_max_size} B)")

    segments: list[tuple[int, bytes]] = [(app_offset, pad(fw, FLASH_SECTOR_ALIGN))]

    sys_offset, sys_max_size = get_partition(csv_path, "system_data")
    sys_fat = build_system_data_image(sys_dir, sys_max_size, out_path.parent / "system_data.fat.bin")
    segments.append((sys_offset, pad(sys_fat, FLASH_SECTOR_ALIGN)))

    version = get_version()
    ext = bytearray()
    for tag, data in [
        (UF2_EXT_DEVICE_TYPE, b"bub!" + bytes([0, 0, hw_rev, 1])),
        (UF2_EXT_COMMIT, f"gem-os-v{version}".encode("ascii")),
    ]:
        ext.extend(struct.pack("<I", (tag << 8) | (4 + len(data))))
        ext.extend(pad(data, 4))

    num_blocks = sum(len(seg) // UF2_PAGE_SIZE for _, seg in segments)
    flags = 0x00002000 | 0x00008000
    out = bytearray()
    idx = 0
    for base_offset, seg in segments:
        assert (base_offset % FLASH_SECTOR_ALIGN) == 0
        for pos in range(0, len(seg), UF2_PAGE_SIZE):
            payload = bytearray(seg[pos : pos + UF2_PAGE_SIZE])
            payload.extend(ext)
            payload = payload.ljust(476, b"\0")
            out.extend(
                struct.pack(
                    "<IIIIIIII476sI",
                    0x0A324655,
                    0x9E5D5157,
                    flags,
                    base_offset + pos,
                    UF2_PAGE_SIZE,
                    idx,
                    num_blocks,
                    UF2_FAMILY_ESP32S3,
                    payload,
                    0x0AB16F30,
                )
            )
            idx += 1

    out_path.write_bytes(out)
    seg_desc = ", ".join(f"0x{off:X}({len(seg)}B)" for off, seg in segments)
    print(f"Wrote {out_path} ({len(out)} bytes, blocks={num_blocks}, segments=[{seg_desc}])")


def get_uf2_filename(version: str | None = None) -> str:
    return f"gem_os_v{version or get_version()}.uf2"


if __name__ == "__main__":
    uf2_name = get_uf2_filename()
    build_uf2_path = Path("build") / uf2_name
    build_uf2(Path("build/gem_os.bin"), Path("partitions.csv"), build_uf2_path)
    for old_uf2 in Path("build").glob("gem_os*.uf2"):
        if old_uf2.name != uf2_name:
            old_uf2.unlink()
    for old_uf2 in Path(".").glob("gem_os*.uf2"):
        if old_uf2.name != uf2_name:
            old_uf2.unlink()
    root_uf2 = Path(uf2_name)
    root_uf2.write_bytes(build_uf2_path.read_bytes())
    print(f"Copied {build_uf2_path} -> {root_uf2}")
