# GEM OS UI Translations (10 Languages, Multi-Script UTF-8)

GEM OS supports 10 built-in UI languages selectable from **Settings › System › Language...**
(displayed in their own native script/alphabet):

- **English** (`en`)
- **Deutsch** (`de`)
- **Español** (`es`)
- **Français** (`fr`)
- **Italiano** (`it`)
- **Português** (`pt`)
- **简体中文** (`zh`) — WenQuanYi Zen Hei Sharp 12px mono bitmap
- **日本語** (`ja`) — Noto Sans CJK JP 12px mono bitmap
- **한국어** (`ko`) — Noto Sans CJK KR 12px mono bitmap
- **हिन्दी** (`hi`) — HarfBuzz-shaped Noto Sans Devanagari 13px mono bitmap

## Regenerating Tables & Font Atlas

```bash
~/fpga-tools/venv/bin/python tools/i18n/gen_i18n.py           # extract keys, shape/rasterize glyphs, emit .inc files
~/fpga-tools/venv/bin/python tools/i18n/gen_i18n.py --report  # list missing/invalid keys per language
~/fpga-tools/venv/bin/python tools/i18n/gen_i18n.py --check   # exit 1 if any key is missing or too wide
```

Outputs:
- `tools/i18n/en.json` — extracted keys with source references, code context, and column budget (`max_chars`, where pixel budget = `max_chars * 8` px)
- `main/ui/i18n_table.inc` — flash-resident UTF-8 translation table sorted for binary search
- `main/ui/font_unicode.inc` — flash-resident 1bpp bitmap atlas for CJK/Korean glyphs and HarfBuzz-shaped Devanagari words

## Screen & Style Constraints

- Screen is 360×240. ASCII and Latin-1 (`U+0020..U+00FF`) use crisp 8×8 bitmaps (8 px advance).
  CJK/Korean use 12px mono bitmaps (~12 px advance), and Hindi uses HarfBuzz-shaped 13px mono
  word glyphs. `gen_i18n.py` validates exact rendered pixel width (`<= max_chars * 8` px) for every
  translation so nothing silently clips mid-word.
- Keep printf specifiers (`%s`, `%d`, `%u`, `%lu`, `%02d`, `%%`, etc.) identical in count and order.
- Keep `< ... >` arrow markers, `[ ... ]` toggle brackets, trailing `...` (sub-menu), and `>` chevrons.
- Keep hardware button labels (`A:`, `B:`, `X:`, `Y:`, `L/R:`, `START`, `SELECT`, `HOME`).
- Do not translate brand/product names: GEM OS, Game Bub, Pip-Boy, Vault-Tec, FlashGBX,
  LaunchBox, Wi-Fi, HDMI, USB, SD, GB/GBC/GBA/NES/SNES/N64/PSX, BIOS, ROM, CRT, HUD, FPS, DMG.
- Keep Pip-Boy background micro-text art ("STAT", "INV", "DATA", "VATS", "VAULT-TEC APPROVED", etc.)
  in English as in-universe artwork; translate all functional UI labels/menus/hints.

## Code Rules

- Wrap user-visible English literals: `TR("Save & Exit")` or `TRW("Volume", 16)`.
- Use `TRF("Inserted %s", name.c_str())` for formatted sentences so each language orders naturally.
- Use `TRN("...")` / `TRNW("...", n)` in static tables and call `TR(ptr)` at display time.
- Measure text width in pixels with `measure_text_px(utf8)` (never `strlen(s) * 8`).
- Use `gamebub::i18n::upper_utf8_inplace()` for Latin uppercasing (never `std::toupper`).
- Never wrap logs (`ESP_LOG*`), paths, extensions, URLs, JSON/NVS keys, or strings compared in logic.
