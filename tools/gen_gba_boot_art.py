#!/usr/bin/env python3
"""Generates authentic GBA-style 4-bit anti-aliased alpha masks for
'GAME BUB' (bold italic) and 'By Gem OS' (crisp GBA pink subtitle) into
main/ui/gba_boot_art.hpp, plus optional preview PNGs for visual inspection.
"""

from __future__ import annotations

import argparse
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

FONT_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
FONT_SUB  = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"


def render_italic_letter(ch: str, font_size: int = 164, shear: float = 0.23, stroke: int = 5) -> Image.Image:
    """Render one ultra-bold italic GBA-style uppercase letter at 4x supersampling,
    then downsample to crisp 4-bit alpha mask."""
    font = ImageFont.truetype(FONT_BOLD, font_size)
    # Render onto oversized transparent canvas
    cw, ch_h = 260, 240
    img = Image.new("L", (cw, ch_h), 0)
    draw = ImageDraw.Draw(img)
    draw.text((40, 30), ch, fill=255, font=font, stroke_width=stroke, stroke_fill=255)

    # Apply classic GBA rightward italic shear: x' = x - shear * (y - cy)
    # In PIL AFFINE (a, b, c, d, e, f), src_x = a*x + b*y + c
    sheared = img.transform(
        (cw + 80, ch_h),
        Image.Transform.AFFINE,
        (1.0, shear, -shear * 110.0 + 10.0, 0.0, 1.0, 0.0),
        resample=Image.Resampling.BICUBIC,
    )

    # Crop horizontally tightly to glyph, keep consistent vertical baseline band
    bbox = sheared.getbbox()
    assert bbox is not None
    return sheared


