#pragma once

#include <cstdint>
#include <string>

namespace gamebub::ui {

// Packed 1bpp bitmap glyph stored in flash for non-Latin-1 scripts:
// - Chinese (Simplified): WenQuanYi Zen Hei Sharp 12px mono
// - Japanese (Kana/Kanji): Noto Sans CJK JP 12px mono
// - Korean (Hangul): Noto Sans CJK KR 12px mono
// - Hindi (Devanagari): HarfBuzz-shaped words in Noto Sans Devanagari 13px mono (PUA U+E000+)
struct UnicodeGlyph {
    uint32_t cp;      // Unicode codepoint (or PUA), sorted ascending
    uint32_t offset;  // Byte offset into kUnicodeBitmaps[]
    uint8_t  w;       // Bitmap width in pixels; row stride = (w + 7) >> 3 bytes (LSB-first)
    uint8_t  h;       // Bitmap height in pixels
    int8_t   y_off;   // Vertical offset relative to 8px ASCII top `y`
    uint8_t  advance; // Horizontal pen advance in pixels
};

// Binary-search lookup in flash; returns nullptr if codepoint is not in the atlas.
const UnicodeGlyph* find_unicode_glyph(uint32_t cp);

// Pointer to raw 1bpp bitmap bytes for a glyph returned by find_unicode_glyph().
const uint8_t* unicode_glyph_bitmap(const UnicodeGlyph* g);

// Pixel advance of one Unicode codepoint (8 for ASCII/Latin-1/fallback, g->advance for atlas).
int codepoint_advance_px(uint32_t cp);

// Exact rendered width in pixels of a UTF-8 string.
int measure_text_px(const char* utf8);
inline int measure_text_px(const std::string& utf8) { return measure_text_px(utf8.c_str()); }

// UTF-8-safe pixel-budget truncation (never splits multi-byte sequences).
std::string truncate_text_end_px(const std::string& text, int max_px);
std::string truncate_text_middle_px(const std::string& text, int max_px);

} // namespace gamebub::ui
