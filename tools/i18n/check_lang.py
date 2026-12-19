#!/usr/bin/env python3
"""Read-only single-language translation validator (safe for parallel translation runs).

Checks tools/i18n/<lang>.json against tools/i18n/en.json using the EXACT same
HarfBuzz Devanagari shaping, CJK/Korean 12px mono rasterization, printf specifier,
delimiter, and exact pixel-width checks as gen_i18n.py — without modifying any files.

Usage:
  ~/fpga-tools/venv/bin/python tools/i18n/check_lang.py de
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gen_i18n  # noqa: E402


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: check_lang.py <de|es|fr|it|pt|zh|ja|ko|hi>")
        return 2
    code = sys.argv[1]
    en_path = gen_i18n.I18N_DIR / "en.json"
    tr_path = gen_i18n.I18N_DIR / f"{code}.json"
    if not en_path.exists():
        print(f"Missing {en_path}")
        return 2
    if not tr_path.exists():
        print(f"Missing {tr_path}")
        return 1

    en_list = json.loads(en_path.read_text(encoding="utf-8"))
    tr_map = json.loads(tr_path.read_text(encoding="utf-8"))
    atlas = gen_i18n.GlyphAtlas()

    # Also check conservative TRF format widths (warn if expanded literal seems very wide)
    missing = []
    invalid = []
    extra = [k for k in tr_map.keys() if k not in {e["en"] for e in en_list}]

    for ent in en_list:
        k = ent["en"]
        t = tr_map.get(k)
        if t is None or t == "":
            missing.append(k)
            continue

        why = None
        if gen_i18n.printf_specs(k) != gen_i18n.printf_specs(t):
            why = f"printf specs differ: en={gen_i18n.printf_specs(k)} vs {code}={gen_i18n.printf_specs(t)}"
        elif k.startswith("< ") and not t.startswith("< "):
            why = "missing leading '< '"
        elif k.endswith(" >") and not t.endswith(" >"):
            why = "missing trailing ' >'"
        elif k.startswith("<") and k.endswith(">") and not (t.startswith("<") and t.endswith(">")):
            why = "missing '<...>' delimiters"
        else:
            try:
                compiled = atlas.compile_string(t, code)
            except Exception as exc:
                why = str(exc)
                compiled = None
            if not why and compiled is not None:
                # For European languages, ensure pure Latin-1 (<= 0xFF) so crisp 8x8 bitmap font is used
                if code in ("de", "es", "fr", "it", "pt"):
                    bad_chars = [ch for ch in t if ord(ch) > 0xFF]
                    if bad_chars:
                        why = f"non-Latin-1 char(s) {bad_chars!r} (use ASCII/Latin-1, e.g. 'oe' not 'œ', straight quotes)"
                if not why and "max_chars" in ent and not gen_i18n.printf_specs(k):
                    max_px = ent["max_chars"] * 8
                    px = atlas.measure_compiled_px(compiled)
                    if px > max_px:
                        why = f"too wide ({px}px > {max_px}px [{ent['max_chars']} cols]): {t!r}"
        if why:
            invalid.append((k, why))

    ok = len(en_list) - len(missing) - len(invalid)
    print(f"[{code}] {ok}/{len(en_list)} ok, {len(missing)} missing, {len(invalid)} invalid, {len(extra)} extra")
    for k, why in invalid[:50]:
        print(f"  INVALID {k!r}: {why}")
    if len(invalid) > 50:
        print(f"  ... and {len(invalid) - 50} more invalid")
    for k in missing[:30]:
        print(f"  MISSING {k!r}")
    if len(missing) > 30:
        print(f"  ... and {len(missing) - 30} more missing")
    return 0 if (not missing and not invalid) else 1


if __name__ == "__main__":
    sys.exit(main())
