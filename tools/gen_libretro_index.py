#!/usr/bin/env python3
"""Generate compact gzipped libretro-thumbnails Named_Boxarts filename indexes for GemOS.

Fetches each system's Named_Boxarts tree from GitHub and writes sorted, newline-separated
boxart stems (without .png) into data/libretro_index/<sys>.txt.gz.

Used as a rate-limit-free CDN mirror fallback when api.github.com returns HTTP 403
(e.g. shared ISP CGNAT / DS-Lite IPv4 addresses).
"""

from __future__ import annotations

import gzip
import json
import os
import urllib.request
from pathlib import Path

SYSTEMS = {
    "gb":   "Nintendo_-_Game_Boy",
    "gbc":  "Nintendo_-_Game_Boy_Color",
    "gba":  "Nintendo_-_Game_Boy_Advance",
    "nes":  "Nintendo_-_Nintendo_Entertainment_System",
    "snes": "Nintendo_-_Super_Nintendo_Entertainment_System",
    "n64":  "Nintendo_-_Nintendo_64",
    "md":   "Sega_-_Mega_Drive_-_Genesis",
}

def main() -> None:
    out_dir = Path(__file__).resolve().parent.parent / "data" / "libretro_index"
    out_dir.mkdir(parents=True, exist_ok=True)
    for short, repo in SYSTEMS.items():
        url = f"https://api.github.com/repos/libretro-thumbnails/{repo}/git/trees/master:Named_Boxarts"
        req = urllib.request.Request(url, headers={
            "User-Agent": "GemOS-IndexGen/1.0",
            "Accept": "application/vnd.github+json",
        })
        with urllib.request.urlopen(req, timeout=30) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        names = []
        for item in data.get("tree", []):
            p = item.get("path", "")
            if p.endswith(".png") and "/" not in p and "\n" not in p:
                names.append(p[:-4])
        names.sort()
        out_path = out_dir / f"{short}.txt.gz"
        raw = ("\n".join(names) + "\n").encode("utf-8")
        with gzip.open(out_path, "wb", compresslevel=9) as gz:
            gz.write(raw)
        print(f"{short:4s}: {len(names):5d} entries -> {out_path.name} ({out_path.stat().st_size:,} B)")

if __name__ == "__main__":
    main()