def build_letter_masks() -> tuple[dict[str, tuple[int, int, bytes]], int]:
    """Generate uniform-height 4-bit alpha masks for G, A, M, E, B, U."""
    chars = ["G", "A", "M", "E", "B", "U"]
    raw_imgs = {c: render_italic_letter(c) for c in chars}

    # Find shared vertical bounds across all letters so baselines match 100%
    y_min = min(im.getbbox()[1] for im in raw_imgs.values())
    y_max = max(im.getbbox()[3] for im in raw_imgs.values())
    raw_h = y_max - y_min

    target_h = 42  # Crisp 42 px tall slightly-condensed bold italic letters (authentic GBA ratio)
    scale = target_h / raw_h

    masks: dict[str, tuple[int, int, bytes]] = {}
    for c, im in raw_imgs.items():
        x0, _, x1, _ = im.getbbox()
        crop = im.crop((max(0, x0 - 2), y_min, min(im.width, x1 + 2), y_max))
        tw = max(2, int(round(crop.width * scale * 0.90)))
        if tw & 1:
            tw += 1
        small = crop.resize((tw, target_h), Image.Resampling.LANCZOS)
        px = list(small.getdata())
        packed = bytearray((tw * target_h) // 2)
        for idx in range(0, len(px), 2):
            a0 = min(15, (px[idx] * 15 + 127) // 255)
            a1 = min(15, (px[idx + 1] * 15 + 127) // 255)
            packed[idx // 2] = (a0 << 4) | a1
        masks[c] = (tw, target_h, bytes(packed))
    return masks, target_h


def build_subtitle_mask(text: str = "By Gem OS") -> tuple[int, int, bytes]:
    """Render crisp GBA-style subtitle ('By Gem OS') matching the 'Nintendo' slot proportions."""
    font = ImageFont.truetype(FONT_SUB, 76)
    img = Image.new("L", (900, 140), 0)
    draw = ImageDraw.Draw(img)
    x = 20
    for ch in text:
        draw.text((x, 20), ch, fill=255, font=font, stroke_width=1, stroke_fill=255)
        adv = draw.textlength(ch, font=font)
        x += int(round(adv)) + (3 if ch != " " else 8)
    bbox = img.getbbox()
    assert bbox is not None
    crop = img.crop((max(0, bbox[0] - 2), max(0, bbox[1] - 2), min(img.width, bbox[2] + 2), min(img.height, bbox[3] + 2)))
    target_h = 16
    tw = max(2, int(round(crop.width * (target_h / crop.height))))
    if tw & 1:
        tw += 1
    small = crop.resize((tw, target_h), Image.Resampling.LANCZOS)
    px = list(small.getdata())
    packed = bytearray((tw * target_h) // 2)
    for idx in range(0, len(px), 2):
        a0 = min(15, (px[idx] * 15 + 127) // 255)
        a1 = min(15, (px[idx + 1] * 15 + 127) // 255)
        packed[idx // 2] = (a0 << 4) | a1
    return tw, target_h, bytes(packed)


def unpack_mask(w: int, h: int, packed: bytes) -> list[int]:
    out = [0] * (w * h)
    for i, b in enumerate(packed):
        out[i * 2] = (b >> 4) & 0xF
        out[i * 2 + 1] = b & 0xF
    return out


def render_preview(masks: dict[str, tuple[int, int, bytes]], sub: tuple[int, int, bytes], out_dir: Path) -> None:
    word = "GAME BUB"
    total_w = 0
    xs = []
    for ch in word:
        if ch == " ":
            xs.append(total_w)
            total_w += 16
        else:
            w, _, _ = masks[ch]
            xs.append(total_w)
            total_w += w - 1  # Crisp separation with slight italic optical tuck
    total_w += 1
    x_start = (360 - total_w) // 2
    y_logo = 86

    img = Image.new("RGB", (360, 240), (255, 255, 255))
    pix = img.load()

    def blit_mask(x0: int, y0: int, w: int, h: int, packed: bytes, rgb: tuple[int, int, int]):
        aa = unpack_mask(w, h, packed)
        r1, g1, b1 = rgb
        for py in range(h):
            yy = y0 + py
            if yy < 0 or yy >= 240:
                continue
            for px in range(w):
                xx = x0 + px
                if xx < 0 or xx >= 360:
                    continue
                a = aa[py * w + px]
                if a == 0:
                    continue
                r0, g0, b0 = pix[xx, yy]
                r = (r0 * (15 - a) + r1 * a) // 15
                g = (g0 * (15 - a) + g1 * a) // 15
                b = (b0 * (15 - a) + b1 * a) // 15
                pix[xx, yy] = (r, g, b)

    # Classic GBA Royal Blue (#1E2690)
    for i, ch in enumerate(word):
        if ch == " ":
            continue
        w, h, data = masks[ch]
        blit_mask(x_start + xs[i], y_logo, w, h, data, (30, 38, 144))

    # Classic GBA Magenta-Pink (#EA2674) for "By Gem OS" centered below
    sw, sh, sdata = sub
    blit_mask((360 - sw) // 2, 150, sw, sh, sdata, (234, 38, 116))

    out_dir.mkdir(parents=True, exist_ok=True)
    img.save(out_dir / "gba_boot_final_preview.png")
    print(f"Saved preview -> {out_dir / 'gba_boot_final_preview.png'} (logo_w={total_w}, sub_w={sw})")


def emit_header(masks: dict[str, tuple[int, int, bytes]], sub: tuple[int, int, bytes], out_hdr: Path) -> None:
    lines = [
        "#pragma once",
        "// Auto-generated by tools/gen_gba_boot_art.py — 4-bit anti-aliased alpha masks",
        "// for authentic GBA-style 'GAME BUB' + 'By Gem OS' startup screen.",
        "#include <cstdint>",
        "",
        "namespace gamebub::ui::gba_art {",
        "",
        "struct AlphaMask4 {",
        "    char           ch;",
        "    uint8_t        w;",
        "    uint8_t        h;",
        "    const uint8_t* data; // (w * h) / 2 bytes, high nibble = even px, low nibble = odd px",
        "};",
        "",
    ]

    for ch, (w, h, data) in masks.items():
        lines.append(f"inline constexpr uint8_t kGlyph_{ch}[{len(data)}] = {{")
        for i in range(0, len(data), 16):
            chunk = ", ".join(f"0x{b:02X}" for b in data[i : i + 16])
            lines.append(f"    {chunk},")
        lines.append("};")
        lines.append("")

    lines.append("inline constexpr AlphaMask4 kLetters[6] = {")
    for ch, (w, h, _) in masks.items():
        lines.append(f"    {{ '{ch}', {w}, {h}, kGlyph_{ch} }},")
    lines.append("};")
    lines.append("")

    sw, sh, sdata = sub
    lines.append(f"inline constexpr uint8_t kSubW = {sw};")
    lines.append(f"inline constexpr uint8_t kSubH = {sh};")
    lines.append(f"inline constexpr uint8_t kSubData[{len(sdata)}] = {{")
    for i in range(0, len(sdata), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in sdata[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append("} // namespace gamebub::ui::gba_art")
    lines.append("")

    out_hdr.write_text("\n".join(lines), encoding="utf-8")
    total_bytes = sum(len(d) for _, _, d in masks.values()) + len(sdata)
    print(f"Wrote {out_hdr} ({total_bytes:,} B of 4-bit alpha masks)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--header", type=Path, default=Path("main/ui/gba_boot_art.hpp"))
    ap.add_argument("--preview-dir", type=Path, default=None)
    args = ap.parse_args()

    masks, _ = build_letter_masks()
    sub = build_subtitle_mask("By Gem OS")
    emit_header(masks, sub, args.header)
    if args.preview_dir:
        render_preview(masks, sub, args.preview_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
