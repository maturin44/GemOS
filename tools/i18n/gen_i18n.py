#!/usr/bin/env python3
"""GEM OS multi-script i18n table & Unicode bitmap glyph atlas generator.

Scans main/ for TR/TRW/TRF/TRN/TRNW English literals, validates translations in
tools/i18n/<lang>.json (UTF-8), shapes Devanagari words via Pillow+Raqm/HarfBuzz
and rasterizes CJK/Korean/Unicode glyphs at 12-13px mono, checks exact rendered
pixel widths against TRW budgets, and emits:
  - main/ui/i18n_table.inc
  - main/ui/font_unicode.inc
  - tools/i18n/en.json

Usage:
  ~/fpga-tools/venv/bin/python tools/i18n/gen_i18n.py           # regenerate tables
  ~/fpga-tools/venv/bin/python tools/i18n/gen_i18n.py --report  # show missing/invalid keys
  ~/fpga-tools/venv/bin/python tools/i18n/gen_i18n.py --check   # exit 1 if any missing/invalid
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from PIL import Image, ImageDraw, ImageFont, features

ROOT_DIR = Path(__file__).resolve().parent.parent.parent
MAIN_DIR = ROOT_DIR / "main"
I18N_DIR = ROOT_DIR / "tools" / "i18n"

# Order MUST match enum class gamebub::i18n::Lang in main/ui/i18n.hpp
LANGS: List[Tuple[str, str, str]] = [
    # (code, short_code, native_name)
    ("en", "EN", "English"),
    ("de", "DE", "Deutsch"),
    ("es", "ES", "Español"),
    ("fr", "FR", "Français"),
    ("it", "IT", "Italiano"),
    ("pt", "PT", "Português"),
    ("zh", "ZH", "简体中文"),
    ("ja", "JA", "日本語"),
    ("ko", "KO", "한국어"),
    ("hi", "HI", "हिन्दी"),
]
TRANS_LANGS = LANGS[1:]

# Font paths (Ubuntu 24.04 + fonts-noto-core + fonts-noto-cjk + fonts-wqy-zenhei)
FONT_WQY_TTC   = "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc"
FONT_CJK_TTC   = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
FONT_DEVA_NOTO = "/usr/share/fonts/truetype/noto/NotoSansDevanagari-Regular.ttf"
FONT_DEJAVU    = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"

# Macro extraction regex: TR / TRN / TRW / TRNW / TRF
MACRO_RE = re.compile(
    r'\b(TRF|TRNW|TRW|TRN|TR)\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)(?:,\s*(\d+)\s*\))?'
)
STR_LIT_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')
PRINTF_SPEC_RE = re.compile(
    r'%(?:%|[-+0 #]*(?:\d+|\*)?(?:\.(?:\d+|\*))?(?:hh|h|ll|l|z|t|j)?[diuoxXfFeEgGaAcspn])'
)
DEVA_WORD_RE = re.compile(r'[\u0900-\u097F\u200C\u200D]+')

PUA_DEVA_BASE = 0xE000
PUA_JA_BASE   = 0xF000


def unescape_c_string(s: str) -> str:
    out: List[str] = []
    i = 0
    n = len(s)
    while i < n:
        if s[i] == "\\" and i + 1 < n:
            c = s[i + 1]
            if c == "n":   out.append("\n"); i += 2
            elif c == "r": out.append("\r"); i += 2
            elif c == "t": out.append("\t"); i += 2
            elif c == '"': out.append('"');  i += 2
            elif c == "\\": out.append("\\"); i += 2
            elif c == "'": out.append("'");  i += 2
            else:          out.append(c);    i += 2
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def extract_keys() -> Dict[str, dict]:
    entries: Dict[str, dict] = {}
    for dirpath, _, filenames in os.walk(MAIN_DIR):
        for fn in sorted(filenames):
            if not fn.endswith((".cpp", ".hpp", ".h")):
                continue
            if fn in ("i18n.hpp", "i18n.cpp", "i18n_table.inc", "font8x8.hpp",
                      "font_unicode.hpp", "font_unicode.cpp", "font_unicode.inc"):
                continue
            fpath = Path(dirpath) / fn
            rel = fpath.relative_to(ROOT_DIR).as_posix()
            text = fpath.read_text(encoding="utf-8", errors="replace")
            lines = text.splitlines()
            for m in MACRO_RE.finditer(text):
                macro = m.group(1)
                raw_lits = m.group(2)
                budget_s = m.group(3)
                parts = STR_LIT_RE.findall(raw_lits)
                if not parts:
                    continue
                key = "".join(unescape_c_string(p) for p in parts)
                if not key:
                    continue
                line_no = text.count("\n", 0, m.start()) + 1
                ctx_line = lines[line_no - 1].strip() if 0 <= line_no - 1 < len(lines) else ""
                ent = entries.setdefault(key, {"en": key, "refs": [], "context": ctx_line})
                ref = f"{rel}:{line_no}"
                if ref not in ent["refs"]:
                    ent["refs"].append(ref)
                if macro in ("TRW", "TRNW") and budget_s is not None:
                    b = int(budget_s)
                    ent["max_chars"] = min(b, ent.get("max_chars", b))
    return entries


def printf_specs(s: str) -> List[str]:
    return [m.group(0) for m in PRINTF_SPEC_RE.finditer(s) if m.group(0) != "%%"]


class GlyphAtlas:
    def __init__(self) -> None:
        if not features.check("raqm"):
            raise RuntimeError("Pillow lacks libraqm/HarfBuzz support; run with ~/fpga-tools/venv/bin/python")
        self.f_zh = ImageFont.truetype(FONT_WQY_TTC, 12, index=2)     # WenQuanYi Zen Hei Sharp
        self.f_zh_fb = ImageFont.truetype(FONT_CJK_TTC, 12, index=2)  # Noto Sans CJK SC fallback
        self.f_ja = ImageFont.truetype(FONT_CJK_TTC, 12, index=0)     # Noto Sans CJK JP
        self.f_ko = ImageFont.truetype(FONT_CJK_TTC, 12, index=1)     # Noto Sans CJK KR
        self.f_hi = ImageFont.truetype(FONT_DEVA_NOTO, 13, index=0)   # Noto Sans Devanagari
        self.f_fb = ImageFont.truetype(FONT_DEJAVU, 12, index=0)      # Generic fallback

        # cp -> (w, h, y_off, advance, packed_bytes)
        self.glyphs: Dict[int, Tuple[int, int, int, int, bytes]] = {}
        self.deva_pua: Dict[str, int] = {}
        self.ja_han_pua: Dict[int, int] = {}
        self.zh_claimed: set[int] = set()

    def _rasterize_mono(self, text: str, font: ImageFont.FreeTypeFont,
                        baseline_off: int, min_gap: int = 0) -> Optional[Tuple[int, int, int, int, bytes]]:
        canvas_w = max(64, len(text) * 28 + 32)
        canvas_h = 40
        base_x, base_y = 8, 24
        img = Image.new("1", (canvas_w, canvas_h), 0)
        dr = ImageDraw.Draw(img)
        dr.fontmode = "1"
        dr.text((base_x, base_y), text, font=font, fill=1, anchor="ls")
        bb = img.getbbox()
        if not bb:
            return None
        x0, y0, x1, y1 = bb
        w = x1 - x0
        h = y1 - y0
        if w <= 0 or h <= 0 or w > 255 or h > 32:
            return None
        y_off = baseline_off + (y0 - base_y)
        # Clamp y_off to int8 range
        y_off = max(-128, min(127, y_off))
        # Compute advance: keep natural font advance, ensure no overlap with next glyph
        font_adv = int(round(font.getlength(text)))
        right_extent = max(w, x1 - base_x)
        advance = max(font_adv, right_extent + min_gap)
        advance = max(1, min(255, advance))

        stride = (w + 7) // 8
        buf = bytearray(stride * h)
        px_acc = img.load()
        for r in range(h):
            row_off = r * stride
            for c in range(w):
                if px_acc[x0 + c, y0 + r]:
                    buf[row_off + (c >> 3)] |= (1 << (c & 7))
        return (w, h, y_off, advance, bytes(buf))

    def ensure_deva_word(self, word: str) -> int:
        if word in self.deva_pua:
            return self.deva_pua[word]
        cp = PUA_DEVA_BASE + len(self.deva_pua)
        if cp >= PUA_JA_BASE:
            raise RuntimeError("Exceeded Devanagari PUA glyph budget")
        g = self._rasterize_mono(word, self.f_hi, baseline_off=8, min_gap=1)
        if g is None:
            raise RuntimeError(f"Failed to rasterize Devanagari word: {word!r}")
        self.deva_pua[word] = cp
        self.glyphs[cp] = g
        return cp

    def ensure_char(self, ch: str, lang_code: str) -> str:
        ocp = ord(ch)
        if ocp < 0x100:
            return ch
        if lang_code == "zh":
            self.zh_claimed.add(ocp)
            if ocp not in self.glyphs:
                g = self._rasterize_mono(ch, self.f_zh, baseline_off=9, min_gap=0)
                if g is None:
                    g = self._rasterize_mono(ch, self.f_zh_fb, baseline_off=9, min_gap=0)
                if g is None:
                    g = self._rasterize_mono(ch, self.f_fb, baseline_off=9, min_gap=0)
                if g is None:
                    raise RuntimeError(f"Failed to rasterize ZH char U+{ocp:04X} ({ch!r})")
                self.glyphs[ocp] = g
            return ch
        if lang_code == "ja":
            # If Han character is also used by ZH, give JA its own authentic Noto JP glyph via PUA
            is_han = (0x4E00 <= ocp <= 0x9FFF) or (0x3400 <= ocp <= 0x4DBF)
            if is_han and ocp in self.zh_claimed:
                if ocp in self.ja_han_pua:
                    return chr(self.ja_han_pua[ocp])
                g_ja = self._rasterize_mono(ch, self.f_ja, baseline_off=9, min_gap=0)
                if g_ja is None:
                    return ch
                if g_ja == self.glyphs.get(ocp):
                    return ch
                pua = PUA_JA_BASE + len(self.ja_han_pua)
                self.ja_han_pua[ocp] = pua
                self.glyphs[pua] = g_ja
                return chr(pua)
            if ocp not in self.glyphs:
                g = self._rasterize_mono(ch, self.f_ja, baseline_off=9, min_gap=0)
                if g is None:
                    g = self._rasterize_mono(ch, self.f_fb, baseline_off=9, min_gap=0)
                if g is None:
                    raise RuntimeError(f"Failed to rasterize JA char U+{ocp:04X} ({ch!r})")
                self.glyphs[ocp] = g
            return ch
        if lang_code == "ko":
            if ocp not in self.glyphs:
                g = self._rasterize_mono(ch, self.f_ko, baseline_off=9, min_gap=0)
                if g is None:
                    g = self._rasterize_mono(ch, self.f_fb, baseline_off=9, min_gap=0)
                if g is None:
                    raise RuntimeError(f"Failed to rasterize KO char U+{ocp:04X} ({ch!r})")
                self.glyphs[ocp] = g
            return ch
        # Other languages / symbols (e.g. accented Latin-ext, symbols)
        if ocp not in self.glyphs:
            g = self._rasterize_mono(ch, self.f_fb, baseline_off=8, min_gap=1)
            if g is None:
                g = self._rasterize_mono(ch, self.f_ja, baseline_off=9, min_gap=0)
            if g is None:
                raise RuntimeError(f"Failed to rasterize char U+{ocp:04X} ({ch!r})")
            self.glyphs[ocp] = g
        return ch

    def compile_string(self, s: str, lang_code: str) -> str:
        # First shape any Devanagari runs into PUA word codepoints
        if DEVA_WORD_RE.search(s):
            def repl(m: re.Match) -> str:
                return chr(self.ensure_deva_word(m.group(0)))
            s = DEVA_WORD_RE.sub(repl, s)
        out: List[str] = []
        for ch in s:
            ocp = ord(ch)
            if PUA_DEVA_BASE <= ocp < PUA_JA_BASE:
                out.append(ch)
            elif ocp < 0x100:
                out.append(ch)
            else:
                out.append(self.ensure_char(ch, lang_code))
        return "".join(out)

    def measure_compiled_px(self, compiled: str) -> int:
        px = 0
        for ch in compiled:
            ocp = ord(ch)
            if ocp < 0x100:
                px += 8
            else:
                g = self.glyphs.get(ocp)
                px += g[3] if g else 8
        return px


def c_escape_utf8(s: str) -> str:
    raw = s.encode("utf-8")
    out: List[str] = ['"']
    prev_octal = False
    for b in raw:
        if b == 0x22:   out.append('\\"'); prev_octal = False
        elif b == 0x5C: out.append('\\\\'); prev_octal = False
        elif b == 0x0A: out.append('\\n'); prev_octal = False
        elif b == 0x0D: out.append('\\r'); prev_octal = False
        elif b == 0x09: out.append('\\t'); prev_octal = False
        elif 0x20 <= b <= 0x7E:
            # Break string literal if digit follows an octal escape
            if prev_octal and (0x30 <= b <= 0x37):
                out.append('""')
            out.append(chr(b))
            prev_octal = False
        else:
            out.append(f"\\{b:03o}")
            prev_octal = True
    out.append('"')
    return "".join(out)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--report", action="store_true", help="List missing/invalid entries per language")
    ap.add_argument("--check", action="store_true", help="Exit 1 if any translation is missing or invalid")
    args = ap.parse_args()

    I18N_DIR.mkdir(parents=True, exist_ok=True)
    entries = extract_keys()

    budgets_path = I18N_DIR / "budgets.json"
    extra_budgets: Dict[str, int] = {}
    if budgets_path.exists():
        extra_budgets = json.loads(budgets_path.read_text(encoding="utf-8"))

    budgets: Dict[str, int] = {}
    for k, ent in entries.items():
        if k in extra_budgets:
            b = int(extra_budgets[k])
            ent["max_chars"] = min(b, ent.get("max_chars", b))
        if "max_chars" in ent:
            budgets[k] = ent["max_chars"]

    # Write tools/i18n/en.json sorted alphabetically by key
    en_list = [entries[k] for k in sorted(entries.keys())]
    (I18N_DIR / "en.json").write_text(
        json.dumps(en_list, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )

    atlas = GlyphAtlas()

    # Compile native names first (ZH before JA so ZH claims shared Han, JA gets authentic Noto JP PUA if needed)
    compiled_native: Dict[str, str] = {}
    for code, _, native in LANGS:
        compiled_native[code] = atlas.compile_string(native, code)

    # Load and validate translations (process zh before ja for deterministic shared-Han handling)
    lang_dicts: Dict[str, Dict[str, str]] = {}
    for code, _, _ in TRANS_LANGS:
        p = I18N_DIR / f"{code}.json"
        if p.exists():
            lang_dicts[code] = json.loads(p.read_text(encoding="utf-8"))
        else:
            lang_dicts[code] = {}

    compiled_table: Dict[str, Dict[str, Optional[str]]] = {k: {} for k in entries}
    missing_by_lang: Dict[str, List[str]] = {c: [] for c, _, _ in TRANS_LANGS}
    invalid_by_lang: Dict[str, List[Tuple[str, str]]] = {c: [] for c, _, _ in TRANS_LANGS}

    sorted_keys = sorted(entries.keys(), key=lambda s: s.encode("utf-8"))
    # Ensure zh is compiled before ja
    process_order = [c for c, _, _ in TRANS_LANGS if c != "ja"] + ["ja"]

    for code in process_order:
        tr_map = lang_dicts[code]
        for k in sorted_keys:
            t = tr_map.get(k)
            if t is None or t == "":
                missing_by_lang[code].append(k)
                compiled_table[k][code] = None
                continue

            why: Optional[str] = None
            # Check printf specifiers
            if printf_specs(k) != printf_specs(t):
                why = f"printf specs differ: en={printf_specs(k)} vs {code}={printf_specs(t)}"
            # Check < ... > delimiters used by renderer arrow styling
            elif k.startswith("< ") and not t.startswith("< "):
                why = "missing leading '< '"
            elif k.endswith(" >") and not t.endswith(" >"):
                why = "missing trailing ' >'"
            elif k.startswith("<") and k.endswith(">") and not (t.startswith("<") and t.endswith(">")):
                why = "missing '<...>' delimiters"

            compiled_s: Optional[str] = None
            if not why:
                try:
                    compiled_s = atlas.compile_string(t, code)
                except Exception as exc:
                    why = str(exc)

            if not why and compiled_s is not None and k in budgets:
                max_px = budgets[k] * 8
                # Only enforce direct rendered pixel width on non-printf strings (printf specs expand at runtime)
                if not printf_specs(k):
                    px = atlas.measure_compiled_px(compiled_s)
                    if px > max_px:
                        why = f"too wide ({px}px > {max_px}px [{budgets[k]} cols]): {t!r}"

            if why:
                invalid_by_lang[code].append((k, why))
                compiled_table[k][code] = None
            else:
                compiled_table[k][code] = compiled_s

    # Emit main/ui/i18n_table.inc
    inc_lines: List[str] = [
        "// Auto-generated by tools/i18n/gen_i18n.py — DO NOT EDIT BY HAND.",
        f"static constexpr int kNumTranslated = {len(TRANS_LANGS)};",
        "",
        "static constexpr const char* kNativeNames[] = {",
    ]
    for code, _, native in LANGS:
        inc_lines.append(f"    {c_escape_utf8(compiled_native[code])}, // {code}: {native}")
    inc_lines.append("};")
    inc_lines.append("")
    inc_lines.append("static constexpr const char* kLangCodes[] = {")
    inc_lines.append("    " + ", ".join(f'"{short}"' for _, short, _ in LANGS))
    inc_lines.append("};")
    inc_lines.append("")
    inc_lines.append("struct Entry {")
    inc_lines.append("    const char* en;")
    inc_lines.append("    const char* t[kNumTranslated];")
    inc_lines.append("};")
    inc_lines.append("")
    inc_lines.append("static constexpr Entry kEntries[] = {")
    if not sorted_keys:
        nulls = ", ".join(["nullptr"] * len(TRANS_LANGS))
        inc_lines.append(f'    {{"", {{{nulls}}}}},')
    else:
        for k in sorted_keys:
            vals = []
            for code, _, _ in TRANS_LANGS:
                cs = compiled_table[k].get(code)
                vals.append(c_escape_utf8(cs) if cs is not None else "nullptr")
            inc_lines.append(f"    {{{c_escape_utf8(k)}, {{{', '.join(vals)}}}}},")
    inc_lines.append("};")
    inc_lines.append(f"static constexpr size_t kEntryCount = {len(sorted_keys)};")
    inc_lines.append("")
    (MAIN_DIR / "ui" / "i18n_table.inc").write_text("\n".join(inc_lines), encoding="utf-8")

    # Emit main/ui/font_unicode.inc
    sorted_cps = sorted(atlas.glyphs.keys())
    bitmap_blob = bytearray()
    glyph_records: List[str] = []
    for cp in sorted_cps:
        w, h, y_off, adv, bdata = atlas.glyphs[cp]
        off = len(bitmap_blob)
        bitmap_blob.extend(bdata)
        glyph_records.append(f"    {{0x{cp:04X}u, {off}u, {w}u, {h}u, {y_off}, {adv}u}},")

    if not bitmap_blob:
        bitmap_blob.append(0)

    font_lines: List[str] = [
        "// Auto-generated by tools/i18n/gen_i18n.py — DO NOT EDIT BY HAND.",
        f"// Glyphs: {len(sorted_cps)} (Devanagari words: {len(atlas.deva_pua)}, JA overrides: {len(atlas.ja_han_pua)}), "
        f"bitmap bytes: {len(bitmap_blob)}",
        "",
        "static constexpr uint8_t kUnicodeBitmaps[] = {",
    ]
    for i in range(0, len(bitmap_blob), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in bitmap_blob[i:i + 16])
        font_lines.append(f"    {chunk},")
    font_lines.append("};")
    font_lines.append("")
    font_lines.append("static constexpr UnicodeGlyph kUnicodeGlyphs[] = {")
    if glyph_records:
        font_lines.extend(glyph_records)
    else:
        font_lines.append("    {0u, 0u, 0u, 0u, 0, 8u},")
    font_lines.append("};")
    font_lines.append(f"static constexpr size_t kUnicodeGlyphCount = {len(sorted_cps)};")
    font_lines.append("")
    (MAIN_DIR / "ui" / "font_unicode.inc").write_text("\n".join(font_lines), encoding="utf-8")

    # Summary
    total_missing = sum(len(v) for v in missing_by_lang.values())
    total_invalid = sum(len(v) for v in invalid_by_lang.values())
    print(f"i18n: {len(sorted_keys)} keys, {len(sorted_cps)} Unicode glyphs "
          f"({len(bitmap_blob):,} B bitmaps, {len(sorted_cps)*12:,} B index)")
    for code, _, _ in TRANS_LANGS:
        m = len(missing_by_lang[code])
        inv = len(invalid_by_lang[code])
        ok = len(sorted_keys) - m - inv
        print(f"  {code}: {ok}/{len(sorted_keys)} ok, {m} missing, {inv} invalid")
        if args.report:
            for k, why in invalid_by_lang[code]:
                print(f"    INVALID [{code}] {k!r}: {why}")
            for k in missing_by_lang[code][:30]:
                print(f"    MISSING [{code}] {k!r}")
            if len(missing_by_lang[code]) > 30:
                print(f"    ... and {len(missing_by_lang[code]) - 30} more missing")

    if args.check and (total_missing > 0 or total_invalid > 0):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
