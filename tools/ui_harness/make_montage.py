#!/home/antigravity/fpga-tools/venv/bin/python
"""
GEM OS UI Harness Contact-Sheet (Montage) Generator.

Stitches rendered 360x240 screenshots from tools/ui_harness/out/png/<theme>/<lang>/<screen>.png
into labeled contact sheets for rapid visual inspection across languages, themes, or screens.
"""

import argparse
import math
import os
import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

LANG_ORDER = ["en", "de", "es", "fr", "it", "pt", "zh", "ja", "ko", "hi"]
LANG_NAMES = {
    "en": "EN (English)",
    "de": "DE (Deutsch)",
    "es": "ES (Espanol)",
    "fr": "FR (Francais)",
    "it": "IT (Italiano)",
    "pt": "PT (Portugues)",
    "zh": "ZH (Chinese)",
    "ja": "JA (Japanese)",
    "ko": "KO (Korean)",
    "hi": "HI (Hindi)",
}
THEME_ORDER = [
    "synthwave", "mascot", "light", "dark", "dmg", "sfc",
    "atomic", "indigo", "pipboy", "amber", "quest", "sakura", "arcade",
]


def load_font(size: int):
    candidates = [
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Bold.ttf",
    ]
    for p in candidates:
        if os.path.exists(p):
            try:
                return ImageFont.truetype(p, size)
            except OSError:
                pass
    return ImageFont.load_default()


def build_contact_sheet(tiles, title: str, cols: int, scale: int, out_path: Path):
    """
    tiles: list of (label: str, img_path: Path)
    """
    if not tiles:
        return False

    tile_w = 360 * scale
    tile_h = 240 * scale
    pad = 10
    label_h = 22
    header_h = 34

    n = len(tiles)
    cols = max(1, min(cols, n))
    rows = math.ceil(n / cols)

    sheet_w = pad + cols * (tile_w + pad)
    sheet_h = header_h + pad + rows * (tile_h + label_h + pad)

    canvas = Image.new("RGB", (sheet_w, sheet_h), (16, 18, 26))
    draw = ImageDraw.Draw(canvas)
    title_font = load_font(16)
    label_font = load_font(13)

    # Top title banner
    draw.rectangle([0, 0, sheet_w, header_h], fill=(24, 28, 42))
    draw.line([0, header_h - 1, sheet_w, header_h - 1], fill=(70, 140, 210))
    draw.text((pad, 8), title, fill=(235, 242, 255), font=title_font)

    for idx, (label, img_path) in enumerate(tiles):
        r = idx // cols
        c = idx % cols
        x0 = pad + c * (tile_w + pad)
        y0 = header_h + pad + r * (tile_h + label_h + pad)

        # Label pill
        draw.rectangle([x0, y0, x0 + tile_w - 1, y0 + label_h - 1], fill=(32, 38, 56))
        draw.text((x0 + 6, y0 + 4), label, fill=(220, 232, 255), font=label_font)

        # Tile image
        try:
            with Image.open(img_path) as im:
                im_rgb = im.convert("RGB")
                if scale != 1 or im_rgb.size != (tile_w, tile_h):
                    im_rgb = im_rgb.resize((tile_w, tile_h), Image.Resampling.NEAREST)
                canvas.paste(im_rgb, (x0, y0 + label_h))
        except OSError as exc:
            draw.rectangle([x0, y0 + label_h, x0 + tile_w - 1, y0 + label_h + tile_h - 1],
                           fill=(60, 20, 20))
            draw.text((x0 + 8, y0 + label_h + 8), f"ERR: {exc}", fill=(255, 180, 180), font=label_font)

        # Crisp border around tile
        draw.rectangle(
            [x0 - 1, y0 - 1, x0 + tile_w, y0 + label_h + tile_h],
            outline=(68, 78, 104),
        )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    canvas.save(out_path, optimize=True)
    return True


def sort_by_order(items, order):
    rank = {name: i for i, name in enumerate(order)}
    return sorted(items, key=lambda x: (rank.get(x, 999), x))


