#!/usr/bin/env python3
"""Generate compact per-system LaunchBox Games Database box art indexes for GemOS.

Reads LaunchBox's official public daily bulk export:
  https://gamesdb.launchbox-app.com/Metadata.zip

Emits compact gzipped TSV files under data/launchbox_index/<sys>.tsv.gz:
  <GameTitle>\t<PrimaryFileName>[|<FallbackPngFileName>]

No images are stored or redistributed in this repository; GemOS downloads
individual images on demand directly from https://images.launchbox-app.com/<FileName>
only when libretro-thumbnails has no matching box art.
"""

from __future__ import annotations

import argparse
import collections
import gzip
import os
import tempfile
import urllib.request
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path

METADATA_URL = "https://gamesdb.launchbox-app.com/Metadata.zip"

TARGET_PLATFORMS = {
    "Nintendo Game Boy": "gb",
    "Nintendo Game Boy Color": "gbc",
    "Nintendo Game Boy Advance": "gba",
    "Nintendo Entertainment System": "nes",
    "Super Nintendo Entertainment System": "snes",
    "Nintendo 64": "n64",
    "Sega Genesis": "md",
}

IMAGE_TYPE_RANK = {
    "Box - Front": 0,
    "Box - Front - Reconstructed": 1,
    "Fanart - Box - Front": 2,
    "Box - 3D": 3,
    "Cart - Front": 4,
    "Screenshot - Game Title": 5,
}

REGION_RANK = {
    "North America": 0,
    "United States": 0,
    "World": 1,
    "": 2,
    "Europe": 3,
    "United Kingdom": 3,
    "Australia": 4,
    "Japan": 5,
}


def clean_ws(text: str | None) -> str:
    return " ".join((text or "").replace("\t", " ").replace("|", " ").split())


def is_valid_filename(fn: str) -> bool:
    if not fn or len(fn) > 96:
        return False
    low = fn.lower()
    if not (low.endswith(".png") or low.endswith(".jpg") or low.endswith(".jpeg")):
        return False
    for ch in fn:
        if not (ch.isalnum() or ch in "._-"):
            return False
    return True


def is_png(fn: str) -> bool:
    return fn.lower().endswith(".png")


def build_indexes(zip_path: Path, out_dir: Path) -> None:
    games: dict[str, tuple[str, str]] = {}
    alts: dict[str, list[str]] = collections.defaultdict(list)
    best_any: dict[str, tuple[int, int, int, str]] = {}
    best_png: dict[str, tuple[int, int, str]] = {}

    with zipfile.ZipFile(zip_path, "r") as zf:
        with zf.open("Metadata.xml") as meta_fp:
            for _, elem in ET.iterparse(meta_fp, events=("end",)):
                tag = elem.tag
                if tag == "Game":
                    plat = (elem.findtext("Platform") or "").strip()
                    sys_key = TARGET_PLATFORMS.get(plat)
                    if sys_key:
                        dbid = (elem.findtext("DatabaseID") or "").strip()
                        name = clean_ws(elem.findtext("Name"))
                        if dbid and name:
                            games[dbid] = (sys_key, name)
                    elem.clear()
                elif tag == "GameAlternateName":
                    dbid = (elem.findtext("DatabaseID") or "").strip()
                    if dbid in games:
                        alt = clean_ws(elem.findtext("AlternateName"))
                        if alt:
                            alts[dbid].append(alt)
                    elem.clear()
                elif tag == "GameImage":
                    dbid = (elem.findtext("DatabaseID") or "").strip()
                    if dbid in games:
                        itype = (elem.findtext("Type") or "").strip()
                        trank = IMAGE_TYPE_RANK.get(itype)
                        if trank is not None:
                            fn = (elem.findtext("FileName") or "").strip()
                            if is_valid_filename(fn):
                                reg = (elem.findtext("Region") or "").strip()
                                rrank = REGION_RANK.get(reg, 6)
                                # Prefer PNG over JPEG at identical (type, region) rank
                                fmt_rank = 0 if is_png(fn) else 1
                                cand = (trank, rrank, fmt_rank, fn)
                                prev = best_any.get(dbid)
                                if prev is None or cand < prev:
                                    best_any[dbid] = cand
                                if is_png(fn):
                                    pcand = (trank, rrank, fn)
                                    pprev = best_png.get(dbid)
                                    if pprev is None or pcand < pprev:
                                        best_png[dbid] = pcand
                    elem.clear()

    by_sys: dict[str, dict[str, str]] = collections.defaultdict(dict)

    # First pass: canonical game names take precedence over alternate aliases
    for dbid, (sys_key, name) in games.items():
        if dbid not in best_any:
            continue
        primary = best_any[dbid][3]
        val = primary
        if not is_png(primary) and dbid in best_png:
            fallback_png = best_png[dbid][2]
            if fallback_png != primary:
                val = f"{primary}|{fallback_png}"
        by_sys[sys_key].setdefault(name, val)

    # Second pass: alternate names for games that have artwork
    for dbid, (sys_key, name) in games.items():
        if dbid not in best_any:
            continue
        val = by_sys[sys_key].get(name)
        if not val:
            continue
        for alt in alts.get(dbid, []):
            if alt and alt != name:
                by_sys[sys_key].setdefault(alt, val)

    out_dir.mkdir(parents=True, exist_ok=True)
    total_gz = 0
    for sys_key in ("gb", "gbc", "gba", "nes", "snes", "n64", "md"):
        rows = sorted(by_sys[sys_key].items(), key=lambda kv: kv[0].casefold())
        raw = ("\n".join(f"{title}\t{files}" for title, files in rows) + "\n").encode("utf-8")
        out_path = out_dir / f"{sys_key}.tsv.gz"
        with gzip.GzipFile(filename="", mode="wb", fileobj=open(out_path, "wb"), compresslevel=9, mtime=0) as gz:
            gz.write(raw)
        gz_size = out_path.stat().st_size
        total_gz += gz_size
        print(f"  {sys_key:4s}: {len(rows):5d} titles | raw={len(raw):7d} B | gz={gz_size:7d} B -> {out_path}")
    print(f"Total compressed index size: {total_gz:,} bytes")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--metadata-zip",
        type=Path,
        default=None,
        help="Path to an existing LaunchBox Metadata.zip (downloads latest if omitted)",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "data" / "launchbox_index",
        help="Output directory for <sys>.tsv.gz files",
    )
    args = parser.parse_args()

    if args.metadata_zip is not None:
        build_indexes(args.metadata_zip, args.out_dir)
        return

    with tempfile.TemporaryDirectory() as tmp:
        zip_path = Path(tmp) / "Metadata.zip"
        print(f"Downloading {METADATA_URL} ...")
        req = urllib.request.Request(METADATA_URL, headers={"User-Agent": "GemOS-IndexBuilder/1.0"})
        with urllib.request.urlopen(req, timeout=120) as resp, open(zip_path, "wb") as dst:
            while True:
                chunk = resp.read(256 * 1024)
                if not chunk:
                    break
                dst.write(chunk)
        build_indexes(zip_path, args.out_dir)


if __name__ == "__main__":
    main()