def main():
    script_dir = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description="Generate GEM OS UI harness contact sheets")
    parser.add_argument("--in", dest="in_dir", default=str(script_dir / "out" / "png"),
                        help="Input PNG root dir (<dir>/<theme>/<lang>/<screen>.png)")
    parser.add_argument("--out", dest="out_dir", default=str(script_dir / "out" / "montage"),
                        help="Output directory for stitched montage PNGs")
    parser.add_argument("--mode", choices=["langs", "themes", "screens", "all"], default="langs",
                        help="Stitch across languages per screen, themes per screen, or all screens")
    parser.add_argument("--theme", default="all",
                        help="Theme slug (or 'all' for all present themes)")
    parser.add_argument("--lang", default="en",
                        help="Language code for themes/screens modes (or 'all')")
    parser.add_argument("--screens", default="all",
                        help="Comma-separated screen names (or 'all')")
    parser.add_argument("--cols", type=int, default=0,
                        help="Columns per grid (0 = auto: 5 for langs/themes, 6 for screens)")
    parser.add_argument("--scale", type=int, choices=[1, 2], default=1,
                        help="Nearest-neighbor pixel scale factor (1 or 2)")
    args = parser.parse_args()

    in_root = Path(args.in_dir)
    out_root = Path(args.out_dir)
    if not in_root.is_dir():
        print(f"ERROR: Input PNG directory does not exist: {in_root}", file=sys.stderr)
        return 1

    avail_themes = sort_by_order(
        [d.name for d in in_root.iterdir() if d.is_dir()],
        THEME_ORDER,
    )
    if not avail_themes:
        print(f"ERROR: No theme directories found under {in_root}", file=sys.stderr)
        return 1

    sel_themes = avail_themes if args.theme.lower() == "all" else [
        t.strip() for t in args.theme.split(",") if t.strip()
    ]
    sel_screens_filter = None if args.screens.lower() == "all" else {
        s.strip() for s in args.screens.split(",") if s.strip()
    }

    modes = ["langs", "themes", "screens"] if args.mode == "all" else [args.mode]
    written = 0

    if "langs" in modes:
        cols = args.cols if args.cols > 0 else 5
        for theme in sel_themes:
            tdir = in_root / theme
            if not tdir.is_dir():
                continue
            langs = sort_by_order([d.name for d in tdir.iterdir() if d.is_dir()], LANG_ORDER)
            if not langs:
                continue
            screen_set = set()
            for l in langs:
                for p in (tdir / l).glob("*.png"):
                    screen_set.add(p.stem)
            screens = sorted(screen_set)
            if sel_screens_filter is not None:
                screens = [s for s in screens if s in sel_screens_filter]

            for scr in screens:
                tiles = []
                for l in langs:
                    p = tdir / l / f"{scr}.png"
                    if p.is_file():
                        tiles.append((LANG_NAMES.get(l, l.upper()), p))
                if tiles:
                    out_file = out_root / f"langs_{theme}_{scr}.png"
                    if build_contact_sheet(
                        tiles,
                        f"GEM OS — Screen: {scr}  |  Theme: {theme}  |  {len(tiles)} language(s)",
                        cols,
                        args.scale,
                        out_file,
                    ):
                        written += 1

    if "themes" in modes:
        cols = args.cols if args.cols > 0 else 5
        first_t = in_root / avail_themes[0]
        avail_langs = sort_by_order([d.name for d in first_t.iterdir() if d.is_dir()], LANG_ORDER)
        sel_langs = avail_langs if args.lang.lower() == "all" else [
            l.strip() for l in args.lang.split(",") if l.strip()
        ]
        for lang in sel_langs:
            screen_set = set()
            for t in sel_themes:
                ldir = in_root / t / lang
                if ldir.is_dir():
                    for p in ldir.glob("*.png"):
                        screen_set.add(p.stem)
            screens = sorted(screen_set)
            if sel_screens_filter is not None:
                screens = [s for s in screens if s in sel_screens_filter]

            for scr in screens:
                tiles = []
                for t in sel_themes:
                    p = in_root / t / lang / f"{scr}.png"
                    if p.is_file():
                        tiles.append((t, p))
                if tiles:
                    out_file = out_root / f"themes_{lang}_{scr}.png"
                    if build_contact_sheet(
                        tiles,
                        f"GEM OS — Screen: {scr}  |  Lang: {LANG_NAMES.get(lang, lang.upper())}  |  {len(tiles)} theme(s)",
                        cols,
                        args.scale,
                        out_file,
                    ):
                        written += 1

    if "screens" in modes:
        cols = args.cols if args.cols > 0 else 6
        for theme in sel_themes:
            tdir = in_root / theme
            if not tdir.is_dir():
                continue
            avail_langs = sort_by_order([d.name for d in tdir.iterdir() if d.is_dir()], LANG_ORDER)
            sel_langs = avail_langs if args.lang.lower() == "all" else [
                l.strip() for l in args.lang.split(",") if l.strip()
            ]
            for lang in sel_langs:
                ldir = tdir / lang
                if not ldir.is_dir():
                    continue
                pngs = sorted(ldir.glob("*.png"))
                if sel_screens_filter is not None:
                    pngs = [p for p in pngs if p.stem in sel_screens_filter]
                tiles = [(p.stem, p) for p in pngs]
                if tiles:
                    out_file = out_root / f"screens_{theme}_{lang}.png"
                    if build_contact_sheet(
                        tiles,
                        f"GEM OS — All Screens ({len(tiles)})  |  Theme: {theme}  |  Lang: {LANG_NAMES.get(lang, lang.upper())}",
                        cols,
                        args.scale,
                        out_file,
                    ):
                        written += 1

    print(f"[make_montage] Wrote {written} contact sheet(s) -> {out_root}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
