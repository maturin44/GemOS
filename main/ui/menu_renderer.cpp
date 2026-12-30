#include "ui/menu_renderer.hpp"
#include "ui/boot_screen.hpp"
#include "ui/crt_warp_lut.hpp"
#include "ui/mascot_art.hpp"
#include "ui/theme_art.hpp"
#include "ui/splash_art.hpp"
#include "ui/font8x8.hpp"
#include "ui/font_unicode.hpp"
#include "ui/i18n.hpp"
#include "core/heatshrink.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"
#include "net/scraper.hpp"
#include "version.hpp"

#ifdef GEMOS_UI_HARNESS
extern void ui_harness_on_text(int strip_y, int x, int y, const char* text,
                               int max_px, int clip_x, int clip_w);
#define UI_HARNESS_TEXT(sy, x, y, txt, mpx, cx, cw) ui_harness_on_text((sy), (x), (y), (txt), (mpx), (cx), (cw))
#else
#define UI_HARNESS_TEXT(sy, x, y, txt, mpx, cx, cw) ((void)0)
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#ifdef ESP_PLATFORM
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif
#include <png.h>

namespace gamebub::ui {

using namespace gamebub::rev4;

static constexpr const char* TAG = "menu_renderer";

// Game core FPGA bitstreams (gba.bit, gameboy.bit, external cores) compile HandheldTop
// with overlayFullDepth = false, packing the overlay framebuffer into 2 bits per pixel
// keyed solely off R[7:6] (a=0 -> transparent, R 0..63 -> black, R 64..191 -> gray,
// R 192..255 -> white). Blue/cyan colors with R < 64 would collapse to black on black,
// so in-game overlays always use these three hardware-safe levels regardless of UI theme.
namespace osd_theme {
    constexpr uint16_t TRANS = 0x0000;
    constexpr uint16_t BLACK = rgb888_to_argb1555(10, 13, 22);    // R=10  -> #000000
    constexpr uint16_t GRAY  = rgb888_to_argb1555(145, 155, 175); // R=145 -> #808080
    constexpr uint16_t WHITE = rgb888_to_argb1555(236, 240, 248); // R=236 -> #FFFFFF
} // namespace osd_theme

MenuRenderer::~MenuRenderer() {
    if (cap_fp_) end_screenshot();
    release_strip();
}

bool MenuRenderer::ensure_strip() {
    if (strip_) return true;
    // Probe first: during a game launch the heap can be too fragmented for the strip. That only costs the loading
    // progress bar, so report it once per outage instead of failing (and logging) an allocation on every redraw.
    const size_t strip_bytes = static_cast<size_t>(WIDTH) * STRIP_H * sizeof(uint16_t);
    const size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (largest_dma < strip_bytes) {
        if (!strip_warned_) {
            strip_warned_ = true;
            ESP_LOGW(TAG, "UI strip unavailable (need %u B, largest DMA block=%u); skipping on-screen progress",
                     static_cast<unsigned>(strip_bytes),
                     static_cast<unsigned>(largest_dma));
        }
        return false;
    }
    strip_ = static_cast<uint16_t*>(
        heap_caps_calloc(static_cast<size_t>(WIDTH) * STRIP_H, sizeof(uint16_t),
                         MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!strip_) {
        ESP_LOGW(TAG, "UI strip alloc failed (%u B, free=%u, largest=%u)",
                 static_cast<unsigned>(strip_bytes),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        return false;
    }
    strip_warned_ = false;
    return true;
}

void MenuRenderer::release_strip() {
    if (cap_fp_) return; // Do not release while streaming a screenshot
    strip_warned_ = false;
    release_crt_frame_buffers();
    release_art_cache();
    if (strip_) {
        heap_caps_free(strip_);
        strip_ = nullptr;
    }
}

void MenuRenderer::release_art_cache() {
    if (art_cache_buf_) {
        heap_caps_free(art_cache_buf_);
        art_cache_buf_ = nullptr;
    }
    art_cache_path_.clear();
    art_cache_path_.shrink_to_fit();
    art_cache_w_    = 0;
    art_cache_h_    = 0;
    art_cache_mono_ = false;
}

bool MenuRenderer::ensure_art_cache(const std::string& path,
                                    uint16_t max_w, uint16_t max_h,
                                    bool mono_filter) {
    if (!ui_theme_has_crt_curve(theme_) || cap_fp_ || !allow_art_cache_ || path.empty()) {
        if (art_cache_buf_) release_art_cache();
        return false;
    }
    if (art_cache_buf_ &&
        art_cache_path_ == path &&
        art_cache_mono_ == mono_filter &&
        art_cache_w_ > 0 && art_cache_h_ > 0 &&
        art_cache_w_ <= max_w && art_cache_h_ <= max_h) {
        return true;
    }

    release_art_cache();

    core::ScopedFile fp(std::fopen(path.c_str(), "rb"));
    if (!fp) return false;

    net::ArtHeader hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, fp.get()) != 1 ||
        std::memcmp(hdr.magic, "GBAR", 4) != 0 ||
        hdr.width == 0 || hdr.height == 0 ||
        hdr.width > max_w || hdr.height > max_h ||
        hdr.width > 148) {
        return false;
    }

    const size_t pixels = static_cast<size_t>(hdr.width) * static_cast<size_t>(hdr.height);
    const size_t bytes  = pixels * (mono_filter ? 1u : 2u);

    // Strictly preserve generous SRAM headroom for Wi-Fi / scraper / overlays / core launch.
    const size_t free_sram    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t largest_sram = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (free_sram < bytes + 96u * 1024u || largest_sram < bytes + 48u * 1024u) {
        return false;
    }

    void* buf = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL);
    if (!buf) return false;

    bool ok = true;
    if (mono_filter) {
        uint8_t* dst = static_cast<uint8_t*>(buf);
        uint16_t row_buf[148]{};
        for (uint16_t y = 0; y < hdr.height; ++y) {
            if (std::fread(row_buf, sizeof(uint16_t), hdr.width, fp.get()) != hdr.width) {
                ok = false;
                break;
            }
            uint8_t* out = dst + static_cast<size_t>(y) * hdr.width;
            for (uint16_t x = 0; x < hdr.width; ++x) {
                const uint16_t px = row_buf[x];
                const uint32_t r5 = (px >> 10) & 31u;
                const uint32_t g5 = (px >> 5)  & 31u;
                const uint32_t b5 =  px        & 31u;
                const uint32_t luma = (r5 * 77u + g5 * 150u + b5 * 29u + 128u) >> 8;
                out[x] = static_cast<uint8_t>((luma > 31u) ? 31u : luma);
            }
        }
    } else {
        ok = (std::fread(buf, sizeof(uint16_t), pixels, fp.get()) == pixels);
    }

    if (!ok) {
        heap_caps_free(buf);
        return false;
    }

    art_cache_buf_  = buf;
    art_cache_path_ = path;
    art_cache_w_    = hdr.width;
    art_cache_h_    = hdr.height;
    art_cache_mono_ = mono_filter;
    return true;
}

bool MenuRenderer::init() {
    if (!ensure_strip()) return false;
    sync_crt_buffer();
    return true;
}

void MenuRenderer::release_crt_frame_buffers() {
    if (crt_out_) {
        heap_caps_free(crt_out_);
        crt_out_ = nullptr;
    }
    crt_out_cap_ = 0;
    if (crt_prev_) {
        heap_caps_free(crt_prev_);
        crt_prev_ = nullptr;
    }
    crt_frame_active_ = false;
    crt_next_emit_y_  = 0;
}

void MenuRenderer::sync_crt_buffer() {
    release_crt_frame_buffers();
    clear_crt_dirty_band();
    crt_prev_sweep_y_ = -1;
    if (ui_theme_has_crt_curve(theme_)) {
        crt_sweep_y_       = 48;
        crt_sweep_y_q4_    = 48 << 4;
        crt_sweep_step_q4_ = 24;
        crt_last_step_us_  = 0;
        crt_next_sweep_us_ = 0;
    } else {
        crt_sweep_y_       = -1;
        crt_sweep_y_q4_    = -16;
        crt_last_step_us_  = 0;
        crt_next_sweep_us_ = 0;
    }
}

void MenuRenderer::set_theme(UiTheme t) {
    if (static_cast<uint8_t>(t) >= static_cast<uint8_t>(UiTheme::Count)) {
        t = UiTheme::Synthwave;
    }
    if (theme_ != t) {
        theme_ = t;
        release_art_cache();
        clear_marquee();
        sync_crt_buffer();
    }
}

bool MenuRenderer::begin_screenshot(const std::string& path) {
    if (cap_fp_ || path.empty()) return false;
    release_crt_frame_buffers();
    release_art_cache();
    clear_crt_dirty_band();

    cap_final_path_ = path;
    cap_tmp_path_   = path + ".tmp";
    cap_fp_ = std::fopen(cap_tmp_path_.c_str(), "wb");
    if (!cap_fp_) {
        ESP_LOGW(TAG, "Screenshot fopen failed: %s (free=%u)",
                 cap_tmp_path_.c_str(),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        return false;
    }

    cap_row_rgb_ = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(WIDTH) * 3));
    if (!cap_row_rgb_) {
        ESP_LOGW(TAG, "Screenshot row buffer alloc failed (free=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        std::fclose(cap_fp_);
        cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) {
        ESP_LOGW(TAG, "Screenshot png_create_write_struct failed (free=%u, largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        std::free(cap_row_rgb_); cap_row_rgb_ = nullptr;
        std::fclose(cap_fp_);    cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        ESP_LOGW(TAG, "Screenshot png_create_info_struct failed (free=%u, largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        png_destroy_write_struct(&png, nullptr);
        std::free(cap_row_rgb_); cap_row_rgb_ = nullptr;
        std::fclose(cap_fp_);    cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }

    if (setjmp(png_jmpbuf(png))) {
        ESP_LOGW(TAG, "Screenshot png_write_info error (free=%u, largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        png_destroy_write_struct(&png, &info);
        std::free(cap_row_rgb_); cap_row_rgb_ = nullptr;
        std::fclose(cap_fp_);    cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }

    png_init_io(png, cap_fp_);
    // Low-memory zlib + single-filter PNG settings safe for 512 KB internal SRAM
    png_set_filter(png, 0, PNG_FILTER_SUB);
    png_set_compression_level(png, 1);
    png_set_compression_mem_level(png, 4);
    png_set_compression_window_bits(png, 11);
    png_set_IHDR(png, info, WIDTH, HEIGHT, 8, PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    cap_png_  = png;
    cap_info_ = info;
    cap_ok_   = true;
    return true;
}

bool MenuRenderer::end_screenshot() {
    release_crt_frame_buffers();
    if (!cap_fp_) return false;
    auto png  = static_cast<png_structp>(cap_png_);
    auto info = static_cast<png_infop>(cap_info_);

    if (cap_ok_ && png && info) {
        if (setjmp(png_jmpbuf(png))) {
            ESP_LOGW(TAG, "Screenshot png_write_end error (free=%u)",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
            cap_ok_ = false;
        } else {
            png_write_end(png, info);
        }
    }

    if (png) png_destroy_write_struct(&png, info ? &info : nullptr);
    cap_png_  = nullptr;
    cap_info_ = nullptr;

    if (cap_row_rgb_) {
        std::free(cap_row_rgb_);
        cap_row_rgb_ = nullptr;
    }

    bool flushed = (std::fflush(cap_fp_) == 0);
    std::fclose(cap_fp_);
    cap_fp_ = nullptr;

    bool ok = cap_ok_ && flushed;
    cap_ok_ = false;
    if (ok) {
        std::remove(cap_final_path_.c_str());
        if (std::rename(cap_tmp_path_.c_str(), cap_final_path_.c_str()) != 0) {
            ESP_LOGW(TAG, "Screenshot rename failed: %s -> %s",
                     cap_tmp_path_.c_str(), cap_final_path_.c_str());
            std::remove(cap_tmp_path_.c_str());
            return false;
        }
        ESP_LOGI(TAG, "Saved menu screenshot: %s", cap_final_path_.c_str());
        return true;
    }
    ESP_LOGW(TAG, "Screenshot capture aborted (flushed=%d)", flushed ? 1 : 0);
    std::remove(cap_tmp_path_.c_str());
    return false;
}

void MenuRenderer::fill_rect_in_strip(int strip_y, int x, int y, int w, int h, uint16_t color) {
    int y0 = std::max(y, strip_y);
    int y1 = std::min(y + h, strip_y + static_cast<int>(STRIP_H));
    int x0 = std::max(x, 0);
    int x1 = std::min(x + w, static_cast<int>(WIDTH));
    for (int py = y0; py < y1; ++py) {
        uint16_t* row = strip_ + (py - strip_y) * WIDTH;
        for (int px = x0; px < x1; ++px) row[px] = color;
    }
}

void MenuRenderer::draw_sprite_4bpp_in_strip(int strip_y, int x, int y, int w, int h,
                                             const uint8_t* data4bpp, const uint16_t* palette16) {
    if (!data4bpp || !palette16 || w <= 0 || h <= 0) return;
    const int y0 = std::max(y, strip_y);
    const int y1 = std::min(y + h, strip_y + static_cast<int>(STRIP_H));
    if (y0 >= y1) return;
    const int x0 = std::max(x, 0);
    const int x1 = std::min(x + w, static_cast<int>(WIDTH));
    if (x0 >= x1) return;

    const int row_bytes = (w + 1) / 2;
    for (int py = y0; py < y1; ++py) {
        const uint8_t* src_row = data4bpp + static_cast<size_t>(py - y) * row_bytes;
        uint16_t* dst_row      = strip_ + static_cast<size_t>(py - strip_y) * WIDTH;
        for (int px = x0; px < x1; ++px) {
            const int sx  = px - x;
            const uint8_t b = src_row[sx >> 1];
            const uint8_t idx = (sx & 1) ? (b & 0x0Fu) : (b >> 4);
            if (idx != 0) dst_row[px] = palette16[idx];
        }
    }
}

static const theme_art::ThemeSpriteSet* get_theme_art(UiTheme t, PipBoyColor pb_color = PipBoyColor::Green) {
    switch (t) {
        case UiTheme::DmgClassic:     return &theme_art::kSetDmg;
        case UiTheme::SuperFamicom:   return &theme_art::kSetSfc;
        case UiTheme::AtomicPurple:   return &theme_art::kSetAtomic;
        case UiTheme::GbaIndigo:      return &theme_art::kSetIndigo;
        case UiTheme::AmberCrt:       return &theme_art::kSetAmber;
        case UiTheme::QuestRpg:       return &theme_art::kSetQuest;
        case UiTheme::SakuraTwilight: return &theme_art::kSetSakura;
        case UiTheme::ArcadeCabinet:  return &theme_art::kSetArcade;
        case UiTheme::PipBoy:         return &theme_art::pipboy_sprite_set(pb_color);
        default:                      return nullptr;
    }
}

void MenuRenderer::draw_sprite_4bpp_scaled_in_strip(int strip_y, int x, int y, int w, int h,
                                                    const uint8_t* data4bpp, const uint16_t* palette16,
                                                    int scale) {
    if (!data4bpp || !palette16 || w <= 0 || h <= 0 || scale <= 0) return;
    if (scale == 1) {
        draw_sprite_4bpp_in_strip(strip_y, x, y, w, h, data4bpp, palette16);
        return;
    }
    const int dst_w = w * scale;
    const int dst_h = h * scale;
    const int y0 = std::max(y, strip_y);
    const int y1 = std::min(y + dst_h, strip_y + static_cast<int>(STRIP_H));
    if (y0 >= y1) return;
    const int x0 = std::max(x, 0);
    const int x1 = std::min(x + dst_w, static_cast<int>(WIDTH));
    if (x0 >= x1) return;

    const int row_bytes = (w + 1) / 2;
    for (int py = y0; py < y1; ++py) {
        const int sy_src = (py - y) / scale;
        const uint8_t* src_row = data4bpp + static_cast<size_t>(sy_src) * row_bytes;
        uint16_t* dst_row      = strip_ + static_cast<size_t>(py - strip_y) * WIDTH;
        for (int px = x0; px < x1; ++px) {
            const int sx_src = (px - x) / scale;
            const uint8_t b  = src_row[sx_src >> 1];
            const uint8_t idx = (sx_src & 1) ? (b & 0x0Fu) : (b >> 4);
            if (idx != 0) dst_row[px] = palette16[idx];
        }
    }
}

void MenuRenderer::draw_glyph8x8_in_strip(int strip_y, int x, int y, const uint8_t* glyph, uint16_t fg,
                                          int clip_x0, int clip_x1) {
    if (!glyph) return;
    if (y + 8 <= strip_y || y >= strip_y + static_cast<int>(STRIP_H)) return;
    if (x + 8 <= clip_x0 || x >= clip_x1) return;
    const int x0 = std::max(0, clip_x0);
    const int x1 = std::min<int>(WIDTH, clip_x1);
    for (int row = 0; row < 8; ++row) {
        const int py = y + row;
        if (py < strip_y || py >= strip_y + static_cast<int>(STRIP_H)) continue;
        const uint8_t bits = glyph[row];
        if (!bits) continue;
        uint16_t* dst = strip_ + (py - strip_y) * WIDTH;
        for (int col = 0; col < 8; ++col) {
            if (bits & (1u << col)) {
                const int px = x + col;
                if (px >= x0 && px < x1) dst[px] = fg;
            }
        }
    }
}

void MenuRenderer::draw_unicode_glyph_in_strip(int strip_y, int x, int y, uint32_t cp, uint16_t fg,
                                               int clip_x0, int clip_x1) {
    if (const uint8_t* g8 = font8x8_glyph_cp(cp)) {
        draw_glyph8x8_in_strip(strip_y, x, y, g8, fg, clip_x0, clip_x1);
        return;
    }
    const UnicodeGlyph* ug = find_unicode_glyph(cp);
    if (!ug) {
        draw_glyph8x8_in_strip(strip_y, x, y, FONT_8X8['?' - 32], fg, clip_x0, clip_x1);
        return;
    }
    const uint8_t* bmp = unicode_glyph_bitmap(ug);
    if (!bmp || ug->w == 0 || ug->h == 0) return;

    const int gy = y + ug->y_off;
    if (gy + ug->h <= strip_y || gy >= strip_y + static_cast<int>(STRIP_H)) return;
    if (x + ug->w <= clip_x0 || x >= clip_x1) return;

    const int x0 = std::max(0, clip_x0);
    const int x1 = std::min<int>(WIDTH, clip_x1);
    const int stride = (static_cast<int>(ug->w) + 7) >> 3;
    for (int row = 0; row < static_cast<int>(ug->h); ++row) {
        const int py = gy + row;
        if (py < strip_y || py >= strip_y + static_cast<int>(STRIP_H)) continue;
        const uint8_t* src = bmp + static_cast<size_t>(row) * stride;
        uint16_t* dst = strip_ + (py - strip_y) * WIDTH;
        for (int col = 0; col < static_cast<int>(ug->w); ++col) {
            if (src[col >> 3] & (1u << (col & 7))) {
                const int px = x + col;
                if (px >= x0 && px < x1) dst[px] = fg;
            }
        }
    }
}

void MenuRenderer::draw_char_in_strip(int strip_y, int x, int y, char c, uint16_t fg) {
#ifdef GEMOS_UI_HARNESS
    char tmp[2] = {c, '\0'};
    UI_HARNESS_TEXT(strip_y, x, y, tmp, 8, 0, 0);
#endif
    draw_glyph8x8_in_strip(strip_y, x, y, font8x8_glyph_cp(static_cast<unsigned char>(c)), fg);
}

void MenuRenderer::draw_text_px_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg, int max_px) {
    if (!text || max_px <= 0) return;
    UI_HARNESS_TEXT(strip_y, x, y, text, max_px, 0, 0);
    // Vertical quick-reject with margin for 12-13px Unicode glyphs (y_off down to -4, height up to 14)
    if (y + 13 <= strip_y || y - 5 >= strip_y + static_cast<int>(STRIP_H)) return;
    const int x_limit = std::min<int>(WIDTH, x + max_px);
    int pen_x = x;
    const char* p = text;
    while (*p) {
        const uint32_t cp = utf8_next(p);
        const int adv = codepoint_advance_px(cp);
        if (pen_x >= x_limit) break;
        // Stop before drawing a narrow glyph that doesn't fit, unless it's a wide shaped word (>16px)
        // which clips cleanly at x_limit so long words degrade gracefully instead of disappearing.
        if (pen_x + adv > x_limit && adv <= 16) break;
        draw_unicode_glyph_in_strip(strip_y, pen_x, y, cp, fg, 0, x_limit);
        pen_x += adv;
    }
}

void MenuRenderer::draw_text_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg, int max_chars) {
    draw_text_px_in_strip(strip_y, x, y, text, fg, max_chars * 8);
}

void MenuRenderer::draw_micro_text_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg) {
    if (!text) return;
    UI_HARNESS_TEXT(strip_y, x, y, text, -4, 0, 0);
    if (y + 5 <= strip_y || y >= strip_y + static_cast<int>(STRIP_H)) return;
    auto glyph3x5 = [](char ch) -> uint16_t {
        // 15-bit packed 3x5 glyph: row r in 0..4, bit (14 - r*3 - c)
        switch (ch) {
            case '0': return 0b111'101'101'101'111;
            case '1': return 0b010'110'010'010'111;
            case '2': return 0b111'001'111'100'111;
            case '3': return 0b111'001'111'001'111;
            case '4': return 0b101'101'111'001'001;
            case '5': return 0b111'100'111'001'111;
            case '6': return 0b111'100'111'101'111;
            case '7': return 0b111'001'010'010'010;
            case '8': return 0b111'101'111'101'111;
            case '9': return 0b111'101'111'001'111;
            case 'A': return 0b010'101'111'101'101;
            case 'B': return 0b110'101'110'101'110;
            case 'C': return 0b111'100'100'100'111;
            case 'D': return 0b110'101'101'101'110;
            case 'E': return 0b111'100'110'100'111;
            case 'F': return 0b111'100'110'100'100;
            case 'G': return 0b111'100'101'101'111;
            case 'H': return 0b101'101'111'101'101;
            case 'I': return 0b111'010'010'010'111;
            case 'J': return 0b001'001'001'101'111;
            case 'K': return 0b101'101'110'101'101;
            case 'L': return 0b100'100'100'100'111;
            case 'M': return 0b101'111'101'101'101;
            case 'N': return 0b101'111'111'101'101;
            case 'O': return 0b111'101'101'101'111;
            case 'P': return 0b111'101'111'100'100;
            case 'Q': return 0b111'101'101'111'001;
            case 'R': return 0b110'101'110'101'101;
            case 'S': return 0b111'100'111'001'111;
            case 'T': return 0b111'010'010'010'010;
            case 'U': return 0b101'101'101'101'111;
            case 'V': return 0b101'101'101'101'010;
            case 'W': return 0b101'101'101'111'101;
            case 'X': return 0b101'101'010'101'101;
            case 'Y': return 0b101'101'010'010'010;
            case 'Z': return 0b111'001'010'100'111;
            case '%': return 0b101'001'010'100'101;
            case '.': return 0b000'000'000'000'010;
            case '-': return 0b000'000'111'000'000;
            case '!': return 0b010'010'010'000'010;
            case '#': return 0b101'111'101'111'101;
            default:  return 0;
        }
    };
    int cx = x;
    const char* p = text;
    while (*p) {
        const uint32_t cp = utf8_next(p);
        char ch = fold_cp_ascii(cp);
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        const uint16_t bits = glyph3x5(ch);
        if (bits != 0) {
            for (int r = 0; r < 5; ++r) {
                const int py = y + r;
                if (py < strip_y || py >= strip_y + static_cast<int>(STRIP_H)) continue;
                uint16_t* dst = strip_ + (py - strip_y) * WIDTH;
                const int shift = (4 - r) * 3;
                for (int c = 0; c < 3; ++c) {
                    if (bits & (1u << (shift + (2 - c)))) {
                        const int px = cx + c;
                        if (px >= 0 && px < WIDTH) dst[px] = fg;
                    }
                }
            }
        }
        cx += 4;
    }
}

static std::string format_truncated_end(const std::string& text, int max_chars) {
    return truncate_text_end_px(text, max_chars * 8);
}

// Preserves the leading title prefix AND trailing disk/system tag + extension (e.g. "Aladdin (1994)..(Disk 2 of 3).adf")
static std::string format_truncated_middle(const std::string& text, int max_chars) {
    return truncate_text_middle_px(text, max_chars * 8);
}

// UTF-8-safe tail truncation to fit within `max_px` (optionally prefixed with "...")
static std::string truncate_path_tail_px(const std::string& text, int max_px, bool add_ellipsis = true) {
    if (max_px <= 0) return {};
    if (measure_text_px(text) <= max_px) return text;
    const int prefix_px = (add_ellipsis && max_px > 32) ? 24 : 0; // "..." = 24 px
    const int budget = max_px - prefix_px;

    struct Span { size_t off; int adv; };
    std::vector<Span> cps;
    const char* base = text.c_str();
    const char* p = base;
    while (*p) {
        const char* s = p;
        const uint32_t cp = utf8_next(p);
        cps.push_back({static_cast<size_t>(s - base), codepoint_advance_px(cp)});
    }
    int tail_px = 0;
    size_t start_idx = cps.size();
    while (start_idx > 0 && tail_px + cps[start_idx - 1].adv <= budget) {
        --start_idx;
        tail_px += cps[start_idx].adv;
    }
    std::string out;
    if (prefix_px > 0) out += "...";
    if (start_idx < cps.size()) out.append(text, cps[start_idx].off, std::string::npos);
    return out;
}

// UTF-8-safe pixel-width word wrap across up to two lines
static void wrap_two_lines_px(const std::string& text, int max_px, std::string& out1, std::string& out2) {
    out1.clear();
    out2.clear();
    if (max_px <= 0 || text.empty()) return;
    if (measure_text_px(text) <= max_px) {
        out1 = text;
        return;
    }
    const char* base = text.c_str();
    const char* p = base;
    int px = 0;
    size_t last_fit_off = 0;
    size_t last_space_off = std::string::npos;
    int last_space_px = 0;
    while (*p) {
        const char* s = p;
        const uint32_t cp = utf8_next(p);
        const int adv = codepoint_advance_px(cp);
        if (px + adv > max_px) break;
        px += adv;
        last_fit_off = static_cast<size_t>(p - base);
        if (cp == ' ') {
            last_space_off = static_cast<size_t>(s - base);
            last_space_px = px;
        }
    }
    if (last_space_off != std::string::npos && last_space_px >= max_px / 3) {
        out1 = text.substr(0, last_space_off);
        out2 = text.substr(last_space_off + 1);
    } else if (last_fit_off > 0) {
        out1 = text.substr(0, last_fit_off);
        out2 = text.substr(last_fit_off);
    } else {
        out1 = text;
    }
}

void MenuRenderer::draw_text_clipped_in_strip(int strip_y, int clip_x, int clip_w,
                                              int text_x, int y, const char* text, uint16_t fg) {
    if (!text || clip_w <= 0) return;
    UI_HARNESS_TEXT(strip_y, text_x, y, text, 0, clip_x, clip_w);
    if (y + 13 <= strip_y || y - 5 >= strip_y + static_cast<int>(STRIP_H)) return;
    const int x_min = std::max(0, clip_x);
    const int x_max = std::min<int>(WIDTH, clip_x + clip_w);
    if (x_min >= x_max) return;

    int pen_x = text_x;
    const char* p = text;
    while (*p) {
        const uint32_t cp = utf8_next(p);
        const int adv = codepoint_advance_px(cp);
        if (pen_x >= x_max) break;
        if (pen_x + adv > x_min) {
            draw_unicode_glyph_in_strip(strip_y, pen_x, y, cp, fg, x_min, x_max);
        }
        pen_x += adv;
    }
}

void MenuRenderer::configure_marquee(const std::string& text, int clip_x, int clip_w,
                                     int y, uint16_t fg, uint16_t bg) {
    if (cap_fp_) return; // Never perturb live marquee state during screenshot capture
    if (ui_theme_has_crt_curve(theme_)) {
        marquee_.active   = false;
        marquee_.finished = false;
        return;
    }
    marquee_frame_armed_ = true;

    // Enforce even pixel alignment for 4-byte DMA-aligned partial scanline writes
    clip_x = std::clamp(clip_x & ~1, 0, static_cast<int>(WIDTH) - 2);
    clip_w = std::clamp(clip_w & ~1, 0, static_cast<int>(WIDTH) - clip_x);

    const int text_px = measure_text_px(text);
    const int overflow = text_px - clip_w;
    if (overflow <= 0 || clip_w <= 0 || y < 0 || y + 8 > HEIGHT) {
        marquee_.active   = false;
        marquee_.finished = false;
        return;
    }

    // Preserve animation progress if background redraw (clock/battery/boxart) repaints the same item
    if (marquee_.active &&
        marquee_.clip_x == clip_x &&
        marquee_.clip_w == clip_w &&
        marquee_.y == y &&
        marquee_.text == text) {
        marquee_.fg = fg;
        marquee_.bg = bg;
        return;
    }

    const int64_t now_us    = esp_timer_get_time();
    marquee_.active         = true;
    marquee_.finished       = false;
    marquee_.text           = text;
    marquee_.clip_x         = clip_x;
    marquee_.clip_w         = clip_w;
    marquee_.y              = y;
    marquee_.fg             = fg;
    marquee_.bg             = bg;
    marquee_.overflow_px    = overflow;
    marquee_.offset_px      = 0;
    marquee_.phase          = MarqueeState::Phase::HoldStart;
    marquee_.phase_since_us = now_us;
    marquee_.last_step_us   = now_us;
    marquee_.cycles_done    = 0;
}

void MenuRenderer::paint_marquee_box(hal::FpgaBus& fpga) {
    const auto& m = marquee_;
    if (cap_fp_ || !m.active || m.clip_w <= 0) return;
    if (m.clip_x < 0 || m.clip_x + m.clip_w > WIDTH || m.y < 0 || m.y + 8 > HEIGHT) return;
    if (!ensure_strip()) return;

    // Use taller 12px band when string contains non-Latin-1 Unicode glyphs (CJK/Hangul/Indic)
    bool has_tall = false;
    for (unsigned char b : m.text) {
        if (b >= 0xE0) { has_tall = true; break; }
    }
    const int band_y0 = has_tall ? std::max(0, m.y - 2) : m.y;
    const int band_h  = has_tall ? std::min(13, HEIGHT - band_y0) : 8;
    const int w = m.clip_w;
    for (int i = 0; i < band_h * w; ++i) strip_[i] = m.bg;

    int pen_x = -m.offset_px;
    const char* p = m.text.c_str();
    while (*p) {
        const uint32_t cp = utf8_next(p);
        const int adv = codepoint_advance_px(cp);
        if (pen_x >= w) break;
        if (pen_x + adv > 0) {
            if (const uint8_t* g8 = font8x8_glyph_cp(cp)) {
                for (int row = 0; row < 8; ++row) {
                    const int dst_r = (m.y + row) - band_y0;
                    if (dst_r < 0 || dst_r >= band_h) continue;
                    const uint8_t bits = g8[row];
                    if (!bits) continue;
                    uint16_t* dst = strip_ + static_cast<size_t>(dst_r) * w;
                    for (int col = 0; col < 8; ++col) {
                        if (bits & (1u << col)) {
                            const int px = pen_x + col;
                            if (px >= 0 && px < w) dst[px] = m.fg;
                        }
                    }
                }
            } else if (const UnicodeGlyph* ug = find_unicode_glyph(cp)) {
                if (const uint8_t* bmp = unicode_glyph_bitmap(ug)) {
                    const int stride = (static_cast<int>(ug->w) + 7) >> 3;
                    for (int row = 0; row < static_cast<int>(ug->h); ++row) {
                        const int dst_r = (m.y + ug->y_off + row) - band_y0;
                        if (dst_r < 0 || dst_r >= band_h) continue;
                        const uint8_t* src = bmp + static_cast<size_t>(row) * stride;
                        uint16_t* dst = strip_ + static_cast<size_t>(dst_r) * w;
                        for (int col = 0; col < static_cast<int>(ug->w); ++col) {
                            if (src[col >> 3] & (1u << (col & 7))) {
                                const int px = pen_x + col;
                                if (px >= 0 && px < w) dst[px] = m.fg;
                            }
                        }
                    }
                }
            }
        }
        pen_x += adv;
    }

    for (int row = 0; row < band_h; ++row) {
        const uint32_t off = (static_cast<uint32_t>(band_y0 + row) * WIDTH +
                              static_cast<uint32_t>(m.clip_x)) * sizeof(uint16_t);
        fpga.write_overlay(off, {strip_ + static_cast<size_t>(row) * w, static_cast<size_t>(w)});
    }
}

bool MenuRenderer::tick_marquee(hal::FpgaBus& fpga, int64_t now_us) {
    auto& m = marquee_;
    if (cap_fp_ || !m.active || m.finished) return false;

    // Pause partial writes whenever an overlapping Volume/Brightness OSD or Toast is on screen
    if (osd_visible_ && m.y < 32 && (m.y + 8) > 8 &&
        m.clip_x < 270 && (m.clip_x + m.clip_w) > 90) {
        m.last_step_us = now_us;
        return false;
    }
    if (toast_visible_ && m.y < 210 && (m.y + 8) > 188) {
        m.last_step_us = now_us;
        return false;
    }

    static constexpr int64_t kHoldStartUs = 850'000;
    static constexpr int64_t kHoldEndUs   = 950'000;
    static constexpr int64_t kStepUs      = 20'000; // 50 FPS smooth 1-px scroll (50 px/sec)
    static constexpr int     kStepPx      = 1;
    static constexpr int     kMaxCycles   = 3;

    const int prev_offset = m.offset_px;

    switch (m.phase) {
        case MarqueeState::Phase::HoldStart:
            if (now_us - m.phase_since_us >= kHoldStartUs) {
                m.phase        = MarqueeState::Phase::ScrollForward;
                m.last_step_us = now_us;
            }
            break;

        case MarqueeState::Phase::ScrollForward:
            if (now_us - m.last_step_us >= kStepUs) {
                const int steps = std::min<int>(4, static_cast<int>((now_us - m.last_step_us) / kStepUs));
                m.last_step_us += static_cast<int64_t>(steps) * kStepUs;
                if (now_us - m.last_step_us > kStepUs * 2) m.last_step_us = now_us;
                m.offset_px += steps * kStepPx;
                if (m.offset_px >= m.overflow_px) {
                    m.offset_px      = m.overflow_px;
                    m.phase          = MarqueeState::Phase::HoldEnd;
                    m.phase_since_us = now_us;
                }
            }
            break;

        case MarqueeState::Phase::HoldEnd:
            if (now_us - m.phase_since_us >= kHoldEndUs) {
                m.phase        = MarqueeState::Phase::ScrollBack;
                m.last_step_us = now_us;
            }
            break;

        case MarqueeState::Phase::ScrollBack:
            if (now_us - m.last_step_us >= kStepUs) {
                const int steps = std::min<int>(4, static_cast<int>((now_us - m.last_step_us) / kStepUs));
                m.last_step_us += static_cast<int64_t>(steps) * kStepUs;
                if (now_us - m.last_step_us > kStepUs * 2) m.last_step_us = now_us;
                m.offset_px -= steps * kStepPx;
                if (m.offset_px <= 0) {
                    m.offset_px      = 0;
                    m.phase          = MarqueeState::Phase::HoldStart;
                    m.phase_since_us = now_us;
                    ++m.cycles_done;
                    if (m.cycles_done >= kMaxCycles) {
                        m.finished = true;
                    }
                }
            }
            break;
    }

    if (m.offset_px != prev_offset) {
        if (!ui_theme_has_crt_curve(theme_)) {
            paint_marquee_box(fpga);
        }
        return true;
    }
    return false;
}

void MenuRenderer::draw_header_divider(int strip_y, int y, uint16_t left_col, uint16_t right_col) {
    const auto& p = pal();
    if (p.dual_header_divider) {
        fill_rect_in_strip(strip_y, 0, y, WIDTH / 2, 1, left_col);
        fill_rect_in_strip(strip_y, WIDTH / 2, y, WIDTH - WIDTH / 2, 1, right_col);
    } else {
        fill_rect_in_strip(strip_y, 0, y, WIDTH, 1, p.border);
    }
}

void MenuRenderer::draw_header_theme_badge_right(int strip_y) {
    if (theme_ == UiTheme::Mascot) {
        draw_sprite_4bpp_in_strip(strip_y, WIDTH - 19, 4,
                                  mascot::kBadgeW, mascot::kBadgeH,
                                  mascot::kBadge4bpp, mascot::kPalette);
    } else if (const auto* art = get_theme_art(theme_, pipboy_color_)) {
        draw_sprite_4bpp_in_strip(strip_y, WIDTH - 19, 4,
                                  theme_art::kBadgeW, theme_art::kBadgeH,
                                  art->badge14_4bpp, art->palette);
    }
}

void MenuRenderer::draw_pipboy_hero_banner_at(int strip_y, int y_off, const char* hero_sub,
                                              PipBoyBanner banner, const char* vault_num) {
    const int top_y = 25 + y_off;
    if (top_y + 39 <= strip_y || top_y >= strip_y + static_cast<int>(STRIP_H)) return;

    const auto& p = pal();
    const uint16_t* const vt_pal = theme_art::pipboy_palette(pipboy_color_);
    auto fy = [y_off](int y) { return y + y_off; };

    auto draw_brackets = [&]() {
        fill_rect_in_strip(strip_y, 12,  fy(25), 336, 1, p.accent);
        fill_rect_in_strip(strip_y, 12,  fy(63), 336, 1, p.accent);
        fill_rect_in_strip(strip_y, 12,  fy(25), 2, 12, p.accent2);
        fill_rect_in_strip(strip_y, 12,  fy(52), 2, 12, p.accent2);
        fill_rect_in_strip(strip_y, 12,  fy(37), 1, 15, p.border);
        fill_rect_in_strip(strip_y, 346, fy(25), 2, 12, p.accent2);
        fill_rect_in_strip(strip_y, 346, fy(52), 2, 12, p.accent2);
        fill_rect_in_strip(strip_y, 347, fy(37), 1, 15, p.border);
    };

    fill_rect_in_strip(strip_y, 12, fy(25), 336, 39, p.panel);

    switch (banner) {
        case PipBoyBanner::GemBoyStat: {
            // GemBoy STAT-3000: Phosphor Bub mascot + limb condition bars + HP/AP/LVL
            fill_rect_in_strip(strip_y, 216, fy(27), 129, 35, p.bg_dark);
            for (int gy = 30; gy <= 58; gy += 6) {
                fill_rect_in_strip(strip_y, 218, fy(gy), 125, 1, p.track_d);
            }
            fill_rect_in_strip(strip_y, 216, fy(27), 1, 35, p.border);

            fill_rect_in_strip(strip_y, 220, fy(27), 21, 7, p.accent);
            draw_micro_text_in_strip(strip_y, 223, fy(28), "STAT", p.sel_text);
            draw_micro_text_in_strip(strip_y, 245, fy(28), "INV",  p.dim);
            draw_micro_text_in_strip(strip_y, 261, fy(28), "DATA", p.track);

            draw_micro_text_in_strip(strip_y, 221, fy(37), "HP", p.accent2);
            for (int i = 0; i < 6; ++i) {
                fill_rect_in_strip(strip_y, 231 + i * 6, fy(38), 4, 4, p.accent);
            }
            draw_micro_text_in_strip(strip_y, 221, fy(46), "AP", p.accent);
            for (int i = 0; i < 6; ++i) {
                fill_rect_in_strip(strip_y, 231 + i * 6, fy(47), 4, 4, (i < 5) ? p.accent : p.track);
            }
            draw_micro_text_in_strip(strip_y, 221, fy(55), "LVL 04 RAD 00", p.dim);

            // Limb condition bars pointing to Bub
            fill_rect_in_strip(strip_y, 285, fy(32), 13, 3, p.accent2);
            fill_rect_in_strip(strip_y, 298, fy(33),  6, 1, p.border);
            fill_rect_in_strip(strip_y, 282, fy(44), 15, 3, p.accent);
            fill_rect_in_strip(strip_y, 297, fy(45),  7, 1, p.border);
            fill_rect_in_strip(strip_y, 285, fy(55), 13, 3, p.accent);
            fill_rect_in_strip(strip_y, 298, fy(56),  6, 1, p.border);

            draw_sprite_4bpp_in_strip(strip_y, 307, fy(27),
                                      mascot::kBannerW, mascot::kBannerH,
                                      mascot::kBanner4bpp, mascot::pipboy_palette(pipboy_color_));

            fill_rect_in_strip(strip_y, 20,  fy(50), 190, 1, p.border);
            fill_rect_in_strip(strip_y, 12,  fy(25), 206, 1, p.accent);
            fill_rect_in_strip(strip_y, 282, fy(25),  66, 1, p.accent);
            fill_rect_in_strip(strip_y, 218, fy(25),   1, 3, p.accent);
            fill_rect_in_strip(strip_y, 282, fy(25),   1, 3, p.accent);
            fill_rect_in_strip(strip_y, 12,  fy(63), 336, 1, p.accent);
            fill_rect_in_strip(strip_y, 12,  fy(25),   2, 39, p.accent2);
            fill_rect_in_strip(strip_y, 346, fy(25),   2, 12, p.accent2);
            fill_rect_in_strip(strip_y, 346, fy(52),   2, 12, p.accent2);
            fill_rect_in_strip(strip_y, 347, fy(37),   1, 15, p.border);
            break;
        }

        case PipBoyBanner::VaultBoy: {
            // Close-up winking Vault Boy face portrait + clean S.P.E.C.I.A.L. status deck
            fill_rect_in_strip(strip_y, 214, fy(26), 132, 37, p.bg_dark);
            fill_rect_in_strip(strip_y, 214, fy(26),   1, 37, p.border);
            for (int gy = 31; gy <= 59; gy += 7) {
                fill_rect_in_strip(strip_y, 216, fy(gy), 129, 1, p.track_d);
            }

            // Clean S.P.E.C.I.A.L. stat bar deck (letters aligned cleanly over 7 phosphor gauges)
            static constexpr const char kSpec[8] = "SPECIAL";
            for (int i = 0; i < 7; ++i) {
                const int lx = 221 + i * 11;
                char ch[2] = { kSpec[i], '\0' };
                draw_micro_text_in_strip(strip_y, lx + 2, fy(31), ch, (i == 6) ? p.accent2 : p.accent);
                fill_rect_in_strip(strip_y, lx,     fy(39), 8, 6, (i < 6) ? p.accent : p.accent2);
                fill_rect_in_strip(strip_y, lx + 1, fy(40), 6, 1, (i == 6) ? p.text  : p.accent2);
            }
            fill_rect_in_strip(strip_y, 221, fy(49), 74, 1, p.border);
            draw_micro_text_in_strip(strip_y, 222, fy(53), "VAULT-TEC APPROVED", p.dim);

            // 30x36 Close-up winking Vault Boy face portrait
            draw_sprite_4bpp_in_strip(strip_y, 309, fy(27),
                                      theme_art::kPipBoyVaultBoyW, theme_art::kPipBoyVaultBoyH,
                                      theme_art::kPipBoyVaultBoy4bpp, vt_pal);

            fill_rect_in_strip(strip_y, 20, fy(50), 190, 1, p.border);
            draw_brackets();
            break;
        }

        case PipBoyBanner::VaultDoor: {
            // Fallout 8-tooth Vault Gear Blast Door with customizable 1-3 digit Vault #
            fill_rect_in_strip(strip_y, 214, fy(26), 132, 37, p.bg_dark);
            fill_rect_in_strip(strip_y, 214, fy(41), 132,  7, p.track_d);
            fill_rect_in_strip(strip_y, 214, fy(40), 132,  1, p.border);
            fill_rect_in_strip(strip_y, 214, fy(48), 132,  1, p.border);

            // Diagonal industrial hazard stripes (bottom-right telemetry strip)
            for (int hy = 0; hy < 5; ++hy) {
                const int py = fy(55 + hy);
                if (py < strip_y || py >= strip_y + static_cast<int>(STRIP_H)) continue;
                uint16_t* row = strip_ + (py - strip_y) * WIDTH;
                for (int hx = 218; hx < 292; ++hx) {
                    const bool stripe = (((hx + hy) >> 2) & 1) != 0;
                    row[hx] = stripe ? p.border : p.track_d;
                }
            }
            fill_rect_in_strip(strip_y, 218, fy(54), 74, 1, p.dim);

            // Compact 14x14 Vault-Tec winged seal + status
            draw_sprite_4bpp_in_strip(strip_y, 219, fy(27),
                                      theme_art::kBadgeW, theme_art::kBadgeH,
                                      theme_art::kBadgePipBoy4bpp, vt_pal);
            draw_micro_text_in_strip(strip_y, 237, fy(29), "VAULT-TEC", p.accent2);
            draw_micro_text_in_strip(strip_y, 237, fy(36), "SEALED OK", p.dim);

            // Vertical hydraulic lock pressure ticks
            for (int i = 0; i < 5; ++i) {
                fill_rect_in_strip(strip_y, 284, fy(30 + i * 4), 8, 2, (i >= 1) ? p.accent : p.track);
            }

            // Precomputed 35x35 Vault Gear Door cog centered at (324, 44)
            draw_sprite_4bpp_in_strip(strip_y, 307, fy(27),
                                      theme_art::kPipBoyVaultDoorW, theme_art::kPipBoyVaultDoorH,
                                      theme_art::kPipBoyVaultDoor4bpp, vt_pal);

            // Dynamically stamp customizable 1-3 digit Vault Number cleanly in the door hub
            char digits[4]{};
            int dlen = 0;
            if (vault_num) {
                for (const char* s = vault_num; *s && dlen < 3; ++s) {
                    if (*s >= '0' && *s <= '9') digits[dlen++] = *s;
                }
            }
            if (dlen == 0) {
                digits[0] = '3';
                digits[1] = '3';
                dlen = 2;
            }
            digits[dlen] = '\0';

            const uint16_t num_col = vt_pal[7];
            if (dlen <= 2) {
                // Bold 5x7 stencil digits (5x7 for 1 digit, 11x7 for 2 digits)
                static constexpr uint8_t kDig5x7[10][7] = {
                    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // 0
                    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // 1
                    {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, // 2
                    {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E}, // 3
                    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // 4
                    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // 5
                    {0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E}, // 6
                    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // 7
                    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // 8
                    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // 9
                };
                const int tot_w = dlen * 5 + (dlen - 1);
                const int x0 = 324 - tot_w / 2;
                const int y0 = fy(41);
                for (int di = 0; di < dlen; ++di) {
                    const uint8_t* bmp = kDig5x7[digits[di] - '0'];
                    for (int r = 0; r < 7; ++r) {
                        const int py = y0 + r;
                        if (py < strip_y || py >= strip_y + static_cast<int>(STRIP_H)) continue;
                        uint16_t* row = strip_ + (py - strip_y) * WIDTH;
                        const uint8_t bits = bmp[r];
                        for (int c = 0; c < 5; ++c) {
                            if (bits & (1u << (4 - c))) {
                                row[x0 + di * 6 + c] = num_col;
                            }
                        }
                    }
                }
            } else {
                // Crisp 3x5 stencil digits (11x5 total) centered symmetrically inside hub
                draw_micro_text_in_strip(strip_y, 319, fy(42), digits, num_col);
            }

            // Industrial double-rail border + corner bolted rivets
            fill_rect_in_strip(strip_y, 20,  fy(50), 190, 1, p.border);
            fill_rect_in_strip(strip_y, 12,  fy(25), 336, 1, p.accent);
            fill_rect_in_strip(strip_y, 12,  fy(63), 336, 1, p.accent);
            fill_rect_in_strip(strip_y, 12,  fy(25),   1, 39, p.accent);
            fill_rect_in_strip(strip_y, 347, fy(25),   1, 39, p.accent);
            fill_rect_in_strip(strip_y, 214, fy(26),   1, 37, p.border);
            fill_rect_in_strip(strip_y, 14,  fy(27),   2,  2, p.accent2);
            fill_rect_in_strip(strip_y, 14,  fy(60),   2,  2, p.accent2);
            fill_rect_in_strip(strip_y, 344, fy(27),   2,  2, p.accent2);
            fill_rect_in_strip(strip_y, 344, fy(60),   2,  2, p.accent2);
            break;
        }

        case PipBoyBanner::WastelandRadio: {
            // Pip-Boy counterpart to Synthwave: oscilloscope wave, sliced sun, horizon & radio tower
            fill_rect_in_strip(strip_y, 13, fy(26), 334, 12, p.bg_dark);
            fill_rect_in_strip(strip_y, 13, fy(38), 334, 12, p.panel);
            fill_rect_in_strip(strip_y, 13, fy(50), 334, 13, p.bg_dark);

            // Sliced phosphor sun behind right horizon (integer half-width LUT for r=17)
            static constexpr uint8_t kSunHw[17] = {
                0, 5, 8, 9, 11, 12, 13, 14, 15, 15, 16, 16, 16, 16, 17, 17, 17
            };
            for (int sy_sun = 33; sy_sun <= 49; ++sy_sun) {
                if (sy_sun == 43 || sy_sun == 46 || sy_sun == 48) continue;
                const int hw = kSunHw[sy_sun - 33];
                const uint16_t col = (sy_sun < 39) ? p.accent2 : ((sy_sun < 44) ? p.accent : p.dim);
                fill_rect_in_strip(strip_y, 280 - hw, fy(sy_sun), hw * 2 + 1, 1, col);
            }

            // Jagged Wasteland horizon crags & ruined overpass silhouette
            struct Crag { int16_t x, y, w; };
            static constexpr Crag kCrags[12] = {
                {206, 48, 8}, {214, 46, 6}, {220, 44, 5}, {225, 47, 9},
                {234, 45, 7}, {241, 48, 12},{253, 47, 8}, {261, 49, 10},
                {294, 48, 9}, {303, 45, 8}, {311, 47, 10},{332, 46, 14},
            };
            for (const auto& c : kCrags) {
                fill_rect_in_strip(strip_y, c.x, fy(c.y), c.w, 51 - c.y, p.bg_dark);
                fill_rect_in_strip(strip_y, c.x, fy(c.y), c.w, 1, p.border);
            }

            // Perspective CRT floor grid below horizon
            fill_rect_in_strip(strip_y, 13, fy(50), 334, 1, p.accent);
            fill_rect_in_strip(strip_y, 13, fy(54), 334, 1, p.track);
            fill_rect_in_strip(strip_y, 13, fy(59), 334, 1, p.border);
            for (int gx = 212; gx <= 340; gx += 18) {
                fill_rect_in_strip(strip_y, gx, fy(51), 1, 12, p.track);
            }

            // Broadcast radio tower on far right (x=326, y=28..50)
            fill_rect_in_strip(strip_y, 326, fy(29), 1, 21, p.accent2);
            fill_rect_in_strip(strip_y, 325, fy(34), 3,  1, p.accent);
            fill_rect_in_strip(strip_y, 324, fy(39), 5,  1, p.accent);
            fill_rect_in_strip(strip_y, 323, fy(44), 7,  1, p.accent);
            fill_rect_in_strip(strip_y, 322, fy(49), 9,  1, p.accent);
            for (int ty = 34; ty < 50; ++ty) {
                const int spx = (ty - 32) / 4;
                fill_rect_in_strip(strip_y, 326 - spx, fy(ty), 1, 1, p.accent);
                fill_rect_in_strip(strip_y, 326 + spx, fy(ty), 1, 1, p.accent);
            }
            fill_rect_in_strip(strip_y, 325, fy(28), 3, 2, vt_pal[7]);
            // Compact radio signal arcs pulsing from tower beacon
            static constexpr int8_t kArcPts[][2] = {
                {-5,-3},{-5,-1},{-5,1},{-5,3}, {5,-3},{5,-1},{5,1},{5,3},
                {-8,-5},{-9,-2},{-9,0},{-9,2},{-8,5}, {8,-5},{9,-2},{9,0},{9,2},{8,5},
                {-11,-6},{-12,-3},{-13,0},{-12,3},{-11,6}, {11,-6},{12,-3},{13,0},{12,3},{11,6},
            };
            for (size_t i = 0; i < sizeof(kArcPts) / sizeof(kArcPts[0]); ++i) {
                const int ax = 326 + kArcPts[i][0];
                const int ay = 30  + kArcPts[i][1];
                if (ax >= 13 && ax < 346 && ay >= 26 && ay <= 46) {
                    const uint16_t acol = (i < 8) ? p.accent2 : ((i < 18) ? p.accent : p.dim);
                    fill_rect_in_strip(strip_y, ax, fy(ay), 1, 1, acol);
                }
            }

            // Oscilloscope carrier waveform (zero float math via kPipBoyRadioWave[94])
            for (int gx = 208; gx <= 302; gx += 4) {
                fill_rect_in_strip(strip_y, gx, fy(37), 1, 1, p.track);
            }
            int prev_wy = 37;
            for (int wx = 0; wx < 94; ++wx) {
                const int wy = 37 - theme_art::kPipBoyRadioWave[wx];
                const int y0 = std::min(prev_wy, wy);
                const int y1 = std::max(prev_wy, wy);
                fill_rect_in_strip(strip_y, 208 + wx, fy(y0 + 1), 1, y1 - y0 + 1, p.track);
                fill_rect_in_strip(strip_y, 208 + wx, fy(y0),     1, y1 - y0 + 1, p.accent2);
                prev_wy = wy;
            }
            draw_micro_text_in_strip(strip_y, 210, fy(27), "GNR 107.7", p.dim);
            draw_brackets();
            break;
        }

        case PipBoyBanner::VatsArmor: {
            // V.A.T.S. 95% targeting HUD + custom 32x32 T-51b Power Armor helmet
            fill_rect_in_strip(strip_y, 214, fy(27), 131, 35, p.bg_dark);
            for (int gx = 224; gx <= 340; gx += 16) {
                fill_rect_in_strip(strip_y, gx, fy(28), 1, 33, p.track_d);
            }

            // V.A.T.S. target callout box
            fill_rect_in_strip(strip_y, 219, fy(30), 54, 19, p.panel);
            fill_rect_in_strip(strip_y, 219, fy(30), 54,  1, p.accent);
            fill_rect_in_strip(strip_y, 219, fy(48), 54,  1, p.accent);
            fill_rect_in_strip(strip_y, 219, fy(30),  1, 19, p.accent);
            fill_rect_in_strip(strip_y, 272, fy(30),  1, 19, p.accent);
            fill_rect_in_strip(strip_y, 220, fy(31), 52,  7, p.accent);
            draw_micro_text_in_strip(strip_y, 223, fy(32), "VATS", p.sel_text);
            draw_micro_text_in_strip(strip_y, 252, fy(32), "HEAD", p.sel_text);
            draw_micro_text_in_strip(strip_y, 223, fy(41), "95%",  p.accent2);
            for (int s = 0; s < 5; ++s) {
                fill_rect_in_strip(strip_y, 240 + s * 6, fy(41), 4, 5, (s < 4) ? p.accent : p.track);
            }

            // Leader line to visor + bottom rangefinder ticks
            fill_rect_in_strip(strip_y, 273, fy(40), 22, 1, p.accent2);
            fill_rect_in_strip(strip_y, 295, fy(39),  3, 3, p.accent2);
            fill_rect_in_strip(strip_y, 219, fy(57), 74, 1, p.border);
            for (int tx = 219; tx <= 293; tx += 6) {
                const bool tall = ((tx - 219) % 18 == 0);
                fill_rect_in_strip(strip_y, tx, fy(tall ? 53 : 55), 1, tall ? 4 : 2, tall ? p.accent : p.dim);
            }

            // 4-corner targeting reticle brackets around helmet
            fill_rect_in_strip(strip_y, 301, fy(27), 6, 1, p.accent2);
            fill_rect_in_strip(strip_y, 301, fy(27), 1, 6, p.accent2);
            fill_rect_in_strip(strip_y, 337, fy(27), 6, 1, p.accent2);
            fill_rect_in_strip(strip_y, 342, fy(27), 1, 6, p.accent2);
            fill_rect_in_strip(strip_y, 301, fy(61), 6, 1, p.accent2);
            fill_rect_in_strip(strip_y, 301, fy(56), 1, 6, p.accent2);
            fill_rect_in_strip(strip_y, 337, fy(61), 6, 1, p.accent2);
            fill_rect_in_strip(strip_y, 342, fy(56), 1, 6, p.accent2);

            draw_sprite_4bpp_in_strip(strip_y, 306, fy(28),
                                      theme_art::kPipBoyPowerArmorW, theme_art::kPipBoyPowerArmorH,
                                      theme_art::kPipBoyPowerArmor4bpp, vt_pal);

            fill_rect_in_strip(strip_y, 20, fy(50), 190, 1, p.border);
            draw_brackets();
            break;
        }

        case PipBoyBanner::RadarCompass: {
            // Circular CRT radar scope + Fallout compass bar + S.P.E.C.I.A.L. bar equalizer
            fill_rect_in_strip(strip_y, 212, fy(26), 134, 37, p.bg_dark);
            fill_rect_in_strip(strip_y, 212, fy(26),   1, 37, p.border);

            static constexpr const char kSpec[8] = "SPECIAL";
            static constexpr int8_t kSpecH[7] = { 7, 5, 8, 6, 9, 6, 8 };
            for (int i = 0; i < 7; ++i) {
                const int lx = 221 + i * 11;
                const int h  = kSpecH[i];
                fill_rect_in_strip(strip_y, lx, fy(29),     5, 10, p.track_d);
                fill_rect_in_strip(strip_y, lx, fy(39 - h), 5,  h, (i == 4) ? p.accent2 : p.accent);
                char ch[2] = { kSpec[i], '\0' };
                draw_micro_text_in_strip(strip_y, lx + 1, fy(41), ch, p.dim);
            }

            // Fallout bottom compass ruler (W .. N .. E + quest & waypoint markers)
            fill_rect_in_strip(strip_y, 217, fy(50), 81, 1, p.accent);
            for (int tx = 219; tx <= 295; tx += 4) {
                const bool maj = ((tx - 219) % 16 == 0);
                fill_rect_in_strip(strip_y, tx, fy(51), 1, maj ? 3 : 2, maj ? p.accent2 : p.dim);
            }
            fill_rect_in_strip(strip_y, 239, fy(48), 4, 4, p.accent2);
            fill_rect_in_strip(strip_y, 240, fy(49), 2, 2, p.bg_dark);
            fill_rect_in_strip(strip_y, 275, fy(48), 3, 3, p.accent2);
            draw_micro_text_in_strip(strip_y, 219, fy(55), "W", p.dim);
            draw_micro_text_in_strip(strip_y, 255, fy(55), "N", p.accent2);
            draw_micro_text_in_strip(strip_y, 291, fy(55), "E", p.dim);

            // Precomputed 33x33 circular CRT radar scope centered at (324, 44)
            draw_sprite_4bpp_in_strip(strip_y, 308, fy(28),
                                      theme_art::kPipBoyRadarW, theme_art::kPipBoyRadarH,
                                      theme_art::kPipBoyRadar4bpp, vt_pal);

            fill_rect_in_strip(strip_y, 20, fy(50), 188, 1, p.border);
            draw_brackets();
            break;
        }

        case PipBoyBanner::VaultTecStat:
        default: {
            // Wide Fallout VAULT-TEC corporate wordmark emblem (84x28) + Pip-Boy 3000 mini-CRT monitor (32x32)
            fill_rect_in_strip(strip_y, 214, fy(26), 90, 37, p.bg_dark);
            fill_rect_in_strip(strip_y, 214, fy(26),  1, 37, p.border);
            for (int gy = 31; gy <= 59; gy += 7) {
                fill_rect_in_strip(strip_y, 216, fy(gy), 87, 1, p.track_d);
            }
            draw_sprite_4bpp_in_strip(strip_y, 217, fy(30),
                                      theme_art::kPipBoyVaultTecWideW, theme_art::kPipBoyVaultTecWideH,
                                      theme_art::kPipBoyVaultTecWide4bpp, vt_pal);

            // Square far-right slot: Pip-Boy 3000 mini-CRT EKG terminal monitor (32x32)
            fill_rect_in_strip(strip_y, 305, fy(26), 41, 37, p.bg_dark);
            fill_rect_in_strip(strip_y, 304, fy(26),  1, 37, p.border);
            draw_sprite_4bpp_in_strip(strip_y, 309, fy(28),
                                      theme_art::kPipBoyCrtTileW, theme_art::kPipBoyCrtTileH,
                                      theme_art::kPipBoyCrtTile4bpp, vt_pal);

            fill_rect_in_strip(strip_y, 20, fy(50), 190, 1, p.border);
            draw_brackets();
            break;
        }
    }

    draw_text_in_strip(strip_y, 22, fy(29), "GAME BUB // GEM OS", p.text, 24);
    draw_text_in_strip(strip_y, 22, fy(40), "v" GEM_OS_VERSION, p.accent2, 20);
    draw_text_in_strip(strip_y, 22, fy(53), hero_sub, p.accent, 31);
}

void MenuRenderer::draw_home_hero_banner(int strip_y, const char* hero_sub) {
    const auto& p = pal();

    if (theme_ == UiTheme::Synthwave) {
        // Original Retro Synthwave Hero Banner (y = 25..63)
        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        fill_rect_in_strip(strip_y, 13, 26, 334, 9,  p.bg_dark);
        fill_rect_in_strip(strip_y, 13, 35, 334, 8,  p.bar_dk);
        fill_rect_in_strip(strip_y, 13, 43, 334, 7,  rgb888_to_argb1555(36, 20, 56));
        // Sliced synthwave sunset sun on the right
        fill_rect_in_strip(strip_y, 294, 28, 24, 4, p.amber);
        fill_rect_in_strip(strip_y, 288, 32, 36, 4, p.amber);
        fill_rect_in_strip(strip_y, 284, 37, 44, 4, rgb888_to_argb1555(255, 128, 72));
        fill_rect_in_strip(strip_y, 282, 42, 48, 3, p.accent2);
        fill_rect_in_strip(strip_y, 282, 46, 48, 3, p.accent2);
        // Horizon neon bar + retro floor grid lines
        fill_rect_in_strip(strip_y, 13, 50, 334, 1, p.accent2);
        fill_rect_in_strip(strip_y, 13, 54, 334, 1, p.track_d);
        fill_rect_in_strip(strip_y, 13, 59, 334, 1, p.border);
        for (int gx = 38; gx <= 326; gx += 36) {
            fill_rect_in_strip(strip_y, gx, 51, 1, 12, p.track_d);
        }
        // Outer neon banner frame
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 63, 336, 1, p.accent);
        fill_rect_in_strip(strip_y, 12, 25, 1, 39, p.border);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);
        // Hero banner branding text
        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.amber, 20);
        draw_text_in_strip(strip_y, 22, 52, hero_sub, p.accent, 34);
    } else if (theme_ == UiTheme::Mascot) {
        // Gem Mascot Emerald Circuit Hero Banner (y = 25..63)
        constexpr uint16_t kSky0    = rgb888_to_argb1555(10, 26, 19);
        constexpr uint16_t kSky1    = rgb888_to_argb1555(14, 36, 26);
        constexpr uint16_t kSky2    = rgb888_to_argb1555(18, 48, 34);
        constexpr uint16_t kTrace   = rgb888_to_argb1555(30, 86, 58);
        constexpr uint16_t kTraceHi = rgb888_to_argb1555(56, 168, 96);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        fill_rect_in_strip(strip_y, 13, 26, 334, 12, kSky0);
        fill_rect_in_strip(strip_y, 13, 38, 334, 12, kSky1);
        fill_rect_in_strip(strip_y, 13, 50, 334, 13, kSky2);

        // PCB circuit trace pattern behind the mascot (inspired by boot_splash.png)
        fill_rect_in_strip(strip_y, 248, 31, 44, 1, kTrace);
        fill_rect_in_strip(strip_y, 244, 30, 3, 3, kTraceHi);
        fill_rect_in_strip(strip_y, 264, 37, 36, 1, kTrace);
        fill_rect_in_strip(strip_y, 260, 36, 3, 3, kTraceHi);
        fill_rect_in_strip(strip_y, 252, 43, 48, 1, kTrace);
        fill_rect_in_strip(strip_y, 248, 42, 3, 3, kTraceHi);
        fill_rect_in_strip(strip_y, 270, 56, 28, 1, kTrace);
        fill_rect_in_strip(strip_y, 266, 55, 3, 3, kTraceHi);
        // Decorative pixel stars (gold, cyan, spike-orange)
        fill_rect_in_strip(strip_y, 232, 32, 1, 5, p.amber);
        fill_rect_in_strip(strip_y, 230, 34, 5, 1, p.amber);
        fill_rect_in_strip(strip_y, 290, 29, 1, 3, p.gbc);
        fill_rect_in_strip(strip_y, 289, 30, 3, 1, p.gbc);
        fill_rect_in_strip(strip_y, 282, 46, 1, 3, p.accent2);
        fill_rect_in_strip(strip_y, 281, 47, 3, 1, p.accent2);

        // Horizon rule separating title and status
        fill_rect_in_strip(strip_y, 13, 50, 286, 1, kTrace);

        // Outer frame with dino-green / spike-orange trim
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 63, 168, 1, p.accent);
        fill_rect_in_strip(strip_y, 180, 63, 168, 1, p.accent2);
        fill_rect_in_strip(strip_y, 12, 25, 3, 39, p.accent);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);

        // Mascot pixel-art sprite (Bub with thumbs-up & rainbow Game Bub!)
        draw_sprite_4bpp_in_strip(strip_y, 304, 27,
                                  mascot::kBannerW, mascot::kBannerH,
                                  mascot::kBanner4bpp, mascot::kPalette);

        // Hero banner branding text
        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.amber, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent2, 20);
        draw_text_in_strip(strip_y, 22, 53, hero_sub, p.accent, 30);
    } else if (theme_ == UiTheme::DmgClassic) {
        // 1989 DMG-01 Olive Dot-Matrix LCD Hero Banner
        constexpr uint16_t kLcdGrid   = rgb888_to_argb1555(128, 160, 16);
        constexpr uint16_t kDmgMaroon = rgb888_to_argb1555(144, 32, 88);
        constexpr uint16_t kDmgNavy   = rgb888_to_argb1555(40, 48, 120);
        constexpr uint16_t kLedRed    = rgb888_to_argb1555(216, 36, 56);
        constexpr uint16_t kLedGlow   = rgb888_to_argb1555(255, 168, 168);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        // Subtle dot-matrix vertical grid in the right field
        for (int gx = 204; gx <= 296; gx += 6) {
            fill_rect_in_strip(strip_y, gx, 33, 1, 27, kLcdGrid);
        }
        // Iconic DMG lens twin pin-stripes (maroon + navy) along top-right
        fill_rect_in_strip(strip_y, 188, 28, 108, 1, kDmgMaroon);
        fill_rect_in_strip(strip_y, 188, 30, 108, 1, kDmgNavy);
        // Left bezel frame + tiny glowing red BATTERY LED
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.accent);
        fill_rect_in_strip(strip_y, 12, 62, 336, 2, p.accent);
        fill_rect_in_strip(strip_y, 12, 25, 2, 39, p.accent);
        fill_rect_in_strip(strip_y, 346, 25, 2, 39, p.accent);
        fill_rect_in_strip(strip_y, 16, 42, 3, 3, kLedRed);
        fill_rect_in_strip(strip_y, 16, 42, 1, 1, kLedGlow);
        fill_rect_in_strip(strip_y, 23, 50, 274, 1, p.border);

        draw_sprite_4bpp_in_strip(strip_y, 306, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconDmg4bpp, theme_art::kPalDmg);

        draw_text_in_strip(strip_y, 23, 29, "GAME BUB // GEM OS", p.text, 20);
        draw_text_in_strip(strip_y, 23, 40, "v" GEM_OS_VERSION, kDmgMaroon, 20);
        draw_text_in_strip(strip_y, 23, 53, hero_sub, p.text, 31);
    } else if (theme_ == UiTheme::SuperFamicom) {
        // Super Famicom 16-Bit Warm Shell + 4-Color Button Bar Hero Banner
        constexpr uint16_t kRecess  = rgb888_to_argb1555(224, 220, 212);
        constexpr uint16_t kVent    = rgb888_to_argb1555(192, 188, 180);
        constexpr uint16_t kSfcRed  = rgb888_to_argb1555(216, 36, 40);
        constexpr uint16_t kSfcYel  = rgb888_to_argb1555(232, 180, 16);
        constexpr uint16_t kSfcGrn  = rgb888_to_argb1555(24, 148, 72);
        constexpr uint16_t kSfcBlu  = rgb888_to_argb1555(28, 92, 216);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        fill_rect_in_strip(strip_y, 294, 26, 53, 36, kRecess);
        // Subtle 16-bit console cooling vent grooves
        fill_rect_in_strip(strip_y, 220, 31, 66, 2, kVent);
        fill_rect_in_strip(strip_y, 220, 36, 66, 2, kVent);
        fill_rect_in_strip(strip_y, 220, 41, 66, 2, kVent);
        fill_rect_in_strip(strip_y, 22, 50, 268, 1, p.border);

        // Outer frame + 4-color left vertical rail + 4-color bottom stripe
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);
        fill_rect_in_strip(strip_y, 12, 26, 3, 9,  kSfcRed);
        fill_rect_in_strip(strip_y, 12, 35, 3, 9,  kSfcYel);
        fill_rect_in_strip(strip_y, 12, 44, 3, 9,  kSfcGrn);
        fill_rect_in_strip(strip_y, 12, 53, 3, 9,  kSfcBlu);
        fill_rect_in_strip(strip_y, 12,  62, 84, 2, kSfcRed);
        fill_rect_in_strip(strip_y, 96,  62, 84, 2, kSfcYel);
        fill_rect_in_strip(strip_y, 180, 62, 84, 2, kSfcGrn);
        fill_rect_in_strip(strip_y, 264, 62, 84, 2, kSfcBlu);

        draw_sprite_4bpp_in_strip(strip_y, 305, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconSfc4bpp, theme_art::kPalSfc);

        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent, 20);
        draw_text_in_strip(strip_y, 22, 52, hero_sub, p.green, 31);
    } else if (theme_ == UiTheme::AtomicPurple) {
        // 90s Atomic Purple Translucent Shell + Gold Copper PCB Traces
        constexpr uint16_t kLay0   = rgb888_to_argb1555(20, 10, 38);
        constexpr uint16_t kLay1   = rgb888_to_argb1555(30, 16, 54);
        constexpr uint16_t kLay2   = rgb888_to_argb1555(42, 22, 74);
        constexpr uint16_t kTrace  = rgb888_to_argb1555(136, 100, 32);
        constexpr uint16_t kPad    = rgb888_to_argb1555(244, 196, 64);
        constexpr uint16_t kSheen  = rgb888_to_argb1555(132, 88, 200);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        fill_rect_in_strip(strip_y, 13, 26, 334, 12, kLay0);
        fill_rect_in_strip(strip_y, 13, 38, 334, 12, kLay1);
        fill_rect_in_strip(strip_y, 13, 50, 334, 13, kLay2);

        // Exposed gold PCB traces & copper via pads
        fill_rect_in_strip(strip_y, 232, 31, 64, 1, kTrace);
        fill_rect_in_strip(strip_y, 228, 30, 3, 3, kPad);
        fill_rect_in_strip(strip_y, 248, 37, 48, 1, kTrace);
        fill_rect_in_strip(strip_y, 244, 36, 3, 3, kPad);
        fill_rect_in_strip(strip_y, 236, 44, 60, 1, kTrace);
        fill_rect_in_strip(strip_y, 232, 43, 3, 3, kPad);
        fill_rect_in_strip(strip_y, 262, 56, 34, 1, kTrace);
        fill_rect_in_strip(strip_y, 258, 55, 3, 3, kPad);
        // Subtle translucent plastic gloss highlight
        fill_rect_in_strip(strip_y, 272, 27, 22, 1, kSheen);
        fill_rect_in_strip(strip_y, 278, 29, 14, 1, kSheen);
        fill_rect_in_strip(strip_y, 13, 50, 286, 1, p.border);

        // Outer frame with electric lime rail + lavender/gold bottom border
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 63, 168, 1, p.accent);
        fill_rect_in_strip(strip_y, 180, 63, 168, 1, p.accent2);
        fill_rect_in_strip(strip_y, 12, 25, 3, 39, p.fill);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);

        draw_sprite_4bpp_in_strip(strip_y, 306, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconAtomic4bpp, theme_art::kPalAtomic);

        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent2, 20);
        draw_text_in_strip(strip_y, 22, 53, hero_sub, p.fill, 31);
    } else if (theme_ == UiTheme::GbaIndigo) {
        // 2001 GBA Royal Indigo Shell + Light-Gray Trim + Green Power LED
        constexpr uint16_t kInd0   = rgb888_to_argb1555(24, 24, 72);
        constexpr uint16_t kInd1   = rgb888_to_argb1555(36, 36, 102);
        constexpr uint16_t kInd2   = rgb888_to_argb1555(48, 46, 128);
        constexpr uint16_t kSpkDot = rgb888_to_argb1555(16, 16, 48);
        constexpr uint16_t kLedHi  = rgb888_to_argb1555(200, 255, 212);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        fill_rect_in_strip(strip_y, 13, 26, 334, 12, kInd0);
        fill_rect_in_strip(strip_y, 13, 38, 334, 12, kInd1);
        fill_rect_in_strip(strip_y, 13, 50, 334, 13, kInd2);

        // Glowing emerald GBA Power LED + tiny speaker grille dots
        fill_rect_in_strip(strip_y, 286, 30, 4, 4, p.green);
        fill_rect_in_strip(strip_y, 287, 31, 2, 2, kLedHi);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                fill_rect_in_strip(strip_y, 274 + c * 5, 39 + r * 4, 2, 2, kSpkDot);
            }
        }
        // Light-gray shoulder accent trim along upper-right
        fill_rect_in_strip(strip_y, 256, 26, 42, 2, p.accent2);
        fill_rect_in_strip(strip_y, 13, 50, 286, 1, p.border);

        // Outer frame with GBA light-gray rail + periwinkle/green bottom trim
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 63, 168, 1, p.accent);
        fill_rect_in_strip(strip_y, 180, 63, 168, 1, p.green);
        fill_rect_in_strip(strip_y, 12, 25, 3, 39, p.accent2);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);

        draw_sprite_4bpp_in_strip(strip_y, 306, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconIndigo4bpp, theme_art::kPalIndigo);

        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent2, 20);
        draw_text_in_strip(strip_y, 22, 53, hero_sub, p.green, 31);
    } else if (theme_ == UiTheme::AmberCrt) {
        // Warm Zero-Blue-Light Amber Phosphor CRT Monitor Hero Banner
        constexpr uint16_t kCrtBg   = rgb888_to_argb1555(8, 4, 0);
        constexpr uint16_t kScan    = rgb888_to_argb1555(22, 12, 0);
        constexpr uint16_t kGridDim = rgb888_to_argb1555(72, 40, 4);
        constexpr uint16_t kWave    = rgb888_to_argb1555(255, 200, 64);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, kCrtBg);
        // Subtle horizontal CRT phosphor scanlines
        for (int ly = 27; ly < 63; ly += 2) {
            fill_rect_in_strip(strip_y, 13, ly, 334, 1, kScan);
        }
        // Subtle oscilloscope reticle + amber waveform pulse on right
        fill_rect_in_strip(strip_y, 224, 41, 72, 1, kGridDim);
        for (int gx = 232; gx <= 288; gx += 14) {
            fill_rect_in_strip(strip_y, gx, 37, 1, 9, kGridDim);
        }
        // Crisp phosphor oscilloscope wave trace
        fill_rect_in_strip(strip_y, 226, 41, 10, 1, p.accent2);
        fill_rect_in_strip(strip_y, 236, 37, 2, 5, kWave);
        fill_rect_in_strip(strip_y, 238, 35, 5, 2, kWave);
        fill_rect_in_strip(strip_y, 243, 37, 2, 9, kWave);
        fill_rect_in_strip(strip_y, 245, 45, 5, 2, kWave);
        fill_rect_in_strip(strip_y, 250, 41, 2, 5, kWave);
        fill_rect_in_strip(strip_y, 252, 41, 12, 1, p.accent2);
        fill_rect_in_strip(strip_y, 264, 38, 2, 4, kWave);
        fill_rect_in_strip(strip_y, 266, 36, 6, 2, kWave);
        fill_rect_in_strip(strip_y, 272, 38, 2, 7, kWave);
        fill_rect_in_strip(strip_y, 274, 44, 6, 2, kWave);
        fill_rect_in_strip(strip_y, 280, 41, 14, 1, p.accent2);

        fill_rect_in_strip(strip_y, 13, 50, 286, 1, kGridDim);

        // Crisp amber CRT bezel border
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 63, 336, 1, p.accent);
        fill_rect_in_strip(strip_y, 12, 25, 3, 39, p.accent);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);

        draw_sprite_4bpp_in_strip(strip_y, 306, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconAmber4bpp, theme_art::kPalAmber);

        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent2, 20);
        draw_text_in_strip(strip_y, 22, 53, hero_sub, p.accent, 31);
    } else if (theme_ == UiTheme::QuestRpg) {
        // Classic 8-Bit / 16-Bit RPG Royal Blue Dialogue Box with Double White Frame
        constexpr uint16_t kRpg0 = rgb888_to_argb1555(24, 56, 168);
        constexpr uint16_t kRpg1 = rgb888_to_argb1555(16, 40, 128);
        constexpr uint16_t kRpg2 = rgb888_to_argb1555(10, 24, 88);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, kRpg2);
        fill_rect_in_strip(strip_y, 14, 27, 332, 12, kRpg0);
        fill_rect_in_strip(strip_y, 14, 39, 332, 12, kRpg1);
        fill_rect_in_strip(strip_y, 14, 51, 332, 11, kRpg2);

        // Twinkling RPG magic sparkles
        fill_rect_in_strip(strip_y, 236, 31, 1, 5, p.accent);
        fill_rect_in_strip(strip_y, 234, 33, 5, 1, p.accent);
        fill_rect_in_strip(strip_y, 278, 35, 1, 3, p.gbc);
        fill_rect_in_strip(strip_y, 277, 36, 3, 1, p.gbc);
        fill_rect_in_strip(strip_y, 256, 43, 1, 3, p.text);
        fill_rect_in_strip(strip_y, 255, 44, 3, 1, p.text);
        fill_rect_in_strip(strip_y, 22, 50, 272, 1, rgb888_to_argb1555(64, 108, 208));

        // Authentic double-pixel crisp white RPG window frame + golden corner studs
        fill_rect_in_strip(strip_y, 13, 25, 334, 1, p.border);
        fill_rect_in_strip(strip_y, 13, 63, 334, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 26, 1, 37, p.border);
        fill_rect_in_strip(strip_y, 347, 26, 1, 37, p.border);
        // Inner white rule
        fill_rect_in_strip(strip_y, 15, 27, 330, 1, p.text);
        fill_rect_in_strip(strip_y, 15, 61, 330, 1, p.text);
        fill_rect_in_strip(strip_y, 14, 28, 1, 33, p.text);
        fill_rect_in_strip(strip_y, 345, 28, 1, 33, p.text);
        // Gold corner gems
        fill_rect_in_strip(strip_y, 13, 26, 2, 2, p.accent);
        fill_rect_in_strip(strip_y, 345, 26, 2, 2, p.accent);
        fill_rect_in_strip(strip_y, 13, 61, 2, 2, p.accent);
        fill_rect_in_strip(strip_y, 345, 61, 2, 2, p.accent);

        draw_sprite_4bpp_in_strip(strip_y, 306, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconQuest4bpp, theme_art::kPalQuest);

        draw_text_in_strip(strip_y, 22, 30, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent, 20);
        draw_text_in_strip(strip_y, 22, 52, hero_sub, p.gbc, 31);
    } else if (theme_ == UiTheme::SakuraTwilight) {
        // Cozy Twilight Plum Dusk + Distant Ridge + Drifting Cherry Blossoms
        constexpr uint16_t kDusk0  = rgb888_to_argb1555(28, 18, 46);
        constexpr uint16_t kDusk1  = rgb888_to_argb1555(46, 26, 64);
        constexpr uint16_t kDusk2  = rgb888_to_argb1555(72, 36, 76);
        constexpr uint16_t kRidge  = rgb888_to_argb1555(26, 16, 40);
        constexpr uint16_t kPetalW = rgb888_to_argb1555(255, 224, 236);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        fill_rect_in_strip(strip_y, 13, 26, 334, 12, kDusk0);
        fill_rect_in_strip(strip_y, 13, 38, 334, 12, kDusk1);
        fill_rect_in_strip(strip_y, 13, 50, 334, 13, kDusk2);

        // Soft twilight mountain ridge silhouette along lower right
        fill_rect_in_strip(strip_y, 210, 56, 86, 7, kRidge);
        fill_rect_in_strip(strip_y, 222, 53, 56, 3, kRidge);
        fill_rect_in_strip(strip_y, 236, 50, 26, 3, kRidge);
        fill_rect_in_strip(strip_y, 274, 52, 26, 4, kRidge);

        // Drifting pink cherry-blossom petals & lantern-gold twilight stars
        fill_rect_in_strip(strip_y, 220, 32, 3, 2, p.accent);
        fill_rect_in_strip(strip_y, 222, 33, 2, 2, kPetalW);
        fill_rect_in_strip(strip_y, 246, 40, 3, 2, p.accent);
        fill_rect_in_strip(strip_y, 268, 30, 2, 2, kPetalW);
        fill_rect_in_strip(strip_y, 286, 45, 3, 2, p.accent);
        fill_rect_in_strip(strip_y, 262, 48, 2, 2, p.accent);
        fill_rect_in_strip(strip_y, 236, 29, 1, 3, p.accent2);
        fill_rect_in_strip(strip_y, 235, 30, 3, 1, p.accent2);
        fill_rect_in_strip(strip_y, 282, 34, 1, 3, p.accent2);
        fill_rect_in_strip(strip_y, 281, 35, 3, 1, p.accent2);

        fill_rect_in_strip(strip_y, 13, 50, 222, 1, p.border);

        // Frame with sakura-pink rail + pink/gold bottom trim
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 63, 168, 1, p.accent);
        fill_rect_in_strip(strip_y, 180, 63, 168, 1, p.accent2);
        fill_rect_in_strip(strip_y, 12, 25, 3, 39, p.accent);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);

        draw_sprite_4bpp_in_strip(strip_y, 306, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconSakura4bpp, theme_art::kPalSakura);

        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent2, 20);
        draw_text_in_strip(strip_y, 22, 53, hero_sub, p.accent, 31);
    } else if (theme_ == UiTheme::ArcadeCabinet) {
        // Midnight Coin-Op Arcade Cabinet Marquee Hero Banner
        constexpr uint16_t kArc0 = rgb888_to_argb1555(10, 10, 22);
        constexpr uint16_t kArc1 = rgb888_to_argb1555(20, 16, 38);

        fill_rect_in_strip(strip_y, 12, 25, 336, 39, kArc0);
        fill_rect_in_strip(strip_y, 13, 38, 334, 24, kArc1);

        // Glowing coin-op marquee top header bar (yellow + red)
        fill_rect_in_strip(strip_y, 12, 25, 336, 2, p.accent);
        fill_rect_in_strip(strip_y, 15, 27, 332, 1, p.accent2);

        // Arcade checkerboard racing accent strip near right horizon
        for (int cx = 216; cx < 296; cx += 8) {
            fill_rect_in_strip(strip_y, cx,     48, 4, 2, p.accent);
            fill_rect_in_strip(strip_y, cx + 4, 50, 4, 2, p.accent2);
        }
        // Neon arcade stars
        fill_rect_in_strip(strip_y, 238, 33, 1, 5, p.accent);
        fill_rect_in_strip(strip_y, 236, 35, 5, 1, p.accent);
        fill_rect_in_strip(strip_y, 272, 36, 1, 3, p.gbc);
        fill_rect_in_strip(strip_y, 271, 37, 3, 1, p.gbc);
        fill_rect_in_strip(strip_y, 288, 32, 2, 2, p.fill);

        fill_rect_in_strip(strip_y, 15, 50, 198, 1, p.border);

        // Frame with marquee red left rail + cobalt right rail + red/yellow/cobalt bottom trim
        fill_rect_in_strip(strip_y, 12, 25, 3, 39, p.accent2);
        fill_rect_in_strip(strip_y, 346, 25, 2, 39, p.gbc);
        fill_rect_in_strip(strip_y, 12,  62, 112, 2, p.accent2);
        fill_rect_in_strip(strip_y, 124, 62, 112, 2, p.accent);
        fill_rect_in_strip(strip_y, 236, 62, 112, 2, p.gbc);

        draw_sprite_4bpp_in_strip(strip_y, 306, 28,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconArcade4bpp, theme_art::kPalArcade);

        draw_text_in_strip(strip_y, 22, 30, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.accent, 20);
        draw_text_in_strip(strip_y, 22, 52, hero_sub, p.fill, 31);
    } else if (theme_ == UiTheme::PipBoy) {
        draw_pipboy_hero_banner_at(strip_y, 0, hero_sub, pipboy_banner_, pipboy_vault_num_);
    } else {
        // Minimalistic Monochrome Hero Banner (Light / Dark)
        fill_rect_in_strip(strip_y, 12, 25, 336, 39, p.panel);
        fill_rect_in_strip(strip_y, 12, 25, 336, 1, p.border);
        fill_rect_in_strip(strip_y, 12, 63, 336, 1, p.accent);
        fill_rect_in_strip(strip_y, 12, 25, 3, 39, p.accent);
        fill_rect_in_strip(strip_y, 347, 25, 1, 39, p.border);
        fill_rect_in_strip(strip_y, 22, 50, 260, 1, p.border);

        // Minimalist geometric Game Bub handheld emblem on the right (44x26)
        constexpr int hx = 294;
        constexpr int hy = 31;
        // Shoulder buttons
        fill_rect_in_strip(strip_y, hx + 4,  hy,     10, 2, p.border);
        fill_rect_in_strip(strip_y, hx + 30, hy,     10, 2, p.border);
        // Handheld shell outline & body
        fill_rect_in_strip(strip_y, hx + 1,  hy + 2, 42, 23, p.accent);
        fill_rect_in_strip(strip_y, hx,      hy + 3, 44, 21, p.accent);
        fill_rect_in_strip(strip_y, hx + 2,  hy + 4, 40, 19, p.bg_dark);
        // Centered screen bezel
        fill_rect_in_strip(strip_y, hx + 12, hy + 6, 20, 14, p.accent);
        fill_rect_in_strip(strip_y, hx + 14, hy + 8, 16, 10, p.panel);
        // Left D-pad
        fill_rect_in_strip(strip_y, hx + 4,  hy + 12, 6, 2, p.accent);
        fill_rect_in_strip(strip_y, hx + 6,  hy + 10, 2, 6, p.accent);
        // Right ABXY buttons
        fill_rect_in_strip(strip_y, hx + 36, hy + 10, 2, 2, p.accent);
        fill_rect_in_strip(strip_y, hx + 38, hy + 12, 2, 2, p.accent);
        fill_rect_in_strip(strip_y, hx + 34, hy + 12, 2, 2, p.dim);
        fill_rect_in_strip(strip_y, hx + 36, hy + 14, 2, 2, p.dim);

        // Hero banner branding text
        draw_text_in_strip(strip_y, 22, 29, "GAME BUB // GEM OS", p.text, 24);
        draw_text_in_strip(strip_y, 22, 40, "v" GEM_OS_VERSION, p.dim, 20);
        draw_text_in_strip(strip_y, 22, 53, hero_sub, p.text, 31);
    }
}

void MenuRenderer::draw_header_bar(int strip_y, const char* title, uint16_t title_col, int max_chars) {
    const auto& p = pal();
    fill_rect_in_strip(strip_y, 0, 0, WIDTH, 22, p.bar);
    fill_rect_in_strip(strip_y, 0, 22, WIDTH, 1, p.border);
    draw_text_in_strip(strip_y, 8, 7, title, title_col, max_chars);
    if (max_chars <= 40) {
        draw_header_theme_badge_right(strip_y);
    }
}

void MenuRenderer::draw_footer_bar(int strip_y, const char* hint, int max_chars) {
    const auto& p = pal();
    fill_rect_in_strip(strip_y, 0, 220, WIDTH, 20, p.bar);
    fill_rect_in_strip(strip_y, 0, 219, WIDTH, 1, p.border);
    draw_text_in_strip(strip_y, 8, 226, hint, p.dim, max_chars);
}

void MenuRenderer::draw_meter_osd_in_strip(int strip_y, const char* prefix, int pct, bool warn_zero, bool mono_2bit, int osd_y) {
    const int OSD_Y     = osd_y;
    constexpr int OSD_H = 24;
    constexpr int OSD_X = 90;
    constexpr int OSD_W = 180;
    if (strip_y >= OSD_Y + OSD_H || strip_y + STRIP_H <= OSD_Y) return;

    const auto& p = pal();
    pct = std::clamp(pct, 0, 100);
    const uint16_t col_bg     = mono_2bit ? osd_theme::BLACK : p.bar_dk;
    const uint16_t col_border = mono_2bit ? osd_theme::WHITE : p.accent;
    const uint16_t col_text   = mono_2bit ? osd_theme::WHITE : p.text;
    const uint16_t col_track  = mono_2bit ? osd_theme::GRAY  : p.track;
    const uint16_t col_fill   = mono_2bit ? osd_theme::WHITE
                                          : ((warn_zero && pct == 0) ? p.warn : p.fill);

    char label[64];
    std::snprintf(label, sizeof(label), "%s %3d%%", prefix, pct);

    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, OSD_H, col_bg);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, 1, col_border);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y + OSD_H - 1, OSD_W, 1, col_border);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, 1, OSD_H, col_border);
    fill_rect_in_strip(strip_y, OSD_X + OSD_W - 1, OSD_Y, 1, OSD_H, col_border);

    const int lbl_px = std::min(measure_text_px(label), 96);
    draw_text_px_in_strip(strip_y, OSD_X + 8, OSD_Y + 8, label, col_text, lbl_px);

    const int bar_x = OSD_X + 8 + lbl_px + 6;
    const int bar_y = OSD_Y + 8;
    const int bar_w = std::max(40, (OSD_X + OSD_W - 10) - bar_x);
    const int bar_h = 8;
    const int fill_w = (pct * bar_w) / 100;
    fill_rect_in_strip(strip_y, bar_x, bar_y, bar_w, bar_h, col_track);
    if (fill_w > 0) {
        fill_rect_in_strip(strip_y, bar_x, bar_y, fill_w, bar_h, col_fill);
    }
}

void MenuRenderer::draw_volume_osd_in_strip(int strip_y, uint8_t volume, bool headphones, bool mono_2bit, int osd_y) {
    int pct = (static_cast<int>(volume) * 100 + 127) / 255;
    draw_meter_osd_in_strip(strip_y, headphones ? TRW("HP", 5) : TRW("VOL", 5), pct, true, mono_2bit, osd_y);
}

void MenuRenderer::draw_brightness_osd_in_strip(int strip_y, float brightness, bool mono_2bit, int osd_y) {
    int pct = static_cast<int>(std::clamp(brightness, 0.0f, 1.0f) * 100.0f + 0.5f);
    draw_meter_osd_in_strip(strip_y, TRW("BRI", 5), pct, false, mono_2bit, osd_y);
}

void MenuRenderer::draw_toast_in_strip(int strip_y, bool mono_2bit) {
    if (!toast_visible_ || toast_msg_.empty()) return;
    constexpr int TOAST_Y = 188;
    constexpr int TOAST_H = 22;
    if (strip_y >= TOAST_Y + TOAST_H || strip_y + STRIP_H <= TOAST_Y) return;

    const auto& p = pal();
    constexpr int kMaxTextPx = WIDTH - 36; // 324 px
    const int text_px = std::min(measure_text_px(toast_msg_), kMaxTextPx);
    const int w = text_px + 20;
    const int x = (WIDTH - w) / 2;

    const uint16_t col_bg     = mono_2bit ? osd_theme::BLACK : p.bar_dk;
    const uint16_t col_border = mono_2bit ? osd_theme::WHITE : p.accent;
    const uint16_t col_text   = mono_2bit ? osd_theme::WHITE : p.text;

    fill_rect_in_strip(strip_y, x, TOAST_Y, w, TOAST_H, col_bg);
    fill_rect_in_strip(strip_y, x, TOAST_Y, w, 1, col_border);
    fill_rect_in_strip(strip_y, x, TOAST_Y + TOAST_H - 1, w, 1, col_border);
    fill_rect_in_strip(strip_y, x, TOAST_Y, 1, TOAST_H, col_border);
    fill_rect_in_strip(strip_y, x + w - 1, TOAST_Y, 1, TOAST_H, col_border);
    draw_text_px_in_strip(strip_y, x + 10, TOAST_Y + 7, toast_msg_.c_str(), col_text, text_px);
}

void MenuRenderer::draw_overlays_in_strip(int strip_y, bool mono_2bit) {
    if (is_capturing_screenshot()) return;
    if (osd_visible_) {
        if (osd_is_bri_) draw_brightness_osd_in_strip(strip_y, osd_bri_, mono_2bit);
        else             draw_volume_osd_in_strip(strip_y, osd_volume_, osd_hp_, mono_2bit);
    }
    if (toast_visible_) draw_toast_in_strip(strip_y, mono_2bit);
}

void MenuRenderer::write_strip_raw(hal::FpgaBus& fpga, int y_start, int rows, const uint16_t* buf) {
    if (rows <= 0 || !buf) return;
    if (cap_fp_) {
        if (cap_ok_ && cap_png_ && cap_row_rgb_) {
            auto png = static_cast<png_structp>(cap_png_);
            if (setjmp(png_jmpbuf(png))) {
                ESP_LOGW(TAG, "Screenshot png_write_row failed at y=%d (free=%u, largest=%u)",
                         y_start,
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                cap_ok_ = false;
            } else {
                for (int row = 0; row < rows && (y_start + row) < HEIGHT; ++row) {
                    const uint16_t* src = buf + static_cast<size_t>(row) * WIDTH;
                    uint8_t* dst = cap_row_rgb_;
                    for (int x = 0; x < WIDTH; ++x) {
                        uint16_t p = src[x];
                        uint8_t r5 = static_cast<uint8_t>((p >> 10) & 0x1Fu);
                        uint8_t g5 = static_cast<uint8_t>((p >> 5)  & 0x1Fu);
                        uint8_t b5 = static_cast<uint8_t>(p & 0x1Fu);
                        dst[x * 3 + 0] = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
                        dst[x * 3 + 1] = static_cast<uint8_t>((g5 << 3) | (g5 >> 2));
                        dst[x * 3 + 2] = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
                    }
                    png_write_row(png, cap_row_rgb_);
                }
            }
        }
        return;
    }

    const uint32_t off = static_cast<uint32_t>(y_start) * WIDTH * sizeof(uint16_t);
    fpga.write_overlay(off, {buf, static_cast<size_t>(rows) * WIDTH});
}

static inline uint16_t crt_bezel_pixel(int x, int y_out, int32_t ux, int32_t vy,
                                       int32_t edge_px_q4, int32_t brush) {
    const int32_t d_out_q4 = -edge_px_q4;
    const int32_t light_q8 = (-ux * 140 - vy * 192) >> 14; // +top-left, -bottom-right
    int32_t lvl = 0;
    if (d_out_q4 < 26) {
        // Inner beveled glass lip catchlight
        lvl = 38 + ((light_q8 * 22) >> 8);
    } else if (d_out_q4 < 56) {
        // Deep recessed gasket groove
        lvl = 14 + ((light_q8 * 6) >> 8);
    } else {
        // Brushed olive-gunmetal outer casing + subtle 4-corner hex screws
        lvl = 28 + ((light_q8 * 10) >> 8) + brush;
        if (d_out_q4 >= 72) {
            const int cx_s = (x < MenuRenderer::WIDTH / 2) ? 4 : (MenuRenderer::WIDTH - 5);
            const int cy_s = (y_out < MenuRenderer::HEIGHT / 2) ? 4 : (MenuRenderer::HEIGHT - 5);
            const int dx_s = x - cx_s;
            const int dy_s = y_out - cy_s;
            if (dx_s == 0 && dy_s == 0) {
                lvl -= 14;
            } else if (dx_s == -1 && dy_s == -1) {
                lvl += 12;
            }
        }
    }
    lvl = std::clamp<int32_t>(lvl, 4, 96);
    const uint8_t r8 = static_cast<uint8_t>((lvl * 204) >> 8);
    const uint8_t g8 = static_cast<uint8_t>(lvl);
    const uint8_t b8 = static_cast<uint8_t>((lvl * 194) >> 8);
    return rgb888_to_argb1555(r8, g8, b8);
}

static inline void crt_pace_frame(int64_t t0_us, int target_ms) {
#ifdef ESP_PLATFORM
    const int64_t elapsed_ms = (esp_timer_get_time() - t0_us) / 1000;
    if (elapsed_ms < target_ms) {
        vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>(target_ms - elapsed_ms)));
    }
#else
    (void)t0_us;
    (void)target_ms;
#endif
}

bool MenuRenderer::advance_crt_scanline(int64_t now_us) {
    if (!is_crt_animating()) return false;

    auto next_rand = [&]() -> uint32_t {
        uint32_t x = crt_rng_ ^ static_cast<uint32_t>(now_us & 0xFFFF'FFFFu);
        if (x == 0u) x = 0x51A7BEEFu;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        crt_rng_ = x;
        return x;
    };

    auto schedule_next_pause = [&]() {
        const uint32_t r = next_rand();
        // ~15% chance of a brief Pip-Boy voltage-hiccup follow-up roll (0.9-1.7s),
        // otherwise an organic calm pause every few seconds (2.5-7.5s).
        const int64_t pause_us = ((r & 0xFFu) < 38u)
                                     ? (900'000LL + static_cast<int64_t>((r >> 8) % 800'000u))
                                     : (2'500'000LL + static_cast<int64_t>((r >> 8) % 5'000'000u));
        crt_next_sweep_us_ = now_us + pause_us;
    };

    // Calm interval between sweeps: stay off-screen until the next randomized trigger
    if (crt_sweep_y_ < 0) {
        if (crt_next_sweep_us_ == 0) {
            schedule_next_pause();
            return false;
        }
        if (now_us < crt_next_sweep_us_) return false;
        const uint32_t r    = next_rand();
        crt_prev_sweep_y_   = -1;
        crt_sweep_y_q4_     = 0;
        crt_sweep_y_        = 0;
        // 1.125..2.0625 px/frame @ 60 Hz (~2.2-4.0s silky-smooth phosphor roll)
        crt_sweep_step_q4_  = 18 + static_cast<int>(r & 15u);
        crt_last_step_us_   = now_us;
        return true;
    }

    if (crt_last_step_us_ == 0) {
        crt_last_step_us_ = now_us;
        return false;
    }
    static constexpr int64_t kStepUs = 16'667; // 60 FPS smooth vertical phosphor roll
    if (now_us - crt_last_step_us_ < kStepUs) return false;
    crt_prev_sweep_y_ = crt_sweep_y_;
    const int steps = std::min<int>(4, static_cast<int>((now_us - crt_last_step_us_) / kStepUs));
    crt_last_step_us_ += static_cast<int64_t>(steps) * kStepUs;
    if (now_us - crt_last_step_us_ > kStepUs * 2) {
        crt_last_step_us_ = now_us;
    }
    crt_sweep_y_q4_ += steps * crt_sweep_step_q4_;
    crt_sweep_y_ = crt_sweep_y_q4_ >> 4;
    if (crt_sweep_y_ >= HEIGHT + 28) {
        // Leading edge and full 28px upward phosphor trail have cleanly exited below the bottom bezel
        crt_sweep_y_    = -1;
        crt_sweep_y_q4_ = -16;
        schedule_next_pause();
    }
    return true;
}

uint32_t MenuRenderer::next_anim_wait_ms(int64_t now_us, bool allow_crt_sweep) const {
    uint32_t wait_ms = 100u;
    if (allow_crt_sweep && is_crt_sweep_active()) {
        static constexpr int64_t kCrtStepUs = 16'667;
        if (crt_last_step_us_ == 0) {
            wait_ms = std::min<uint32_t>(wait_ms, 16u);
        } else {
            const int64_t rem_us = (crt_last_step_us_ + kCrtStepUs) - now_us;
            const uint32_t rem_ms = (rem_us <= 0) ? 1u : static_cast<uint32_t>((rem_us + 999) / 1000);
            wait_ms = std::min(wait_ms, std::clamp<uint32_t>(rem_ms, 1u, 17u));
        }
    }
    if (is_marquee_animating()) {
        const auto& m = marquee_;
        if (m.phase == MarqueeState::Phase::ScrollForward ||
            m.phase == MarqueeState::Phase::ScrollBack) {
            static constexpr int64_t kMarqStepUs = 20'000;
            const int64_t rem_us = (m.last_step_us + kMarqStepUs) - now_us;
            const uint32_t rem_ms = (rem_us <= 0) ? 1u : static_cast<uint32_t>((rem_us + 999) / 1000);
            wait_ms = std::min(wait_ms, std::clamp<uint32_t>(rem_ms, 1u, 20u));
        } else {
            const int64_t hold_us = (m.phase == MarqueeState::Phase::HoldStart) ? 850'000 : 950'000;
            const int64_t rem_us  = (m.phase_since_us + hold_us) - now_us;
            const uint32_t rem_ms = (rem_us <= 0) ? 1u : static_cast<uint32_t>((rem_us + 999) / 1000);
            wait_ms = std::min(wait_ms, std::clamp<uint32_t>(rem_ms, 1u, 30u));
        }
    }
    return wait_ms;
}

void MenuRenderer::set_crt_dirty_band(int y0, int y1) {
    if (cap_fp_) {
        clear_crt_dirty_band();
        return;
    }
    y0 = std::clamp(y0, 0, static_cast<int>(HEIGHT) - 1);
    y1 = std::clamp(y1, 0, static_cast<int>(HEIGHT) - 1);
    if (y0 <= y1) {
        crt_dirty_y0_ = y0;
        crt_dirty_y1_ = y1;
    } else {
        clear_crt_dirty_band();
    }
}

void MenuRenderer::crt_src_to_out_band(int src_y0, int src_y1, int& out_y0, int& out_y1) const {
    src_y0 = std::clamp(src_y0, 0, static_cast<int>(HEIGHT) - 1);
    src_y1 = std::clamp(src_y1, 0, static_cast<int>(HEIGHT) - 1);
    int y0 = HEIGHT;
    int y1 = -1;
    for (int y = 0; y < HEIGHT; ++y) {
        const int hi = static_cast<int>(crt_lut::max_src_y[y]);
        const int lo = std::max(0, (static_cast<int>(HEIGHT) - 1) -
                                       static_cast<int>(crt_lut::max_src_y[(HEIGHT - 1) - y]) - 1);
        if (hi >= src_y0 && lo <= src_y1) {
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    }
    if (y0 <= y1) {
        out_y0 = std::max(0, y0 - 1);
        out_y1 = std::min(static_cast<int>(HEIGHT) - 1, y1 + 1);
    } else {
        out_y0 = 0;
        out_y1 = HEIGHT - 1;
    }
}

void MenuRenderer::set_crt_dirty_src_band(int src_y0, int src_y1) {
    if (cap_fp_) {
        clear_crt_dirty_band();
        return;
    }
    int y0 = 0, y1 = HEIGHT - 1;
    crt_src_to_out_band(src_y0, src_y1, y0, y1);
    set_crt_dirty_band(y0, y1);
}

void MenuRenderer::expand_crt_dirty_src_band(int src_y0, int src_y1) {
    if (cap_fp_) {
        clear_crt_dirty_band();
        return;
    }
    int y0 = 0, y1 = HEIGHT - 1;
    crt_src_to_out_band(src_y0, src_y1, y0, y1);
    crt_dirty_y0_ = std::min(crt_dirty_y0_, y0);
    crt_dirty_y1_ = std::max(crt_dirty_y1_, y1);
}

bool MenuRenderer::crt_src_range_needed(int src_y0, int src_y1) const {
    if (cap_fp_ || !ui_theme_has_crt_curve(theme_)) return true;
    const int d0 = std::clamp(crt_dirty_y0_, 0, static_cast<int>(HEIGHT) - 1);
    const int d1 = std::clamp(crt_dirty_y1_, 0, static_cast<int>(HEIGHT) - 1);
    if (d0 <= 0 && d1 >= static_cast<int>(HEIGHT) - 1) return true;
    const int req_y0 = (d0 == 0)
                           ? 0
                           : std::max(0, (static_cast<int>(HEIGHT) - 1) -
                                             static_cast<int>(crt_lut::max_src_y[(HEIGHT - 1) - d0]) - 2);
    const int req_y1 = (d1 >= static_cast<int>(HEIGHT) - 1)
                           ? (static_cast<int>(HEIGHT) - 1)
                           : std::min<int>(static_cast<int>(HEIGHT) - 1,
                                           static_cast<int>(crt_lut::max_src_y[d1]) + 1);
    return (src_y1 >= req_y0) && (src_y0 <= req_y1);
}

void MenuRenderer::arm_crt_sweep_dirty_band() {
    if (cap_fp_) {
        clear_crt_dirty_band();
        return;
    }
    int y0 = HEIGHT;
    int y1 = -1;
    auto expand = [&](int sy) {
        if (sy >= 0) {
            y0 = std::min(y0, std::max(0, sy - 27));
            y1 = std::max(y1, std::min(static_cast<int>(HEIGHT) - 1, sy));
        }
    };
    expand(crt_prev_sweep_y_);
    expand(crt_sweep_y_);
    if (y0 <= y1) {
        crt_dirty_y0_ = y0;
        crt_dirty_y1_ = y1;
    } else {
        clear_crt_dirty_band();
    }
}

void MenuRenderer::arm_crt_marquee_dirty_band() {
    if (cap_fp_ || !marquee_.active) {
        clear_crt_dirty_band();
        return;
    }
    set_crt_dirty_src_band(marquee_.y - 1, marquee_.y + 8);
}

void MenuRenderer::expand_crt_marquee_dirty_band() {
    if (cap_fp_ || !marquee_.active) return;
    expand_crt_dirty_src_band(marquee_.y - 1, marquee_.y + 8);
}

void MenuRenderer::warp_crt_row(int y_out, int cur_sy, int cur_rows, uint16_t* dst_row) const {
    const int32_t  vy       = crt_lut::v_q14[y_out];
    const int32_t  vscale_i = static_cast<int32_t>(crt_lut::v_scale_q14[y_out]);
    const uint32_t v2       = crt_lut::v2_q10[y_out];
    const uint32_t gy2      = crt_lut::gy2_q10[y_out];
    const int32_t  brush    = (y_out & 1) ? 2 : 0;
    const uint16_t* const mul_tbl = (y_out & 1) ? crt_lut::mul_odd_q8 : crt_lut::mul_even_q8;

    auto paint_bezel_span = [&](int x_lo, int x_hi) {
        for (int x = x_lo; x <= x_hi; ++x) {
            const int32_t ux = crt_lut::u_q14[x];
            const int32_t us = (ux * vscale_i) >> 14;
            const int32_t vs = (vy * static_cast<int32_t>(crt_lut::u_scale_q14[x])) >> 14;
            const int32_t ax = (us < 0) ? -us : us;
            const int32_t ay = (vs < 0) ? -vs : vs;
            const int32_t edge_px_q4 = crt_lut::calc_edge_px_q4(ax, ay);
            dst_row[x] = crt_bezel_pixel(x, y_out, ux, vy, edge_px_q4, brush);
        }
    };

    const int gx0 = crt_lut::glass_x0[y_out];
    if (gx0 == 255) {
        paint_bezel_span(0, WIDTH - 1);
        return;
    }
    const int gx1 = (WIDTH - 1) - static_cast<int>(crt_lut::glass_x1_off[y_out]);
    if (gx0 > 0) paint_bezel_span(0, gx0 - 1);
    if (gx1 < WIDTH - 1) paint_bezel_span(gx1 + 1, WIDTH - 1);

    // Animated Pip-Boy rolling phosphor refresh bar (28px soft translucent upward trail)
    const auto& tint = pipboy_crt_tint(pipboy_color_);
    const uint32_t t_gl_r = tint.glare_r_q8;
    const uint32_t t_gl_g = tint.glare_g_q8;
    const uint32_t t_gl_b = tint.glare_b_q8;
    uint32_t sweep_r_q8 = 0;
    uint32_t sweep_g_q8 = 0;
    uint32_t sweep_b_q8 = 0;
    bool     has_sweep  = false;
    if (crt_sweep_y_ >= 0) {
        const int dist = crt_sweep_y_ - y_out;
        if (dist >= 0 && dist < 28) {
            static constexpr uint16_t kSweepG[28] = {
                1220, 1024, 860, 740, 650, 580, 520, 465,
                 415,  370, 330, 292, 258, 226, 198, 172,
                 148,  126, 106,  88,  72,  58,  46,  36,
                  27,   20,  14,   8
            };
            const uint32_t sw   = kSweepG[dist];
            const uint32_t core = (dist <= 2) ? (sw >> 3) : 0u;
            sweep_r_q8 = ((sw * tint.sweep_r_q8) >> 8) + core;
            sweep_g_q8 = ((sw * tint.sweep_g_q8) >> 8) + core;
            sweep_b_q8 = ((sw * tint.sweep_b_q8) >> 8) + core;
            has_sweep  = true;
        }
    }

    // Build 24-entry source row pointer table once per row (zero branch/mul in X loop)
    const int win_lo  = std::max(0, cur_sy - CRT_PREV_H);
    const int win_hi  = cur_sy + cur_rows - 1;
    const int win_len = win_hi - win_lo + 1;
    const uint16_t* row_ptrs[CRT_PREV_H + STRIP_H];
    for (int i = 0; i < win_len; ++i) {
        const int y = win_lo + i;
        row_ptrs[i] = (y >= cur_sy)
                          ? (strip_ + static_cast<size_t>(y - cur_sy) * WIDTH)
                          : (crt_prev_ + static_cast<size_t>(y - (cur_sy - CRT_PREV_H)) * WIDTH);
    }
    const int max_row_idx = win_len - 1;

    // Narrow curved inner-bezel rim shadow pixels (~5.3% of frame)
    auto paint_rim_span = [&](int x_lo, int x_hi) {
        for (int x = x_lo; x <= x_hi; ++x) {
            const int32_t ux = crt_lut::u_q14[x];
            const int32_t us = (ux * vscale_i) >> 14;
            const int32_t vs = (vy * static_cast<int32_t>(crt_lut::u_scale_q14[x])) >> 14;
            const int32_t ax = (us < 0) ? -us : us;
            const int32_t ay = (vs < 0) ? -vs : vs;

            const int32_t edge_px_q4 = crt_lut::calc_edge_px_q4(ax, ay);
            const uint32_t rim_q8 = (edge_px_q4 < 72)
                                        ? static_cast<uint32_t>(108 + ((edge_px_q4 * 134711) >> 16))
                                        : 256u;
            const uint32_t mul_q8 = (static_cast<uint32_t>(mul_tbl[(crt_lut::u2_q10[x] + v2) >> 3]) * rim_q8) >> 8;

            int32_t xs_q4 = ((us + 16384) * crt_lut::kCxQ4) >> 14;
            int32_t ys_q4 = ((vs + 16384) * crt_lut::kCyQ4) >> 14;
            xs_q4 = std::clamp<int32_t>(xs_q4, 0, (WIDTH - 1) * 16 - 1);
            ys_q4 = std::clamp<int32_t>(ys_q4, 0, (HEIGHT - 1) * 16 - 1);

            const int x0 = xs_q4 >> 4;
            const int y0 = ys_q4 >> 4;
            const int r0_idx = std::clamp(y0 - win_lo, 0, max_row_idx);
            const int r1_idx = std::clamp(y0 + 1 - win_lo, 0, max_row_idx);
            const uint16_t* const r0 = row_ptrs[r0_idx];
            const uint16_t* const r1 = row_ptrs[r1_idx];
            const uint16_t p00 = r0[x0];
            const uint16_t p10 = r0[x0 + 1];
            const uint16_t p01 = r1[x0];
            const uint16_t p11 = r1[x0 + 1];

            const uint32_t gd_idx  = (crt_lut::gx2_q10[x] + gy2) >> 6;
            const uint32_t gl_base = (gd_idx < 64u) ? crt_lut::glare_g_q8[gd_idx] : 0u;
            uint32_t gl_r_q8 = (gl_base * t_gl_r) >> 8;
            uint32_t gl_g_q8 = (gl_base * t_gl_g) >> 8;
            uint32_t gl_b_q8 = (gl_base * t_gl_b) >> 8;
            if (has_sweep) {
                gl_r_q8 += (sweep_r_q8 * rim_q8) >> 8;
                gl_g_q8 += (sweep_g_q8 * rim_q8) >> 8;
                gl_b_q8 += (sweep_b_q8 * rim_q8) >> 8;
            }

            if (((p00 ^ p10) | (p00 ^ p01) | (p00 ^ p11)) == 0) {
                const uint32_t r5 = std::min<uint32_t>(31u, (static_cast<uint32_t>((p00 >> 10) & 31u) * mul_q8 + gl_r_q8 + 128u) >> 8);
                const uint32_t g5 = std::min<uint32_t>(31u, (static_cast<uint32_t>((p00 >> 5)  & 31u) * mul_q8 + gl_g_q8 + 128u) >> 8);
                const uint32_t b5 = std::min<uint32_t>(31u, (static_cast<uint32_t>(p00 & 31u)         * mul_q8 + gl_b_q8 + 128u) >> 8);
                dst_row[x] = static_cast<uint16_t>(0x8000u | (r5 << 10) | (g5 << 5) | b5);
            } else {
                const uint32_t fx  = crt_lut::kSharpLut[xs_q4 & 15];
                const uint32_t fy  = crt_lut::kSharpLut[ys_q4 & 15];
                const uint32_t ifx = 16u - fx;
                const uint32_t ify = 16u - fy;
                const uint32_t w00 = ifx * ify;
                const uint32_t w10 = fx  * ify;
                const uint32_t w01 = ifx * fy;
                const uint32_t w11 = fx  * fy;
                const uint32_t rb_q8 =
                    (((static_cast<uint32_t>(p00 & 0x7C00u) << 6) | (p00 & 0x001Fu)) * w00) +
                    (((static_cast<uint32_t>(p10 & 0x7C00u) << 6) | (p10 & 0x001Fu)) * w10) +
                    (((static_cast<uint32_t>(p01 & 0x7C00u) << 6) | (p01 & 0x001Fu)) * w01) +
                    (((static_cast<uint32_t>(p11 & 0x7C00u) << 6) | (p11 & 0x001Fu)) * w11);
                const uint32_t g_q8 =
                    static_cast<uint32_t>((p00 >> 5) & 31u) * w00 +
                    static_cast<uint32_t>((p10 >> 5) & 31u) * w10 +
                    static_cast<uint32_t>((p01 >> 5) & 31u) * w01 +
                    static_cast<uint32_t>((p11 >> 5) & 31u) * w11;
                const uint32_t r5 = std::min<uint32_t>(31u, ((rb_q8 >> 16) * mul_q8 + (gl_r_q8 << 8) + 32768u) >> 16);
                const uint32_t g5 = std::min<uint32_t>(31u, (g_q8          * mul_q8 + (gl_g_q8 << 8) + 32768u) >> 16);
                const uint32_t b5 = std::min<uint32_t>(31u, ((rb_q8 & 0xFFFFu) * mul_q8 + (gl_b_q8 << 8) + 32768u) >> 16);
                dst_row[x] = static_cast<uint16_t>(0x8000u | (r5 << 10) | (g5 << 5) | b5);
            }
        }
    };

    const int ix0 = crt_lut::inner_x0[y_out];
    if (ix0 == 255) {
        paint_rim_span(gx0, gx1);
        return;
    }
    const int ix1 = (WIDTH - 1) - static_cast<int>(crt_lut::inner_x1_off[y_out]);
    if (gx0 < ix0) paint_rim_span(gx0, ix0 - 1);
    if (ix1 < gx1) paint_rim_span(ix1 + 1, gx1);

    // Hot interior glass span (84.4% of frame): zero edge checks, zero divisions, zero clamps, SWAR solid-quad fast path
    if (!has_sweep) {
        for (int x = ix0; x <= ix1; ++x) {
            const int32_t us = (static_cast<int32_t>(crt_lut::u_q14[x]) * vscale_i) >> 14;
            const int32_t vs = (vy * static_cast<int32_t>(crt_lut::u_scale_q14[x])) >> 14;
            const int32_t xs_q4 = ((us + 16384) * crt_lut::kCxQ4) >> 14;
            const int32_t ys_q4 = ((vs + 16384) * crt_lut::kCyQ4) >> 14;

            const int x0 = xs_q4 >> 4;
            const int y0 = ys_q4 >> 4;
            const uint16_t* const r0 = row_ptrs[y0 - win_lo];
            const uint16_t* const r1 = row_ptrs[y0 + 1 - win_lo];
            const uint16_t p00 = r0[x0];
            const uint16_t p10 = r0[x0 + 1];
            const uint16_t p01 = r1[x0];
            const uint16_t p11 = r1[x0 + 1];

            const uint32_t mul_q8 = mul_tbl[(crt_lut::u2_q10[x] + v2) >> 3];
            const uint32_t gd_idx = (crt_lut::gx2_q10[x] + gy2) >> 6;

            if (((p00 ^ p10) | (p00 ^ p01) | (p00 ^ p11)) == 0) {
                if (gd_idx >= 64u) {
                    uint32_t rb = (static_cast<uint32_t>(p00 & 0x7C00u) << 6) | (p00 & 0x001Fu);
                    rb = rb * mul_q8 + 0x00800080u;
                    const uint32_t g5 = (static_cast<uint32_t>((p00 >> 5) & 0x1Fu) * mul_q8 + 128u) >> 8;
                    dst_row[x] = static_cast<uint16_t>(0x8000u | ((rb >> 14) & 0x7C00u) | (g5 << 5) | ((rb >> 8) & 0x1Fu));
                } else {
                    const uint32_t gl_base = crt_lut::glare_g_q8[gd_idx];
                    const uint32_t r5 = std::min<uint32_t>(31u, (static_cast<uint32_t>((p00 >> 10) & 31u) * mul_q8 + ((gl_base * t_gl_r) >> 8) + 128u) >> 8);
                    const uint32_t g5 = std::min<uint32_t>(31u, (static_cast<uint32_t>((p00 >> 5)  & 31u) * mul_q8 + ((gl_base * t_gl_g) >> 8) + 128u) >> 8);
                    const uint32_t b5 = std::min<uint32_t>(31u, (static_cast<uint32_t>(p00 & 31u)         * mul_q8 + ((gl_base * t_gl_b) >> 8) + 128u) >> 8);
                    dst_row[x] = static_cast<uint16_t>(0x8000u | (r5 << 10) | (g5 << 5) | b5);
                }
            } else {
                const uint32_t fx  = crt_lut::kSharpLut[xs_q4 & 15];
                const uint32_t fy  = crt_lut::kSharpLut[ys_q4 & 15];
                const uint32_t ifx = 16u - fx;
                const uint32_t ify = 16u - fy;
                const uint32_t w00 = ifx * ify;
                const uint32_t w10 = fx  * ify;
                const uint32_t w01 = ifx * fy;
                const uint32_t w11 = fx  * fy;
                const uint32_t rb_q8 =
                    (((static_cast<uint32_t>(p00 & 0x7C00u) << 6) | (p00 & 0x001Fu)) * w00) +
                    (((static_cast<uint32_t>(p10 & 0x7C00u) << 6) | (p10 & 0x001Fu)) * w10) +
                    (((static_cast<uint32_t>(p01 & 0x7C00u) << 6) | (p01 & 0x001Fu)) * w01) +
                    (((static_cast<uint32_t>(p11 & 0x7C00u) << 6) | (p11 & 0x001Fu)) * w11);
                const uint32_t g_q8 =
                    static_cast<uint32_t>((p00 >> 5) & 31u) * w00 +
                    static_cast<uint32_t>((p10 >> 5) & 31u) * w10 +
                    static_cast<uint32_t>((p01 >> 5) & 31u) * w01 +
                    static_cast<uint32_t>((p11 >> 5) & 31u) * w11;
                if (gd_idx >= 64u) {
                    const uint32_t r5 = ((rb_q8 >> 16)     * mul_q8 + 32768u) >> 16;
                    const uint32_t g5 = (g_q8              * mul_q8 + 32768u) >> 16;
                    const uint32_t b5 = ((rb_q8 & 0xFFFFu) * mul_q8 + 32768u) >> 16;
                    dst_row[x] = static_cast<uint16_t>(0x8000u | (r5 << 10) | (g5 << 5) | b5);
                } else {
                    const uint32_t gl_base = crt_lut::glare_g_q8[gd_idx];
                    const uint32_t r5 = std::min<uint32_t>(31u, ((rb_q8 >> 16)     * mul_q8 + (gl_base * t_gl_r) + 32768u) >> 16);
                    const uint32_t g5 = std::min<uint32_t>(31u, (g_q8              * mul_q8 + (gl_base * t_gl_g) + 32768u) >> 16);
                    const uint32_t b5 = std::min<uint32_t>(31u, ((rb_q8 & 0xFFFFu) * mul_q8 + (gl_base * t_gl_b) + 32768u) >> 16);
                    dst_row[x] = static_cast<uint16_t>(0x8000u | (r5 << 10) | (g5 << 5) | b5);
                }
            }
        }
    } else {
        for (int x = ix0; x <= ix1; ++x) {
            const int32_t us = (static_cast<int32_t>(crt_lut::u_q14[x]) * vscale_i) >> 14;
            const int32_t vs = (vy * static_cast<int32_t>(crt_lut::u_scale_q14[x])) >> 14;
            const int32_t xs_q4 = ((us + 16384) * crt_lut::kCxQ4) >> 14;
            const int32_t ys_q4 = ((vs + 16384) * crt_lut::kCyQ4) >> 14;

            const int x0 = xs_q4 >> 4;
            const int y0 = ys_q4 >> 4;
            const uint16_t* const r0 = row_ptrs[y0 - win_lo];
            const uint16_t* const r1 = row_ptrs[y0 + 1 - win_lo];
            const uint16_t p00 = r0[x0];
            const uint16_t p10 = r0[x0 + 1];
            const uint16_t p01 = r1[x0];
            const uint16_t p11 = r1[x0 + 1];

            const uint32_t mul_q8  = mul_tbl[(crt_lut::u2_q10[x] + v2) >> 3];
            const uint32_t gd_idx  = (crt_lut::gx2_q10[x] + gy2) >> 6;
            const uint32_t gl_base = (gd_idx < 64u) ? crt_lut::glare_g_q8[gd_idx] : 0u;
            const uint32_t gl_r_q8 = sweep_r_q8 + ((gl_base * t_gl_r) >> 8);
            const uint32_t gl_g_q8 = sweep_g_q8 + ((gl_base * t_gl_g) >> 8);
            const uint32_t gl_b_q8 = sweep_b_q8 + ((gl_base * t_gl_b) >> 8);

            if (((p00 ^ p10) | (p00 ^ p01) | (p00 ^ p11)) == 0) {
                const uint32_t r5 = std::min<uint32_t>(31u, (static_cast<uint32_t>((p00 >> 10) & 31u) * mul_q8 + gl_r_q8 + 128u) >> 8);
                const uint32_t g5 = std::min<uint32_t>(31u, (static_cast<uint32_t>((p00 >> 5)  & 31u) * mul_q8 + gl_g_q8 + 128u) >> 8);
                const uint32_t b5 = std::min<uint32_t>(31u, (static_cast<uint32_t>(p00 & 31u)         * mul_q8 + gl_b_q8 + 128u) >> 8);
                dst_row[x] = static_cast<uint16_t>(0x8000u | (r5 << 10) | (g5 << 5) | b5);
            } else {
                const uint32_t fx  = crt_lut::kSharpLut[xs_q4 & 15];
                const uint32_t fy  = crt_lut::kSharpLut[ys_q4 & 15];
                const uint32_t ifx = 16u - fx;
                const uint32_t ify = 16u - fy;
                const uint32_t w00 = ifx * ify;
                const uint32_t w10 = fx  * ify;
                const uint32_t w01 = ifx * fy;
                const uint32_t w11 = fx  * fy;
                const uint32_t rb_q8 =
                    (((static_cast<uint32_t>(p00 & 0x7C00u) << 6) | (p00 & 0x001Fu)) * w00) +
                    (((static_cast<uint32_t>(p10 & 0x7C00u) << 6) | (p10 & 0x001Fu)) * w10) +
                    (((static_cast<uint32_t>(p01 & 0x7C00u) << 6) | (p01 & 0x001Fu)) * w01) +
                    (((static_cast<uint32_t>(p11 & 0x7C00u) << 6) | (p11 & 0x001Fu)) * w11);
                const uint32_t g_q8 =
                    static_cast<uint32_t>((p00 >> 5) & 31u) * w00 +
                    static_cast<uint32_t>((p10 >> 5) & 31u) * w10 +
                    static_cast<uint32_t>((p01 >> 5) & 31u) * w01 +
                    static_cast<uint32_t>((p11 >> 5) & 31u) * w11;
                const uint32_t r5 = std::min<uint32_t>(31u, ((rb_q8 >> 16)     * mul_q8 + (gl_r_q8 << 8) + 32768u) >> 16);
                const uint32_t g5 = std::min<uint32_t>(31u, (g_q8              * mul_q8 + (gl_g_q8 << 8) + 32768u) >> 16);
                const uint32_t b5 = std::min<uint32_t>(31u, ((rb_q8 & 0xFFFFu) * mul_q8 + (gl_b_q8 << 8) + 32768u) >> 16);
                dst_row[x] = static_cast<uint16_t>(0x8000u | (r5 << 10) | (g5 << 5) | b5);
            }
        }
    }
}

void MenuRenderer::render_crt_power_frame(hal::FpgaBus& fpga,
                                          int half_w, int half_h,
                                          int beam_boost_q8,
                                          int dot_radius_px, int dot_bright_q8,
                                          int y_lo, int y_hi) {
    if (!ensure_strip()) return;

    const auto& tint = pipboy_crt_tint(pipboy_color_);
    const int32_t bm_r = static_cast<int32_t>(tint.beam_r_q8);
    const int32_t bm_g = static_cast<int32_t>(tint.beam_g_q8);
    const int32_t bm_b = static_cast<int32_t>(tint.beam_b_q8);
    const int32_t gl_r = static_cast<int32_t>(tint.glare_r_q8);
    const int32_t gl_g = static_cast<int32_t>(tint.glare_g_q8);
    const int32_t gl_b = static_cast<int32_t>(tint.glare_b_q8);

    const int y_start = std::clamp(y_lo, 0, static_cast<int>(HEIGHT) - 1);
    const int y_end   = std::clamp(y_hi, y_start, static_cast<int>(HEIGHT) - 1);

    const int32_t dot_r2  = (dot_radius_px > 0) ? (dot_radius_px * dot_radius_px) : 0;
    const int32_t core_r2 = std::max<int32_t>(1, dot_r2 / 4);
    const int32_t inv_hw_q16 = (half_w > 0) ? (65536 / half_w) : 0;
    const int32_t inv_hh_q16 = (half_h > 0) ? (65536 / half_h) : 0;
    const int32_t inv_dr2_q16 = (dot_r2 > 0) ? (65536 / dot_r2) : 0;
    const int32_t inv_cr2_q16 = (dot_r2 > 0) ? (65536 / core_r2) : 0;

    for (int sy = y_start; sy <= y_end; sy += STRIP_H) {
        const int rows = std::min<int>(STRIP_H, y_end - sy + 1);
        for (int r = 0; r < rows; ++r) {
            const int y_out = sy + r;
            uint16_t* dst_row = strip_ + static_cast<size_t>(r) * WIDTH;
            const int32_t  vy       = crt_lut::v_q14[y_out];
            const int32_t  vscale_i = static_cast<int32_t>(crt_lut::v_scale_q14[y_out]);
            const uint32_t gy2      = crt_lut::gy2_q10[y_out];
            const int32_t  scan_q8  = (y_out & 1) ? 216 : 256;
            const int32_t  brush    = (y_out & 1) ? 2 : 0;
            const int32_t  dy_dot   = y_out - (HEIGHT / 2);
            const int32_t  dy_dot2  = dy_dot * dy_dot;
            const int      gx0      = crt_lut::glass_x0[y_out];
            const int      gx1      = (gx0 == 255) ? -1 : ((WIDTH - 1) - static_cast<int>(crt_lut::glass_x1_off[y_out]));
            const int      ix0      = crt_lut::inner_x0[y_out];
            const int      ix1      = (ix0 == 255) ? -1 : ((WIDTH - 1) - static_cast<int>(crt_lut::inner_x1_off[y_out]));

            for (int x = 0; x < WIDTH; ++x) {
                const int32_t ux = crt_lut::u_q14[x];
                const int32_t us = (ux * vscale_i) >> 14;
                const int32_t vs = (vy * static_cast<int32_t>(crt_lut::u_scale_q14[x])) >> 14;
                const int32_t ax = (us < 0) ? -us : us;
                const int32_t ay = (vs < 0) ? -vs : vs;

                if (x < gx0 || x > gx1) {
                    const int32_t edge_px_q4 = crt_lut::calc_edge_px_q4(ax, ay);
                    dst_row[x] = crt_bezel_pixel(x, y_out, ux, vy, edge_px_q4, brush);
                    continue;
                }

                // Base unlit dark CRT glass + subtle dome glass reflection (color-matched)
                const uint32_t gd_idx = (crt_lut::gx2_q10[x] + gy2) >> 6;
                const int32_t gl_5 = (gd_idx < 64u) ? ((static_cast<int32_t>(crt_lut::glare_g_q8[gd_idx]) * 180) >> 16) : 0;
                int32_t r5 = static_cast<int32_t>(tint.unlit_r5) + ((gl_5 * gl_r) >> 8);
                int32_t g5 = static_cast<int32_t>(tint.unlit_g5) + ((gl_5 * gl_g) >> 8);
                int32_t b5 = static_cast<int32_t>(tint.unlit_b5) + ((gl_5 * gl_b) >> 8);

                // Collapsing / expanding curved phosphor raster beam
                if (half_w > 0 && half_h > 0 && beam_boost_q8 > 0) {
                    const int32_t dx_px = (ax * crt_lut::kCxQ4) >> 18;
                    const int32_t dy_px = (ay * crt_lut::kCyQ4) >> 18;
                    if (dx_px <= half_w && dy_px <= half_h) {
                        const int32_t x_fall = 256 - (((dx_px * 72) * inv_hw_q16) >> 16);
                        const int32_t y_fall = 256 - (((dy_px * 96) * inv_hh_q16) >> 16);
                        int32_t inten = (beam_boost_q8 * x_fall) >> 8;
                        inten = (inten * y_fall) >> 8;
                        if (half_h >= 14) {
                            const int band = ((dy_px * 7) * inv_hh_q16) >> 16;
                            const int32_t echo_q8 = ((band & 1) == 0) ? 256 : 168;
                            inten = (inten * echo_q8) >> 8;
                            inten = (inten * scan_q8) >> 8;
                        }
                        const int32_t p5 = (inten * 31) >> 8;
                        r5 += (p5 * bm_r) >> 8;
                        g5 += (p5 * bm_g) >> 8;
                        b5 += (p5 * bm_b) >> 8;
                        if (inten > 160) {
                            const int32_t hot = ((inten - 160) * 28) >> 8;
                            r5 += hot;
                            g5 += hot;
                            b5 += hot;
                        }
                    } else if (dx_px <= half_w && dy_px > half_h && dy_px <= half_h + 5) {
                        const int32_t d_halo = dy_px - half_h;
                        const int32_t x_taper = 256 - (((dx_px * 128) * inv_hw_q16) >> 16);
                        const int32_t h_inten = ((((beam_boost_q8 * (6 - d_halo)) * 4681) >> 16) * x_taper) >> 8;
                        const int32_t h5 = (h_inten * 20) >> 8;
                        r5 += (h5 * bm_r) >> 8;
                        g5 += (h5 * bm_g) >> 8;
                        b5 += (h5 * bm_b) >> 8;
                    }
                }

                // Central pinpoint CRT cathode phosphor dot + glow halo
                if (dot_r2 > 0 && dot_bright_q8 > 0) {
                    const int32_t dx_dot = x - (WIDTH / 2);
                    const int32_t d2 = dx_dot * dx_dot + dy_dot2;
                    if (d2 < dot_r2) {
                        const int32_t fall = (((dot_r2 - d2) * dot_bright_q8) * inv_dr2_q16) >> 16;
                        const int32_t f5 = (fall * 31) >> 8;
                        r5 += (f5 * bm_r) >> 8;
                        g5 += (f5 * bm_g) >> 8;
                        b5 += (f5 * bm_b) >> 8;
                        if (d2 < core_r2) {
                            const int32_t core = (((core_r2 - d2) * dot_bright_q8) * inv_cr2_q16) >> 16;
                            const int32_t c5 = (core * 28) >> 8;
                            r5 += c5;
                            g5 += c5;
                            b5 += c5;
                        }
                    }
                }

                // Inner curved bezel rim drop shadow (skip for interior glass pixels)
                if (x < ix0 || x > ix1) {
                    const int32_t edge_px_q4 = crt_lut::calc_edge_px_q4(ax, ay);
                    if (edge_px_q4 < 72) {
                        const int32_t sh_q8 = 108 + ((edge_px_q4 * 134711) >> 16);
                        r5 = (r5 * sh_q8) >> 8;
                        g5 = (g5 * sh_q8) >> 8;
                        b5 = (b5 * sh_q8) >> 8;
                    }
                }

                r5 = std::clamp<int32_t>(r5, 0, 31);
                g5 = std::clamp<int32_t>(g5, 0, 31);
                b5 = std::clamp<int32_t>(b5, 0, 31);
                dst_row[x] = static_cast<uint16_t>(0x8000u | (static_cast<uint16_t>(r5) << 10) |
                                                   (static_cast<uint16_t>(g5) << 5) | static_cast<uint16_t>(b5));
            }
        }
        write_strip_raw(fpga, sy, rows, strip_);
    }
}

void MenuRenderer::render_crt_standby_blank(hal::FpgaBus& fpga, bool show_standby_hint) {
    if (!show_standby_hint) {
        render_crt_power_frame(fpga, 0, 0, 0, 0, 0);
        return;
    }
    if (!ensure_strip()) return;
    const auto& p = pal();
    const char* l1 = TRW("PIP-BUB STANDBY", 36);
    const char* l2 = TRW("Press POWER to wake", 36);
    const int l1_px = std::min(measure_text_px(l1), 36 * 8);
    const int l2_px = std::min(measure_text_px(l2), 36 * 8);
    const int saved_sweep = crt_sweep_y_;
    crt_sweep_y_ = -1; // Calm dark standby CRT with dim phosphor status text
    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        draw_text_px_in_strip(sy, (WIDTH - l1_px) / 2, 108, l1, p.dim, 36 * 8);
        draw_text_px_in_strip(sy, (WIDTH - l2_px) / 2, 124, l2, p.border, 36 * 8);
        flush_strip(fpga, sy, /*allow_crt=*/true);
    }
    crt_sweep_y_ = saved_sweep;
}

void MenuRenderer::play_crt_sleep_anim(hal::FpgaBus& fpga, bool show_standby_hint) {
    if (!ui_theme_has_crt_curve(theme_) || !ensure_strip()) return;
    struct KeyFrame { int hw, hh, beam, dr, db, ms; };
    // Smooth ~60 FPS CRT raster collapse -> white-hot horizontal beam -> cathode dot decay (~305 ms total)
    static constexpr KeyFrame kOffFrames[] = {
        { 172, 104, 155,  0,   0, 17 },
        { 172,  76, 185,  0,   0, 17 },
        { 172,  48, 218,  0,   0, 17 },
        { 172,  26, 250,  0,   0, 17 },
        { 172,  12, 288,  0,   0, 17 },
        { 170,   4, 330,  5, 130, 17 },
        { 152,   2, 360,  8, 210, 17 },
        { 108,   2, 348, 11, 268, 17 },
        {  62,   2, 326, 13, 305, 17 },
        {  24,   2, 295, 14, 330, 17 },
        {   0,   0,   0, 14, 320, 20 },
        {   0,   0,   0, 12, 260, 22 },
        {   0,   0,   0, 10, 195, 22 },
        {   0,   0,   0,  7, 130, 22 },
        {   0,   0,   0,  5,  78, 22 },
        {   0,   0,   0,  3,  38, 20 },
    };
    auto frame_ext = [](const KeyFrame& f) -> int {
        const int beam_ext = (f.hh > 0) ? (f.hh + 8) : 0;
        const int dot_ext  = (f.dr > 0) ? (f.dr + 2) : 0;
        return std::max(beam_ext, dot_ext) + 10;
    };
    int prev_ext = HEIGHT;
    for (size_t i = 0; i < sizeof(kOffFrames) / sizeof(kOffFrames[0]); ++i) {
        const auto& f = kOffFrames[i];
        const int cur_ext = frame_ext(f);
        const int span = (i == 0) ? HEIGHT : std::max(prev_ext, cur_ext);
        const int y0 = (span >= HEIGHT / 2) ? 0 : (HEIGHT / 2 - span);
        const int y1 = (span >= HEIGHT / 2) ? (HEIGHT - 1) : (HEIGHT / 2 + span);
        const int64_t t0 = esp_timer_get_time();
        render_crt_power_frame(fpga, f.hw, f.hh, f.beam, f.dr, f.db, y0, y1);
        crt_pace_frame(t0, f.ms);
        prev_ext = cur_ext;
    }
    if (show_standby_hint) {
        render_crt_standby_blank(fpga, true);
    } else {
        const int y0 = std::max(0, HEIGHT / 2 - prev_ext);
        const int y1 = std::min(static_cast<int>(HEIGHT) - 1, HEIGHT / 2 + prev_ext);
        render_crt_power_frame(fpga, 0, 0, 0, 0, 0, y0, y1);
    }
}

void MenuRenderer::play_crt_wake_anim(hal::FpgaBus& fpga) {
    if (!ui_theme_has_crt_curve(theme_) || !ensure_strip()) return;
    struct KeyFrame { int hw, hh, beam, dr, db, ms; };
    // Smooth ~60 FPS CRT cathode warm-up dot -> horizontal beam flash -> vertical raster bloom (~230 ms total)
    static constexpr KeyFrame kOnFrames[] = {
        {   0,   0,   0,  4,  90, 18 },
        {   0,   0,   0,  9, 210, 18 },
        {   0,   0,   0, 13, 315, 18 },
        {  36,   2, 315, 12, 285, 17 },
        {  92,   2, 345,  9, 230, 17 },
        { 148,   2, 355,  5, 145, 17 },
        { 172,   5, 325,  0,   0, 17 },
        { 172,  14, 282,  0,   0, 17 },
        { 172,  28, 245,  0,   0, 17 },
        { 172,  48, 210,  0,   0, 17 },
        { 172,  72, 180,  0,   0, 17 },
        { 172,  96, 150,  0,   0, 17 },
        { 172, 114, 125,  0,   0, 17 },
    };
    auto frame_ext = [](const KeyFrame& f) -> int {
        const int beam_ext = (f.hh > 0) ? (f.hh + 8) : 0;
        const int dot_ext  = (f.dr > 0) ? (f.dr + 2) : 0;
        return std::max(beam_ext, dot_ext) + 10;
    };
    int prev_ext = HEIGHT;
    for (size_t i = 0; i < sizeof(kOnFrames) / sizeof(kOnFrames[0]); ++i) {
        const auto& f = kOnFrames[i];
        const int cur_ext = frame_ext(f);
        const int span = (i == 0) ? HEIGHT : std::max(prev_ext, cur_ext);
        const int y0 = (span >= HEIGHT / 2) ? 0 : (HEIGHT / 2 - span);
        const int y1 = (span >= HEIGHT / 2) ? (HEIGHT - 1) : (HEIGHT / 2 + span);
        const int64_t t0 = esp_timer_get_time();
        render_crt_power_frame(fpga, f.hw, f.hh, f.beam, f.dr, f.db, y0, y1);
        crt_pace_frame(t0, f.ms);
        prev_ext = cur_ext;
    }
    crt_prev_sweep_y_  = -1;
    crt_sweep_y_       = 0;
    crt_sweep_y_q4_    = 0;
    crt_sweep_step_q4_ = 24;
    crt_last_step_us_  = esp_timer_get_time();
    crt_next_sweep_us_ = 0;
}

void MenuRenderer::render_pipboy_boot_terminal(hal::FpgaBus& fpga, int visible_lines, bool show_cursor,
                                               int last_line_chars) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    struct BootLine { const char* text; int y; bool centered; uint16_t col; };
    const BootLine kLines[] = {
        { "******* PIP-OS(R) V7.1.0.8 *******",        28,  true,  p.accent2 },
        { "COPYRIGHT 2075 ROBCO(R)",                   60,  false, p.accent  },
        { "LOADER V1.1 // GEM OS v" GEM_OS_VERSION,    76,  false, p.accent  },
        { "EXEC VERSION 41.10",                        92,  false, p.accent  },
        { "64K RAM SYSTEM // XC7A100T FPGA OK",       108,  false, p.accent  },
        { "38911 BYTES FREE",                         124,  false, p.dim     },
        { "NO HOLOTAPE FOUND",                        140,  false, p.dim     },
        { "LOAD ROM(1): DEITRIX 303",                 156,  false, p.accent  },
        { "> INITIALIZING GEMBOY BIOS... [OK]",       188,  false, p.accent2 },
    };
    constexpr int kTotal = static_cast<int>(sizeof(kLines) / sizeof(kLines[0]));
    const int n = std::clamp(visible_lines, 0, kTotal);

    int cur_x = 26;
    int cur_y = 60;
    int last_shown_len = 0;
    if (n > 0) {
        const auto& last = kLines[n - 1];
        const int full_len = static_cast<int>(std::strlen(last.text));
        last_shown_len = (last_line_chars < 0) ? full_len : std::clamp(last_line_chars, 0, full_len);
        const int lx = last.centered ? (WIDTH - full_len * 8) / 2 : 26;
        cur_x = std::min(WIDTH - 30, lx + last_shown_len * 8 + 2);
        cur_y = last.y;
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy, /*allow_crt=*/true);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        // Pip-Boy curved terminal corner brackets
        fill_rect_in_strip(sy, 18,  16, 324, 1, p.border);
        fill_rect_in_strip(sy, 18, 222, 324, 1, p.border);
        fill_rect_in_strip(sy, 18,  16,   2, 10, p.accent);
        fill_rect_in_strip(sy, 340, 16,   2, 10, p.accent);
        fill_rect_in_strip(sy, 18, 213,   2, 10, p.accent);
        fill_rect_in_strip(sy, 340, 213,  2, 10, p.accent);

        for (int i = 0; i < n; ++i) {
            const int len = static_cast<int>(std::strlen(kLines[i].text));
            const int lx  = kLines[i].centered ? (WIDTH - len * 8) / 2 : 26;
            const int mc  = (i == n - 1) ? std::min(39, last_shown_len) : 39;
            if (mc > 0) {
                draw_text_in_strip(sy, lx, kLines[i].y, kLines[i].text, kLines[i].col, mc);
            }
        }
        if (show_cursor) {
            fill_rect_in_strip(sy, cur_x, cur_y, 7, 8, p.accent2);
        }

        flush_strip(fpga, sy, /*allow_crt=*/true);
    }
}

void MenuRenderer::render_pipboy_boot_mascot(hal::FpgaBus& fpga, int title_chars, bool show_sub) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    const uint16_t kRadar = p.track;
    const uint16_t* const vt_pal   = theme_art::pipboy_palette(pipboy_color_);
    const uint16_t* const bub_pal  = mascot::pipboy_palette(pipboy_color_);
    constexpr int kMascotW = mascot::kCardW * 2; // 112 px
    constexpr int kMascotX = (WIDTH - kMascotW) / 2;
    constexpr int kMascotY = 28;
    const char* kTitle = "GemBoy, by Vault-Tec";
    const char* kSub   = "ROBCO PIP-OS  //  GEM OS READY";
    const int title_len   = static_cast<int>(std::strlen(kTitle));
    const int shown_title = (title_chars < 0) ? title_len : std::clamp(title_chars, 0, title_len);
    const int title_x     = (WIDTH - title_len * 8) / 2;
    const int sub_x       = (WIDTH - static_cast<int>(std::strlen(kSub)) * 8) / 2;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy, /*allow_crt=*/true);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        // Pip-Boy curved CRT outer corner brackets
        fill_rect_in_strip(sy, 18,  16, 324, 1, p.border);
        fill_rect_in_strip(sy, 18, 222, 324, 1, p.border);
        fill_rect_in_strip(sy, 18,  16,   2, 14, p.accent2);
        fill_rect_in_strip(sy, 340, 16,   2, 14, p.accent2);
        fill_rect_in_strip(sy, 18, 209,   2, 14, p.accent2);
        fill_rect_in_strip(sy, 340, 209,  2, 14, p.accent2);

        // Flanking Vault-Tec winged ring emblems + subtle radar horizon lines
        draw_sprite_4bpp_in_strip(sy, 34, 72,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconPipBoy4bpp, vt_pal);
        draw_sprite_4bpp_in_strip(sy, WIDTH - 34 - theme_art::kIconW, 72,
                                  theme_art::kIconW, theme_art::kIconH,
                                  theme_art::kIconPipBoy4bpp, vt_pal);
        fill_rect_in_strip(sy, 34, 110, 44, 1, kRadar);
        fill_rect_in_strip(sy, WIDTH - 34 - 44, 110, 44, 1, kRadar);

        // 2x scaled Pip-Boy phosphor Bub mascot giving thumbs-up
        draw_sprite_4bpp_scaled_in_strip(sy, kMascotX, kMascotY,
                                         mascot::kCardW, mascot::kCardH,
                                         mascot::kCard4bpp, bub_pal, 2);

        // Phosphor pedestal divider + "GemBoy, by Vault-Tec" title
        fill_rect_in_strip(sy, 72, 156, 216, 1, p.accent);
        fill_rect_in_strip(sy, 96, 158, 168, 1, p.dim);
        if (shown_title > 0) {
            draw_text_in_strip(sy, title_x, 169, kTitle, p.accent2, shown_title);
        }
        if (title_chars >= 0 && shown_title < title_len) {
            fill_rect_in_strip(sy, title_x + shown_title * 8 + 2, 169, 7, 8, p.accent2);
        }
        if (show_sub) {
            draw_text_in_strip(sy, sub_x, 189, kSub, p.dim, 34);
        }

        flush_strip(fpga, sy, /*allow_crt=*/true);
    }
}

void MenuRenderer::flush_strip(hal::FpgaBus& fpga, int sy, bool allow_crt) {
    if (!strip_) return;
    if (sy == 0 && !cap_fp_) {
        if (!marquee_frame_armed_) {
            marquee_.active   = false;
            marquee_.finished = false;
        }
        marquee_frame_armed_ = false;
    }

    const int rows = std::min<int>(STRIP_H, static_cast<int>(HEIGHT) - sy);
    if (rows <= 0) return;

    if (allow_crt && ui_theme_has_crt_curve(theme_)) {
        const int have_end = sy + rows;
        const int dirty_y0 = cap_fp_ ? 0 : std::clamp(crt_dirty_y0_, 0, static_cast<int>(HEIGHT) - 1);
        const int dirty_y1 = cap_fp_ ? (static_cast<int>(HEIGHT) - 1)
                                     : std::clamp(crt_dirty_y1_, 0, static_cast<int>(HEIGHT) - 1);
        const bool partial_band = (dirty_y0 > 0 || dirty_y1 < static_cast<int>(HEIGHT) - 1);

        if (sy == 0) {
            release_crt_frame_buffers();
            const int want_out_h = cap_fp_ ? 1 : CRT_OUT_H;
            const uint32_t out_caps = cap_fp_ ? MALLOC_CAP_INTERNAL
                                              : (MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
            crt_prev_ = static_cast<uint16_t*>(
                heap_caps_malloc(static_cast<size_t>(WIDTH) * CRT_PREV_H * sizeof(uint16_t),
                                 MALLOC_CAP_INTERNAL));
            crt_out_ = static_cast<uint16_t*>(
                heap_caps_malloc(static_cast<size_t>(WIDTH) * static_cast<size_t>(want_out_h) * sizeof(uint16_t),
                                 out_caps));
            if (crt_prev_ && crt_out_) {
                crt_out_cap_      = want_out_h;
                crt_frame_active_ = true;
                crt_next_emit_y_  = 0;
            } else {
                ESP_LOGW(TAG, "CRT transient alloc failed (cap=%d, free=%u, largest=%u); falling back to flat strip",
                         cap_fp_ ? 1 : 0,
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                release_crt_frame_buffers();
            }
        }

        if (crt_frame_active_ && crt_prev_ && crt_out_) {
            while (crt_next_emit_y_ < HEIGHT &&
                   (have_end >= HEIGHT || static_cast<int>(crt_lut::max_src_y[crt_next_emit_y_]) < have_end)) {
                while (crt_next_emit_y_ < HEIGHT &&
                       (have_end >= HEIGHT || static_cast<int>(crt_lut::max_src_y[crt_next_emit_y_]) < have_end) &&
                       (crt_next_emit_y_ < dirty_y0 || crt_next_emit_y_ > dirty_y1)) {
                    ++crt_next_emit_y_;
                }
                int batch = 0;
                const int batch_y0 = crt_next_emit_y_;
                while (batch < crt_out_cap_ &&
                       crt_next_emit_y_ < HEIGHT &&
                       crt_next_emit_y_ >= dirty_y0 &&
                       crt_next_emit_y_ <= dirty_y1 &&
                       (have_end >= HEIGHT || static_cast<int>(crt_lut::max_src_y[crt_next_emit_y_]) < have_end)) {
                    warp_crt_row(crt_next_emit_y_, sy, rows,
                                 crt_out_ + static_cast<size_t>(batch) * WIDTH);
                    ++crt_next_emit_y_;
                    ++batch;
                }
                if (batch > 0) {
                    write_strip_raw(fpga, batch_y0, batch, crt_out_);
                }
            }

            if (have_end < HEIGHT) {
                const int req_y0 = (dirty_y0 == 0)
                                       ? 0
                                       : std::max(0, (static_cast<int>(HEIGHT) - 1) -
                                                         static_cast<int>(crt_lut::max_src_y[(HEIGHT - 1) - dirty_y0]) - 2);
                if (crt_next_emit_y_ <= dirty_y1 && have_end > req_y0) {
                    if (rows >= CRT_PREV_H) {
                        std::memcpy(crt_prev_,
                                    strip_ + static_cast<size_t>(rows - CRT_PREV_H) * WIDTH,
                                    static_cast<size_t>(CRT_PREV_H) * WIDTH * sizeof(uint16_t));
                    } else {
                        const int keep = CRT_PREV_H - rows;
                        std::memmove(crt_prev_,
                                     crt_prev_ + static_cast<size_t>(rows) * WIDTH,
                                     static_cast<size_t>(keep) * WIDTH * sizeof(uint16_t));
                        std::memcpy(crt_prev_ + static_cast<size_t>(keep) * WIDTH,
                                    strip_,
                                    static_cast<size_t>(rows) * WIDTH * sizeof(uint16_t));
                    }
                }
            } else {
                release_crt_frame_buffers();
                clear_crt_dirty_band();
            }
            return;
        }
        if (partial_band) {
            if (have_end >= HEIGHT) {
                clear_crt_dirty_band();
            }
            return;
        }
    }

    write_strip_raw(fpga, sy, rows, strip_);
}

void MenuRenderer::reset_ingame_overlays() {
    last_hud_y0_      = -1;
    last_hud_y1_      = -1;
    last_osd_y0_      = -1;
    last_osd_y1_      = -1;
    osd_ingame_y_     = 8;
    last_ra_toast_y0_ = -1;
    last_ra_toast_y1_ = -1;
    ra_toast_active_  = false;
    last_ra_ind_y0_   = -1;
    last_ra_ind_y1_   = -1;
    ra_ind_active_    = false;
    ra_ind_pill_[0]   = '\0';
}

void MenuRenderer::draw_active_meter_osd_in_strip(int sy) {
    if (!osd_visible_ || last_osd_y0_ < 0 || last_osd_y1_ <= last_osd_y0_) return;
    if (sy < last_osd_y0_ || sy >= last_osd_y1_) return;
    if (osd_is_bri_) draw_brightness_osd_in_strip(sy, osd_bri_, /*mono_2bit=*/true, osd_ingame_y_);
    else             draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_, /*mono_2bit=*/true, osd_ingame_y_);
}

void MenuRenderer::render_meter_osd_ingame(hal::FpgaBus& fpga, bool is_bri,
                                           uint8_t volume, bool headphones, float brightness,
                                           bool clear_transparent) {
    if (!ensure_strip()) return;

    const int old_y0 = last_osd_y0_;
    const int old_y1 = last_osd_y1_;

    if (clear_transparent) {
        const int clr_y0 = (old_y0 >= 0 && old_y1 > old_y0) ? old_y0 : 0;
        const int clr_y1 = (old_y0 >= 0 && old_y1 > old_y0) ? old_y1 : 32;
        last_osd_y0_  = -1;
        last_osd_y1_  = -1;
        osd_ingame_y_ = 8;
        for (int sy = clr_y0; sy < clr_y1; sy += STRIP_H) {
            if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
                sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
                continue;
            }
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
            draw_ra_indicator_in_strip(sy);
            flush_strip(fpga, sy, /*allow_crt=*/false);
        }
        return;
    }

    // Shift Volume/Brightness OSD neatly below an active Top RA toast so pressing Vol+/Vol-
    // or Home+Vol never overwrites, flickers, or obscures a single pixel of an unlock banner.
    const bool avoid_top_ra = (ra_toast_active_ && last_ra_toast_y0_ >= 0 && last_ra_toast_y0_ < 48);
    const int target_y = avoid_top_ra ? 48 : 8;
    const int new_y0   = (target_y / STRIP_H) * STRIP_H;
    const int new_y1   = std::min<int>(HEIGHT, ((target_y + 24 + STRIP_H - 1) / STRIP_H) * STRIP_H);

    // Clear any previously-occupied OSD strips if the bar moved vertically
    if (old_y0 >= 0 && old_y1 > old_y0) {
        for (int sy = old_y0; sy < old_y1; sy += STRIP_H) {
            if (sy >= new_y0 && sy < new_y1) continue;
            if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
                sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
                continue;
            }
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
            draw_ra_indicator_in_strip(sy);
            flush_strip(fpga, sy, /*allow_crt=*/false);
        }
    }

    osd_ingame_y_ = target_y;
    last_osd_y0_  = new_y0;
    last_osd_y1_  = new_y1;

    for (int sy = new_y0; sy < new_y1; sy += STRIP_H) {
        if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
            sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        if (is_bri) draw_brightness_osd_in_strip(sy, brightness, /*mono_2bit=*/true, target_y);
        else        draw_volume_osd_in_strip(sy, volume, headphones, /*mono_2bit=*/true, target_y);
        draw_ra_indicator_in_strip(sy, 90, 270);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
}

void MenuRenderer::render_volume_osd_ingame(hal::FpgaBus& fpga, uint8_t volume, bool headphones, bool clear_transparent) {
    render_meter_osd_ingame(fpga, /*is_bri=*/false, volume, headphones, 0.0f, clear_transparent);
}

void MenuRenderer::render_brightness_osd_ingame(hal::FpgaBus& fpga, float brightness, bool clear_transparent) {
    render_meter_osd_ingame(fpga, /*is_bri=*/true, 0, false, brightness, clear_transparent);
}

void MenuRenderer::render_toast_ingame(hal::FpgaBus& fpga, bool clear_transparent) {
    // Never overwrite or clip an active Bottom RA toast (strips 192..240)
    if (!clear_transparent && ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
        last_ra_toast_y0_ < 224 && last_ra_toast_y1_ > 176) {
        return;
    }
    if (!ensure_strip()) return;
    for (int sy = 176; sy < 224; sy += STRIP_H) {
        if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
            sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        if (!clear_transparent) {
            draw_toast_in_strip(sy, /*mono_2bit=*/true);
        }
        draw_ra_indicator_in_strip(sy);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
}

void MenuRenderer::clear_perf_osd_ingame(hal::FpgaBus& fpga) {
    if (last_hud_y0_ < 0 || last_hud_y1_ <= last_hud_y0_) return;
    if (!ensure_strip()) return;
    for (int sy = last_hud_y0_; sy < last_hud_y1_; sy += STRIP_H) {
        if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
            sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        draw_active_meter_osd_in_strip(sy);
        draw_ra_indicator_in_strip(sy);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
    last_hud_y0_ = -1;
    last_hud_y1_ = -1;
}

void MenuRenderer::render_perf_osd_ingame(hal::FpgaBus& fpga,
                                          const PerfOsdConfig& cfg,
                                          const PerfOsdSnapshot& snap) {
    if (!cfg.enabled || cfg.metrics == 0) {
        clear_perf_osd_ingame(fpga);
        return;
    }
    if (!ensure_strip()) return;

    // Build metric strings according to selected style
    std::vector<std::string> lines;
    if (cfg.style == PerfOsdStyle::CompactBox) {
        char buf[32];
        if (cfg.has_metric(perf_metric::FPS)) {
            if (snap.fps_x10 >= 0)
                std::snprintf(buf, sizeof(buf), "FPS %2d.%d", snap.fps_x10 / 10, snap.fps_x10 % 10);
            else
                std::snprintf(buf, sizeof(buf), "FPS --.-");
            lines.emplace_back(buf);
        }
        if (cfg.has_metric(perf_metric::CPU)) {
            if (snap.cpu0_pct >= 0)
                std::snprintf(buf, sizeof(buf), "CPU %2d/%2d%%", snap.cpu0_pct, std::max(0, snap.cpu1_pct));
            else
                std::snprintf(buf, sizeof(buf), "CPU --/--%%");
            lines.emplace_back(buf);
        }
        if (cfg.has_metric(perf_metric::RAM)) {
            std::snprintf(buf, sizeof(buf), "RAM %luKB", static_cast<unsigned long>(snap.free_ram_kb));
            lines.emplace_back(buf);
        }
        if (cfg.has_metric(perf_metric::BATTERY)) {
            if (snap.batt_pct >= 0) {
                std::snprintf(buf, sizeof(buf), "BAT %d%%%s %.1fV",
                              snap.batt_pct, snap.batt_charging ? "+" : "",
                              static_cast<double>(snap.batt_volts));
            } else {
                std::snprintf(buf, sizeof(buf), "BAT --%%");
            }
            lines.emplace_back(buf);
        }
        if (cfg.has_metric(perf_metric::POWER)) {
            if (snap.batt_pct >= 0) {
                std::snprintf(buf, sizeof(buf), "PWR %+dmA", snap.batt_ma);
            } else {
                std::snprintf(buf, sizeof(buf), "PWR N/A");
            }
            lines.emplace_back(buf);
        }
        if (cfg.has_metric(perf_metric::CLOCK)) {
            std::snprintf(buf, sizeof(buf), "CLK %s", snap.clock_str);
            lines.emplace_back(buf);
        }
        if (cfg.has_metric(perf_metric::STALL) && snap.stall_pct_x10 >= 0) {
            std::snprintf(buf, sizeof(buf), "STL %d.%d%%", snap.stall_pct_x10 / 10, snap.stall_pct_x10 % 10);
            lines.emplace_back(buf);
        }
    } else {
        // MinimalBar or TextOnly: single ultra-compact inline line
        std::string row;
        auto append_tok = [&](const char* tok) {
            if (!row.empty()) row.push_back(' ');
            row += tok;
        };
        char buf[24];
        if (cfg.has_metric(perf_metric::FPS)) {
            if (snap.fps_x10 >= 0)
                std::snprintf(buf, sizeof(buf), "%d.%dF", snap.fps_x10 / 10, snap.fps_x10 % 10);
            else
                std::snprintf(buf, sizeof(buf), "--F");
            append_tok(buf);
        }
        if (cfg.has_metric(perf_metric::CPU)) {
            if (snap.cpu0_pct >= 0)
                std::snprintf(buf, sizeof(buf), "C%d/%d", snap.cpu0_pct, std::max(0, snap.cpu1_pct));
            else
                std::snprintf(buf, sizeof(buf), "C--");
            append_tok(buf);
        }
        if (cfg.has_metric(perf_metric::RAM)) {
            std::snprintf(buf, sizeof(buf), "%luK", static_cast<unsigned long>(snap.free_ram_kb));
            append_tok(buf);
        }
        if (cfg.has_metric(perf_metric::BATTERY)) {
            if (snap.batt_pct >= 0)
                std::snprintf(buf, sizeof(buf), "%d%%%s", snap.batt_pct, snap.batt_charging ? "+" : "");
            else
                std::snprintf(buf, sizeof(buf), "--%%");
            append_tok(buf);
        }
        if (cfg.has_metric(perf_metric::POWER)) {
            if (snap.batt_pct >= 0)
                std::snprintf(buf, sizeof(buf), "%+dmA", snap.batt_ma);
            else
                std::snprintf(buf, sizeof(buf), "--mA");
            append_tok(buf);
        }
        if (cfg.has_metric(perf_metric::CLOCK)) {
            append_tok(snap.clock_str);
        }
        if (cfg.has_metric(perf_metric::STALL) && snap.stall_pct_x10 >= 0) {
            std::snprintf(buf, sizeof(buf), "S%d.%d", snap.stall_pct_x10 / 10, snap.stall_pct_x10 % 10);
            append_tok(buf);
        }
        if (!row.empty()) {
            if (row.size() > 42) row.resize(42);
            lines.push_back(std::move(row));
        }
    }

    if (lines.empty()) {
        clear_perf_osd_ingame(fpga);
        return;
    }

    int max_px = 0;
    for (const auto& l : lines) max_px = std::max(max_px, measure_text_px(l));

    const bool is_box  = (cfg.style == PerfOsdStyle::CompactBox);
    const bool is_text = (cfg.style == PerfOsdStyle::TextOnly);
    const int pad_x = is_text ? 2 : 5;
    const int pad_y = is_text ? 2 : 3;
    const int line_h = is_box ? 10 : 8;
    const int box_w = std::min<int>(WIDTH - 8, max_px + pad_x * 2);
    const int box_h = static_cast<int>(lines.size()) * line_h + pad_y * 2 - (is_box ? 2 : 0);

    const bool is_right  = (cfg.position == PerfOsdPosition::TopRight || cfg.position == PerfOsdPosition::BottomRight);
    const bool is_bottom = (cfg.position == PerfOsdPosition::BottomLeft || cfg.position == PerfOsdPosition::BottomRight);

    const int box_x = is_right ? (WIDTH - 4 - box_w) : 4;
    const int box_y = is_bottom ? (HEIGHT - 4 - box_h) : 4;

    // Align strip range to 16-row FPGA overlay strips
    const int new_y0 = (box_y / STRIP_H) * STRIP_H;
    const int new_y1 = std::min<int>(HEIGHT, ((box_y + box_h + STRIP_H - 1) / STRIP_H) * STRIP_H);

    // If an active RetroAchievements toast owns this vertical edge, cleanly yield the entire HUD
    // (including any overhanging CompactBox strips) until the toast expires.
    if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
        new_y0 < last_ra_toast_y1_ && new_y1 > last_ra_toast_y0_) {
        if (last_hud_y0_ >= 0 && last_hud_y1_ > last_hud_y0_) {
            clear_perf_osd_ingame(fpga);
        }
        return;
    }

    // Clear any previously-occupied strips that are no longer part of the new HUD bounds
    if (last_hud_y0_ >= 0 && last_hud_y1_ > last_hud_y0_) {
        for (int sy = last_hud_y0_; sy < last_hud_y1_; sy += STRIP_H) {
            if (sy >= new_y0 && sy < new_y1) continue;
            if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
                sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
                continue;
            }
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
            draw_active_meter_osd_in_strip(sy);
            draw_ra_indicator_in_strip(sy);
            flush_strip(fpga, sy, /*allow_crt=*/false);
        }
    }

    // Never overwrite strips currently displaying an active RetroAchievements toast banner!
    const int text_max_px = std::max(8, box_w - pad_x * 2);
    for (int sy = new_y0; sy < new_y1; sy += STRIP_H) {
        if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
            sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);

        if (is_text) {
            // Minimal high-contrast dark backing strictly behind glyphs (borderless)
            fill_rect_in_strip(sy, box_x, box_y, box_w, box_h, osd_theme::BLACK);
        } else {
            fill_rect_in_strip(sy, box_x, box_y, box_w, box_h, osd_theme::BLACK);
            fill_rect_in_strip(sy, box_x, box_y, box_w, 1, osd_theme::GRAY);
            fill_rect_in_strip(sy, box_x, box_y + box_h - 1, box_w, 1, osd_theme::GRAY);
            fill_rect_in_strip(sy, box_x, box_y, 1, box_h, osd_theme::GRAY);
            fill_rect_in_strip(sy, box_x + box_w - 1, box_y, 1, box_h, osd_theme::GRAY);
        }

        for (size_t i = 0; i < lines.size(); ++i) {
            const int ty = box_y + pad_y + static_cast<int>(i) * line_h;
            draw_text_px_in_strip(sy, box_x + pad_x, ty, lines[i].c_str(), osd_theme::WHITE, text_max_px);
        }

        // Preserve Volume / Brightness OSD if currently showing in this strip
        draw_active_meter_osd_in_strip(sy);
        // Composite active RA progress/challenge pill on the same strip if horizontally disjoint
        draw_ra_indicator_in_strip(sy, box_x, box_x + box_w);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }

    last_hud_y0_ = new_y0;
    last_hud_y1_ = new_y1;
}

void MenuRenderer::draw_ra_toast_in_strip(int sy) {
    if (!ra_toast_active_) return;
    constexpr int BOX_W = 328;
    constexpr int BOX_H = 34;
    constexpr int BOX_X = (WIDTH - BOX_W) / 2; // 16
    const int box_y     = ra_toast_box_y_;
    if (box_y + BOX_H <= sy || box_y >= sy + STRIP_H) return;

    const int pts_px       = measure_text_px(ra_toast_pts_);
    const int text_x       = BOX_X + 32;
    const int title_max_px = std::max(64, (BOX_X + BOX_W - 8) - text_x - pts_px - 8);
    const int sub_max_px   = (BOX_X + BOX_W - 8) - text_x;

    // High-contrast 2-bit monochrome framed toast banner
    fill_rect_in_strip(sy, BOX_X, box_y, BOX_W, BOX_H, osd_theme::BLACK);
    const uint16_t bcol = ra_toast_is_trophy_ ? osd_theme::WHITE : osd_theme::GRAY;
    fill_rect_in_strip(sy, BOX_X, box_y, BOX_W, 1, bcol);
    fill_rect_in_strip(sy, BOX_X, box_y + BOX_H - 1, BOX_W, 1, bcol);
    fill_rect_in_strip(sy, BOX_X, box_y, 2, BOX_H, bcol);
    fill_rect_in_strip(sy, BOX_X + BOX_W - 1, box_y, 1, BOX_H, bcol);

    // Left 22x22 icon badge (trophy cup for unlocks, RA crest for info/warning)
    const int ix = BOX_X + 6;
    const int iy = box_y + 6;
    fill_rect_in_strip(sy, ix, iy, 22, 22, osd_theme::GRAY);
    fill_rect_in_strip(sy, ix + 1, iy + 1, 20, 20, osd_theme::BLACK);
    if (ra_toast_is_trophy_) {
        // Crisp pixel trophy cup
        fill_rect_in_strip(sy, ix + 6, iy + 4, 10, 7, osd_theme::WHITE);
        fill_rect_in_strip(sy, ix + 4, iy + 5, 2, 4, osd_theme::WHITE);
        fill_rect_in_strip(sy, ix + 16, iy + 5, 2, 4, osd_theme::WHITE);
        fill_rect_in_strip(sy, ix + 8, iy + 11, 6, 2, osd_theme::WHITE);
        fill_rect_in_strip(sy, ix + 10, iy + 13, 2, 3, osd_theme::WHITE);
        fill_rect_in_strip(sy, ix + 6, iy + 16, 10, 2, osd_theme::WHITE);
    } else {
        draw_text_in_strip(sy, ix + 3, iy + 7, ra_toast_is_warn_ ? "!!" : "RA",
                           osd_theme::WHITE, 2);
    }

    // Title + points pill + subtitle
    draw_text_px_in_strip(sy, text_x, box_y + 5, ra_toast_title_, osd_theme::WHITE, title_max_px);
    draw_text_px_in_strip(sy, BOX_X + BOX_W - 8 - pts_px, box_y + 5, ra_toast_pts_, osd_theme::WHITE, pts_px + 2);
    draw_text_px_in_strip(sy, text_x, box_y + 19, ra_toast_sub_, osd_theme::GRAY, sub_max_px);
}

void MenuRenderer::clear_ra_toast_ingame(hal::FpgaBus& fpga) {
    ra_toast_active_ = false;
    if (last_ra_toast_y0_ < 0 || last_ra_toast_y1_ <= last_ra_toast_y0_) {
        last_ra_toast_y0_ = -1;
        last_ra_toast_y1_ = -1;
        return;
    }
    if (!ensure_strip()) {
        last_ra_toast_y0_ = -1;
        last_ra_toast_y1_ = -1;
        return;
    }
    for (int sy = last_ra_toast_y0_; sy < last_ra_toast_y1_; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        draw_active_meter_osd_in_strip(sy);
        draw_ra_indicator_in_strip(sy);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
    last_ra_toast_y0_ = -1;
    last_ra_toast_y1_ = -1;
}

bool MenuRenderer::render_ra_toast_ingame(hal::FpgaBus& fpga,
                                          const net::RaToast& toast,
                                          net::RaToastPosition pos) {
    if (!ensure_strip()) return false;

    constexpr int BOX_W = 328;
    constexpr int BOX_H = 34;
    constexpr int BOX_X = (WIDTH - BOX_W) / 2; // 16
    const int box_y     = (pos == net::RaToastPosition::Bottom) ? (HEIGHT - BOX_H - 8) : 8;

    const int new_y0 = (box_y / STRIP_H) * STRIP_H;
    const int new_y1 = std::min<int>(HEIGHT, ((box_y + BOX_H + STRIP_H - 1) / STRIP_H) * STRIP_H);

    // Clear previous toast band if position moved
    if (last_ra_toast_y0_ >= 0 && (last_ra_toast_y0_ != new_y0 || last_ra_toast_y1_ != new_y1)) {
        clear_ra_toast_ingame(fpga);
    }

    // Clear any overhanging same-edge Perf HUD strips (e.g., tall CompactBox) so no fragment
    // dangles below/above the toast while it is displayed.
    if (last_hud_y0_ >= 0 && last_hud_y1_ > last_hud_y0_ &&
        last_hud_y0_ < new_y1 && last_hud_y1_ > new_y0) {
        for (int sy = last_hud_y0_; sy < last_hud_y1_; sy += STRIP_H) {
            if (sy >= new_y0 && sy < new_y1) continue; // Overwritten immediately below
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
            draw_active_meter_osd_in_strip(sy);
            draw_ra_indicator_in_strip(sy);
            flush_strip(fpga, sy, /*allow_crt=*/false);
        }
        last_hud_y0_ = -1;
        last_hud_y1_ = -1;
    }

    char pts_buf[20]{};
    if (toast.kind == net::RaToastKind::Unlock && toast.points > 0) {
        std::snprintf(pts_buf, sizeof(pts_buf), "+%lu", static_cast<unsigned long>(toast.points));
    } else if (toast.kind == net::RaToastKind::Mastered) {
        std::snprintf(pts_buf, sizeof(pts_buf), "100%%");
    } else if (toast.kind == net::RaToastKind::Info) {
        std::snprintf(pts_buf, sizeof(pts_buf), "RA");
    } else {
        std::snprintf(pts_buf, sizeof(pts_buf), "!");
    }
    const int pts_px       = measure_text_px(pts_buf);
    const int text_x       = BOX_X + 32;
    const int title_max_px = std::max(64, (BOX_X + BOX_W - 8) - text_x - pts_px - 8);
    const int sub_max_px   = (BOX_X + BOX_W - 8) - text_x;
    const std::string t_str = truncate_text_end_px(toast.title, title_max_px);
    const std::string s_str = truncate_text_end_px(toast.subtitle, sub_max_px);

    ra_toast_active_    = true;
    ra_toast_is_trophy_ = (toast.kind == net::RaToastKind::Unlock || toast.kind == net::RaToastKind::Mastered);
    ra_toast_is_warn_   = (toast.kind == net::RaToastKind::Warning);
    ra_toast_box_y_     = box_y;
    std::snprintf(ra_toast_title_, sizeof(ra_toast_title_), "%s", t_str.c_str());
    std::snprintf(ra_toast_sub_,   sizeof(ra_toast_sub_),   "%s", s_str.c_str());
    std::snprintf(ra_toast_pts_,   sizeof(ra_toast_pts_),   "%s", pts_buf);
    last_ra_toast_y0_   = new_y0;
    last_ra_toast_y1_   = new_y1;

    for (int sy = new_y0; sy < new_y1; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        draw_ra_toast_in_strip(sy);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }

    // If Volume/Brightness OSD was already showing in the top band, relocate it cleanly below
    // the Top RA toast (y=48..72) so both remain 100% legible with zero overlap.
    if (osd_visible_ && new_y0 < 48) {
        render_meter_osd_ingame(fpga, osd_is_bri_, osd_volume_, osd_hp_, osd_bri_, /*clear_transparent=*/false);
    }
    return true;
}

void MenuRenderer::draw_ra_indicator_in_strip(int sy, int avoid_x0, int avoid_x1) {
    if (!ra_ind_active_ || ra_ind_pill_[0] == '\0') return;
    constexpr int box_h = 14;
    if (ra_ind_box_y_ + box_h <= sy || ra_ind_box_y_ >= sy + STRIP_H) return;
    const int txt_px = std::min(measure_text_px(ra_ind_pill_), 120);
    const int box_w  = txt_px + 10;
    const int box_x  = WIDTH - box_w - 6;
    if (avoid_x0 >= 0 && box_x < avoid_x1 + 2 && (box_x + box_w) > avoid_x0 - 2) return;
    fill_rect_in_strip(sy, box_x, ra_ind_box_y_, box_w, box_h, osd_theme::BLACK);
    fill_rect_in_strip(sy, box_x, ra_ind_box_y_, box_w, 1, osd_theme::GRAY);
    fill_rect_in_strip(sy, box_x, ra_ind_box_y_ + box_h - 1, box_w, 1, osd_theme::GRAY);
    fill_rect_in_strip(sy, box_x, ra_ind_box_y_, 1, box_h, osd_theme::GRAY);
    fill_rect_in_strip(sy, box_x + box_w - 1, ra_ind_box_y_, 1, box_h, osd_theme::GRAY);
    draw_text_px_in_strip(sy, box_x + 5, ra_ind_box_y_ + 3, ra_ind_pill_, osd_theme::WHITE, txt_px);
}

void MenuRenderer::clear_ra_indicator_ingame(hal::FpgaBus& fpga) {
    ra_ind_active_  = false;
    ra_ind_pill_[0] = '\0';
    if (last_ra_ind_y0_ < 0 || last_ra_ind_y1_ <= last_ra_ind_y0_) return;
    if (!ensure_strip()) {
        last_ra_ind_y0_ = -1;
        last_ra_ind_y1_ = -1;
        return;
    }
    for (int sy = last_ra_ind_y0_; sy < last_ra_ind_y1_; sy += STRIP_H) {
        if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
            sy >= last_ra_toast_y0_ && sy < last_ra_toast_y1_) {
            continue;
        }
        if (last_hud_y0_ >= 0 && sy >= last_hud_y0_ && sy < last_hud_y1_) continue;
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        draw_active_meter_osd_in_strip(sy);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
    last_ra_ind_y0_ = -1;
    last_ra_ind_y1_ = -1;
}

void MenuRenderer::render_ra_indicator_ingame(hal::FpgaBus& fpga,
                                              const net::RaProgressState& prog,
                                              const net::RaChallengeState& chal,
                                              net::RaToastPosition toast_pos) {
    if (!prog.visible && !chal.visible) {
        clear_ra_indicator_ingame(fpga);
        return;
    }

    std::string pill;
    if (prog.visible) {
        pill = "RA " + (prog.progress_text.empty() ? std::string("...") : prog.progress_text);
    } else {
        pill = "RA [!]";
    }
    constexpr int box_h = 14;
    // Place indicator on opposite vertical edge from toast to avoid overlap
    const int box_y  = (toast_pos == net::RaToastPosition::Top) ? (HEIGHT - box_h - 4) : 4;

    const int new_y0 = (box_y / STRIP_H) * STRIP_H;
    const int new_y1 = std::min<int>(HEIGHT, ((box_y + box_h + STRIP_H - 1) / STRIP_H) * STRIP_H);

    // Do not clobber an active toast in the same strip band
    if (ra_toast_active_ && last_ra_toast_y0_ >= 0 &&
        new_y0 < last_ra_toast_y1_ && new_y1 > last_ra_toast_y0_) {
        return;
    }

    if (last_ra_ind_y0_ >= 0 && (last_ra_ind_y0_ != new_y0 || last_ra_ind_y1_ != new_y1)) {
        clear_ra_indicator_ingame(fpga);
    }

    ra_ind_active_ = true;
    ra_ind_box_y_  = box_y;
    std::snprintf(ra_ind_pill_, sizeof(ra_ind_pill_), "%s", pill.c_str());

    if (!ensure_strip()) return;
    for (int sy = new_y0; sy < new_y1; sy += STRIP_H) {
        // If Perf HUD occupies this strip, let render_perf_osd_ingame composite both cleanly
        if (last_hud_y0_ >= 0 && sy >= last_hud_y0_ && sy < last_hud_y1_) continue;
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        draw_active_meter_osd_in_strip(sy);
        draw_ra_indicator_in_strip(sy);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }

    last_ra_ind_y0_ = new_y0;
    last_ra_ind_y1_ = new_y1;
}

void MenuRenderer::render_splash(hal::FpgaBus& fpga) {
    if (!ensure_strip()) return;
    core::ScopedFile f(fmemopen(const_cast<uint8_t*>(kSplashLogoHs), kSplashHsByteCount, "rb"));
    if (!f) return;

    std::unique_ptr<core::HeatshrinkStream> hs(new (std::nothrow) core::HeatshrinkStream(f.get()));
    if (!hs) return;
    uint16_t run_rem = 0;
    uint16_t run_col = 0x8000u; // opaque black
    bool stream_ok   = true;

    auto next_pixel_argb1555 = [&]() -> uint16_t {
        if (run_rem == 0 && stream_ok) {
            uint8_t raw[4];
            if (hs->read_exact(raw, 4)) {
                run_rem = static_cast<uint16_t>(raw[0] | (static_cast<uint16_t>(raw[1]) << 8));
                uint16_t p565 = static_cast<uint16_t>(raw[2] | (static_cast<uint16_t>(raw[3]) << 8));
                uint16_t r = (p565 >> 11) & 0x1Fu;
                uint16_t g = (p565 >> 5)  & 0x3Fu;
                uint16_t b = p565 & 0x1Fu;
                run_col = static_cast<uint16_t>(0x8000u | (r << 10) | ((g >> 1) << 5) | b);
            } else {
                stream_ok = false;
                run_col   = 0x8000u;
            }
        }
        if (run_rem > 0) --run_rem;
        return run_col;
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        for (int dy = 0; dy < STRIP_H && (sy + dy) < HEIGHT; ++dy) {
            for (int x = 0; x < WIDTH; ++x) {
                strip_[static_cast<size_t>(dy) * WIDTH + x] = next_pixel_argb1555();
            }
        }
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
}

void MenuRenderer::render_about(hal::FpgaBus& fpga, int scroll_offset, int& out_max_scroll) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    struct AboutLine { const char* text; uint16_t col; };
    const AboutLine kLines[] = {
        { "GEM OS v" GEM_OS_VERSION,                                            p.accent },
        { TRW("Community Firmware for Game Bub (Rev 4)", 43),                   p.text },
        { TRW("Target: ESP32-S3 + Xilinx XC7A100T FPGA", 43),                   p.dim },
        { "",                                                                   p.dim },
        { TRW("CREDITS", 43),                                                   p.green },
        { TRW("Created by the Game Bub Community", 43),                         p.text },
        { TRW("Co-developed with Gemini (Google)", 43),                         p.text },
        { "",                                                                   p.dim },
        { "SPECIAL THANKS FOR TESTING",                                         p.green },
        { "Humanoide70, tcr716, powkakashi",                                    p.text },
        { "And thank you to everyone in the community",                         p.dim },
        { "who contributed to testing or suggestions!",                         p.dim },
        { "",                                                                   p.dim },
        { TRW("STOCK HARDWARE & FIRMWARE ATTRIBUTION", 43),                     p.green },
        { TRW("Game Bub Open-Source FPGA Handheld", 43),                        p.text },
        { TRW("by Eli Lipsitz (github.com/elipsitz/gamebub)", 44),              p.dim },
        { TRW("Hardware bring-up, FPGA bus, GB/GBA cores", 43),                 p.dim },
        { "",                                                                   p.dim },
        { "FX / WHITE BALANCE",                                                 p.green },
        { "Color temp, white balance & FPGA pixel FX",                          p.text },
        { "by ghogan42 (github.com/ghogan42/gamebub)",                          p.dim },
        { "",                                                                   p.dim },
        { TRW("LIBRARIES & LICENSES", 43),                                      p.green },
        { TRW("SameBoy Boot ROMs & Cult-of-GBA-BIOS - MIT", 43),                p.dim },
        { TRW("ESP-IDF (Espressif Systems) - Apache-2.0", 43),                  p.dim },
        { TRW("Heatshrink (Scott Vokes) - ISC License", 43),                    p.dim },
        { TRW("rcheevos v12.5.0 (RetroAchievements) - MIT", 43),                p.dim },
        { TRW("Powered by RetroAchievements (Softcore)", 43),                   p.accent },
        { "  https://retroachievements.org",                                    p.dim },
        { TRW("GEM OS Release License: GPL-3.0-or-later", 43),                  p.text },
    };
    constexpr int kTotalLines = static_cast<int>(sizeof(kLines) / sizeof(kLines[0]));
    constexpr int kVisible    = 13;
    out_max_scroll = (kTotalLines > kVisible) ? (kTotalLines - kVisible) : 0;
    int start = std::clamp(scroll_offset, 0, out_max_scroll);

    const char* hdr_txt = TRW("ABOUT & CREDITS", 40);
    const char* ftr_txt = TRW("U/D:Scroll  SEL:Shot  B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt, p.accent, 40);

        for (int i = 0; i < kVisible && (start + i) < kTotalLines; ++i) {
            int ry = 28 + i * 14;
            draw_text_in_strip(sy, 6, ry, kLines[start + i].text, kLines[start + i].col, 44);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_diagnostics_warning(hal::FpgaBus& fpga) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* hdr_txt = TRW("SYSTEM DIAGNOSTICS - NOTICE", 40);
    const char* l_head  = TRW("ADVANCED HARDWARE TELEMETRY MENU", 39);
    const char* l1      = TRW("Displays live SRAM, CPU load,", 39);
    const char* l2      = TRW("battery voltage, power draw,", 39);
    const char* l3      = TRW("uptime, Wi-Fi IP, and USB JTAG.", 39);
    const char* l4      = TRW("Intended for troubleshooting and", 39);
    const char* l5      = TRW("hardware performance monitoring.", 39);
    const char* prompt  = TRW("Proceed to System Diagnostics?", 42);
    const char* ftr_txt = TRW("A:Continue  B:Cancel", 43);
    const int prompt_px = std::min(measure_text_px(prompt), 42 * 8);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt, p.amber, 40);

        fill_rect_in_strip(sy, 16, 40, 328, 126, p.warn_bg);
        fill_rect_in_strip(sy, 16, 40, 328, 2, p.warn);
        fill_rect_in_strip(sy, 16, 165, 328, 1, p.warn);
        fill_rect_in_strip(sy, 16, 40, 1, 126, p.warn);
        fill_rect_in_strip(sy, 343, 40, 1, 126, p.warn);

        draw_text_in_strip(sy, 24,  52, l_head, p.amber, 39);
        draw_text_in_strip(sy, 24,  72, l1,     p.text,  39);
        draw_text_in_strip(sy, 24,  86, l2,     p.text,  39);
        draw_text_in_strip(sy, 24, 100, l3,     p.text,  39);
        draw_text_in_strip(sy, 24, 124, l4,     p.dim,   39);
        draw_text_in_strip(sy, 24, 138, l5,     p.dim,   39);

        draw_text_px_in_strip(sy, (WIDTH - prompt_px) / 2, 180, prompt, p.accent, 42 * 8);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_diagnostics(hal::FpgaBus& fpga,
                                      size_t sram_free, size_t sram_min, size_t sram_total,
                                      size_t sram_largest,
                                      int cpu0_pct, int cpu1_pct,
                                      int batt_pct, float batt_volts, int batt_ma, bool batt_charging,
                                      uint32_t uptime_sec, const std::string& wifi_ip,
                                      const std::string& dock_status,
                                      const std::string& hw_serial,
                                      float batt_temp_c,
                                      uint16_t batt_flags,
                                      bool usb_jtag_mode) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const std::string l_sram = TRF("SRAM Free : %u / %u KB",
                                   static_cast<unsigned>(sram_free / 1024),
                                   static_cast<unsigned>(sram_total / 1024));
    const std::string l_smin = TRF("SRAM Min  : %u KB",
                                   static_cast<unsigned>(sram_min / 1024));
    const std::string l_lrg  = TRF("LargestBlk: %u KB",
                                   static_cast<unsigned>(sram_largest / 1024));

    std::string l_cpu;
    if (cpu0_pct >= 0 && cpu1_pct >= 0) {
        l_cpu = TRF("CPU Load  : C0 %2d%%  C1 %2d%%",
                    std::clamp(cpu0_pct, 0, 100), std::clamp(cpu1_pct, 0, 100));
    } else {
        l_cpu = TRW("CPU Load  : Sampling...", 42);
    }

    const bool temp_valid = (batt_temp_c >= -30.0f && batt_temp_c <= 110.0f);
    const bool batt_hot   = ((batt_flags & (1u << 15)) != 0) || (temp_valid && batt_temp_c >= 55.0f);
    const bool batt_full  = ((batt_flags & (1u << 9)) != 0);
    const uint16_t batt_col = batt_hot ? p.warn : p.text;

    std::string l_batt, l_pwr;
    if (batt_pct >= 0) {
        const char* st_tag = batt_hot      ? TRW("HOT!", 8)
                           : batt_charging ? TRW("CHG", 8)
                           : batt_full     ? TRW("FULL", 8)
                                           : TRW("DIS", 8);
        if (temp_valid) {
            l_batt = TRF("Battery   : %d%% %.2fV %.1fC %s",
                         std::clamp(batt_pct, 0, 100), batt_volts, batt_temp_c, st_tag);
        } else {
            l_batt = TRF("Battery   : %d%% (%.2fV) %s",
                         std::clamp(batt_pct, 0, 100), batt_volts, st_tag);
        }
        int mw = static_cast<int>(batt_volts * static_cast<float>(batt_ma));
        l_pwr = TRF("Power Draw: %+d mA (%+d mW)", batt_ma, mw);
    } else {
        l_batt = TRW("Battery   : N/A", 42);
        l_pwr  = TRW("Power Draw: N/A", 42);
    }

    unsigned hrs  = uptime_sec / 3600u;
    unsigned mins = (uptime_sec % 3600u) / 60u;
    unsigned secs = uptime_sec % 60u;
    const std::string l_up   = TRF("Uptime    : %02u:%02u:%02u", hrs, mins, secs);
    const std::string l_wifi = TRF("Wi-Fi IP  : %s",
                                   wifi_ip.empty() ? TRW("Disconnected", 28) : wifi_ip.c_str());
    const char* dock_disp = (dock_status.empty() || dock_status == "Not docked")
                                ? TRW("Not docked", 28)
                                : dock_status.c_str();
    const std::string l_dock = TRF("Dock      : %s", dock_disp);
    const std::string l_usb  = TRF("USB Mode  : %s",
                                   usb_jtag_mode ? TRW("Serial/JTAG (No Dock)", 28)
                                                 : TRW("Dock+Serial (Auto)", 28));
    const std::string l_bld  = TRF("GEM OS v%s  SN:%s", GEM_OS_VERSION,
                                   hw_serial.empty() ? "--------" : hw_serial.c_str());

    const std::string hdr_txt = TRF("GEM OS v%s - DIAGNOSTICS", GEM_OS_VERSION);
    const char* sec_mem = TRW("MEMORY", 42);
    const char* sec_cpu = TRW("CPU, POWER & USB", 42);
    const char* ftr_txt = TRW("X:USB-JTAG  SEL:Shot  B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt.c_str(), p.green, 40);

        draw_text_in_strip(sy, 14,  25, sec_mem,        p.accent, 42);
        draw_text_in_strip(sy, 14,  39, l_sram.c_str(), p.text,   42);
        draw_text_in_strip(sy, 14,  53, l_smin.c_str(), p.dim,    42);
        draw_text_in_strip(sy, 14,  67, l_lrg.c_str(),  p.text,   42);

        draw_text_in_strip(sy, 14,  84, sec_cpu,        p.accent, 42);
        draw_text_in_strip(sy, 14,  98, l_cpu.c_str(),  p.text,   42);
        draw_text_in_strip(sy, 14, 112, l_batt.c_str(), batt_col, 42);
        draw_text_in_strip(sy, 14, 126, l_pwr.c_str(),  p.text,   42);
        draw_text_in_strip(sy, 14, 140, l_up.c_str(),   p.text,   42);
        draw_text_in_strip(sy, 14, 154, l_wifi.c_str(), p.text,   42);
        draw_text_in_strip(sy, 14, 168, l_dock.c_str(), p.accent, 42);
        draw_text_in_strip(sy, 14, 182, l_usb.c_str(),  usb_jtag_mode ? p.amber : p.text, 42);
        draw_text_in_strip(sy, 14, 202, l_bld.c_str(),  p.dim,    42);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_flashgbx(hal::FpgaBus& fpga,
                                   bool is_gb_slot,
                                   bool cart_powered,
                                   bool usb_ready,
                                   bool usb_connected,
                                   uint64_t tx_bytes,
                                   uint64_t rx_bytes) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    auto fmt_bytes = [](uint64_t bytes, char* buf, size_t sz) {
        if (bytes >= 1024ULL * 1024ULL) {
            std::snprintf(buf, sz, "%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        } else if (bytes >= 1024ULL) {
            std::snprintf(buf, sz, "%.1f KB", static_cast<double>(bytes) / 1024.0);
        } else {
            std::snprintf(buf, sz, "%llu B", static_cast<unsigned long long>(bytes));
        }
    };

    char rx_str[24], tx_str[24];
    fmt_bytes(rx_bytes, rx_str, sizeof(rx_str));
    fmt_bytes(tx_bytes, tx_str, sizeof(tx_str));

    const char* usb_label = usb_connected ? TRW("Connected (FlashGBX)", 26)
                          : usb_ready     ? TRW("USB Ready (Open FlashGBX)", 26)
                                          : TRW("Waiting for USB cable...", 26);
    const uint16_t usb_col = usb_connected ? p.green
                           : usb_ready     ? p.accent
                                           : p.amber;

    const std::string l_usb  = TRF("USB Link    : %s", usb_label);
    const std::string l_slot = TRF("Cart Slot   : %s", is_gb_slot ? "GB / GBC" : "GBA");
    const std::string l_pwr  = TRF("Cart Power  : %s",
                                   cart_powered ? TRW("ON (Active)", 26) : TRW("OFF (Standby)", 26));
    const std::string l_rx   = TRF("PC -> Cart  : %s", rx_str);
    const std::string l_tx   = TRF("Cart -> PC  : %s", tx_str);

    const char* hdr_txt   = TRW("FLASHGBX CARTRIDGE UTILITY", 40);
    const char* sec_stat  = TRW("BRIDGE STATUS", 40);
    const char* sec_howto = TRW("HOW TO USE", 40);
    const char* step1     = TRW("1. Connect USB-C cable to your PC", 40);
    const char* step2     = TRW("2. Open FlashGBX (v5.0+) -> Game Bub", 40);
    const char* step3     = TRW("3. Dump or flash ROMs and saves", 40);
    const char* ftr_txt   = TRW("B / HOME: Exit FlashGBX Mode", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        draw_header_bar(sy, hdr_txt, p.accent, 40);

        // Live Bridge Status panel
        fill_rect_in_strip(sy, 14, 30, 332, 102, p.panel);
        fill_rect_in_strip(sy, 14, 30, 332, 1, p.border);
        fill_rect_in_strip(sy, 14, 131, 332, 1, p.border);
        fill_rect_in_strip(sy, 14, 30, 3, 102, usb_col);

        draw_text_in_strip(sy, 24,  38, sec_stat,       p.accent, 40);
        draw_text_in_strip(sy, 24,  54, l_usb.c_str(),  usb_col, 40);
        draw_text_in_strip(sy, 24,  70, l_slot.c_str(), is_gb_slot ? p.gbc : p.accent, 40);
        draw_text_in_strip(sy, 24,  86, l_pwr.c_str(),  cart_powered ? p.green : p.dim, 40);
        draw_text_in_strip(sy, 24, 102, l_rx.c_str(),   p.text, 40);
        draw_text_in_strip(sy, 24, 116, l_tx.c_str(),   p.text, 40);

        // Quick usage panel
        fill_rect_in_strip(sy, 14, 140, 332, 72, p.panel);
        fill_rect_in_strip(sy, 14, 140, 332, 1, p.border);
        fill_rect_in_strip(sy, 14, 211, 332, 1, p.border);
        fill_rect_in_strip(sy, 14, 140, 3, 72, p.accent2);

        draw_text_in_strip(sy, 24, 148, sec_howto, p.accent2, 40);
        draw_text_in_strip(sy, 24, 164, step1,     p.text,    40);
        draw_text_in_strip(sy, 24, 178, step2,     p.text,    40);
        draw_text_in_strip(sy, 24, 192, step3,     p.dim,     40);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_core_select(hal::FpgaBus& fpga,
                                      const std::string& rom_name,
                                      const std::vector<std::string>& core_names,
                                      int selected_idx) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    constexpr int kMaxVis = 9;
    const int total = static_cast<int>(core_names.size());
    int top = 0;
    if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;

    const std::string disp_rom = format_truncated_middle(rom_name, 42);
    std::string vis_names[kMaxVis];
    for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
        const int idx = top + i;
        if (idx == selected_idx) {
            configure_marquee(core_names[idx], 22, 40 * 8, 48 + i * 18 + 1, p.sel_text, p.sel);
        } else {
            vis_names[i] = format_truncated_end(core_names[idx], 40);
        }
    }

    const char* hdr_txt = TRW("SELECT CORE", 40);
    const char* ftr_txt = TRW("A:Launch  Y:Remember Folder  B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt, p.accent, 40);
        draw_text_in_strip(sy, 14, 30, disp_rom.c_str(), p.dim, 42);

        for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
            const int idx = top + i;
            const int ry  = 48 + i * 18;
            if (idx == selected_idx) {
                fill_rect_in_strip(sy, 12, ry - 3, 336, 15, p.sel);
                fill_rect_in_strip(sy, 12, ry - 3, 3, 15, p.sel_bar);
                draw_text_clipped_in_strip(sy, 22, 40 * 8, 22 - active_marquee_offset(), ry + 1,
                                           core_names[idx].c_str(), p.sel_text);
            } else {
                draw_text_in_strip(sy, 22, ry + 1, vis_names[i].c_str(), p.text, 40);
            }
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_launch_core(hal::FpgaBus& fpga,
                                      const std::vector<LaunchCoreViewItem>& items,
                                      int selected_idx) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    constexpr int kMaxVis = 5;
    const int total = static_cast<int>(items.size());
    int top = 0;
    if (total > kMaxVis) {
        if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;
        if (top > total - kMaxVis) top = total - kMaxVis;
        if (top < 0) top = 0;
    }

    std::string count_str;
    if (total > 0) {
        char count_buf[32];
        std::snprintf(count_buf, sizeof(count_buf), "%d/%d",
                      std::clamp(selected_idx + 1, 1, total), total);
        count_str = count_buf;
    } else {
        count_str = TRW("0 CORES", 14);
    }
    const int cw = std::min(measure_text_px(count_str), 14 * 8);

    const char* hdr_txt   = TRW("LAUNCH CORE", 30);
    const char* empty_txt = TRW("No cores found in /sdcard/cores/", 40);
    const char* comm_auth = TRW("Community Core", 39);
    const char* ftr_txt   = TRW("A:Open Core   U/D:Move   B:Back", 43);

    int vis_name_px[kMaxVis]{};
    int vis_badge_px[kMaxVis]{};
    std::string vis_names[kMaxVis];
    std::string vis_auths[kMaxVis];
    for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
        const int idx = top + i;
        const auto& it = items[idx];
        const int badge_px = it.badge.empty() ? 0 : std::min(measure_text_px(it.badge), 120);
        const int badge_w = badge_px > 0 ? (badge_px + 8) : 0;
        const int name_max_px = badge_w > 0 ? std::max(80, 342 - badge_w - 28) : 316;
        vis_badge_px[i] = badge_px;
        vis_name_px[i]  = name_max_px;
        if (idx == selected_idx) {
            configure_marquee(it.name, 22, name_max_px, 28 + i * 36 + 6, p.sel_text, p.sel_dk);
        } else {
            vis_names[i] = truncate_text_end_px(it.name, name_max_px);
        }
        vis_auths[i] = truncate_text_end_px(it.author.empty() ? std::string(comm_auth) : it.author, 39 * 8);
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.green, p.accent);
        draw_text_px_in_strip(sy, 8, 7, hdr_txt, p.green, std::max(80, WIDTH - 10 - cw - 16));
        draw_text_px_in_strip(sy, WIDTH - 10 - cw, 7, count_str.c_str(), p.dim, cw + 4);

        if (items.empty()) {
            draw_text_in_strip(sy, 24, 96, empty_txt, p.dim, 40);
        } else {
            for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
                const int idx = top + i;
                const auto& it = items[idx];
                const int cy = 28 + i * 36;
                const bool sel = (idx == selected_idx);
                const uint16_t accent = it.is_builtin ? p.accent : p.green;
                const uint16_t rail   = sel ? p.sel_bar : accent;

                fill_rect_in_strip(sy, 12, cy, 336, 32, sel ? p.sel_dk : p.panel);
                fill_rect_in_strip(sy, 12, cy, 336, sel ? 2 : 1, sel ? accent : p.border);
                fill_rect_in_strip(sy, 12, cy + 31, 336, 1, sel ? accent : p.border);
                fill_rect_in_strip(sy, 12, cy, sel ? 4 : 2, 32, rail);
                fill_rect_in_strip(sy, 347, cy, 1, 32, sel ? accent : p.border);

                const int badge_px = vis_badge_px[i];
                const int badge_w = badge_px > 0 ? (badge_px + 8) : 0;
                if (badge_w > 0) {
                    const int bx = 342 - badge_w;
                    fill_rect_in_strip(sy, bx, cy + 4, badge_w, 11, sel ? p.sel_pill_bg : p.track_d);
                    draw_text_px_in_strip(sy, bx + 4, cy + 6, it.badge.c_str(), accent, badge_px + 2);
                }

                const int name_max_px = vis_name_px[i];
                if (sel) {
                    draw_text_clipped_in_strip(sy, 22, name_max_px, 22 - active_marquee_offset(),
                                               cy + 6, it.name.c_str(), p.sel_text);
                } else {
                    draw_text_px_in_strip(sy, 22, cy + 6, vis_names[i].c_str(), accent, name_max_px);
                }
                draw_text_in_strip(sy, 22, cy + 19, vis_auths[i].c_str(), sel ? p.sel_dim : p.dim, 39);
            }
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_core_slot_setup(hal::FpgaBus& fpga,
                                          const std::string& core_name,
                                          const std::string& status_banner,
                                          bool ready_to_launch,
                                          const std::vector<CoreSlotViewRow>& rows,
                                          int selected_idx) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    constexpr int kMaxVis = 8;
    const int total = static_cast<int>(rows.size());
    int top = 0;
    if (total > kMaxVis) {
        if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;
        if (top > total - kMaxVis) top = total - kMaxVis;
        if (top < 0) top = 0;
    }

    const uint16_t st_col = ready_to_launch ? p.green : p.amber;
    const char* setup_lbl = TRW("SETUP", 14);
    const int   setup_px  = std::min(measure_text_px(setup_lbl), 14 * 8);
    const int   setup_x   = WIDTH - 10 - setup_px;
    const char* ftr_txt   = TRW("A:Pick  X:Clear  START:Run  B:Back", 43);

    const char* tr_none = TR("<None>");
    const char* tr_req  = TR("<Required>");
    auto is_none_val = [&](const std::string& v) -> bool {
        return v == "<None>" || (tr_none && v == tr_none);
    };
    auto is_req_val = [&](const CoreSlotViewRow& r) -> bool {
        return r.is_missing || r.value == "<Required>" || (tr_req && r.value == tr_req);
    };

    constexpr int kValMaxPx = 21 * 8; // 168 px
    std::string vis_labels[kMaxVis];
    std::string vis_values[kMaxVis];
    int vis_lbl_px[kMaxVis]{};
    int vis_val_x[kMaxVis]{};
    bool vis_val_marquee[kMaxVis]{};
    for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
        const int idx = top + i;
        const auto& r = rows[idx];
        const bool sel = (idx == selected_idx);
        const bool none_v = is_none_val(r.value);
        const bool req_v  = is_req_val(r);
        if (!r.value.empty()) {
            const uint16_t val_col = sel
                ? (r.is_launch ? (ready_to_launch ? p.sel_good : p.sel_accent)
                   : req_v ? p.sel_warn
                   : none_v ? p.sel_dim : p.sel_accent)
                : (r.is_launch  ? (ready_to_launch ? p.green : p.amber)
                   : req_v ? p.accent2
                   : none_v ? p.dim : p.text);
            const int vpx = measure_text_px(r.value);
            if (sel && !r.is_launch && vpx > kValMaxPx) {
                vis_val_marquee[i] = true;
                vis_val_x[i]       = 176;
                configure_marquee(r.value, 176, kValMaxPx, 46 + i * 21 + 3, val_col, p.sel_dk);
            } else {
                if (vpx > kValMaxPx) {
                    const bool is_filename = !r.is_launch && !req_v && !none_v;
                    vis_values[i] = is_filename ? truncate_text_middle_px(r.value, kValMaxPx)
                                                : truncate_text_end_px(r.value, kValMaxPx);
                } else {
                    vis_values[i] = r.value;
                }
                const int shown_vpx = std::min(measure_text_px(vis_values[i]), kValMaxPx);
                vis_val_x[i] = std::max(176, 344 - shown_vpx);
            }
            vis_lbl_px[i] = std::max(144, vis_val_x[i] - 24);
        } else {
            vis_lbl_px[i] = 326;
        }
        vis_labels[i] = truncate_text_end_px(r.label, vis_lbl_px[i]);
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.green, p.accent);
        draw_text_px_in_strip(sy, 8, 7, core_name.c_str(), p.text, std::max(80, setup_x - 16));
        draw_text_px_in_strip(sy, setup_x, 7, setup_lbl, p.green, setup_px + 4);

        // Status banner strip (y = 24..40)
        fill_rect_in_strip(sy, 10, 25, 340, 15, p.panel);
        fill_rect_in_strip(sy, 10, 25, 3, 15, st_col);
        draw_text_in_strip(sy, 18, 29, status_banner.c_str(), st_col, 41);

        for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
            const int idx = top + i;
            const auto& r = rows[idx];
            const int ry = 46 + i * 21;
            const bool sel = (idx == selected_idx);
            const bool none_v = is_none_val(r.value);
            const bool req_v  = is_req_val(r);

            const uint16_t bar_col = r.is_launch ? (ready_to_launch ? p.green : p.amber)
                                   : req_v       ? p.accent2
                                                 : p.accent;
            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 18, p.sel_dk);
                fill_rect_in_strip(sy, 10, ry - 2, 340, 1, bar_col);
                fill_rect_in_strip(sy, 10, ry + 15, 340, 1, bar_col);
                fill_rect_in_strip(sy, 10, ry - 2, 3, 18, p.sel_bar);
            } else if (r.is_launch) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 18, p.panel);
                fill_rect_in_strip(sy, 10, ry - 2, 2, 18, bar_col);
            }

            const uint16_t lbl_col = sel
                ? (r.is_launch ? (ready_to_launch ? p.sel_good : p.sel_accent)
                   : req_v ? p.sel_warn : p.sel_text)
                : (r.is_launch ? (ready_to_launch ? p.green : p.amber)
                   : req_v ? p.amber : p.text);
            draw_text_px_in_strip(sy, 18, ry + 3, vis_labels[i].c_str(), lbl_col, vis_lbl_px[i]);

            if (!r.value.empty()) {
                const uint16_t val_col = sel
                    ? (r.is_launch ? (ready_to_launch ? p.sel_good : p.sel_accent)
                       : req_v ? p.sel_warn
                       : none_v ? p.sel_dim : p.sel_accent)
                    : (r.is_launch  ? (ready_to_launch ? p.green : p.amber)
                       : req_v ? p.accent2
                       : none_v ? p.dim : p.text);
                if (vis_val_marquee[i]) {
                    draw_text_clipped_in_strip(sy, 176, kValMaxPx, 176 - active_marquee_offset(),
                                               ry + 3, r.value.c_str(), val_col);
                } else {
                    draw_text_px_in_strip(sy, vis_val_x[i], ry + 3, vis_values[i].c_str(), val_col,
                                          344 - vis_val_x[i] + 2);
                }
            }
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_core_file_picker(hal::FpgaBus& fpga,
                                           const std::string& slot_label,
                                           const std::string& display_dir,
                                           const std::string& exts_hint,
                                           const std::vector<CoreFilePickerEntry>& entries,
                                           int cursor_idx,
                                           int scroll_top) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    constexpr int kMaxVis = 9;
    const int total = static_cast<int>(entries.size());

    std::string header = TRF("SELECT %s", slot_label.c_str());
    i18n::upper_utf8_inplace(header);

    const std::string shown_dir = truncate_path_tail_px(display_dir, 43 * 8);

    const char* none_tag  = TRW("[NONE]", 10);
    const char* dir_tag   = TRW("[DIR]", 8);
    const char* empty_txt = TRW("No matching files in this folder", 40);
    const char* ftr_txt   = TRW("A:Select  B:Up  Y:Cancel  L/R:Page", 43);

    const int none_tag_px = std::min(measure_text_px(none_tag), 10 * 8);
    const int dir_tag_px  = std::min(measure_text_px(dir_tag),  8 * 8);
    const int none_name_x = 16 + none_tag_px + 8;
    const int dir_name_x  = 16 + dir_tag_px + 8;
    const int none_name_w = std::max(120, 344 - none_name_x);
    const int dir_name_w  = std::max(120, 344 - dir_name_x);
    constexpr int kFileNameW = 33 * 8;

    const int ext_px = exts_hint.empty() ? 0 : std::min(measure_text_px(exts_hint), 14 * 8);
    const int hdr_max_px = ext_px > 0 ? std::max(80, WIDTH - 8 - ext_px - 16) : 344;

    std::string vis_names[kMaxVis];
    for (int i = 0; i < kMaxVis && (scroll_top + i) < total; ++i) {
        const int idx = scroll_top + i;
        const auto& e = entries[idx];
        const int max_px = e.is_none ? none_name_w : (e.is_dir ? dir_name_w : kFileNameW);
        if (idx == cursor_idx) {
            const int clip_x = e.is_none ? none_name_x : (e.is_dir ? dir_name_x : 16);
            configure_marquee(e.name, clip_x, max_px, 44 + i * 19 + 2, p.sel_text, p.sel_dk);
        } else {
            vis_names[i] = e.is_none ? truncate_text_end_px(e.name, max_px)
                                     : truncate_text_middle_px(e.name, max_px);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.green);
        draw_text_px_in_strip(sy, 8, 7, header.c_str(), p.accent, hdr_max_px);

        if (ext_px > 0) {
            draw_text_px_in_strip(sy, WIDTH - 8 - ext_px, 7, exts_hint.c_str(), p.amber, ext_px + 4);
        }

        // Current directory sub-bar
        fill_rect_in_strip(sy, 0, 22, WIDTH, 16, p.panel);
        fill_rect_in_strip(sy, 0, 38, WIDTH, 1, p.border);
        draw_text_in_strip(sy, 8, 26, shown_dir.c_str(), p.dim, 43);

        if (entries.empty()) {
            draw_text_in_strip(sy, 24, 98, empty_txt, p.dim, 40);
        } else {
            for (int i = 0; i < kMaxVis && (scroll_top + i) < total; ++i) {
                const int idx = scroll_top + i;
                const auto& e = entries[idx];
                const int ry = 44 + i * 19;
                const bool sel = (idx == cursor_idx);

                if (sel) {
                    fill_rect_in_strip(sy, 8, ry - 2, 344, 17, p.sel_dk);
                    fill_rect_in_strip(sy, 8, ry - 2, 3, 17, p.sel_bar);
                }

                if (e.is_none) {
                    draw_text_px_in_strip(sy, 16, ry + 2, none_tag, sel ? p.sel_accent : p.amber, none_tag_px + 2);
                    if (sel) {
                        draw_text_clipped_in_strip(sy, none_name_x, none_name_w,
                                                   none_name_x - active_marquee_offset(),
                                                   ry + 2, e.name.c_str(), p.sel_text);
                    } else {
                        draw_text_px_in_strip(sy, none_name_x, ry + 2, vis_names[i].c_str(), p.amber, none_name_w);
                    }
                } else if (e.is_dir) {
                    draw_text_px_in_strip(sy, 16, ry + 2, dir_tag, sel ? p.sel_accent : p.accent, dir_tag_px + 2);
                    if (sel) {
                        draw_text_clipped_in_strip(sy, dir_name_x, dir_name_w,
                                                   dir_name_x - active_marquee_offset(),
                                                   ry + 2, e.name.c_str(), p.sel_text);
                    } else {
                        draw_text_px_in_strip(sy, dir_name_x, ry + 2, vis_names[i].c_str(), p.accent, dir_name_w);
                    }
                } else {
                    char sz_buf[32]{};
                    if (e.size_bytes >= 1024ULL * 1024ULL * 1024ULL) {
                        const uint64_t gb10 = (e.size_bytes * 10ULL) / (1024ULL * 1024ULL * 1024ULL);
                        std::snprintf(sz_buf, sizeof(sz_buf), "%llu.%lluG",
                                      static_cast<unsigned long long>(gb10 / 10),
                                      static_cast<unsigned long long>(gb10 % 10));
                    } else if (e.size_bytes >= 1024ULL * 1024ULL) {
                        std::snprintf(sz_buf, sizeof(sz_buf), "%.1fM",
                                      static_cast<double>(e.size_bytes) / (1024.0 * 1024.0));
                    } else if (e.size_bytes >= 1024ULL) {
                        std::snprintf(sz_buf, sizeof(sz_buf), "%lluK",
                                      static_cast<unsigned long long>(e.size_bytes / 1024ULL));
                    } else {
                        std::snprintf(sz_buf, sizeof(sz_buf), "%lluB",
                                      static_cast<unsigned long long>(e.size_bytes));
                    }
                    const int sw = measure_text_px(sz_buf);
                    if (sel) {
                        draw_text_clipped_in_strip(sy, 16, kFileNameW, 16 - active_marquee_offset(),
                                                   ry + 2, e.name.c_str(), p.sel_text);
                    } else {
                        draw_text_px_in_strip(sy, 16, ry + 2, vis_names[i].c_str(), p.text, kFileNameW);
                    }
                    draw_text_px_in_strip(sy, 346 - sw, ry + 2, sz_buf, sel ? p.sel_dim : p.dim, sw + 2);
                }
            }
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_factory_reset_choice(hal::FpgaBus& fpga, int selected_opt) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    static constexpr const char* kOpts[3] = {
        TRNW("Reset OS Only (Keep SD Card)", 40),
        TRNW("Reset OS + Wipe SD Card", 40),
        TRNW("Cancel", 40)
    };

    const char* hdr_txt = TRW("FACTORY RESET", 40);
    const char* sub1    = TRW("Clears saved Wi-Fi, timezone, volume,", 42);
    const char* sub2    = TRW("and brightness from internal flash.", 42);
    const char* ftr_txt = TRW("U/D:Select  A:Continue  B:Cancel", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt, p.warn, 40);

        draw_text_in_strip(sy, 16, 38, sub1, p.dim, 42);
        draw_text_in_strip(sy, 16, 52, sub2, p.dim, 42);

        for (int i = 0; i < 3; ++i) {
            int ry = 82 + i * 24;
            bool sel = (i == selected_opt);
            if (sel) {
                fill_rect_in_strip(sy, 14, ry - 4, 332, 18, p.sel);
                fill_rect_in_strip(sy, 14, ry - 4, 3, 18, p.sel_bar);
            }
            uint16_t col = sel ? p.sel_text : ((i == 1) ? p.warn : p.text);
            draw_text_in_strip(sy, 24, ry + 1, TR(kOpts[i]), col, 40);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_factory_reset_pin(hal::FpgaBus& fpga,
                                            bool wipe_sd,
                                            const int target_pin[4],
                                            const int entered_pin[4],
                                            int cursor_pos,
                                            bool mismatch) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const std::string code_line = TRF("CODE:   %d   %d   %d   %d",
                                      target_pin[0], target_pin[1], target_pin[2], target_pin[3]);
    const int code_px = std::min(measure_text_px(code_line), 42 * 8);

    const char* hdr_txt  = TRW("CONFIRM FACTORY RESET", 40);
    const char* mode_txt = wipe_sd ? TRW("MODE: RESET OS + WIPE ENTIRE SD CARD!", 42)
                                   : TRW("MODE: RESET OS ONLY (SD CARD KEPT)", 42);
    const char* prompt   = TRW("Enter this 4-digit code to proceed:", 42);
    const char* mm_txt   = TRW("Code mismatch - please try again", 42);
    const int   mm_px    = std::min(measure_text_px(mm_txt), 42 * 8);
    const char* ftr_txt  = TRW("U/D:Digit L/R:Move A:Confirm B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt, p.warn, 40);

        draw_text_in_strip(sy, 16, 36, mode_txt, wipe_sd ? p.warn : p.accent, 42);
        draw_text_in_strip(sy, 16, 54, prompt, p.dim, 42);
        draw_text_px_in_strip(sy, (WIDTH - code_px) / 2, 76, code_line.c_str(), p.text, 42 * 8);

        for (int i = 0; i < 4; ++i) {
            int bx = 92 + i * 44;
            int by = 112;
            bool sel = (i == cursor_pos);
            fill_rect_in_strip(sy, bx, by, 30, 28, sel ? p.sel : p.bar);
            fill_rect_in_strip(sy, bx, by, 30, 1, sel ? p.accent : p.border);
            fill_rect_in_strip(sy, bx, by + 27, 30, 1, sel ? p.accent : p.border);
            char d[2] = { static_cast<char>('0' + (entered_pin[i] % 10)), '\0' };
            draw_text_in_strip(sy, bx + 11, by + 10, d, sel ? p.sel_text : p.text, 1);
            if (sel) {
                draw_text_in_strip(sy, bx + 11, by - 12, "^", p.accent, 1);
                draw_text_in_strip(sy, bx + 11, by + 32, "v", p.accent, 1);
            }
        }

        if (mismatch) {
            draw_text_px_in_strip(sy, (WIDTH - mm_px) / 2, 172, mm_txt, p.warn, 42 * 8);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_message(hal::FpgaBus& fpga, const std::string& title, const std::string& subtitle) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_text_in_strip(sy, 24, 104, title.c_str(), p.text, 41);
        draw_text_in_strip(sy, 24, 124, subtitle.c_str(), p.dim, 41);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_loading_progress(hal::FpgaBus& fpga,
                                           const std::string& title,
                                           const std::string& subtitle,
                                           uint8_t pct,
                                           bool bar_only) {
    if (!ensure_strip()) return;
    if (pct > 100) pct = 100;

    // Progress bar + percentage live entirely inside strip sy=144 (y=144..159),
    // allowing bar_only updates in ~1.2 ms without stalling ROM transfers.
    // Runs on the newly configured game core bitstream (2-bit monochrome overlay).
    constexpr int BAR_STRIP_Y = 144;
    constexpr int BAR_X       = 24;
    constexpr int BAR_Y       = 146;
    constexpr int BAR_W       = 264;
    constexpr int BAR_H       = 12;
    const int fill_w = (static_cast<int>(pct) * (BAR_W - 2)) / 100;

    char pct_buf[8];
    std::snprintf(pct_buf, sizeof(pct_buf), "%3u%%", static_cast<unsigned>(pct));

    const int y_start = bar_only ? BAR_STRIP_Y : 0;
    const int y_end   = bar_only ? (BAR_STRIP_Y + STRIP_H) : HEIGHT;

    for (int sy = y_start; sy < y_end; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::BLACK);
        if (!bar_only) {
            draw_text_in_strip(sy, 24, 96,  title.c_str(), osd_theme::WHITE, 41);
            draw_text_in_strip(sy, 24, 116, subtitle.c_str(), osd_theme::GRAY, 41);
        }
        fill_rect_in_strip(sy, BAR_X, BAR_Y, BAR_W, BAR_H, osd_theme::BLACK);
        fill_rect_in_strip(sy, BAR_X, BAR_Y, BAR_W, 1, osd_theme::GRAY);
        fill_rect_in_strip(sy, BAR_X, BAR_Y + BAR_H - 1, BAR_W, 1, osd_theme::GRAY);
        fill_rect_in_strip(sy, BAR_X, BAR_Y, 1, BAR_H, osd_theme::GRAY);
        fill_rect_in_strip(sy, BAR_X + BAR_W - 1, BAR_Y, 1, BAR_H, osd_theme::GRAY);
        if (fill_w > 0) {
            fill_rect_in_strip(sy, BAR_X + 1, BAR_Y + 1, fill_w, BAR_H - 2, osd_theme::WHITE);
        }
        draw_text_in_strip(sy, BAR_X + BAR_W + 10, BAR_Y + 2, pct_buf, osd_theme::WHITE, 4);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
}

void MenuRenderer::render_ingame_menu(hal::FpgaBus& fpga,
                                      const std::string& title,
                                      const std::vector<InGameMenuRow>& rows,
                                      int selected_idx,
                                      const std::string& notice,
                                      const std::string& footer_hint,
                                      int window_start,
                                      int total_override) {
    if (!ensure_strip()) return;
    reset_ingame_overlays();

    constexpr int CARD_W   = 308;
    constexpr int CARD_X   = (WIDTH - CARD_W) / 2;
    constexpr int HEADER_H = 22;
    constexpr int ROW_H    = 18;
    constexpr int FOOTER_H = 18;
    constexpr int MAX_VIS  = 8;

    const bool paged      = (total_override >= 0);
    const int total_rows  = paged ? total_override : static_cast<int>(rows.size());
    int scroll_top        = paged ? std::max(0, window_start) : 0;
    if (!paged && total_rows > MAX_VIS) {
        if (selected_idx >= MAX_VIS) scroll_top = selected_idx - MAX_VIS + 1;
        if (scroll_top > total_rows - MAX_VIS) scroll_top = total_rows - MAX_VIS;
        if (scroll_top < 0) scroll_top = 0;
    }
    const int vis_rows = paged
                             ? std::min<int>(static_cast<int>(rows.size()), MAX_VIS)
                             : std::min<int>(total_rows, MAX_VIS);

    const int notice_h = notice.empty() ? 0 : 18;
    const int body_h   = vis_rows * ROW_H + 10;
    const int card_h   = HEADER_H + body_h + notice_h + FOOTER_H;
    const int card_y   = std::max(28, (HEIGHT - card_h) / 2);

    const int rows_top = card_y + HEADER_H + 6;
    const int notice_y = rows_top + vis_rows * ROW_H + 4;
    const int footer_y = card_y + card_h - FOOTER_H;
    const char* ftxt   = footer_hint.empty() ? TRW("A:Select L/R:Set B/HOME:Resume", 36) : footer_hint.c_str();

    char pg_buf[24]{};
    int pg_px = 0;
    if (total_rows > MAX_VIS) {
        std::snprintf(pg_buf, sizeof(pg_buf), "%d/%d", selected_idx + 1, total_rows);
        pg_px = measure_text_px(pg_buf);
    }
    const int title_max_px = CARD_W - 22 - (pg_px > 0 ? (pg_px + 8) : 0);

    constexpr int kRowInnerPx = CARD_W - 30; // 278 px (CARD_X+16 .. CARD_X+CARD_W-14)
    constexpr int kMaxValPx   = 152;         // 19 cols
    std::string vis_labels[MAX_VIS];
    int vis_lbl_px[MAX_VIS]{};
    int vis_val_px[MAX_VIS]{};
    for (int vi = 0; vi < vis_rows; ++vi) {
        const int i = scroll_top + vi;
        const int ridx = paged ? vi : i;
        const auto& r = rows[static_cast<size_t>(ridx)];
        const int val_px = r.value.empty() ? 0 : std::min(measure_text_px(r.value), kMaxValPx);
        const int lbl_px = r.value.empty() ? kRowInnerPx : std::max(96, kRowInnerPx - val_px - 8);
        vis_val_px[vi] = val_px;
        vis_lbl_px[vi] = lbl_px;
        if (i == selected_idx) {
            configure_marquee(r.label, CARD_X + 16, lbl_px,
                              rows_top + vi * ROW_H + 1, osd_theme::BLACK, osd_theme::WHITE);
        } else {
            vis_labels[vi] = truncate_text_end_px(r.label, lbl_px);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        // Transparent backdrop lets the darkened paused game show around the card
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);

        // Centered dark modal card matching GemOS's framed layout in 2-bit monochrome
        fill_rect_in_strip(sy, CARD_X, card_y, CARD_W, card_h, osd_theme::BLACK);
        fill_rect_in_strip(sy, CARD_X, card_y, 1, card_h, osd_theme::GRAY);
        fill_rect_in_strip(sy, CARD_X + CARD_W - 1, card_y, 1, card_h, osd_theme::GRAY);
        fill_rect_in_strip(sy, CARD_X, card_y + card_h - 1, CARD_W, 1, osd_theme::GRAY);
        fill_rect_in_strip(sy, CARD_X, card_y, CARD_W, 2, osd_theme::WHITE);
        fill_rect_in_strip(sy, CARD_X + 1, card_y + HEADER_H - 1, CARD_W - 2, 1, osd_theme::GRAY);

        draw_text_px_in_strip(sy, CARD_X + 12, card_y + 8, title.c_str(), osd_theme::WHITE, title_max_px);
        if (pg_px > 0) {
            draw_text_px_in_strip(sy, CARD_X + CARD_W - 10 - pg_px, card_y + 8, pg_buf, osd_theme::GRAY, pg_px + 4);
        }

        for (int vi = 0; vi < vis_rows; ++vi) {
            const int i = scroll_top + vi;
            const int ridx = paged ? vi : i;
            const int ry = rows_top + vi * ROW_H;
            const bool sel = (i == selected_idx);
            const auto& r = rows[static_cast<size_t>(ridx)];

            if (vi > 0 && r.is_danger) {
                fill_rect_in_strip(sy, CARD_X + 12, ry - 5, CARD_W - 24, 1, osd_theme::GRAY);
            }
            if (sel) {
                fill_rect_in_strip(sy, CARD_X + 8, ry - 3, CARD_W - 16, 15, osd_theme::WHITE);
                fill_rect_in_strip(sy, CARD_X + 8, ry - 3, 3, 15, osd_theme::GRAY);
            }

            const uint16_t fg = sel ? osd_theme::BLACK : osd_theme::WHITE;
            const int lbl_px = vis_lbl_px[vi];
            if (sel) {
                draw_text_clipped_in_strip(sy, CARD_X + 16, lbl_px,
                                           CARD_X + 16 - active_marquee_offset(),
                                           ry + 1, r.label.c_str(), fg);
            } else {
                draw_text_px_in_strip(sy, CARD_X + 16, ry + 1, vis_labels[vi].c_str(), fg, lbl_px);
            }
            if (!r.value.empty()) {
                const int val_px = vis_val_px[vi];
                const int vx = CARD_X + CARD_W - 14 - val_px;
                if (!sel && r.value.size() >= 4 && r.value.front() == '<' && r.value.back() == '>' &&
                    measure_text_px(r.value) <= kMaxValPx) {
                    const std::string inner = r.value.substr(1, r.value.size() - 2);
                    const int inner_px = measure_text_px(inner);
                    draw_char_in_strip(sy, vx, ry + 1, '<', osd_theme::GRAY);
                    draw_text_px_in_strip(sy, vx + 8, ry + 1, inner.c_str(), osd_theme::WHITE, inner_px);
                    draw_char_in_strip(sy, vx + 8 + inner_px, ry + 1, '>', osd_theme::GRAY);
                } else {
                    draw_text_px_in_strip(sy, vx, ry + 1, r.value.c_str(), fg, val_px + 2);
                }
            }
        }

        if (!notice.empty()) {
            fill_rect_in_strip(sy, CARD_X + 12, notice_y - 4, CARD_W - 24, 1, osd_theme::GRAY);
            draw_text_in_strip(sy, CARD_X + 12, notice_y, notice.c_str(), osd_theme::WHITE, 36);
        }

        fill_rect_in_strip(sy, CARD_X + 1, footer_y, CARD_W - 2, 1, osd_theme::GRAY);
        draw_text_in_strip(sy, CARD_X + 12, footer_y + 5, ftxt, osd_theme::GRAY, 36);

        draw_overlays_in_strip(sy, /*mono_2bit=*/true);
        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
}

static std::string clean_display_name(const char* raw) {
    std::string s(raw ? raw : "");
    // Strip trailing (...) or [...] region/revision tags
    while (true) {
        while (!s.empty() && s.back() == ' ') s.pop_back();
        if (s.empty()) break;
        if (s.back() == ')' || s.back() == ']') {
            char open = (s.back() == ')') ? '(' : '[';
            size_t pos = s.find_last_of(open);
            if (pos != std::string::npos && pos > 0) {
                s.erase(pos);
                continue;
            }
        }
        break;
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s.empty() ? std::string(raw ? raw : "") : s;
}

static void wifi_pill_spec(const ThemePalette& p, net::WifiState st, const char*& out_txt, uint16_t& out_col) {
    switch (st) {
        case net::WifiState::Active:
            out_txt = TRW("NET", 8);
            out_col = p.wifi_on;
            break;
        case net::WifiState::Idle:
            out_txt = TRW("NET-IDLE", 8);
            out_col = p.amber;
            break;
        case net::WifiState::Off:
        default:
            out_txt = TRW("NET-OFF", 8);
            out_col = p.wifi_of;
            break;
    }
}

void MenuRenderer::render_menu(hal::FpgaBus& fpga,
                               const std::string& header_title,
                               const std::string& footer_status,
                               net::WifiState wifi_state,
                               const std::vector<core::RomEntry>& visible_rows,
                               uint32_t selected_in_window,
                               bool show_art_panel,
                               const std::string& selected_art_path,
                               const std::string& clock_str,
                               uint32_t cursor_idx,
                               uint32_t total_items,
                               int batt_pct,
                               bool batt_charging,
                               bool docked,
                               uint32_t dock_gamepads,
                               const char* art_placeholder,
                               bool show_hidden) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* ph_raw   = (art_placeholder && art_placeholder[0]) ? art_placeholder : TRW("NO ART", 15);
    const char* ph_txt   = TR(ph_raw);
    const int   ph_px    = std::min(measure_text_px(ph_txt), 132);
    const int   ph_box_w = std::clamp(ph_px + 16, 80, 140);
    const int   ph_box_x = 206 + (148 - ph_box_w) / 2;
    const int   ph_txt_x = ph_box_x + (ph_box_w - ph_px) / 2;
    uint16_t    ph_col   = p.dim;
    if (std::strcmp(ph_txt, "WAKING...") == 0 || std::strcmp(ph_txt, TRW("WAKING...", 15)) == 0 ||
        std::strcmp(ph_txt, "LOW MEMORY") == 0 || std::strcmp(ph_txt, TRW("LOW MEMORY", 15)) == 0) {
        ph_col = p.amber;
    } else if (std::strcmp(ph_txt, "LOADING...") == 0 || std::strcmp(ph_txt, TRW("LOADING...", 15)) == 0) {
        ph_col = p.accent;
    }

    const uint16_t* const art_pb_ramp =
        (theme_ == UiTheme::PipBoy && pipboy_art_filter_) ? pipboy_art_ramp(pipboy_color_) : nullptr;

    core::ScopedFile art_file;
    net::ArtHeader art_hdr{};
    int art_ox = 0, art_oy = 0;
    int art_next_row = 0;
    bool use_art_cache = false;
    uint16_t art_line[148]{};
    if (!show_art_panel || selected_art_path.empty()) {
        if (art_cache_buf_) release_art_cache();
    } else if (crt_src_range_needed(36, 206)) {
        if (ensure_art_cache(selected_art_path, 148, 190, art_pb_ramp != nullptr)) {
            use_art_cache  = true;
            art_hdr.width  = art_cache_w_;
            art_hdr.height = art_cache_h_;
            art_ox = 209 + (142 - static_cast<int>(art_hdr.width)) / 2;
            art_oy = 36  + (170 - static_cast<int>(art_hdr.height)) / 2;
        } else {
            art_file = core::ScopedFile(std::fopen(selected_art_path.c_str(), "rb"));
            if (art_file) {
                if (std::fread(&art_hdr, sizeof(art_hdr), 1, art_file.get()) == 1 &&
                    std::memcmp(art_hdr.magic, "GBAR", 4) == 0 &&
                    art_hdr.width > 0 && art_hdr.height > 0 &&
                    art_hdr.width <= 148 && art_hdr.height <= 190) {
                    art_ox = 209 + (142 - static_cast<int>(art_hdr.width)) / 2;
                    art_oy = 36  + (170 - static_cast<int>(art_hdr.height)) / 2;
                } else {
                    art_file = core::ScopedFile();
                }
            }
        }
    }

    const char* wifi_txt = nullptr;
    uint16_t wifi_col = p.wifi_of;
    wifi_pill_spec(p, wifi_state, wifi_txt, wifi_col);
    const int wifi_tpx = std::min(measure_text_px(wifi_txt), 64);
    const int wifi_pw  = 13 + wifi_tpx;
    const int wifi_px  = WIDTH - 3 - wifi_pw;

    char dock_pill[8]{};
    if (docked) {
        if (dock_gamepads > 0) {
            std::snprintf(dock_pill, sizeof(dock_pill), "DK:%lu",
                          static_cast<unsigned long>(std::min<uint32_t>(dock_gamepads, 9)));
        } else {
            std::snprintf(dock_pill, sizeof(dock_pill), "DOCK");
        }
    }

    char count_buf[24]{};
    int count_px = 0;
    if (total_items > 0) {
        std::snprintf(count_buf, sizeof(count_buf), "%lu/%lu",
                      static_cast<unsigned long>(cursor_idx + 1),
                      static_cast<unsigned long>(total_items));
        count_px = measure_text_px(count_buf);
    }
    constexpr int HID_PILL_W = 28;
    int right_x = WIDTH - 8;
    int count_x = 0;
    if (count_px > 0) {
        count_x = right_x - count_px;
        right_x = count_x - 6;
    }
    int hid_pill_x = -1;
    if (show_hidden) {
        hid_pill_x = right_x - HID_PILL_W;
        right_x = hid_pill_x - 6;
    }
    const int footer_max_px = std::max(80, right_x - 8);

    // Layout geometry: full-width clean list when selected item has no scraper support
    const int list_w      = show_art_panel ? 192 : 342;
    const int max_chars   = show_art_panel ? 19  : 37;
    const int pill_x      = show_art_panel ? 166 : 314;
    const int scrollbar_x = show_art_panel ? 199 : 350;

    // Scrollbar math
    constexpr int SB_TOP = 28;
    constexpr int SB_H   = 182;
    int thumb_h = SB_H;
    int thumb_y = SB_TOP;
    if (total_items > 13) {
        thumb_h = std::max(14, (SB_H * 13) / static_cast<int>(total_items));
        thumb_y = SB_TOP + ((SB_H - thumb_h) * static_cast<int>(cursor_idx)) / static_cast<int>(total_items - 1);
    }

    // Pre-clean visible display names once per frame & arm marquee for highlighted row
    std::vector<std::string> clean_names;
    clean_names.reserve(visible_rows.size());
    for (uint32_t i = 0; i < visible_rows.size() && i < 13; ++i) {
        const auto& r = visible_rows[i];
        std::string nm = (r.flags & 0x01) ? std::string(r.display_name) : clean_display_name(r.display_name);
        if (i == selected_in_window) {
            const uint16_t sel_fg = (r.flags & 0x02) ? p.sel_dim : p.sel_text;
            configure_marquee(nm, 10, max_chars * 8, 28 + static_cast<int>(i) * 14, sel_fg, p.sel_dk);
            clean_names.push_back(std::move(nm));
        } else {
            clean_names.push_back(format_truncated_end(nm, max_chars));
        }
    }

    const bool is_mascot = (theme_ == UiTheme::Mascot);
    const theme_art::ThemeSpriteSet* t_art = get_theme_art(theme_, pipboy_color_);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        // Top header bar
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        if (is_mascot) {
            draw_sprite_4bpp_in_strip(sy, 4, 4,
                                      mascot::kBadgeW, mascot::kBadgeH,
                                      mascot::kBadge4bpp, mascot::kPalette);
            draw_text_in_strip(sy, 20, 7, header_title.c_str(), p.text, docked ? 14 : 19);
        } else if (t_art) {
            draw_sprite_4bpp_in_strip(sy, 4, 4,
                                      theme_art::kBadgeW, theme_art::kBadgeH,
                                      t_art->badge14_4bpp, t_art->palette);
            draw_text_in_strip(sy, 20, 7, header_title.c_str(), p.text, docked ? 14 : 19);
        } else {
            draw_text_in_strip(sy, 8, 7, header_title.c_str(), p.text, docked ? 15 : 20);
        }

        if (docked) {
            fill_rect_in_strip(sy, 134, 4, 40, 13, p.track_d);
            draw_text_in_strip(sy, 138, 7, dock_pill, p.accent, 4);
        }

        if (!clock_str.empty()) {
            draw_text_in_strip(sy, 178, 7, clock_str.c_str(), p.accent, 5);
        }
        // Battery icon + %
        if (batt_pct >= 0) {
            uint16_t bcol = batt_charging ? p.accent : (batt_pct <= 15 ? p.accent2 : p.wifi_on);
            constexpr int bx = 223;
            fill_rect_in_strip(sy, bx, 6, 16, 9, p.border);
            fill_rect_in_strip(sy, bx + 1, 7, 14, 7, p.bar_dk);
            fill_rect_in_strip(sy, bx + 16, 8, 2, 5, p.border);
            int fill_w = (std::clamp(batt_pct, 0, 100) * 12) / 100;
            if (fill_w > 0) fill_rect_in_strip(sy, bx + 2, 8, fill_w, 5, bcol);
            char bbuf[16];
            std::snprintf(bbuf, sizeof(bbuf), "%d%%", std::clamp(batt_pct, 0, 100));
            draw_text_in_strip(sy, bx + 20, 7, bbuf, bcol, 4);
        }
        // 3-state Wi-Fi status pill
        fill_rect_in_strip(sy, wifi_px, 4, wifi_pw, 13, p.track_d);
        fill_rect_in_strip(sy, wifi_px + 3, 8, 4, 5, wifi_col);
        draw_text_px_in_strip(sy, wifi_px + 10, 7, wifi_txt, wifi_col, wifi_tpx + 2);

        // ROM / Folder list
        if (clean_names.empty()) {
            const char* empty_title = TRW("Folder is empty", 34);
            const char* empty_hint  = show_hidden ? TRW("No ROMs or folders found", 38)
                                                  : TRW("Press Y to show hidden items", 38);
            const int et_px = std::min(measure_text_px(empty_title), WIDTH - 32);
            const int eh_px = std::min(measure_text_px(empty_hint),  WIDTH - 32);
            draw_text_px_in_strip(sy, (WIDTH - et_px) / 2, 96,  empty_title, p.text, et_px + 2);
            draw_text_px_in_strip(sy, (WIDTH - eh_px) / 2, 114, empty_hint,  p.dim,  eh_px + 2);
        }
        for (uint32_t i = 0; i < clean_names.size(); ++i) {
            int row_y = 28 + static_cast<int>(i) * 14;
            bool is_sel = (i == selected_in_window);
            bool is_dir = (visible_rows[i].flags & 0x01) != 0;
            bool is_hid = (visible_rows[i].flags & 0x02) != 0;
            if (is_sel) {
                fill_rect_in_strip(sy, 4, row_y - 2, list_w, 13, p.sel_dk);
                fill_rect_in_strip(sy, 4, row_y - 2, 3, 13, p.sel_bar);
            }
            char ext_tag[4] = {' ', ' ', ' ', '\0'};
            const char* tag = ext_tag;
            uint16_t tag_col = p.dim;
            uint16_t name_col = is_sel ? p.sel_text : p.dim;
            if (is_hid) {
                tag = "HID";
                tag_col = p.accent2;
                name_col = is_sel ? p.sel_dim : p.dim;
            } else if (is_dir) {
                tag = "DIR";
                tag_col = p.amber;
                name_col = is_sel ? p.sel_text : p.amber;
            } else {
                auto sys = static_cast<core::SystemType>(visible_rows[i].system);
                if (sys == core::SystemType::GB)             { tag = "GB "; tag_col = p.gb; }
                else if (sys == core::SystemType::GBC)       { tag = "GBC"; tag_col = p.gbc; }
                else if (sys == core::SystemType::GBA)       { tag = "GBA"; tag_col = p.accent; }
                else if (sys == core::SystemType::NES)       { tag = "NES"; tag_col = p.accent2; }
                else if (sys == core::SystemType::SNES)      { tag = "SFC"; tag_col = p.amber; }
                else if (sys == core::SystemType::N64)       { tag = "N64"; tag_col = p.accent; }
                else if (sys == core::SystemType::MegaDrive) { tag = "MD "; tag_col = p.md; }
                else {
                    const char* fn = visible_rows[i].filename;
                    const char* dot = std::strrchr(fn, '.');
                    if (dot && dot[1] != '\0') {
                        int k = 0;
                        for (const char* p_ext = dot + 1; *p_ext && k < 3; ++p_ext, ++k) {
                            ext_tag[k] = static_cast<char>(std::toupper(static_cast<unsigned char>(*p_ext)));
                        }
                        while (k < 3) ext_tag[k++] = ' ';
                        ext_tag[3] = '\0';
                    }
                    tag = ext_tag;
                    tag_col = p.dim;
                }
            }
            if (is_sel) {
                draw_text_clipped_in_strip(sy, 10, max_chars * 8, 10 - active_marquee_offset(),
                                           row_y, clean_names[i].c_str(), name_col);
            } else {
                draw_text_in_strip(sy, 10, row_y, clean_names[i].c_str(), name_col, max_chars);
            }
            fill_rect_in_strip(sy, pill_x, row_y - 1, 28, 10, is_sel ? p.sel_pill_bg : p.track_d);
            draw_text_in_strip(sy, pill_x + 2, row_y, tag, tag_col, 3);
        }

        // Slim vertical scrollbar
        if (!clean_names.empty()) {
            fill_rect_in_strip(sy, scrollbar_x, SB_TOP, 3, SB_H, p.track_d);
            fill_rect_in_strip(sy, scrollbar_x, thumb_y, 3, thumb_h, p.accent);
        }

        // Framed box-art card (only rendered for scraper-supported systems)
        if (show_art_panel) {
            fill_rect_in_strip(sy, 206, 28, 148, 184, p.panel);
            fill_rect_in_strip(sy, 206, 28, 148, 1, p.border);
            fill_rect_in_strip(sy, 206, 211, 148, 1, p.border);
            fill_rect_in_strip(sy, 206, 28, 1, 184, p.border);
            fill_rect_in_strip(sy, 353, 28, 1, 184, p.border);
            fill_rect_in_strip(sy, 206, 28, 148, 2, p.accent);

            if (use_art_cache) {
                for (int row = 0; row < STRIP_H; ++row) {
                    int y = sy + row;
                    int ay = y - art_oy;
                    if (ay >= 0 && ay < static_cast<int>(art_hdr.height)) {
                        uint16_t* dst = &strip_[row * WIDTH + art_ox];
                        if (art_cache_mono_ && art_pb_ramp) {
                            const uint8_t* src = static_cast<const uint8_t*>(art_cache_buf_) +
                                                 static_cast<size_t>(ay) * art_hdr.width;
                            for (uint16_t ax = 0; ax < art_hdr.width; ++ax) {
                                dst[ax] = art_pb_ramp[src[ax]];
                            }
                        } else {
                            const uint16_t* src = static_cast<const uint16_t*>(art_cache_buf_) +
                                                  static_cast<size_t>(ay) * art_hdr.width;
                            std::memcpy(dst, src, static_cast<size_t>(art_hdr.width) * 2u);
                        }
                    }
                }
            } else if (art_file) {
                for (int row = 0; row < STRIP_H; ++row) {
                    int y = sy + row;
                    int ay = y - art_oy;
                    if (ay >= 0 && ay < static_cast<int>(art_hdr.height)) {
                        if (ay != art_next_row) {
                            long offset = static_cast<long>(sizeof(art_hdr)) +
                                          static_cast<long>(ay) * static_cast<long>(art_hdr.width) * 2L;
                            std::fseek(art_file.get(), offset, SEEK_SET);
                            art_next_row = ay;
                        }
                        if (std::fread(art_line, 2, art_hdr.width, art_file.get()) == art_hdr.width) {
                            uint16_t* dst = &strip_[row * WIDTH + art_ox];
                            if (art_pb_ramp) {
                                for (uint16_t ax = 0; ax < art_hdr.width; ++ax) {
                                    dst[ax] = pipboy_filter_pixel(art_line[ax], art_pb_ramp);
                                }
                            } else {
                                std::memcpy(dst, art_line, art_hdr.width * 2);
                            }
                        }
                        ++art_next_row;
                    }
                }
            } else if (is_mascot) {
                // Mascot theme: Bub happily hangs out in the art panel when no cover art is cached
                const int mx = 206 + (148 - mascot::kCardW) / 2;
                const int my = 52;
                // Subtle emerald circuit traces + pixel stars flanking Bub
                fill_rect_in_strip(sy, 218, 62, 24, 1, p.border);
                fill_rect_in_strip(sy, 215, 61, 3, 3, p.accent);
                fill_rect_in_strip(sy, 316, 70, 22, 1, p.border);
                fill_rect_in_strip(sy, 338, 69, 3, 3, p.accent);
                fill_rect_in_strip(sy, 228, 44, 1, 5, p.amber);
                fill_rect_in_strip(sy, 226, 46, 5, 1, p.amber);
                fill_rect_in_strip(sy, 326, 48, 1, 3, p.gbc);
                fill_rect_in_strip(sy, 325, 49, 3, 1, p.gbc);
                draw_sprite_4bpp_in_strip(sy, mx, my,
                                          mascot::kCardW, mascot::kCardH,
                                          mascot::kCard4bpp, mascot::kPalette);
                fill_rect_in_strip(sy, ph_box_x, 132, ph_box_w, 22, p.track_d);
                fill_rect_in_strip(sy, ph_box_x, 132, ph_box_w, 1, p.border);
                fill_rect_in_strip(sy, ph_box_x, 153, ph_box_w, 1, p.border);
                draw_text_px_in_strip(sy, ph_txt_x, 139, ph_txt, ph_col, ph_px + 2);
                draw_text_in_strip(sy, 244, 166, "GEM OS BUB", p.amber, 10);
            } else if (t_art) {
                // Theme-specific 2x pixel-art centerpiece (64x64) + themed accents
                if (theme_ == UiTheme::AmberCrt) {
                    constexpr uint16_t kScan = rgb888_to_argb1555(12, 6, 0);
                    for (int ly = 32; ly < 209; ly += 3) {
                        fill_rect_in_strip(sy, 208, ly, 144, 1, kScan);
                    }
                } else if (theme_ == UiTheme::SuperFamicom) {
                    fill_rect_in_strip(sy, 207, 198, 36, 3, rgb888_to_argb1555(216, 36, 40));
                    fill_rect_in_strip(sy, 243, 198, 37, 3, rgb888_to_argb1555(232, 180, 16));
                    fill_rect_in_strip(sy, 280, 198, 36, 3, rgb888_to_argb1555(24, 148, 72));
                    fill_rect_in_strip(sy, 316, 198, 36, 3, rgb888_to_argb1555(28, 92, 216));
                } else if (theme_ == UiTheme::QuestRpg) {
                    fill_rect_in_strip(sy, 209, 31, 142, 1, p.text);
                    fill_rect_in_strip(sy, 209, 208, 142, 1, p.text);
                    fill_rect_in_strip(sy, 209, 31, 1, 178, p.text);
                    fill_rect_in_strip(sy, 350, 31, 1, 178, p.text);
                    fill_rect_in_strip(sy, 208, 30, 2, 2, p.accent);
                    fill_rect_in_strip(sy, 350, 30, 2, 2, p.accent);
                    fill_rect_in_strip(sy, 208, 208, 2, 2, p.accent);
                    fill_rect_in_strip(sy, 350, 208, 2, 2, p.accent);
                } else if (theme_ == UiTheme::SakuraTwilight) {
                    fill_rect_in_strip(sy, 218, 46, 3, 2, p.accent);
                    fill_rect_in_strip(sy, 332, 54, 3, 2, p.accent);
                    fill_rect_in_strip(sy, 226, 98, 2, 2, p.accent2);
                    fill_rect_in_strip(sy, 336, 108, 3, 2, p.accent);
                    fill_rect_in_strip(sy, 224, 186, 3, 2, p.accent);
                    fill_rect_in_strip(sy, 330, 190, 2, 2, p.accent2);
                } else if (theme_ == UiTheme::PipBoy) {
                    // Pip-Boy 3000 telemetry corner L-brackets & condition bar
                    fill_rect_in_strip(sy, 214, 36, 12, 2, p.accent2);
                    fill_rect_in_strip(sy, 214, 36, 2, 12, p.accent2);
                    fill_rect_in_strip(sy, 334, 36, 12, 2, p.accent2);
                    fill_rect_in_strip(sy, 344, 36, 2, 12, p.accent2);
                    fill_rect_in_strip(sy, 214, 198, 12, 2, p.accent2);
                    fill_rect_in_strip(sy, 214, 188, 2, 12, p.accent2);
                    fill_rect_in_strip(sy, 334, 198, 12, 2, p.accent2);
                    fill_rect_in_strip(sy, 344, 188, 2, 12, p.accent2);
                    for (int s = 0; s < 10; ++s) {
                        fill_rect_in_strip(sy, 232 + s * 10, 184, 7, 4, (s < 8) ? p.accent : p.border);
                    }
                } else {
                    fill_rect_in_strip(sy, 216, 78, 22, 1, p.border);
                    fill_rect_in_strip(sy, 214, 77, 3, 3, p.accent);
                    fill_rect_in_strip(sy, 322, 78, 22, 1, p.border);
                    fill_rect_in_strip(sy, 343, 77, 3, 3, p.accent2);
                }

                constexpr int kScaledW = theme_art::kIconW * 2;
                const int mx = 206 + (148 - kScaledW) / 2;
                const int my = 48;
                draw_sprite_4bpp_scaled_in_strip(sy, mx, my,
                                                 theme_art::kIconW, theme_art::kIconH,
                                                 t_art->icon32_4bpp, t_art->palette, 2);
                fill_rect_in_strip(sy, ph_box_x, 132, ph_box_w, 22, p.track_d);
                fill_rect_in_strip(sy, ph_box_x, 132, ph_box_w, 1, p.border);
                fill_rect_in_strip(sy, ph_box_x, 153, ph_box_w, 1, p.border);
                draw_text_px_in_strip(sy, ph_txt_x, 139, ph_txt, ph_col, ph_px + 2);
                const int cap_px = std::min(measure_text_px(t_art->card_caption), 136);
                const int cap_x  = 206 + (148 - cap_px) / 2;
                draw_text_px_in_strip(sy, cap_x, 166, t_art->card_caption, p.accent, cap_px + 2);
            } else {
                fill_rect_in_strip(sy, ph_box_x, 108, ph_box_w, 24, p.track_d);
                fill_rect_in_strip(sy, ph_box_x, 108, ph_box_w, 1, p.border);
                fill_rect_in_strip(sy, ph_box_x, 131, ph_box_w, 1, p.border);
                draw_text_px_in_strip(sy, ph_txt_x, 116, ph_txt, ph_col, ph_px + 2);
            }
        }

        // Bottom footer bar with optional HID mode badge and item counter
        fill_rect_in_strip(sy, 0, 218, WIDTH, 22, p.bar_dk);
        fill_rect_in_strip(sy, 0, 218, WIDTH, 1, p.border);
        draw_text_px_in_strip(sy, 8, 225, footer_status.c_str(), p.dim, footer_max_px);
        if (hid_pill_x >= 0) {
            fill_rect_in_strip(sy, hid_pill_x, 223, HID_PILL_W, 12, p.track_d);
            fill_rect_in_strip(sy, hid_pill_x, 223, HID_PILL_W, 1,  p.accent2);
            fill_rect_in_strip(sy, hid_pill_x, 234, HID_PILL_W, 1,  p.accent2);
            draw_text_in_strip(sy, hid_pill_x + 2, 225, "HID", p.accent2, 3);
        }
        if (count_px > 0) {
            draw_text_px_in_strip(sy, count_x, 225, count_buf, p.accent, count_px + 4);
        }

        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::draw_settings_row_in_strip(int sy, int ry, SettingsItem item, bool sel, const SettingsViewState& st) {
    const auto& p = pal();
    if (sel) {
        fill_rect_in_strip(sy, 10, ry - 2, 340, 14, p.sel_dk);
        fill_rect_in_strip(sy, 10, ry - 2, 3, 14, p.sel_bar);
    }

    const uint16_t c_text   = sel ? p.sel_text   : p.text;
    const uint16_t c_dim    = sel ? p.sel_dim    : p.dim;
    const uint16_t c_accent = sel ? p.sel_accent : p.accent;
    const uint16_t c_good   = sel ? p.sel_good   : p.fill;
    const uint16_t c_warn   = sel ? p.sel_warn   : p.warn;
    const uint16_t c_amber  = sel ? p.sel_accent : p.amber;
    const uint16_t c_gbc    = sel ? p.sel_accent : p.gbc;
    const uint16_t c_green  = sel ? p.sel_good   : p.green;
    const uint16_t c_track  = sel ? p.sel_track  : p.track;

    int vol_pct = (static_cast<int>(st.volume) * 100 + 127) / 255;
    int bri_pct = static_cast<int>(st.brightness * 100.0f + 0.5f);
    char buf[128];

    switch (item) {
        case SettingsItem::Volume:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Volume", 16), c_text, 16);
            fill_rect_in_strip(sy, 150, ry + 1, 130, 8, c_track);
            fill_rect_in_strip(sy, 150, ry + 1, (vol_pct * 130) / 100, 8, c_good);
            std::snprintf(buf, sizeof(buf), "%3d%%", vol_pct);
            draw_text_in_strip(sy, 292, ry + 1, buf, c_text, 6);
            break;
        case SettingsItem::Brightness:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Brightness", 16), c_text, 16);
            fill_rect_in_strip(sy, 150, ry + 1, 130, 8, c_track);
            fill_rect_in_strip(sy, 150, ry + 1, (bri_pct * 130) / 100, 8, c_good);
            std::snprintf(buf, sizeof(buf), "%3d%%", bri_pct);
            draw_text_in_strip(sy, 292, ry + 1, buf, c_text, 6);
            break;
        case SettingsItem::AutoDim:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Auto-Dim LCD", 18), c_text, 18);
            std::snprintf(buf, sizeof(buf), "< %s >", TR(st.auto_dim_label.c_str()));
            draw_text_in_strip(sy, 166, ry + 1, buf, c_text, 22);
            break;
        case SettingsItem::PerfHudConfig:
            draw_text_in_strip(sy, 18, ry + 1, TRW("In-Game HUD...", 18), c_accent, 18);
            draw_text_in_strip(sy, 166, ry + 1,
                               st.perf_osd_enabled ? st.perf_osd_summary.c_str() : TRW("[ OFF ]", 16),
                               st.perf_osd_enabled ? c_good : c_dim, 22);
            break;
        case SettingsItem::HomeStyle:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Home UI Style", 18), c_text, 18);
            draw_text_in_strip(sy, 166, ry + 1,
                               st.ui_minimal ? TRW("< Minimal >", 22)
                                             : st.ui_classic ? TRW("< Classic >", 22) : TRW("< Modern >", 22),
                               st.ui_minimal ? c_good : st.ui_classic ? c_amber : c_accent, 22);
            break;
        case SettingsItem::UiTheme:
            draw_text_in_strip(sy, 18, ry + 1, TRW("UI Theme...", 18), c_accent, 18);
            draw_text_in_strip(sy, 166, ry + 1, ui_theme_label(st.ui_theme), c_text, 20);
            draw_text_in_strip(sy, 336, ry + 1, ">", c_dim, 1);
            break;
        case SettingsItem::PipBoyOptions:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Pip-Boy CRT...", 18), c_accent, 18);
            draw_text_in_strip(sy, 166, ry + 1, st.pipboy_opts_summary.c_str(), c_text, 20);
            draw_text_in_strip(sy, 336, ry + 1, ">", c_dim, 1);
            break;
        case SettingsItem::TimeZone:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Time Zone", 18), c_text, 18);
            std::snprintf(buf, sizeof(buf), "< %s >", st.tz_label.c_str());
            draw_text_in_strip(sy, 166, ry + 1, buf, c_text, 22);
            break;
        case SettingsItem::DmgPalette:
            draw_text_in_strip(sy, 18, ry + 1, TRW("DMG Palette", 18), c_text, 18);
            std::snprintf(buf, sizeof(buf), "< %s >", TR(st.dmg_pal_label.c_str()));
            draw_text_in_strip(sy, 166, ry + 1, buf, c_text, 22);
            break;
        case SettingsItem::ColorProfile:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Color Profile", 18), c_text, 18);
            std::snprintf(buf, sizeof(buf), "< %s >", TR(st.color_prof_label.c_str()));
            draw_text_in_strip(sy, 166, ry + 1, buf, c_text, 22);
            break;
        case SettingsItem::GbaGbp:
            draw_text_in_strip(sy, 18, ry + 1, TRW("GBA GB Player", 18), c_text, 18);
            draw_text_in_strip(sy, 166, ry + 1, st.gba_gbp ? TRW("[ ON  ]", 16) : TRW("[ OFF ]", 16),
                               st.gba_gbp ? c_good : c_dim, 22);
            break;
        case SettingsItem::AutoBootCart:
            draw_text_in_strip(sy, 18, ry + 1, "Auto-Boot Cart", c_text, 18);
            draw_text_in_strip(sy, 166, ry + 1, st.auto_boot_cart ? TRW("[ ON  ]", 16) : TRW("[ OFF ]", 16),
                               st.auto_boot_cart ? c_good : c_dim, 22);
            break;
        case SettingsItem::DockScreen:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Dock Display", 18), c_text, 18);
            draw_text_in_strip(sy, 166, ry + 1,
                               st.dock_use_builtin ? TRW("< Built-in >", 22) : TRW("< TV (HDMI) >", 22),
                               st.docked ? c_accent : c_text, 22);
            break;
        case SettingsItem::DockSwapAbxy:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Dock Swap ABXY", 18), c_text, 18);
            draw_text_in_strip(sy, 166, ry + 1, st.dock_swap_abxy ? TRW("[ ON  ]", 16) : TRW("[ OFF ]", 16),
                               st.dock_swap_abxy ? c_good : c_dim, 22);
            break;
        case SettingsItem::PowerOnHold:
            draw_text_in_strip(sy, 18, ry + 1, TRW("1s Power Hold", 18), c_text, 18);
            draw_text_in_strip(sy, 166, ry + 1, st.power_on_hold ? TRW("[ ON  ]", 16) : TRW("[ OFF ]", 16),
                               st.power_on_hold ? c_good : c_dim, 22);
            break;
        case SettingsItem::WifiRadio: {
            draw_text_in_strip(sy, 18, ry + 1, TRW("Wi-Fi Radio", 18), c_text, 18);
            const char* wlbl = (st.wifi_state == net::WifiState::Off)    ? TRW("[ OFF ]", 16)
                             : (st.wifi_state == net::WifiState::Active) ? TRW("[ ON  ]", 16)
                                                                         : TRW("[IDLE ]", 16);
            const uint16_t wcol = (st.wifi_state == net::WifiState::Off)    ? (sel ? p.sel_dim : p.wifi_of)
                                : (st.wifi_state == net::WifiState::Active) ? c_good
                                                                            : c_amber;
            draw_text_in_strip(sy, 166, ry + 1, wlbl, wcol, 22);
            break;
        }
        case SettingsItem::WifiScan:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Scan Wi-Fi Networks...", 41), c_text, 41);
            break;
        case SettingsItem::RetroAchievements: {
            draw_text_in_strip(sy, 18, ry + 1, TRW("RetroAchievements...", 21), c_accent, 21);
            const std::string ra_val = st.ra_enabled
                                           ? (st.ra_summary.empty() ? std::string(TRW("[ ON  ]", 16)) : st.ra_summary)
                                           : std::string(TRW("[ OFF ]", 16));
            draw_text_in_strip(sy, 192, ry + 1, ra_val.c_str(),
                               st.ra_enabled ? c_good : c_dim, 17);
            draw_text_in_strip(sy, 336, ry + 1, ">", c_dim, 1);
            break;
        }
        case SettingsItem::FileManager:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Open File Manager...", 41), c_gbc, 41);
            break;
        case SettingsItem::LaunchCore:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Launch Core (Pick Files)...", 41), c_green, 41);
            break;
        case SettingsItem::BootCart:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Boot Physical Cartridge", 41), c_text, 41);
            break;
        case SettingsItem::CartOptions:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Cartridge Cheats & Info...", 41), c_accent, 41);
            break;
        case SettingsItem::FlashGbx:
            draw_text_in_strip(sy, 18, ry + 1, TRW("FlashGBX Cart Utility...", 41),
                               st.docked ? c_dim : c_gbc, 41);
            break;
        case SettingsItem::BatchScrape:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Scrape Active Folder", 41), c_text, 41);
            break;
        case SettingsItem::UsbMsc:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Mount SD Card over USB", 41),
                               st.docked ? c_dim : c_text, 41);
            break;
        case SettingsItem::Diagnostics:
            draw_text_in_strip(sy, 18, ry + 1, TRW("System Diagnostics...", 41), c_amber, 41);
            break;
        case SettingsItem::Reboot:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Reboot System", 41), c_text, 41);
            break;
        case SettingsItem::PowerOff:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Power Off", 41), c_text, 41);
            break;
        case SettingsItem::About:
            draw_text_in_strip(sy, 18, ry + 1, TRW("About & Credits...", 41), c_accent, 41);
            break;
        case SettingsItem::FactoryReset:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Factory Reset...", 41), c_warn, 41);
            break;
        case SettingsItem::GhDisplay:
            draw_text_in_strip(sy, 18, ry + 1, "FX / White Balance...", c_accent, 41);
            draw_text_in_strip(sy, 336, ry + 1, ">", c_dim, 1);
            break;
        case SettingsItem::BootScreen: {
            draw_text_in_strip(sy, 18, ry + 1, "Boot Screen...", c_accent, 18);
            const char* bname = st.boot_screen_name.empty() ? "Default" : st.boot_screen_name.c_str();
            draw_text_in_strip(sy, 166, ry + 1, bname, c_text, 20);
            draw_text_in_strip(sy, 336, ry + 1, ">", c_dim, 1);
            break;
        }
        case SettingsItem::Language:
            draw_text_in_strip(sy, 18, ry + 1, TRW("Language...", 18), c_accent, 18);
            draw_text_in_strip(sy, 166, ry + 1, i18n::language_native_name(i18n::language()), c_text, 20);
            draw_text_in_strip(sy, 336, ry + 1, ">", c_dim, 1);
            break;
        default:
            break;
    }
}

void MenuRenderer::render_home(hal::FpgaBus& fpga, int selected_tile, const HomeViewState& st) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* wifi_txt = nullptr;
    uint16_t wifi_col = p.wifi_of;
    wifi_pill_spec(p, st.wifi_state, wifi_txt, wifi_col);
    const int wifi_tpx = std::min(measure_text_px(wifi_txt), 64);
    const int wifi_pw  = 13 + wifi_tpx;
    const int wifi_px  = WIDTH - 3 - wifi_pw;

    char dock_pill[8]{};
    if (st.docked) {
        if (st.dock_gamepads > 0) {
            std::snprintf(dock_pill, sizeof(dock_pill), "DK:%lu",
                          static_cast<unsigned long>(std::min<uint32_t>(st.dock_gamepads, 9)));
        } else {
            std::snprintf(dock_pill, sizeof(dock_pill), "DOCK");
        }
    }

    std::string hero_sub;
    if (st.docked) {
        hero_sub = TRF("DOCKED %s | %u CORES",
                       st.dock_use_builtin ? "LCD" : "HDMI",
                       static_cast<unsigned>(2 + st.ext_core_count));
    } else {
        hero_sub = TRF("%s | %u CORES READY",
                       st.sd_mounted ? TRW("SD READY", 14) : TRW("NO SD CARD", 14),
                       static_cast<unsigned>(2 + st.ext_core_count));
    }

    struct TileSpec {
        int         x, y, w, h;
        const char* title;
        const char* subtitle;
        uint16_t    accent;
        bool        wide;
    };
    const TileSpec tiles[5] = {
        { 12,  68, 164, 45, TRW("PLAY GAMES", 15),   TRW("ROM Library & Art", 19),   p.accent,  false },
        {184,  68, 164, 45, TRW("LAUNCH CORE", 15),  TRW("Pick Core & Disks", 19),   p.green,   false },
        { 12, 117, 164, 45, TRW("FILE MANAGER", 15), TRW("Move, Rename, Del", 19),   p.gbc,     false },
        {184, 117, 164, 45, TRW("SETTINGS", 15),     TRW("Audio, Dock, Wi-Fi", 19),  p.amber,   false },
        { 12, 166, 336, 44, TRW("POWER & CARTRIDGE", 36),
          st.is_gb_cart ? TRW("GB/GBC Cart, FlashGBX, Sleep, Power", 36)
                        : TRW("GBA Cart, FlashGBX, Sleep, Power", 36),               p.accent2, true  },
    };
    const char* ftr_txt = TRW("D-Pad:Move  A:Open  X:Cores  START:Set", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        // 1. Top status bar
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, "GEM OS", p.accent, 6);
        if (!st.docked) {
            draw_text_in_strip(sy, 60, 7, "v" GEM_OS_VERSION, p.dim, 14);
        }

        if (st.docked) {
            fill_rect_in_strip(sy, 134, 4, 40, 13, p.track_d);
            draw_text_in_strip(sy, 138, 7, dock_pill, p.accent, 4);
        }
        if (!st.clock_str.empty()) {
            draw_text_in_strip(sy, 178, 7, st.clock_str.c_str(), p.accent, 5);
        }
        if (st.batt_pct >= 0) {
            uint16_t bcol = st.batt_charging ? p.accent : (st.batt_pct <= 15 ? p.accent2 : p.wifi_on);
            constexpr int bx = 223;
            fill_rect_in_strip(sy, bx, 6, 16, 9, p.border);
            fill_rect_in_strip(sy, bx + 1, 7, 14, 7, p.bar_dk);
            fill_rect_in_strip(sy, bx + 16, 8, 2, 5, p.border);
            int fill_w = (std::clamp(st.batt_pct, 0, 100) * 12) / 100;
            if (fill_w > 0) fill_rect_in_strip(sy, bx + 2, 8, fill_w, 5, bcol);
            char bbuf[16];
            std::snprintf(bbuf, sizeof(bbuf), "%d%%", std::clamp(st.batt_pct, 0, 100));
            draw_text_in_strip(sy, bx + 20, 7, bbuf, bcol, 4);
        }
        fill_rect_in_strip(sy, wifi_px, 4, wifi_pw, 13, p.track_d);
        fill_rect_in_strip(sy, wifi_px + 3, 8, 4, 5, wifi_col);
        draw_text_px_in_strip(sy, wifi_px + 10, 7, wifi_txt, wifi_col, wifi_tpx + 2);

        // 2. Theme-Specific Hero Banner (y = 25..63)
        draw_home_hero_banner(sy, hero_sub.c_str());

        // 3. 5 Interactive Tiles (2x2 + full-width bottom bar)
        for (int i = 0; i < 5; ++i) {
            const auto& t = tiles[i];
            const bool sel = (i == selected_tile);
            const uint16_t bg     = sel ? p.sel_dk : p.panel;
            const uint16_t border = sel ? t.accent : p.border;
            const bool color_rail = p.dual_header_divider && (theme_ != UiTheme::DmgClassic);
            const uint16_t rail   = sel ? (color_rail ? t.accent : p.sel_bar) : border;

            fill_rect_in_strip(sy, t.x, t.y, t.w, t.h, bg);
            fill_rect_in_strip(sy, t.x, t.y, t.w, sel ? 2 : 1, border);
            fill_rect_in_strip(sy, t.x, t.y + t.h - 1, t.w, 1, border);
            fill_rect_in_strip(sy, t.x, t.y, sel ? 3 : 1, t.h, rail);
            fill_rect_in_strip(sy, t.x + t.w - 1, t.y, 1, t.h, border);

            // Pixel-art icon badge box (26x22)
            const int ix = t.x + 8;
            const int iy = t.wide ? (t.y + 11) : (t.y + 5);
            fill_rect_in_strip(sy, ix, iy, 26, 22, p.icon_bg);
            fill_rect_in_strip(sy, ix, iy, 26, 1, t.accent);
            fill_rect_in_strip(sy, ix, iy + 21, 26, 1, p.border);

            if (i == 0) {
                // Gamepad pixel icon
                fill_rect_in_strip(sy, ix + 3, iy + 6, 20, 10, t.accent);
                fill_rect_in_strip(sy, ix + 5, iy + 8, 6, 2, p.icon_cutout);
                fill_rect_in_strip(sy, ix + 7, iy + 6, 2, 6, p.icon_cutout);
                fill_rect_in_strip(sy, ix + 17, iy + 8, 2, 2, color_rail ? p.accent2 : p.icon_cutout);
                fill_rect_in_strip(sy, ix + 20, iy + 10, 2, 2, color_rail ? p.amber : p.icon_cutout);
            } else if (i == 1) {
                // FPGA Core microchip pixel icon
                fill_rect_in_strip(sy, ix + 6, iy + 5, 14, 12, t.accent);
                fill_rect_in_strip(sy, ix + 9, iy + 8, 8, 6, p.icon_cutout);
                fill_rect_in_strip(sy, ix + 11, iy + 10, 4, 2, p.accent);
                fill_rect_in_strip(sy, ix + 3, iy + 7, 3, 2, p.dim);
                fill_rect_in_strip(sy, ix + 3, iy + 13, 3, 2, p.dim);
                fill_rect_in_strip(sy, ix + 20, iy + 7, 3, 2, p.dim);
                fill_rect_in_strip(sy, ix + 20, iy + 13, 3, 2, p.dim);
            } else if (i == 2) {
                // Folder pixel icon
                fill_rect_in_strip(sy, ix + 3, iy + 4, 9, 3, t.accent);
                fill_rect_in_strip(sy, ix + 3, iy + 7, 20, 11, t.accent);
                fill_rect_in_strip(sy, ix + 5, iy + 10, 16, 6, p.icon_cutout);
                fill_rect_in_strip(sy, ix + 7, iy + 12, 12, 2, p.icon_detail);
            } else if (i == 3) {
                // Sliders / Settings pixel icon
                fill_rect_in_strip(sy, ix + 4, iy + 5, 18, 2, p.border);
                fill_rect_in_strip(sy, ix + 13, iy + 3, 4, 6, t.accent);
                fill_rect_in_strip(sy, ix + 4, iy + 11, 18, 2, p.border);
                fill_rect_in_strip(sy, ix + 7, iy + 9, 4, 6, p.accent);
                fill_rect_in_strip(sy, ix + 4, iy + 17, 18, 2, p.border);
                fill_rect_in_strip(sy, ix + 16, iy + 15, 4, 6, p.accent2);
            } else {
                // Cartridge / Power pixel icon
                fill_rect_in_strip(sy, ix + 6, iy + 3, 14, 16, t.accent);
                fill_rect_in_strip(sy, ix + 8, iy + 5, 10, 6, p.icon_cutout);
                fill_rect_in_strip(sy, ix + 9, iy + 14, 8, 3, color_rail ? p.amber : p.icon_cutout);
            }

            if (t.wide) {
                draw_text_in_strip(sy, t.x + 42, t.y + 9,  t.title, sel ? p.sel_text : t.accent, 36);
                draw_text_in_strip(sy, t.x + 42, t.y + 24, t.subtitle, sel ? p.sel_dim : p.dim, 36);
            } else {
                draw_text_in_strip(sy, t.x + 40, t.y + 12, t.title, sel ? p.sel_text : t.accent, 15);
                draw_text_in_strip(sy, t.x + 10, t.y + 32, t.subtitle, sel ? p.sel_dim : p.dim, 19);
            }
        }

        // 4. Footer bar
        fill_rect_in_strip(sy, 0, 218, WIDTH, 22, p.bar_dk);
        fill_rect_in_strip(sy, 0, 218, WIDTH, 1, p.border);
        draw_text_in_strip(sy, 8, 225, ftr_txt, p.dim, 43);

        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_power_menu(hal::FpgaBus& fpga, int selected_row, bool is_gb_cart) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    struct PowerOpt {
        const char* title;
        const char* desc;
        uint16_t    accent;
    };
    const PowerOpt opts[6] = {
        { TRW("Boot Physical Cartridge", 39),
          is_gb_cart ? TRW("Slot: GB/GBC Mode  (X: Cheats)", 39) : TRW("Slot: GBA Mode  (X: Cheats)", 39), p.accent  },
        { TRW("Cartridge Cheats & Info", 39), TRW("Identify cart, download & toggle cheats", 39),         p.wifi_on },
        { TRW("FlashGBX Cart Utility", 39),   TRW("Dump/flash GB, GBC & GBA carts over USB", 39),         p.gbc     },
        { TRW("Sleep Mode", 39),              TRW("Low-power standby (Wake: POWER)", 39),                 p.amber   },
        { TRW("Reboot System", 39),           TRW("Clean restart of GemOS firmware", 39),                 p.amber   },
        { TRW("Power Off", 39),               TRW("Clean shutdown (Hold POWER to boot)", 39),             p.accent2 },
    };
    const char* hdr_txt = TRW("POWER & CARTRIDGE", 38);
    const char* ftr_txt = TRW("A:Confirm   X:Cart Cheats   B:Home", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, hdr_txt, p.accent2, 38);
        draw_header_theme_badge_right(sy);

        for (int i = 0; i < 6; ++i) {
            const int cy = 27 + i * 31;
            const bool sel = (i == selected_row);
            const bool color_rail = p.dual_header_divider && (theme_ != UiTheme::DmgClassic);
            const uint16_t rail = sel ? (color_rail ? opts[i].accent : p.sel_bar) : opts[i].accent;
            fill_rect_in_strip(sy, 14, cy, 332, 27, sel ? p.sel_dk : p.panel);
            fill_rect_in_strip(sy, 14, cy, 332, sel ? 2 : 1, sel ? opts[i].accent : p.border);
            fill_rect_in_strip(sy, 14, cy + 26, 332, 1, sel ? opts[i].accent : p.border);
            fill_rect_in_strip(sy, 14, cy, sel ? 4 : 2, 27, rail);
            fill_rect_in_strip(sy, 345, cy, 1, 27, sel ? opts[i].accent : p.border);

            draw_text_in_strip(sy, 26, cy + 4,  opts[i].title, sel ? p.sel_text : opts[i].accent, 39);
            draw_text_in_strip(sy, 26, cy + 15, opts[i].desc,  sel ? p.sel_dim : p.dim, 39);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_power_dialog(hal::FpgaBus& fpga,
                                       int selected_row,
                                       bool in_game,
                                       int batt_pct,
                                       bool batt_charging,
                                       bool over_ingame_menu) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    if (in_game) {
        reset_ingame_overlays();
    }

    const char* cancel_desc = !in_game          ? TRW("Dismiss power menu", 33)
                            : over_ingame_menu  ? TRW("Return to game menu", 33)
                                                : TRW("Return to game", 33);
    struct DialogOpt {
        const char* title;
        const char* desc;
        uint16_t    accent;
    };
    const DialogOpt opts[4] = {
        { TRW("Sleep Mode", 33),    TRW("Low-power standby (Wake: POWER)", 33),                                   p.accent  },
        { TRW("Reboot System", 33), in_game ? TRW("Save game & cleanly restart", 33) : TRW("Clean restart", 33),  p.amber   },
        { TRW("Power Off", 33),     in_game ? TRW("Save game & shut down", 33) : TRW("Clean shutdown", 33),       p.accent2 },
        { TRW("Cancel", 17),        cancel_desc,                                                                  p.wifi_on },
    };

    std::string batt_str;
    if (batt_pct >= 0) {
        const int clamped_pct = std::clamp(batt_pct, 0, 100);
        batt_str = batt_charging ? TRF("CHG %d%%", clamped_pct) : TRF("BAT %d%%", clamped_pct);
    } else {
        batt_str = TRW("PWR", 6);
    }
    const int batt_w = std::min(measure_text_px(batt_str), 12 * 8);

    const char* hdr_txt   = TRW("POWER MENU", 26);
    const char* ig_ftr    = over_ingame_menu ? TRW("U/D:Pick A:Select B/PWR:Back", 35)
                                             : TRW("U/D:Pick A:Select B/PWR:Resume", 35);
    const char* menu_ftr  = TRW("U/D:Pick  A:Confirm  B/PWR:Back", 35);

    constexpr int CX = 28, CY = 20, CW = 304, CH = 200;
    constexpr int HDR_H = 24;
    constexpr int FTR_H = 18;
    constexpr int ROW_X = CX + 12;
    constexpr int ROW_W = CW - 24;
    constexpr int ROW_H = 31;
    constexpr int ROW_STEP = 36;
    constexpr int ROWS_Y = CY + HDR_H + 9;
    constexpr int FTR_Y = CY + CH - FTR_H;
    const int hdr_max_px = std::max(80, CW - 24 - batt_w - 8);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (in_game) {
            // Transparent backdrop lets darkened paused gameplay show around the modal card
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);

            // High-contrast 2-bit monochrome card (game FPGA cores use overlayFullDepth = false)
            fill_rect_in_strip(sy, CX, CY, CW, CH, osd_theme::BLACK);
            fill_rect_in_strip(sy, CX, CY, CW, 2, osd_theme::WHITE);
            fill_rect_in_strip(sy, CX, CY + CH - 1, CW, 1, osd_theme::GRAY);
            fill_rect_in_strip(sy, CX, CY, 1, CH, osd_theme::GRAY);
            fill_rect_in_strip(sy, CX + CW - 1, CY, 1, CH, osd_theme::GRAY);
            fill_rect_in_strip(sy, CX + 1, CY + HDR_H - 1, CW - 2, 1, osd_theme::GRAY);

            draw_text_px_in_strip(sy, CX + 12, CY + 8, hdr_txt, osd_theme::WHITE, hdr_max_px);
            draw_text_px_in_strip(sy, CX + CW - 12 - batt_w, CY + 8, batt_str.c_str(), osd_theme::GRAY, batt_w + 4);

            for (int i = 0; i < 4; ++i) {
                const int ry = ROWS_Y + i * ROW_STEP;
                const bool sel = (i == selected_row);
                if (sel) {
                    fill_rect_in_strip(sy, ROW_X, ry, ROW_W, ROW_H, osd_theme::WHITE);
                    fill_rect_in_strip(sy, ROW_X, ry, 4, ROW_H, osd_theme::GRAY);
                } else {
                    fill_rect_in_strip(sy, ROW_X, ry, ROW_W, 1, osd_theme::GRAY);
                    fill_rect_in_strip(sy, ROW_X, ry + ROW_H - 1, ROW_W, 1, osd_theme::GRAY);
                    fill_rect_in_strip(sy, ROW_X, ry, 2, ROW_H, osd_theme::WHITE);
                    fill_rect_in_strip(sy, ROW_X + ROW_W - 1, ry, 1, ROW_H, osd_theme::GRAY);
                }
                const uint16_t tcol = sel ? osd_theme::BLACK : osd_theme::WHITE;
                const uint16_t dcol = sel ? osd_theme::BLACK : osd_theme::GRAY;
                draw_text_in_strip(sy, ROW_X + 12, ry + 5,  opts[i].title, tcol, 33);
                draw_text_in_strip(sy, ROW_X + 12, ry + 18, opts[i].desc,  dcol, 33);
            }

            fill_rect_in_strip(sy, CX + 1, FTR_Y, CW - 2, 1, osd_theme::GRAY);
            draw_text_in_strip(sy, CX + 12, FTR_Y + 5, ig_ftr, osd_theme::GRAY, 35);
            draw_overlays_in_strip(sy, /*mono_2bit=*/true);
        } else {
            // Full themed modal on OS menus (ARGB1555)
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
            fill_rect_in_strip(sy, 0, 10, WIDTH, 1, p.track_d);
            fill_rect_in_strip(sy, 0, 229, WIDTH, 1, p.track_d);

            // Floating modal card
            fill_rect_in_strip(sy, CX, CY, CW, CH, p.panel);
            fill_rect_in_strip(sy, CX, CY, CW, HDR_H, p.bar_dk);
            if (p.dual_header_divider) {
                fill_rect_in_strip(sy, CX, CY, CW / 2, 2, p.accent);
                fill_rect_in_strip(sy, CX + CW / 2, CY, CW - CW / 2, 2, p.accent2);
                fill_rect_in_strip(sy, CX, CY + HDR_H - 1, CW / 2, 1, p.accent);
                fill_rect_in_strip(sy, CX + CW / 2, CY + HDR_H - 1, CW - CW / 2, 1, p.accent2);
                fill_rect_in_strip(sy, CX, CY + CH - 1, CW, 1, p.accent2);
            } else {
                fill_rect_in_strip(sy, CX, CY, CW, 2, p.accent);
                fill_rect_in_strip(sy, CX, CY + HDR_H - 1, CW, 1, p.border);
                fill_rect_in_strip(sy, CX, CY + CH - 1, CW, 1, p.border);
            }
            fill_rect_in_strip(sy, CX, CY + 2, 1, CH - 2, p.border);
            fill_rect_in_strip(sy, CX + CW - 1, CY + 2, 1, CH - 2, p.border);

            draw_text_px_in_strip(sy, CX + 12, CY + 8, hdr_txt, p.accent, hdr_max_px);
            const uint16_t bcol = (batt_pct >= 0 && batt_pct <= 20 && !batt_charging)
                                      ? p.warn
                                      : (batt_charging ? p.wifi_on : p.accent2);
            draw_text_px_in_strip(sy, CX + CW - 12 - batt_w, CY + 8, batt_str.c_str(), bcol, batt_w + 4);

            for (int i = 0; i < 4; ++i) {
                const int ry = ROWS_Y + i * ROW_STEP;
                const bool sel = (i == selected_row);
                const bool color_rail = p.dual_header_divider && (theme_ != UiTheme::DmgClassic);
                const uint16_t rail = sel ? (color_rail ? opts[i].accent : p.sel_bar) : opts[i].accent;
                fill_rect_in_strip(sy, ROW_X, ry, ROW_W, ROW_H, sel ? p.sel_dk : p.bar);
                fill_rect_in_strip(sy, ROW_X, ry, ROW_W, sel ? 2 : 1, sel ? opts[i].accent : p.border);
                fill_rect_in_strip(sy, ROW_X, ry + ROW_H - 1, ROW_W, 1, sel ? opts[i].accent : p.border);
                fill_rect_in_strip(sy, ROW_X, ry, sel ? 4 : 2, ROW_H, rail);
                fill_rect_in_strip(sy, ROW_X + ROW_W - 1, ry, 1, ROW_H, sel ? opts[i].accent : p.border);

                draw_text_in_strip(sy, ROW_X + 12, ry + 5,  opts[i].title, sel ? p.sel_text : opts[i].accent, 33);
                draw_text_in_strip(sy, ROW_X + 12, ry + 18, opts[i].desc,  sel ? p.sel_dim : p.dim, 33);
            }

            fill_rect_in_strip(sy, CX + 1, FTR_Y, CW - 2, FTR_H - 1, p.bar_dk);
            fill_rect_in_strip(sy, CX + 1, FTR_Y, CW - 2, 1, p.border);
            draw_text_in_strip(sy, CX + 12, FTR_Y + 5, menu_ftr, p.dim, 35);
            draw_overlays_in_strip(sy);
        }
        flush_strip(fpga, sy, !in_game);
    }
}

void MenuRenderer::render_settings_hub(hal::FpgaBus& fpga, int selected_cat, const SettingsViewState& st) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const std::string disp_sub = TRF("Vol %d%%  Bri %d%%  %s  %s",
                                     (static_cast<int>(st.volume) * 100 + 127) / 255,
                                     static_cast<int>(st.brightness * 100.0f + 0.5f),
                                     st.ui_minimal ? TRW("Minimal", 12)
                                                   : st.ui_classic ? TRW("Classic", 12) : TRW("Modern", 12),
                                     ui_theme_short_label(st.ui_theme));
    std::string dock_sub;
    if (st.docked) {
        dock_sub = TRF("Docked (%s) | Pads: %lu",
                       st.dock_use_builtin ? "LCD" : "HDMI",
                       static_cast<unsigned long>(st.dock_gamepads));
    } else {
        dock_sub = TRF("Screen: %s | Swap ABXY: %s",
                       st.dock_use_builtin ? "LCD" : "HDMI",
                       st.dock_swap_abxy ? TRW("ON", 6) : TRW("OFF", 6));
    }
    std::string net_sub;
    if (st.wifi_state == net::WifiState::Off) {
        net_sub = st.ui_classic ? TRW("Wi-Fi OFF | File Mgr | USB SD", 37)
                                : TRW("Wi-Fi OFF | USB SD | Time Zone", 37);
    } else if (st.wifi_state == net::WifiState::Active) {
        net_sub = st.ui_classic ? TRF("Wi-Fi: %s | Files | USB SD", st.ssid.c_str())
                                : TRF("Wi-Fi: %s | USB SD | TZ", st.ssid.c_str());
    } else {
        net_sub = st.ui_classic ? TRW("Wi-Fi IDLE (Save) | Files | USB", 37)
                                : TRW("Wi-Fi IDLE (Save) | USB SD | TZ", 37);
    }

    struct CatSpec {
        const char* name;
        const char* sub;
        uint16_t    accent;
    };
    const CatSpec cats[5] = {
        { TRW("Display & Audio", 37),      disp_sub.c_str(),                                              p.accent  },
        { TRW("Emulation & Cores", 37),
          st.ui_classic ? TRW("Palette, GBP, Cart, FlashGBX, Art", 37)
                        : TRW("DMG Palette, Color, GBP, Box Art", 37),                                    p.gbc     },
        { TRW("Dock & Controllers", 37),   dock_sub.c_str(),                                              p.wifi_on },
        { TRW("Network & Storage", 37),    net_sub.c_str(),                                               p.amber   },
        { TRW("System & Maintenance", 37), TRW("Language, Diagnostics, About, Reset", 37),                p.accent2 },
    };
    const std::string hdr_txt = TRF("SETTINGS  v%s", GEM_OS_VERSION);
    const char* ftr_txt = TRW("A:Open Category  SEL:Shot  B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, hdr_txt.c_str(), p.text, 40);
        draw_header_theme_badge_right(sy);

        for (int i = 0; i < 5; ++i) {
            const int cy = 29 + i * 36;
            const bool sel = (i == selected_cat);
            const bool color_rail = p.dual_header_divider && (theme_ != UiTheme::DmgClassic);
            const uint16_t rail = sel ? (color_rail ? cats[i].accent : p.sel_bar) : cats[i].accent;
            fill_rect_in_strip(sy, 14, cy, 332, 30, sel ? p.sel_dk : p.panel);
            fill_rect_in_strip(sy, 14, cy, 332, sel ? 2 : 1, sel ? cats[i].accent : p.border);
            fill_rect_in_strip(sy, 14, cy + 29, 332, 1, sel ? cats[i].accent : p.border);
            fill_rect_in_strip(sy, 14, cy, sel ? 4 : 2, 30, rail);
            fill_rect_in_strip(sy, 345, cy, 1, 30, sel ? cats[i].accent : p.border);

            draw_text_in_strip(sy, 26, cy + 4,  cats[i].name, sel ? p.sel_text : cats[i].accent, 37);
            draw_text_in_strip(sy, 26, cy + 18, cats[i].sub,  sel ? p.sel_dim : p.dim, 37);
            draw_text_in_strip(sy, 330, cy + 11, ">", sel ? p.sel_accent : p.dim, 1);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_settings_category(hal::FpgaBus& fpga,
                                            SettingsCategory cat,
                                            const std::vector<SettingsItem>& items,
                                            int selected_row,
                                            const SettingsViewState& st) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* title = TRW("SETTINGS", 15);
    uint16_t accent = p.accent;
    switch (cat) {
        case SettingsCategory::DisplayAudio:   title = TRW("SETTINGS > DISPLAY & AUDIO", 40);   accent = p.accent;  break;
        case SettingsCategory::Emulation:      title = TRW("SETTINGS > EMULATION & CORES", 40); accent = p.gbc;     break;
        case SettingsCategory::DockInput:      title = TRW("SETTINGS > DOCK & INPUT", 40);      accent = p.wifi_on; break;
        case SettingsCategory::NetworkStorage: title = TRW("SETTINGS > NETWORK & STORAGE", 40); accent = p.amber;   break;
        case SettingsCategory::System:         title = TRW("SETTINGS > SYSTEM", 40);            accent = p.accent2; break;
        default: break;
    }

    std::string info_line;
    if (cat == SettingsCategory::DockInput) {
        if (st.docked) {
            info_line = TRF("Dock: v%s (%08lX) Pads:%lu",
                            st.dock_fw.empty() ? "?" : st.dock_fw.c_str(),
                            static_cast<unsigned long>(st.dock_serial),
                            static_cast<unsigned long>(st.dock_gamepads));
        } else {
            info_line = TRW("Dock: Not connected (plug into Dock)", 41);
        }
    } else if (cat == SettingsCategory::NetworkStorage) {
        const SettingsItem cur_item =
            (selected_row >= 0 && selected_row < static_cast<int>(items.size()))
                ? items[static_cast<size_t>(selected_row)]
                : SettingsItem::WifiRadio;
        if (cur_item == SettingsItem::RetroAchievements) {
            info_line = TRW("Softcore only via retroachievements.org", 41);
        } else if (st.wifi_state == net::WifiState::Off) {
            info_line = TRW("Wi-Fi: OFF (0 mA Power Save)", 41);
        } else if (st.wifi_state == net::WifiState::Active) {
            info_line = TRF("Wi-Fi: %s (%s)", st.ssid.c_str(), st.ip.c_str());
        } else if (!st.ssid.empty() && st.wifi_parked) {
            info_line = TRF("Wi-Fi: Parked/Idle (%s)", st.ssid.c_str());
        } else if (!st.ssid.empty()) {
            info_line = TRF("Wi-Fi: Connecting to %s...", st.ssid.c_str());
        } else {
            info_line = TRW("Wi-Fi: Idle (Not configured)", 41);
        }
    } else if (cat == SettingsCategory::DisplayAudio) {
        const SettingsItem cur_item =
            (selected_row >= 0 && selected_row < static_cast<int>(items.size()))
                ? items[static_cast<size_t>(selected_row)]
                : SettingsItem::Volume;
        if (cur_item == SettingsItem::BootScreen) {
            info_line = "Custom .gbs boot screens (/bootscreens)";
        } else if (cur_item == SettingsItem::UiTheme) {
            info_line = TRW("Press A to browse 13 themes & preview", 41);
        } else if (cur_item == SettingsItem::PipBoyOptions) {
            info_line = TRW("Pip-Boy color, CRT sound & box-art filter", 41);
        } else {
            info_line = TRW("Home Style: Modern / Classic / Minimal", 41);
        }
    } else if (cat == SettingsCategory::Emulation) {
        const SettingsItem cur_item =
            (selected_row >= 0 && selected_row < static_cast<int>(items.size()))
                ? items[static_cast<size_t>(selected_row)]
                : SettingsItem::DmgPalette;
        if (cur_item == SettingsItem::GhDisplay) {
            info_line = "Color temp, white balance & FPGA pixel FX";
        } else if (cur_item == SettingsItem::AutoBootCart) {
            info_line = "Boot cart on power-on (Hold B for GemOS)";
        }
    } else if (cat == SettingsCategory::System) {
        const SettingsItem cur_item =
            (selected_row >= 0 && selected_row < static_cast<int>(items.size()))
                ? items[static_cast<size_t>(selected_row)]
                : SettingsItem::Language;
        if (cur_item == SettingsItem::Language) {
            info_line = TRW("Press A to choose display language", 41);
        } else if (st.usb_jtag_mode) {
            info_line = TRW("USB JTAG override ON (toggle in Diag)", 41);
        } else {
            info_line = TRW("1s Power Hold: Require 1s hold to boot", 41);
        }
    }
    const char* ftr_txt = TRW("L/R:Adjust  A:Select  SEL:Shot  B:Back", 43);

    constexpr size_t kMaxVis = 8;
    size_t scroll_start = 0;
    if (items.size() > kMaxVis && selected_row >= static_cast<int>(kMaxVis)) {
        scroll_start = static_cast<size_t>(selected_row) - (kMaxVis - 1);
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        fill_rect_in_strip(sy, 0, 21, WIDTH, 1, p.dual_header_divider ? accent : p.border);
        draw_text_in_strip(sy, 8, 7, title, accent, 40);
        draw_header_theme_badge_right(sy);

        for (size_t vi = 0; vi < kMaxVis && (scroll_start + vi) < items.size(); ++vi) {
            const size_t idx = scroll_start + vi;
            const int ry = 32 + static_cast<int>(vi) * 20;
            draw_settings_row_in_strip(sy, ry, items[idx], static_cast<int>(idx) == selected_row, st);
        }

        if (!info_line.empty()) {
            fill_rect_in_strip(sy, 10, 194, 340, 20, p.panel);
            fill_rect_in_strip(sy, 10, 194, 340, 1, p.border);
            draw_text_in_strip(sy, 18, 200, info_line.c_str(),
                               (cat == SettingsCategory::DockInput && st.docked) ? p.accent : p.dim, 41);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_hud_config(hal::FpgaBus& fpga, const PerfOsdConfig& cfg, int selected_row) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* on_lbl  = TRW("[ ON  ]", 16);
    const char* off_lbl = TRW("[ OFF ]", 16);

    struct HudRow {
        const char* label;
        std::string value;
        bool        is_on;
    };
    const HudRow rows[11] = {
        { TRW("In-Game HUD", 19),   cfg.enabled ? on_lbl : off_lbl,                                          cfg.enabled },
        { TRW("Position", 19),      std::string("< ") + TR(PerfOsdConfig::position_label(cfg.position)) + " >", true },
        { TRW("Style", 19),         std::string("< ") + TR(PerfOsdConfig::style_label(cfg.style)) + " >",       true },
        { TRW("Refresh Rate", 19),  std::string("< ") + TR(PerfOsdConfig::refresh_label(cfg.refresh_mode)) + " >", true },
        { TRW("Show FPS", 19),      cfg.has_metric(perf_metric::FPS)     ? on_lbl : off_lbl, cfg.has_metric(perf_metric::FPS) },
        { TRW("Show CPU %", 19),    cfg.has_metric(perf_metric::CPU)     ? on_lbl : off_lbl, cfg.has_metric(perf_metric::CPU) },
        { TRW("Show Free RAM", 19), cfg.has_metric(perf_metric::RAM)     ? on_lbl : off_lbl, cfg.has_metric(perf_metric::RAM) },
        { TRW("Show Battery", 19),  cfg.has_metric(perf_metric::BATTERY) ? on_lbl : off_lbl, cfg.has_metric(perf_metric::BATTERY) },
        { TRW("Power Draw mA", 19), cfg.has_metric(perf_metric::POWER)   ? on_lbl : off_lbl, cfg.has_metric(perf_metric::POWER) },
        { TRW("Show Clock", 19),    cfg.has_metric(perf_metric::CLOCK)   ? on_lbl : off_lbl, cfg.has_metric(perf_metric::CLOCK) },
        { TRW("FPGA Stall %", 19),  cfg.has_metric(perf_metric::STALL)   ? on_lbl : off_lbl, cfg.has_metric(perf_metric::STALL) },
    };
    const char* hdr_txt = TRW("IN-GAME PERFORMANCE HUD", 40);
    const char* ftr_txt = TRW("A/L/R:Toggle or Cycle   B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, hdr_txt, p.accent, 40);
        draw_header_theme_badge_right(sy);

        for (int i = 0; i < 11; ++i) {
            const int ry = 26 + i * 17;
            const bool sel = (i == selected_row);
            if (sel) {
                fill_rect_in_strip(sy, 12, ry - 2, 336, 14, p.sel_dk);
                fill_rect_in_strip(sy, 12, ry - 2, 3, 14, p.sel_bar);
            }
            draw_text_in_strip(sy, 22, ry + 1, rows[i].label, sel ? p.sel_text : p.text, 19);
            const uint16_t vcol = sel
                ? ((i >= 1 && i <= 3) ? p.sel_accent : (rows[i].is_on ? p.sel_good : p.sel_dim))
                : ((i >= 1 && i <= 3) ? p.accent : (rows[i].is_on ? p.fill : p.dim));
            draw_text_in_strip(sy, 184, ry + 1, rows[i].value.c_str(), vcol, 20);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

// [GHogan42] Display Tuning: panel color temperature, FPGA white-point fix and GB/GBA pixel effects.
// Ideas, panel-gamma research and FPGA logic by ghogan42 (github.com/ghogan42/gamebub). These strings are
// proper nouns / technical terms and are deliberately not run through the i18n tables.
void MenuRenderer::render_gh_display(hal::FpgaBus& fpga, const GhDisplayView& view, int selected_row) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    struct Row { const char* label; std::string value; };
    const Row rows[4] = {
        { "Color Temperature",   "< " + view.temp_label   + " >" },
        { "White Balance",       "< " + view.fix_label    + " >" },
        { "GB/GBC Pixel FX",     "< " + view.fx_gb_label  + " >" },
        { "GBA Pixel FX",        "< " + view.fx_gba_label + " >" },
    };
    const char* hdr_txt = "SETTINGS > FX / WHITE BALANCE";
    const char* ftr_txt = "L/R:Adjust  SEL:Shot  B:Back";

    const char* info = "";
    switch (selected_row) {
        case 0: info = "Panel gamma (Rev 4). Live; all cores + UI."; break;
        case 1: info = "Rev 4 LCD white balance (live in GB/GBA)."; break;
        case 2: info = "GB/GBC LCD grid, interlace & shadow FX."; break;
        case 3: info = "GBA LCD grid, interlace & scanline FX."; break;
        default: break;
    }
    const char* fpga_txt = (view.fpga_support == 0)
                               ? "Color Temp + White Balance live (stock core)"
                               : "Hardware Pixel FX ready (live in Pause Menu)";
    const uint16_t fpga_col = (view.fpga_support == 0) ? p.accent : p.fill;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, hdr_txt, p.accent, 40);
        draw_header_theme_badge_right(sy);

        for (int i = 0; i < 4; ++i) {
            const int ry = 32 + i * 20;
            const bool sel = (i == selected_row);
            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 14, p.sel_dk);
                fill_rect_in_strip(sy, 10, ry - 2, 3, 14, p.sel_bar);
            }
            draw_text_in_strip(sy, 18, ry + 1, rows[i].label, sel ? p.sel_text : p.text, 21);
            draw_text_in_strip(sy, 190, ry + 1, rows[i].value.c_str(), sel ? p.sel_accent : p.accent, 20);
        }

        draw_text_in_strip(sy, 18, 128, fpga_txt, fpga_col, 44);

        fill_rect_in_strip(sy, 10, 194, 340, 20, p.panel);
        fill_rect_in_strip(sy, 10, 194, 340, 1, p.border);
        draw_text_in_strip(sy, 18, 200, info, p.dim, 41);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_boot_screen_picker(hal::FpgaBus& fpga,
                                             const std::vector<BootScreenEntry>& entries,
                                             int selected_row,
                                             const std::string& active_id,
                                             bool pcm_audio_ready) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* hdr_txt = "SETTINGS > BOOT SCREEN";
    const char* ftr_txt = "A:Select  X:Preview  Y:Rescan  B:Back";

    const size_t total = entries.size();
    const int sel_clamped = (total > 0) ? std::clamp(selected_row, 0, static_cast<int>(total) - 1) : 0;
    constexpr size_t kVisRows = 7;
    size_t start = 0;
    if (total > kVisRows && static_cast<size_t>(sel_clamped) >= kVisRows) {
        start = static_cast<size_t>(sel_clamped) - (kVisRows - 1);
    }

    size_t custom_cnt = 0;
    for (const auto& e : entries) {
        if (e.kind == BootScreenKind::CustomGbs) {
            ++custom_cnt;
        }
    }

    char info_buf[64];
    std::snprintf(info_buf, sizeof(info_buf), "SD /bootscreens (.gbs): %u | Audio: %s",
                  static_cast<unsigned>(custom_cnt),
                  pcm_audio_ready ? "OK" : "OFF");

    auto badge_for = [](const BootScreenEntry& e) -> const char* {
        switch (e.kind) {
            case BootScreenKind::BuiltinDefault: return "THEME";
            case BootScreenKind::BuiltinAdvance: return "GBA+SFX";
            case BootScreenKind::BuiltinSega:    return "MD+VOX";
            case BootScreenKind::BuiltinDmg:     return "DMG+SFX";
            case BootScreenKind::BuiltinPsx:     return "PSX+SFX";
            case BootScreenKind::BuiltinNone:    return "FAST";
            case BootScreenKind::CustomGbs:      return e.has_audio ? "GBS+SFX" : "GBS";
        }
        return "";
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, hdr_txt, p.accent, 40);
        draw_header_theme_badge_right(sy);

        for (size_t vi = 0; vi < kVisRows && (start + vi) < total; ++vi) {
            const size_t idx = start + vi;
            const auto& e = entries[idx];
            const int ry = 30 + static_cast<int>(vi) * 20;
            const bool sel = (static_cast<int>(idx) == sel_clamped);
            const bool is_active = (e.id == active_id);

            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 14, p.sel_dk);
                fill_rect_in_strip(sy, 10, ry - 2, 3, 14, p.sel_bar);
            }
            draw_text_in_strip(sy, 16, ry + 1, is_active ? "*" : " ", is_active ? p.green : p.dim, 1);
            draw_text_in_strip(sy, 28, ry + 1, e.name.c_str(), sel ? p.sel_text : (is_active ? p.accent : p.text), 27);
            const char* bdg = badge_for(e);
            const uint16_t bdg_col = sel ? p.sel_accent : (e.has_audio ? p.green : p.dim);
            draw_text_in_strip(sy, 280, ry + 1, bdg, bdg_col, 8);
        }

        draw_text_in_strip(sy, 18, 174, "Drop .gbs in /bootscreens (BootCreator!)", p.dim, 41);

        fill_rect_in_strip(sy, 10, 194, 340, 20, p.panel);
        fill_rect_in_strip(sy, 10, 194, 340, 1, p.border);
        draw_text_in_strip(sy, 18, 200, info_buf, pcm_audio_ready ? p.accent : p.amber, 41);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_ra_settings(hal::FpgaBus& fpga, const RaSettingsView& view, int selected_row) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* on_lbl  = TRW("[ ON  ]", 16);
    const char* off_lbl = TRW("[ OFF ]", 16);
    const char* hdr_txt = TRW("RETROACHIEVEMENTS (SOFTCORE)", 40);
    const char* attr_tx = TRW("Powered by RetroAchievements (Softcore)", 41);
    const char* ftr_txt = TRW("A/L/R:Toggle or Select   B:Back", 43);

    std::string acct_line;
    uint16_t acct_col = p.dim;
    if (view.signing_in) {
        acct_line = TRW("Signing in to RetroAchievements...", 39);
        acct_col  = p.amber;
    } else if (view.signed_in) {
        acct_line = TRF("Account: %s (%lu pts)",
                        view.username.c_str(),
                        static_cast<unsigned long>(view.softcore_points));
        acct_col  = p.fill;
    } else {
        acct_line = TRW("Account: Not signed in", 39);
        acct_col  = p.dim;
    }
    acct_line = truncate_text_end_px(acct_line, 316);

    std::string sub_line;
    uint16_t sub_col = p.dim;
    if (!view.status_line.empty()) {
        sub_line = view.status_line;
        sub_col  = p.text;
    } else if (view.pending_sync_count > 0) {
        sub_line = TRF("Pending offline sync: %lu", static_cast<unsigned long>(view.pending_sync_count));
        sub_col  = p.amber;
    } else {
        sub_line = TRW("Mode: Softcore (Casual) only", 39);
        sub_col  = p.dim;
    }
    sub_line = truncate_text_end_px(sub_line, 316);

    struct RaRow {
        const char* label;
        std::string value;
        bool        is_action;
        bool        is_on;
        bool        is_cycle;
        bool        is_danger;
    };
    const RaRow rows[7] = {
        { TRW("Enable Achievements", 22),
          view.enabled ? on_lbl : off_lbl,
          false, view.enabled, false, false },
        { view.signed_in ? TRW("Switch Account (Keyboard)...", 36) : TRW("Sign In (Keyboard)...", 36),
          "", true, true, false, false },
        { TRW("Import /sdcard/ra_login.txt", 36),
          "", true, true, false, false },
        { TRW("Sign Out", 22),
          view.signed_in ? std::string(TRW("Clear Token", 16)) : std::string("[ -- ]"),
          false, view.signed_in, false, true },
        { TRW("Toast Position", 22),
          (view.toast_pos == net::RaToastPosition::Top) ? TRW("< Top >", 16) : TRW("< Bottom >", 16),
          false, true, true, false },
        { TRW("Progress Indicator", 22),
          view.progress_hud ? on_lbl : off_lbl,
          false, view.progress_hud, false, false },
        { TRW("Unlock Vibration", 22),
          view.unlock_haptic ? on_lbl : off_lbl,
          false, view.unlock_haptic, false, false },
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, hdr_txt, p.accent, 40);
        draw_header_theme_badge_right(sy);

        // Account & status summary card
        fill_rect_in_strip(sy, 12, 26, 336, 32, p.panel);
        fill_rect_in_strip(sy, 12, 26, 336, 1, p.border);
        fill_rect_in_strip(sy, 12, 57, 336, 1, p.border);
        fill_rect_in_strip(sy, 12, 26, 3, 32, view.signed_in ? p.fill : p.accent);
        fill_rect_in_strip(sy, 347, 26, 1, 32, p.border);
        draw_text_px_in_strip(sy, 22, 31, acct_line.c_str(), acct_col, 316);
        draw_text_px_in_strip(sy, 22, 44, sub_line.c_str(), sub_col, 316);

        for (int i = 0; i < 7; ++i) {
            const int ry   = 64 + i * 18;
            const bool sel = (i == selected_row);
            if (sel) {
                fill_rect_in_strip(sy, 12, ry - 2, 336, 14, p.sel_dk);
                fill_rect_in_strip(sy, 12, ry - 2, 3, 14, p.sel_bar);
            }
            if (rows[i].is_action) {
                const uint16_t lcol = sel ? p.sel_text : ((i == 1) ? p.accent : p.gbc);
                draw_text_in_strip(sy, 22, ry + 1, rows[i].label, lcol, 36);
                draw_text_in_strip(sy, 334, ry + 1, ">", sel ? p.sel_accent : p.dim, 1);
            } else {
                const uint16_t lcol = sel ? p.sel_text : (rows[i].is_danger && rows[i].is_on ? p.warn : p.text);
                draw_text_in_strip(sy, 22, ry + 1, rows[i].label, lcol, 22);
                uint16_t vcol = sel ? p.sel_dim : p.dim;
                if (rows[i].is_cycle) {
                    vcol = sel ? p.sel_accent : p.accent;
                } else if (rows[i].is_danger) {
                    vcol = rows[i].is_on ? (sel ? p.sel_text : p.warn) : (sel ? p.sel_dim : p.dim);
                } else if (rows[i].is_on) {
                    vcol = sel ? p.sel_good : p.fill;
                }
                draw_text_in_strip(sy, 204, ry + 1, rows[i].value.c_str(), vcol, 16);
            }
        }

        // Required RetroAchievements attribution banner
        fill_rect_in_strip(sy, 10, 194, 340, 20, p.panel);
        fill_rect_in_strip(sy, 10, 194, 340, 1, p.border);
        draw_text_in_strip(sy, 18, 200, attr_tx, p.dim, 41);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_ra_achievements(hal::FpgaBus& fpga,
                                          const net::RaGameSummary& summary,
                                          const std::vector<net::RaAchievementEntry>& window_items,
                                          int total_items,
                                          int selected_idx,
                                          int scroll_top,
                                          int window_start) {
    std::vector<net::RaAchievementView> views;
    views.reserve(window_items.size());
    for (const auto& e : window_items) {
        net::RaAchievementView v{};
        v.id                = e.id;
        v.points            = e.points;
        v.title             = e.title.c_str();
        v.description       = e.description.c_str();
        v.measured_progress = e.measured_progress.c_str();
        v.unlocked          = e.unlocked;
        v.missable          = e.missable;
        v.progression       = e.progression;
        v.win_condition     = e.win_condition;
        v.unsupported       = e.unsupported;
        views.push_back(v);
    }
    render_ra_achievements(fpga, summary, views, selected_idx, scroll_top, window_start, total_items);
}

void MenuRenderer::render_ra_achievements(hal::FpgaBus& fpga,
                                          const net::RaGameSummary& summary,
                                          const std::vector<net::RaAchievementView>& items,
                                          int selected_idx,
                                          int scroll_top,
                                          int window_start,
                                          int total_override) {
    if (!ensure_strip()) return;
    reset_ingame_overlays();

    constexpr int CARD_W   = 336;
    constexpr int CARD_X   = (WIDTH - CARD_W) / 2;
    constexpr int CARD_Y   = 12;
    constexpr int CARD_H   = 216;
    constexpr int MAX_VIS  = 7;
    constexpr int ROW_H    = 16;
    constexpr int LIST_Y   = 54;
    constexpr int DESC_Y   = 168;
    constexpr int FOOTER_Y = 208;

    const int total = (total_override >= 0) ? total_override : static_cast<int>(items.size());
    if (total > 0) {
        selected_idx = std::clamp(selected_idx, 0, total - 1);
        int max_top  = std::max(0, total - MAX_VIS);
        scroll_top   = std::clamp(scroll_top, 0, max_top);
        if (selected_idx < scroll_top) scroll_top = selected_idx;
        if (selected_idx >= scroll_top + MAX_VIS) scroll_top = selected_idx - MAX_VIS + 1;
    } else {
        selected_idx = 0;
        scroll_top   = 0;
    }
    const int vis = std::min(total - scroll_top, MAX_VIS);

    auto get_item = [&](int global_idx) -> const net::RaAchievementView* {
        const int local = global_idx - window_start;
        if (local < 0 || local >= static_cast<int>(items.size())) return nullptr;
        return &items[static_cast<size_t>(local)];
    };

    char stat_buf[48]{};
    if (summary.identified) {
        std::snprintf(stat_buf, sizeof(stat_buf), "%lu/%lu %lup",
                      static_cast<unsigned long>(summary.num_unlocked),
                      static_cast<unsigned long>(summary.num_core),
                      static_cast<unsigned long>(summary.points_unlocked));
    } else {
        std::snprintf(stat_buf, sizeof(stat_buf), "%s", TRW("SOFTCORE", 12));
    }
    const int stat_px      = std::min(measure_text_px(stat_buf), 120);
    const int title_max_px = CARD_W - 28 - stat_px;
    const std::string hdr_title = truncate_text_end_px(
        (summary.identified && !summary.game_title.empty())
            ? summary.game_title
            : std::string(TRW("RETROACHIEVEMENTS", 24)),
        title_max_px);

    std::string sub_text;
    if (summary.identified && !summary.rich_presence.empty()) {
        sub_text = summary.rich_presence;
    } else if (!summary.status_text.empty()) {
        sub_text = summary.status_text;
    } else {
        sub_text = TRW("Softcore Mode (Casual)", 38);
    }
    sub_text = truncate_text_end_px(sub_text, CARD_W - 20);

    std::string row_titles[MAX_VIS];
    std::string row_metas[MAX_VIS];
    int row_meta_px[MAX_VIS]{};
    int row_title_px[MAX_VIS]{};
    for (int vi = 0; vi < vis; ++vi) {
        const int idx = scroll_top + vi;
        const net::RaAchievementView* itp = get_item(idx);
        if (!itp) continue;
        const auto& it = *itp;
        const bool has_prog = (it.measured_progress && it.measured_progress[0] != '\0');
        char mbuf[32]{};
        if (!it.unlocked && it.unsupported) {
            std::snprintf(mbuf, sizeof(mbuf), "[N/A] %lup", static_cast<unsigned long>(it.points));
        } else if (!it.unlocked && has_prog) {
            std::snprintf(mbuf, sizeof(mbuf), "%s %lup",
                          it.measured_progress, static_cast<unsigned long>(it.points));
        } else if (it.missable) {
            std::snprintf(mbuf, sizeof(mbuf), "[M] %lup", static_cast<unsigned long>(it.points));
        } else {
            std::snprintf(mbuf, sizeof(mbuf), "%lup", static_cast<unsigned long>(it.points));
        }
        row_metas[vi]   = mbuf;
        row_meta_px[vi] = std::min(measure_text_px(row_metas[vi]), 96);
        const int t_px  = std::max(80, CARD_W - 56 - row_meta_px[vi]);
        row_title_px[vi] = t_px;
        const char* t_cstr = it.title ? it.title : "";
        if (idx == selected_idx) {
            configure_marquee(t_cstr, CARD_X + 38, t_px,
                              LIST_Y + vi * ROW_H + 1, osd_theme::BLACK, osd_theme::WHITE);
        } else {
            row_titles[vi] = truncate_text_end_px(t_cstr, t_px);
        }
    }

    std::string desc1, desc2;
    if (total > 0) {
        const net::RaAchievementView* selp = get_item(selected_idx);
        const char* d_cstr = (selp && selp->description) ? selp->description : "";
        wrap_two_lines_px(d_cstr, CARD_W - 20, desc1, desc2);
    } else {
        desc1 = truncate_text_end_px(
            summary.status_text.empty() ? std::string(TRW("No achievements loaded", 38)) : summary.status_text,
            CARD_W - 20);
        desc2 = truncate_text_end_px(TRW("Powered by RetroAchievements (Softcore)", 39), CARD_W - 20);
    }

    char pg_buf[32]{};
    int pg_px = 0;
    if (total > 0) {
        std::snprintf(pg_buf, sizeof(pg_buf), "%d/%d", selected_idx + 1, total);
        pg_px = measure_text_px(pg_buf);
    }
    const char* ftr_txt = TRW("U/D:Scroll  B:Back  Softcore", 32);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);

        // Card frame (2-bit monochrome overlay safe)
        fill_rect_in_strip(sy, CARD_X, CARD_Y, CARD_W, CARD_H, osd_theme::BLACK);
        fill_rect_in_strip(sy, CARD_X, CARD_Y, 1, CARD_H, osd_theme::GRAY);
        fill_rect_in_strip(sy, CARD_X + CARD_W - 1, CARD_Y, 1, CARD_H, osd_theme::GRAY);
        fill_rect_in_strip(sy, CARD_X, CARD_Y + CARD_H - 1, CARD_W, 1, osd_theme::GRAY);
        fill_rect_in_strip(sy, CARD_X, CARD_Y, CARD_W, 2, osd_theme::WHITE);

        // Header bar
        fill_rect_in_strip(sy, CARD_X + 1, CARD_Y + 21, CARD_W - 2, 1, osd_theme::GRAY);
        draw_text_px_in_strip(sy, CARD_X + 10, CARD_Y + 7, hdr_title.c_str(), osd_theme::WHITE, title_max_px);
        draw_text_px_in_strip(sy, CARD_X + CARD_W - 10 - stat_px, CARD_Y + 7, stat_buf, osd_theme::GRAY, stat_px);

        // Sub-header (Rich Presence / Status)
        fill_rect_in_strip(sy, CARD_X + 1, 50, CARD_W - 2, 1, osd_theme::GRAY);
        draw_text_px_in_strip(sy, CARD_X + 10, 38, sub_text.c_str(),
                              (summary.identified && !summary.rich_presence.empty()) ? osd_theme::WHITE : osd_theme::GRAY,
                              CARD_W - 20);

        // Achievement rows
        if (vis == 0) {
            const char* empty_msg = summary.loading
                                        ? TRW("Loading achievements...", 36)
                                        : TRW("No achievements for this game", 36);
            const int em_px = std::min(measure_text_px(empty_msg), CARD_W - 20);
            draw_text_px_in_strip(sy, CARD_X + (CARD_W - em_px) / 2, 102, empty_msg, osd_theme::WHITE, em_px);
        } else {
            for (int vi = 0; vi < vis; ++vi) {
                const int idx  = scroll_top + vi;
                const net::RaAchievementView* itp = get_item(idx);
                if (!itp) continue;
                const auto& it = *itp;
                const int ry   = LIST_Y + vi * ROW_H;
                const bool sel = (idx == selected_idx);
                if (sel) {
                    fill_rect_in_strip(sy, CARD_X + 6, ry - 2, CARD_W - 12, 13, osd_theme::WHITE);
                }
                const uint16_t fg = sel ? osd_theme::BLACK
                                        : (it.unlocked ? osd_theme::WHITE : osd_theme::GRAY);
                const bool has_prog = (it.measured_progress && it.measured_progress[0] != '\0');
                const char* box = it.unlocked ? "[X]"
                                : (it.unsupported ? "[-]" : (has_prog ? "[%]" : "[ ]"));
                draw_text_in_strip(sy, CARD_X + 10, ry + 1, box, fg, 3);
                if (sel) {
                    draw_text_clipped_in_strip(sy, CARD_X + 38, row_title_px[vi],
                                               CARD_X + 38 - active_marquee_offset(), ry + 1,
                                               it.title ? it.title : "", fg);
                } else {
                    draw_text_px_in_strip(sy, CARD_X + 38, ry + 1, row_titles[vi].c_str(), fg, row_title_px[vi]);
                }
                draw_text_px_in_strip(sy, CARD_X + CARD_W - 10 - row_meta_px[vi], ry + 1,
                                      row_metas[vi].c_str(), fg, row_meta_px[vi]);
            }
        }

        // Description box (2 lines)
        fill_rect_in_strip(sy, CARD_X + 1, DESC_Y, CARD_W - 2, 1, osd_theme::GRAY);
        if (!desc1.empty()) {
            draw_text_px_in_strip(sy, CARD_X + 10, DESC_Y + 7, desc1.c_str(), osd_theme::WHITE, CARD_W - 20);
        }
        if (!desc2.empty()) {
            draw_text_px_in_strip(sy, CARD_X + 10, DESC_Y + 21, desc2.c_str(), osd_theme::GRAY, CARD_W - 20);
        }

        // Footer bar
        fill_rect_in_strip(sy, CARD_X + 1, FOOTER_Y, CARD_W - 2, 1, osd_theme::GRAY);
        draw_text_px_in_strip(sy, CARD_X + 10, FOOTER_Y + 6, ftr_txt, osd_theme::GRAY,
                              CARD_W - 24 - pg_px);
        if (pg_px > 0) {
            draw_text_px_in_strip(sy, CARD_X + CARD_W - 10 - pg_px, FOOTER_Y + 6, pg_buf, osd_theme::GRAY, pg_px);
        }

        flush_strip(fpga, sy, /*allow_crt=*/false);
    }
}

void MenuRenderer::render_theme_picker(hal::FpgaBus& fpga, int selected_row, UiTheme saved_theme) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    constexpr int kThemeCount = static_cast<int>(UiTheme::Count);
    constexpr int kTotalRows  = kThemeCount + 1; // 13 themes + "Reset Theme to Default"
    constexpr int kVis        = 9;
    selected_row = std::clamp(selected_row, 0, kTotalRows - 1);

    int scroll_top = 0;
    if (selected_row > 4) {
        scroll_top = std::min(selected_row - 4, kTotalRows - kVis);
    }

    std::string count_str;
    if (selected_row < kThemeCount) {
        char count_buf[16];
        std::snprintf(count_buf, sizeof(count_buf), "%d/%d", selected_row + 1, kThemeCount);
        count_str = count_buf;
    } else {
        count_str = TRW("RESET", 10);
    }
    const int count_px = std::min(measure_text_px(count_str), 10 * 8);

    const char* hdr_l      = TRW("UI THEME", 16);
    const char* hdr_r      = TRW("- LIVE PREVIEW", 18);
    const char* active_lbl = TRW("[ACTIVE]", 14);
    const char* def_lbl    = TRW("DEFAULT", 14);
    const char* rst_lbl    = TRW("Reset Theme to Default", 25);
    const int   active_px  = std::min(measure_text_px(active_lbl), 14 * 8);
    const int   def_px     = std::min(measure_text_px(def_lbl), 14 * 8);

    const char* info_txt = (selected_row < kThemeCount)
                               ? TR(kThemeCatalog[selected_row].tagline)
                               : TRW("Revert UI theme to default Synthwave", 41);

    constexpr int kSbY = 26;
    constexpr int kSbH = 159;
    const int thumb_h  = std::max(18, (kSbH * kVis) / kTotalRows);
    const int max_top  = std::max(1, kTotalRows - kVis);
    const int thumb_y  = kSbY + ((kSbH - thumb_h) * scroll_top) / max_top;

    const bool on_pipboy_row = (selected_row < kThemeCount &&
                                kThemeCatalog[selected_row].id == UiTheme::PipBoy);
    const char* footer_hint = on_pipboy_row
                                  ? TRW("A:Apply & Options  X:Reset  B:Cancel", 43)
                                  : TRW("A:Apply  X:Reset Default  B:Cancel", 43);

    const bool has_hdr_badge = (theme_ == UiTheme::Mascot) || (get_theme_art(theme_, pipboy_color_) != nullptr);
    const int count_x = WIDTH - (has_hdr_badge ? 24 : 8) - count_px;
    const int hdr_l_px = std::min(measure_text_px(hdr_l), std::max(40, count_x - 20));
    const int hdr_r_x  = 8 + hdr_l_px + 8;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        // Top header bar with live preview tag, index counter, and active theme badge
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_px_in_strip(sy, 8, 7, hdr_l, p.accent, hdr_l_px);
        if (count_x - hdr_r_x >= 24) {
            draw_text_px_in_strip(sy, hdr_r_x, 7, hdr_r, p.dim, count_x - hdr_r_x - 6);
        }
        draw_text_px_in_strip(sy, count_x, 7, count_str.c_str(), p.text, count_px + 4);
        draw_header_theme_badge_right(sy);

        // Scrollable theme list (9 visible rows)
        for (int vis = 0; vis < kVis && (scroll_top + vis) < kTotalRows; ++vis) {
            const int idx      = scroll_top + vis;
            const int ry       = 28 + vis * 18;
            const bool sel     = (idx == selected_row);
            const bool is_rst  = (idx == kThemeCount);

            if (is_rst && vis > 0) {
                fill_rect_in_strip(sy, 12, ry - 4, 331, 1, p.border);
            }

            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 335, 15, p.sel_dk);
                fill_rect_in_strip(sy, 10, ry - 2, 3, 15, is_rst ? p.sel_warn : p.sel_bar);
            }

            if (!is_rst) {
                const auto& meta     = kThemeCatalog[idx];
                const auto& tp       = theme_palette(meta.id, pipboy_color_);
                const bool  is_saved = (meta.id == saved_theme);

                // 4-chip live color swatch (bg, panel, accent, accent2)
                fill_rect_in_strip(sy, 17, ry - 1, 30, 11, sel ? p.sel_dim : p.border);
                fill_rect_in_strip(sy, 18, ry,      7,  9, tp.bg_dark);
                fill_rect_in_strip(sy, 25, ry,      7,  9, tp.panel);
                fill_rect_in_strip(sy, 32, ry,      7,  9, tp.accent);
                fill_rect_in_strip(sy, 39, ry,      7,  9, tp.accent2);

                // Curated group badge pill (GEM / MIN / HW / MOOD)
                const char* grp_txt = TR(meta.group);
                const int grp_px = std::min(measure_text_px(grp_txt), 40);
                const int pill_w = std::max(42, grp_px + 6);
                const int pill_x = 338 - pill_w;
                fill_rect_in_strip(sy, pill_x, ry - 1, pill_w, 11, sel ? p.sel_pill_bg : p.track_d);
                draw_text_px_in_strip(sy, pill_x + (pill_w - grp_px) / 2, ry + 1, grp_txt,
                                      sel ? p.accent : p.dim, grp_px + 2);

                // Saved active badge or signature default marker, right-aligned before group pill
                int right_edge = pill_x - 6;
                if (is_saved) {
                    const int ax = std::max(178, right_edge - active_px);
                    draw_text_px_in_strip(sy, ax, ry + 1, active_lbl, sel ? p.sel_good : p.fill, right_edge - ax + 2);
                    right_edge = ax - 6;
                } else if (meta.id == UiTheme::Synthwave) {
                    const int dx = std::max(178, right_edge - def_px);
                    draw_text_px_in_strip(sy, dx, ry + 1, def_lbl, sel ? p.sel_dim : p.dim, right_edge - dx + 2);
                    right_edge = dx - 6;
                }

                // Theme name
                const uint16_t name_col = sel ? p.sel_text : (is_saved ? p.accent : p.text);
                draw_text_px_in_strip(sy, 54, ry + 1, meta.name, name_col, std::max(80, right_edge - 54));
            } else {
                // Dedicated "Reset Theme to Default" action row
                const auto& sp = theme_palette(UiTheme::Synthwave);
                fill_rect_in_strip(sy, 17, ry - 1, 30, 11, sel ? p.sel_dim : p.border);
                fill_rect_in_strip(sy, 18, ry,      7,  9, sp.bg_dark);
                fill_rect_in_strip(sy, 25, ry,      7,  9, sp.panel);
                fill_rect_in_strip(sy, 32, ry,      7,  9, sp.accent);
                fill_rect_in_strip(sy, 39, ry,      7,  9, sp.accent2);

                draw_text_px_in_strip(sy, 54,  ry + 1, rst_lbl, sel ? p.sel_text : p.warn, 206);
                draw_text_in_strip(sy, 266, ry + 1, "Synthwave", sel ? p.sel_accent : p.dim, 9);
            }
        }

        // Slim vertical scrollbar
        fill_rect_in_strip(sy, 350, kSbY,    3, kSbH,    p.track_d);
        fill_rect_in_strip(sy, 350, thumb_y, 3, thumb_h, p.accent);

        // Live preview description / tagline bar
        fill_rect_in_strip(sy, 10, 191, 340, 23, p.panel);
        fill_rect_in_strip(sy, 10, 191, 340, 1, p.border);
        fill_rect_in_strip(sy, 10, 191, 3, 23, p.accent);
        draw_text_in_strip(sy, 19, 199, info_txt, p.text, 41);

        draw_footer_bar(sy, footer_hint);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_language_picker(hal::FpgaBus& fpga, int selected_row, i18n::Lang saved_lang) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    constexpr int kLangCount = static_cast<int>(i18n::Lang::Count);
    selected_row = std::clamp(selected_row, 0, kLangCount - 1);

    char count_buf[16];
    std::snprintf(count_buf, sizeof(count_buf), "%d/%d", selected_row + 1, kLangCount);
    const int count_px = measure_text_px(count_buf);

    const char* hdr_title   = TRW("LANGUAGE", 28);
    const char* active_lbl  = TRW("[ACTIVE]", 14);
    const int   active_px   = measure_text_px(active_lbl);
    const char* footer_hint = TRW("A:Apply  B:Cancel", 42);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        const bool has_hdr_badge = (theme_ == UiTheme::Mascot) || (get_theme_art(theme_, pipboy_color_) != nullptr);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        const int count_x = WIDTH - (has_hdr_badge ? 24 : 8) - count_px;
        draw_text_px_in_strip(sy, 8, 7, hdr_title, p.accent, std::max(40, count_x - 16));
        draw_text_px_in_strip(sy, count_x, 7, count_buf, p.text, count_px + 4);
        draw_header_theme_badge_right(sy);

        // All 10 languages fit cleanly on one screen (18px pitch: y=26..206)
        for (int i = 0; i < kLangCount; ++i) {
            const auto lang      = static_cast<i18n::Lang>(i);
            const int  ry        = 28 + i * 18;
            const bool sel       = (i == selected_row);
            const bool is_saved  = (lang == saved_lang);

            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 15, p.sel_dk);
                fill_rect_in_strip(sy, 10, ry - 2, 3,   15, p.sel_bar);
            }

            // Short ISO badge pill ("EN", "DE", "ZH", "JA", "KO", "HI"...)
            fill_rect_in_strip(sy, 17, ry - 1, 24, 11, sel ? p.sel_pill_bg : p.track_d);
            draw_text_in_strip(sy, 21, ry + 1, i18n::language_code(lang), sel ? p.accent : p.dim, 2);

            // Native language name in its own script/alphabet
            const uint16_t name_col = sel ? p.sel_text : (is_saved ? p.accent : p.text);
            const int active_x = 344 - active_px;
            const int name_max_px = is_saved ? std::max(80, active_x - 56) : 288;
            draw_text_px_in_strip(sy, 50, ry + 1, i18n::language_native_name(lang), name_col, name_max_px);

            if (is_saved) {
                draw_text_px_in_strip(sy, active_x, ry + 1, active_lbl, sel ? p.sel_good : p.fill, active_px + 4);
            }
        }

        draw_footer_bar(sy, footer_hint);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_pipboy_options(hal::FpgaBus& fpga,
                                         int selected_row,
                                         PipBoyColor color,
                                         PipBoyBanner banner,
                                         const char* vault_num,
                                         bool crt_sound_on,
                                         bool art_filter_on) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    const bool is_vault_door = (banner == PipBoyBanner::VaultDoor);
    const int num_rows = is_vault_door ? 5 : 4;
    selected_row = std::clamp(selected_row, 0, num_rows - 1);

    const char* vnum_str = (vault_num && vault_num[0]) ? vault_num : "33";

    // Prepare tiny stack-local 16-color Bub preview palette (zero heap / zero SRAM):
    // either full-color Bub or filtered through the exact same phosphor box-art filter.
    uint16_t preview_pal[16];
    preview_pal[0] = 0x0000u;
    if (art_filter_on) {
        const uint16_t* ramp = pipboy_art_ramp(color);
        for (int i = 1; i < 16; ++i) {
            preview_pal[i] = pipboy_filter_pixel(mascot::kPalette[i], ramp);
        }
    } else {
        for (int i = 1; i < 16; ++i) {
            preview_pal[i] = mascot::kPalette[i];
        }
    }

    const std::string col_val  = std::string("< ") + TR(pipboy_color_label(color)) + " >";
    const std::string ban_val  = std::string("< ") + TR(pipboy_banner_label(banner)) + " >";
    const std::string vnum_val = TRF("< #%s > A:Type", vnum_str);

    enum class PbRowId : uint8_t { Color, Banner, VaultNum, Sound, ArtFilter };
    struct OptRow { PbRowId id; const char* label; const char* value; bool accent_val; bool good_val; };
    OptRow rows[5];
    int rc = 0;
    rows[rc++] = { PbRowId::Color,     TRW("Phosphor Color", 18), col_val.c_str(), true, false };
    rows[rc++] = { PbRowId::Banner,    TRW("Hero Banner", 18),    ban_val.c_str(), true, false };
    if (is_vault_door) {
        rows[rc++] = { PbRowId::VaultNum, TRW("Vault Number", 18), vnum_val.c_str(), true, false };
    }
    rows[rc++] = { PbRowId::Sound,     TRW("CRT Sound SFX", 18),
                   crt_sound_on  ? TRW("[ ON  ]", 16) : TRW("[ OFF ]", 16), false, crt_sound_on };
    rows[rc++] = { PbRowId::ArtFilter, TRW("Box-Art Filter", 18),
                   art_filter_on ? TRW("< Phosphor >", 21) : TRW("< Full Color >", 21), true, false };

    const PbRowId sel_id = rows[selected_row].id;

    const char* footer_hint = (sel_id == PbRowId::VaultNum)
                                  ? TRW("L/R:Presets  L1/R1:-/+1  A:OSK  B:Done", 43)
                                  : TRW("L/R or A:Change   B:Done   SEL:Shot", 43);

    std::string preview_hdr_r;
    if (is_vault_door) {
        preview_hdr_r = TRF("VAULT #%s", vnum_str);
    } else {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d/%d",
                      static_cast<int>(banner) + 1, static_cast<int>(PipBoyBanner::Count));
        preview_hdr_r = buf;
    }
    const int rpx = std::min(measure_text_px(preview_hdr_r), 14 * 8);
    const int rx  = 344 - rpx;

    const std::string pb_preview_sub = TRF("%s | %u CORES READY", TRW("SD READY", 14), 8u);

    const char* hdr_txt      = TRW("PIP-BOY CRT OPTIONS", 40);
    const char* color_hint   = TRW("Tints UI, CRT glow, banner & boot", 40);
    const char* prev_hdr_l   = TRW("LIVE HERO BANNER PREVIEW", 28);
    const char* ban_desc     = TR(pipboy_banner_desc(banner));
    const char* ban_hint     = (sel_id == PbRowId::VaultNum)
                                   ? TRW("L/R:Presets  L1/R1:-/+1  A:Keyboard", 41)
                               : is_vault_door
                                   ? TRW("Move down to customize Vault # (0-999)", 41)
                                   : TRW("L/R or A:Switch banner  (7 styles)", 41);
    const char* snd_hdr      = TRW("CRT AUDIO ENGINE", 27);
    const char* art_hdr      = TRW("BOX-ART PHOSPHOR", 27);
    const char* snd_l1       = TRW("Retro Pip-Boy UI clicks &", 27);
    const char* snd_l2       = TRW("CRT tube power on/off SFX.", 27);
    const char* snd_st       = crt_sound_on ? TRW("Status: Audio ACTIVE", 27) : TRW("Status: Audio MUTED", 27);
    const char* art_l1       = art_filter_on ? TRW("Maps ROM & Cart box art to", 27)
                                             : TRW("Shows ROM & Cart box art in", 27);
    const char* art_l2       = art_filter_on ? TRW("matching Pip-Boy phosphor.", 27)
                                             : TRW("original full color on CRT.", 27);
    const char* art_l3       = TRW("0 B extra RAM (32-lvl LUT)", 27);
    const char* apply_now    = TRW("Changes apply immediately", 27);
    const char* mode_lbl     = art_filter_on ? TRW("PHOSPHOR", 12) : TRW("ORIGINAL", 12);
    const int   mode_px      = std::min(measure_text_px(mode_lbl), 96);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        // Top header bar
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_in_strip(sy, 8, 7, hdr_txt, p.accent, 40);
        draw_header_theme_badge_right(sy);

        // Option rows (4 or 5 compact rows: y = 25..111)
        const int row_pitch = is_vault_door ? 18 : 21;
        const int row_h     = is_vault_door ? 15 : 17;
        const int row_y0    = is_vault_door ? 25 : 27;
        for (int i = 0; i < num_rows; ++i) {
            const int ry = row_y0 + i * row_pitch;
            const bool sel = (i == selected_row);
            if (sel) {
                fill_rect_in_strip(sy, 12, ry, 336, row_h, p.sel_dk);
                fill_rect_in_strip(sy, 12, ry, 3,   row_h, p.sel_bar);
            } else {
                fill_rect_in_strip(sy, 12, ry, 336, row_h, p.panel);
                fill_rect_in_strip(sy, 12, ry + row_h - 1, 336, 1, p.border);
            }
            const uint16_t lcol = sel ? p.sel_text : p.text;
            const uint16_t vcol = sel
                ? (rows[i].accent_val ? p.sel_accent : (rows[i].good_val ? p.sel_good : p.sel_dim))
                : (rows[i].accent_val ? p.accent     : (rows[i].good_val ? p.fill     : p.dim));
            const int ty = ry + (row_h - 8) / 2;
            draw_text_in_strip(sy, 22,  ty, rows[i].label, lcol, 18);
            draw_text_in_strip(sy, 174, ty, rows[i].value, vcol, 21);
        }

        // Adaptive bottom live-preview deck (x = 10..349, y = 117..214)
        fill_rect_in_strip(sy, 10, 117, 340, 98, p.panel);
        fill_rect_in_strip(sy, 10, 117, 340,  1, p.accent);
        fill_rect_in_strip(sy, 10, 214, 340,  1, p.border);
        fill_rect_in_strip(sy, 10, 117,   1, 98, p.border);
        fill_rect_in_strip(sy, 349, 117,  1, 98, p.border);

        if (sel_id == PbRowId::Color) {
            // 5-color Phosphor Swatches + Live 1:1 Hero Banner recoloring
            constexpr int kNumCols = static_cast<int>(PipBoyColor::Count);
            for (int ci = 0; ci < kNumCols; ++ci) {
                const auto pc = static_cast<PipBoyColor>(ci);
                const auto& cp = pipboy_theme_palette(pc);
                const int sx = 14 + ci * 68;
                const bool active = (pc == color);
                fill_rect_in_strip(sy, sx, 121, 62, 23, active ? p.accent2 : p.border);
                fill_rect_in_strip(sy, sx + (active ? 2 : 1), 121 + (active ? 2 : 1),
                                   62 - (active ? 4 : 2), 23 - (active ? 4 : 2), cp.bg_dark);
                fill_rect_in_strip(sy, sx + 4, 124, 54, 6, cp.accent);
                const char* clbl = TR(pipboy_color_short_label(pc));
                const int cpx = std::min(measure_text_px(clbl), 54);
                draw_text_px_in_strip(sy, sx + (62 - cpx) / 2, 133, clbl, cp.text, 54);
            }
            // Live 1:1 336x39 Hero Banner preview at y = 150..188 (y_off = 125)
            draw_pipboy_hero_banner_at(sy, 125, pb_preview_sub.c_str(), banner, vnum_str);
            draw_text_in_strip(sy, 22, 197, color_hint, p.dim, 40);
        } else if (sel_id == PbRowId::Banner || sel_id == PbRowId::VaultNum) {
            // Live 1:1 Full-Scale Hero Banner Preview (336x39 px at y = 135..173, y_off = 110)
            draw_text_px_in_strip(sy, 18, 122, prev_hdr_l, p.accent, std::max(80, rx - 24));
            draw_text_px_in_strip(sy, rx, 122, preview_hdr_r.c_str(), p.accent2, rpx + 4);

            draw_pipboy_hero_banner_at(sy, 110, pb_preview_sub.c_str(), banner, vnum_str);

            draw_text_in_strip(sy, 18, 181, ban_desc, p.text, 41);
            draw_text_in_strip(sy, 18, 196, ban_hint,
                               (sel_id == PbRowId::VaultNum || is_vault_door) ? p.accent2 : p.dim, 41);
        } else {
            // CRT Sound SFX / Box-Art Filter: Description + Live Bub Box-Art Filter Preview
            const bool is_snd = (sel_id == PbRowId::Sound);
            draw_text_in_strip(sy, 18, 124, is_snd ? snd_hdr : art_hdr, p.accent, 27);
            fill_rect_in_strip(sy, 18, 137, 208, 1, p.border);
            if (is_snd) {
                draw_text_in_strip(sy, 18, 146, snd_l1, p.text, 27);
                draw_text_in_strip(sy, 18, 160, snd_l2, p.dim,  27);
                draw_text_in_strip(sy, 18, 178, snd_st, crt_sound_on ? p.accent2 : p.dim, 27);
            } else {
                draw_text_in_strip(sy, 18, 146, art_l1, p.text, 27);
                draw_text_in_strip(sy, 18, 160, art_l2, p.dim,  27);
                draw_text_in_strip(sy, 18, 178, art_l3, p.dim,  27);
            }
            draw_text_in_strip(sy, 18, 196, apply_now, p.accent2, 27);

            // Right: Live Box-Art Filter Preview card (Bub artwork)
            fill_rect_in_strip(sy, 236, 121, 106, 90, p.bg_dark);
            fill_rect_in_strip(sy, 236, 121, 106,  2, p.accent);
            fill_rect_in_strip(sy, 236, 210, 106,  1, p.border);
            fill_rect_in_strip(sy, 236, 121,   1, 90, p.border);
            fill_rect_in_strip(sy, 341, 121,   1, 90, p.border);

            draw_sprite_4bpp_in_strip(sy, 236 + (106 - mascot::kCardW) / 2, 126,
                                      mascot::kCardW, mascot::kCardH,
                                      mascot::kCard4bpp, preview_pal);
            draw_text_px_in_strip(sy, 236 + (106 - mode_px) / 2, 194, mode_lbl, p.accent2, 98);
        }

        draw_footer_bar(sy, footer_hint);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

static void format_file_size(uint64_t bytes, char* out, size_t out_sz) {
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        uint64_t gb10 = (bytes * 10ULL) / (1024ULL * 1024ULL * 1024ULL);
        std::snprintf(out, out_sz, "%llu.%lluG",
                      static_cast<unsigned long long>(gb10 / 10),
                      static_cast<unsigned long long>(gb10 % 10));
    } else if (bytes >= 1024ULL * 1024ULL) {
        uint64_t mb10 = (bytes * 10ULL) / (1024ULL * 1024ULL);
        std::snprintf(out, out_sz, "%llu.%lluM",
                      static_cast<unsigned long long>(mb10 / 10),
                      static_cast<unsigned long long>(mb10 % 10));
    } else if (bytes >= 1024ULL) {
        std::snprintf(out, out_sz, "%lluK", static_cast<unsigned long long>((bytes + 511ULL) / 1024ULL));
    } else {
        std::snprintf(out, out_sz, "%lluB", static_cast<unsigned long long>(bytes));
    }
}

void MenuRenderer::render_file_manager(hal::FpgaBus& fpga,
                                       const std::string& cur_path,
                                       const std::vector<FileManagerEntry>& entries,
                                       int cursor_idx,
                                       int scroll_top,
                                       const std::string& clipboard_banner,
                                       const std::string& footer_hint) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const char* files_hdr  = TRW("FILES:", 12);
    const int files_hdr_px = std::min(measure_text_px(files_hdr), 12 * 8);
    const int path_x       = 8 + files_hdr_px + 6;
    const int path_max_px  = std::max(80, 336 - path_x);
    const std::string shown_path = truncate_path_tail_px(cur_path, path_max_px);

    const char* empty_l1 = TRW("Folder is empty", 41);
    const char* empty_l2 = TRW("Press Y for New Folder or Paste", 41);
    const char* dir_tag  = TRW("[DIR]", 8);
    const int   dir_px   = std::min(measure_text_px(dir_tag), 8 * 8);
    const int   name_w   = std::min(33 * 8, 348 - 14 - std::max(64, dir_px) - 6);

    const bool has_clip = !clipboard_banner.empty();
    const int list_top  = has_clip ? 42 : 26;
    const int max_vis   = has_clip ? 11 : 12;

    char count_buf[24]{};
    int count_px = 0;
    if (!entries.empty()) {
        std::snprintf(count_buf, sizeof(count_buf), "%d/%d",
                      cursor_idx + 1, static_cast<int>(entries.size()));
        count_px = measure_text_px(count_buf);
    }
    const int footer_max_px = WIDTH - 16 - (count_px > 0 ? (count_px + 8) : 0);

    std::string vis_names[12];
    for (int vi = 0; vi < max_vis && (scroll_top + vi) < static_cast<int>(entries.size()); ++vi) {
        const int idx = scroll_top + vi;
        const auto& e = entries[idx];
        if (idx == cursor_idx) {
            configure_marquee(e.name, 14, name_w, list_top + vi * 15 + 1, p.sel_text, p.sel_dk);
        } else {
            vis_names[vi] = truncate_text_middle_px(e.name, name_w);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.gbc, p.accent);
        draw_text_px_in_strip(sy, 8, 7, files_hdr, p.gbc, files_hdr_px + 2);
        draw_text_px_in_strip(sy, path_x, 7, shown_path.c_str(), p.text, path_max_px);
        draw_header_theme_badge_right(sy);

        if (has_clip) {
            fill_rect_in_strip(sy, 6, 24, 348, 14, p.track_d);
            fill_rect_in_strip(sy, 6, 24, 3, 14, p.amber);
            draw_text_in_strip(sy, 14, 27, clipboard_banner.c_str(), p.amber, 41);
        }

        if (entries.empty()) {
            draw_text_in_strip(sy, 20, 96,  empty_l1, p.dim,    41);
            draw_text_in_strip(sy, 20, 114, empty_l2, p.accent, 41);
        } else {
            for (int vi = 0; vi < max_vis && (scroll_top + vi) < static_cast<int>(entries.size()); ++vi) {
                const int idx = scroll_top + vi;
                const auto& e = entries[idx];
                const int ry  = list_top + vi * 15;
                const bool sel = (idx == cursor_idx);

                if (sel) {
                    const bool color_rail = p.dual_header_divider && (theme_ != UiTheme::DmgClassic);
                    fill_rect_in_strip(sy, 6, ry - 2, 348, 14, p.sel_dk);
                    fill_rect_in_strip(sy, 6, ry - 2, 3, 14, color_rail ? p.gbc : p.sel_bar);
                }

                uint16_t name_col = sel ? p.sel_text : (e.is_dir ? p.accent : (e.is_rom ? p.wifi_on : p.dim));
                if (sel) {
                    draw_text_clipped_in_strip(sy, 14, name_w, 14 - active_marquee_offset(),
                                               ry + 1, e.name.c_str(), name_col);
                } else {
                    draw_text_px_in_strip(sy, 14, ry + 1, vis_names[vi].c_str(), name_col, name_w);
                }

                if (e.is_dir) {
                    draw_text_px_in_strip(sy, 348 - dir_px, ry + 1, dir_tag,
                                          sel ? p.sel_accent : p.accent, dir_px + 2);
                } else {
                    char sbuf[24];
                    format_file_size(e.size_bytes, sbuf, sizeof(sbuf));
                    const int spx = measure_text_px(sbuf);
                    draw_text_px_in_strip(sy, 348 - spx, ry + 1, sbuf, sel ? p.sel_dim : p.dim, spx + 2);
                }
            }
        }

        fill_rect_in_strip(sy, 0, 218, WIDTH, 22, p.bar_dk);
        fill_rect_in_strip(sy, 0, 218, WIDTH, 1, p.border);
        draw_text_px_in_strip(sy, 8, 225, footer_hint.c_str(), p.dim, footer_max_px);
        if (count_px > 0) {
            int cx = WIDTH - count_px - 8;
            draw_text_px_in_strip(sy, cx, 225, count_buf, p.gbc, count_px + 4);
        }

        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_file_action(hal::FpgaBus& fpga,
                                      const std::string& item_name,
                                      bool is_dir,
                                      const std::vector<std::string>& actions,
                                      int selected_idx) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const int n = static_cast<int>(actions.size());
    const int card_w = 276;
    const int card_x = (WIDTH - card_w) / 2;
    const int card_h = std::min(198, 46 + n * 18 + 18);
    const int card_y = (HEIGHT - card_h) / 2;

    const char* title_txt = is_dir ? TRW("FOLDER ACTIONS", 31) : TRW("FILE ACTIONS", 31);
    const char* ftr_txt   = TRW("A:Select   B:Cancel", 31);
    const char* del_tr    = TR("Delete...");

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, card_x, card_y, card_w, card_h, p.panel);
        fill_rect_in_strip(sy, card_x, card_y, card_w, 2, p.gbc);
        fill_rect_in_strip(sy, card_x, card_y + card_h - 1, card_w, 1, p.border);
        fill_rect_in_strip(sy, card_x, card_y, 1, card_h, p.border);
        fill_rect_in_strip(sy, card_x + card_w - 1, card_y, 1, card_h, p.border);

        draw_text_in_strip(sy, card_x + 12, card_y + 8,  title_txt, p.gbc, 31);
        draw_text_in_strip(sy, card_x + 12, card_y + 22, item_name.c_str(), p.dim, 31);
        fill_rect_in_strip(sy, card_x + 8, card_y + 34, card_w - 16, 1, p.border);

        for (int i = 0; i < n; ++i) {
            const int ry = card_y + 42 + i * 18;
            const bool sel = (i == selected_idx);
            const bool is_del = (actions[i].find("Delete") != std::string::npos) ||
                                (del_tr && del_tr[0] && actions[i].find(del_tr) != std::string::npos);
            if (sel) {
                fill_rect_in_strip(sy, card_x + 8, ry - 2, card_w - 16, 14, p.sel_dk);
                fill_rect_in_strip(sy, card_x + 8, ry - 2, 3, 14, is_del ? p.sel_warn : p.sel_bar);
            }
            uint16_t col = sel ? (is_del ? p.sel_warn : p.sel_text) : (is_del ? p.warn : p.dim);
            draw_text_in_strip(sy, card_x + 18, ry + 1, actions[i].c_str(), col, 31);
        }

        draw_text_in_strip(sy, card_x + 12, card_y + card_h - 14, ftr_txt, p.dim, 31);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_confirm_dialog(hal::FpgaBus& fpga,
                                         const std::string& title,
                                         const std::string& line1,
                                         const std::string& line2,
                                         const std::string& confirm_label,
                                         bool confirm_selected,
                                         bool is_danger,
                                         const std::string& line3,
                                         const std::string& cancel_label) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const uint16_t accent = is_danger ? p.warn : p.accent;
    constexpr int CX = 12, CY = 40, CW = 336, CH = 152;
    constexpr int BW = 144, BH = 28;
    constexpr int BX_L = CX + 16;
    constexpr int BX_R = CX + 176;
    constexpr int BY   = CY + 104;
    constexpr int kBtnTextMaxPx = BW - 8; // 136 px = 17 cols

    const std::string left_lbl = (cancel_label.empty() || cancel_label == "Cancel")
                                     ? std::string(TRW("Cancel", 17))
                                     : cancel_label;
    const int lpx = std::min(measure_text_px(left_lbl), kBtnTextMaxPx);
    const int rpx = std::min(measure_text_px(confirm_label), kBtnTextMaxPx);
    const char* ftr_txt = TRW("L/R:Choose   A:Confirm   B:Cancel", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, CX, CY, CW, CH, p.panel);
        fill_rect_in_strip(sy, CX, CY, CW, 2, accent);
        fill_rect_in_strip(sy, CX, CY + CH - 1, CW, 1, accent);
        fill_rect_in_strip(sy, CX, CY, 1, CH, accent);
        fill_rect_in_strip(sy, CX + CW - 1, CY, 1, CH, accent);

        draw_text_in_strip(sy, CX + 12, CY + 12, title.c_str(), accent, 39);
        fill_rect_in_strip(sy, CX + 10, CY + 26, CW - 20, 1, p.border);

        draw_text_in_strip(sy, CX + 12, CY + 36, line1.c_str(), p.text, 39);
        draw_text_in_strip(sy, CX + 12, CY + 52, line2.c_str(), p.dim,  39);
        if (!line3.empty()) {
            draw_text_in_strip(sy, CX + 12, CY + 68, line3.c_str(),
                               is_danger ? p.text : p.accent, 39);
        }

        // Two wide symmetric buttons: Cancel/Left and Confirm/Right
        const uint16_t lbg = !confirm_selected ? p.sel : p.key;
        const uint16_t rbg =  confirm_selected ? (is_danger ? p.warn : p.sel) : p.key;
        const uint16_t lfg = !confirm_selected ? p.sel_text : p.text;
        const uint16_t rfg =  confirm_selected ? (is_danger ? p.btn_danger_fg : p.sel_text) : p.text;
        fill_rect_in_strip(sy, BX_L, BY, BW, BH, lbg);
        fill_rect_in_strip(sy, BX_R, BY, BW, BH, rbg);
        if (!confirm_selected) {
            fill_rect_in_strip(sy, BX_L, BY, BW, 2, p.sel_accent);
        } else {
            fill_rect_in_strip(sy, BX_R, BY, BW, 2, is_danger ? p.btn_danger_fg : p.sel_accent);
        }

        draw_text_px_in_strip(sy, BX_L + std::max(4, (BW - lpx) / 2), BY + 10,
                              left_lbl.c_str(), lfg, kBtnTextMaxPx);
        draw_text_px_in_strip(sy, BX_R + std::max(4, (BW - rpx) / 2), BY + 10,
                              confirm_label.c_str(), rfg, kBtnTextMaxPx);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_rom_options(hal::FpgaBus& fpga,
                                      const std::string& rom_title,
                                      const std::string& sys_tag,
                                      const std::string& cheat_status,
                                      bool cheat_ready,
                                      const std::vector<InGameMenuRow>& rows,
                                      int selected_idx,
                                      const char* header_title) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    constexpr int kVis = 7;
    const int total = static_cast<int>(rows.size());
    int scroll_top = 0;
    if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
    if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);

    const char* hdr_txt = (!header_title || !header_title[0] || std::strcmp(header_title, "ROM OPTIONS") == 0)
                              ? TRW("ROM OPTIONS", 36)
                              : TR(header_title);
    const int tag_px = std::min(measure_text_px(sys_tag), 48);
    const int tag_x  = WIDTH - 10 - tag_px;
    const char* ftr_txt = TRW("A:Select   L/R:Change   B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_px_in_strip(sy, 8, 7, hdr_txt, p.accent, std::max(80, tag_x - 16));
        if (tag_px > 0) {
            draw_text_px_in_strip(sy, tag_x, 7, sys_tag.c_str(), p.accent2, tag_px + 4);
        }

        // ROM Title & Cheat status header card
        fill_rect_in_strip(sy, 12, 28, 336, 36, p.panel);
        fill_rect_in_strip(sy, 12, 28, 336, 1, p.border);
        fill_rect_in_strip(sy, 12, 63, 336, 1, p.border);
        fill_rect_in_strip(sy, 12, 28, 3, 36, p.accent);
        draw_text_in_strip(sy, 22, 34, rom_title.c_str(), p.text, 40);
        draw_text_in_strip(sy, 22, 49, cheat_status.c_str(), cheat_ready ? p.wifi_on : p.dim, 40);

        for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
            const int idx = scroll_top + vis;
            const int ry = 74 + vis * 19;
            const bool sel = (idx == selected_idx);
            const auto& r = rows[static_cast<size_t>(idx)];

            if (sel) {
                fill_rect_in_strip(sy, 12, ry - 2, 336, 15, p.sel_dk);
                fill_rect_in_strip(sy, 12, ry - 2, 3, 15, r.is_danger ? p.sel_warn : p.sel_bar);
            }
            const uint16_t lcol = sel
                ? (r.is_danger ? p.sel_warn : p.sel_text)
                : (r.is_danger ? p.warn : (r.is_accent ? p.accent : p.dim));
            if (r.value.empty()) {
                draw_text_in_strip(sy, 22, ry + 1, r.label.c_str(), lcol, 40);
            } else {
                const int vpx = std::min(measure_text_px(r.value), 160);
                const int vx  = 342 - vpx;
                const int lmax_px = std::max(120, vx - 28);
                draw_text_px_in_strip(sy, 22, ry + 1, r.label.c_str(), lcol, lmax_px);
                draw_text_px_in_strip(sy, vx, ry + 1, r.value.c_str(), sel ? p.sel_accent : p.accent, vpx + 2);
            }
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_cart_options(hal::FpgaBus& fpga,
                                       const CartInfoView& info,
                                       const std::vector<InGameMenuRow>& rows,
                                       int selected_idx) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const uint16_t* const art_pb_ramp =
        (theme_ == UiTheme::PipBoy && pipboy_art_filter_) ? pipboy_art_ramp(pipboy_color_) : nullptr;

    // Open cached .raw GBAR box art (if available) for zero-copy strip streaming or Pip-Boy RAM cache
    core::ScopedFile art_file;
    net::ArtHeader art_hdr{};
    int art_ox = 0, art_oy = 0;
    int art_next_row = 0;
    bool use_art_cache = false;
    uint16_t art_line[148]{};
    if (info.art_path.empty()) {
        if (art_cache_buf_) release_art_cache();
    } else if (crt_src_range_needed(30, 176)) {
        if (ensure_art_cache(info.art_path, 140, 146, art_pb_ramp != nullptr)) {
            use_art_cache  = true;
            art_hdr.width  = art_cache_w_;
            art_hdr.height = art_cache_h_;
            art_ox = 214 + (140 - static_cast<int>(art_hdr.width)) / 2;
            art_oy = 30  + (146 - static_cast<int>(art_hdr.height)) / 2;
        } else {
            art_file = core::ScopedFile(std::fopen(info.art_path.c_str(), "rb"));
            if (art_file) {
                if (std::fread(&art_hdr, sizeof(art_hdr), 1, art_file.get()) == 1 &&
                    std::memcmp(art_hdr.magic, "GBAR", 4) == 0 &&
                    art_hdr.width > 0 && art_hdr.height > 0 &&
                    art_hdr.width <= 140 && art_hdr.height <= 146) {
                    art_ox = 214 + (140 - static_cast<int>(art_hdr.width)) / 2;
                    art_oy = 30  + (146 - static_cast<int>(art_hdr.height)) / 2;
                } else {
                    art_file = core::ScopedFile();
                }
            }
        }
    }

    // Wrap game title cleanly across up to 2 lines (24 cols = 192 px each, UTF-8 safe)
    std::string tline1, tline2;
    bool tline2_is_sub = false;
    if (measure_text_px(info.display_title) <= 24 * 8) {
        tline1 = info.display_title;
        if (!info.subtitle.empty()) {
            tline2 = info.subtitle;
            tline2_is_sub = true;
        }
    } else {
        wrap_two_lines_px(info.display_title, 24 * 8, tline1, tline2);
    }

    uint16_t sys_col = p.accent;
    if (info.sys_badge == "GB")       sys_col = p.gb;
    else if (info.sys_badge == "GBC") sys_col = p.gbc;

    constexpr int kVis = 7;
    const int total = static_cast<int>(rows.size());
    int scroll_top = 0;
    if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
    if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);

    const int hpx = std::min(measure_text_px(info.header_title), 136);
    const int cpx = std::min(measure_text_px(info.crc_text), 136);

    const char* hdr_txt      = TRW("CARTRIDGE INFO & CHEATS", 30);
    const char* cheat_lbl    = TRW("CHEAT", 8);
    const char* fetch_lbl    = TRW("FETCHING ART...", 15);
    const char* no_art_lbl   = TRW("NO BOX ART", 15);
    const char* wifi_off_lbl = TRW("Wi-Fi OFF", 16);
    const char* ftr_txt      = TRW("A:Select  L/R:Set  SEL:Shot  B:Back", 43);

    const int bpx  = std::min(measure_text_px(info.sys_badge), 40);
    const int bpw  = std::max(28, bpx + 10);
    const int bpx_x = WIDTH - 6 - bpw;
    int hdr_right = bpx_x - 6;
    int ch_px = 0, ch_w = 0, ch_x = 0;
    if (info.cheat_mode) {
        ch_px = std::min(measure_text_px(cheat_lbl), 64);
        ch_w  = std::max(44, ch_px + 10);
        ch_x  = hdr_right - ch_w;
        hdr_right = ch_x - 6;
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        if (!crt_src_range_needed(sy, sy + STRIP_H - 1)) {
            flush_strip(fpga, sy);
            continue;
        }
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);

        // Top header bar
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, sys_col, p.accent2);
        draw_text_px_in_strip(sy, 8, 7, hdr_txt, p.accent, std::max(80, hdr_right - 8));

        if (info.cheat_mode) {
            fill_rect_in_strip(sy, ch_x, 4, ch_w, 13, p.track_d);
            draw_text_px_in_strip(sy, ch_x + (ch_w - ch_px) / 2, 7, cheat_lbl, p.wifi_on, ch_px + 2);
        }
        fill_rect_in_strip(sy, bpx_x, 4, bpw, 13, p.track_d);
        draw_text_px_in_strip(sy, bpx_x + (bpw - bpx) / 2, 7, info.sys_badge.c_str(), sys_col, bpx + 2);

        // Left Info Card (x=4..205, y=26..83)
        fill_rect_in_strip(sy, 4, 26, 202, 58, p.panel);
        fill_rect_in_strip(sy, 4, 26, 202, 1, p.border);
        fill_rect_in_strip(sy, 4, 83, 202, 1, p.border);
        fill_rect_in_strip(sy, 205, 26, 1, 58, p.border);
        fill_rect_in_strip(sy, 4, 26, 3, 58, sys_col);

        draw_text_in_strip(sy, 11, 30, tline1.c_str(), p.text, 24);
        if (!tline2.empty()) {
            draw_text_in_strip(sy, 11, 41, tline2.c_str(), tline2_is_sub ? p.dim : p.text, 24);
        }
        draw_text_in_strip(sy, 11, 55, info.hw_spec.c_str(), p.accent, 24);
        const uint16_t scol = info.cheat_ready ? p.wifi_on : (info.cheat_mode ? p.amber : p.dim);
        draw_text_in_strip(sy, 11, 69, info.cheat_status.c_str(), scol, 24);

        // Left Action List (x=4..205, y=89..214, up to 7 visible rows)
        for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
            const int idx = scroll_top + vis;
            const int ry  = 91 + vis * 18;
            const bool sel = (idx == selected_idx);
            const auto& r  = rows[static_cast<size_t>(idx)];

            if (sel) {
                fill_rect_in_strip(sy, 4, ry - 2, 201, 14, p.sel_dk);
                fill_rect_in_strip(sy, 4, ry - 2, 3, 14, r.is_danger ? p.sel_warn : p.sel_bar);
            }
            const uint16_t lcol = sel
                ? (r.is_danger ? p.sel_warn : p.sel_text)
                : (r.is_danger ? p.warn : (r.is_accent ? p.accent : p.dim));
            if (r.value.empty()) {
                draw_text_px_in_strip(sy, 11, ry + 1, r.label.c_str(), lcol, 191);
            } else {
                const int vpx = std::min(measure_text_px(r.value), 104);
                const int vx  = 202 - vpx;
                const int lmax_px = std::max(48, vx - 15);
                draw_text_px_in_strip(sy, 11, ry + 1, r.label.c_str(), lcol, lmax_px);
                draw_text_px_in_strip(sy, vx, ry + 1, r.value.c_str(), sel ? p.sel_accent : p.accent, vpx + 2);
            }
        }

        if (total > kVis) {
            constexpr int track_y = 89;
            constexpr int track_h = 124;
            fill_rect_in_strip(sy, 207, track_y, 3, track_h, p.panel);
            const int thumb_h = std::max(16, (track_h * kVis) / total);
            const int max_top = std::max(1, total - kVis);
            const int thumb_y = track_y + ((track_h - thumb_h) * scroll_top) / max_top;
            fill_rect_in_strip(sy, 207, thumb_y, 3, thumb_h, p.accent);
        }

        // Right Box-Art + Raw Header/CRC Card (x=212..355, y=26..213)
        fill_rect_in_strip(sy, 212, 26, 144, 188, p.panel);
        fill_rect_in_strip(sy, 212, 26, 144, 2, info.cheat_mode ? p.wifi_on : p.accent);
        fill_rect_in_strip(sy, 212, 213, 144, 1, p.border);
        fill_rect_in_strip(sy, 212, 26, 1, 188, p.border);
        fill_rect_in_strip(sy, 355, 26, 1, 188, p.border);

        auto draw_art_box = [&](int box_y, const char* txt, uint16_t border_col, uint16_t txt_col) {
            const int tpx = std::min(measure_text_px(txt), 124);
            const int bw  = std::clamp(tpx + 16, 100, 136);
            const int bx  = 212 + (144 - bw) / 2;
            fill_rect_in_strip(sy, bx, box_y, bw, 22, p.track_d);
            fill_rect_in_strip(sy, bx, box_y, bw, 1, border_col);
            fill_rect_in_strip(sy, bx, box_y + 21, bw, 1, border_col);
            draw_text_px_in_strip(sy, bx + (bw - tpx) / 2, box_y + 7, txt, txt_col, 126);
        };
        auto draw_wifi_off_hint = [&](int wy) {
            if (!info.wifi_off) return;
            const int wpx = std::min(measure_text_px(wifi_off_lbl), 128);
            draw_text_px_in_strip(sy, 212 + (144 - wpx) / 2, wy, wifi_off_lbl, p.wifi_of, 130);
        };

        if (use_art_cache) {
            for (int row = 0; row < STRIP_H; ++row) {
                const int y  = sy + row;
                const int ay = y - art_oy;
                if (ay >= 0 && ay < static_cast<int>(art_hdr.height)) {
                    uint16_t* dst = &strip_[row * WIDTH + art_ox];
                    if (art_cache_mono_ && art_pb_ramp) {
                        const uint8_t* src = static_cast<const uint8_t*>(art_cache_buf_) +
                                             static_cast<size_t>(ay) * art_hdr.width;
                        for (uint16_t ax = 0; ax < art_hdr.width; ++ax) {
                            dst[ax] = art_pb_ramp[src[ax]];
                        }
                    } else {
                        const uint16_t* src = static_cast<const uint16_t*>(art_cache_buf_) +
                                              static_cast<size_t>(ay) * art_hdr.width;
                        std::memcpy(dst, src, static_cast<size_t>(art_hdr.width) * 2u);
                    }
                }
            }
        } else if (art_file) {
            for (int row = 0; row < STRIP_H; ++row) {
                const int y  = sy + row;
                const int ay = y - art_oy;
                if (ay >= 0 && ay < static_cast<int>(art_hdr.height)) {
                    if (ay != art_next_row) {
                        const long offset = static_cast<long>(sizeof(art_hdr)) +
                                            static_cast<long>(ay) * static_cast<long>(art_hdr.width) * 2L;
                        std::fseek(art_file.get(), offset, SEEK_SET);
                        art_next_row = ay;
                    }
                    if (std::fread(art_line, 2, art_hdr.width, art_file.get()) == art_hdr.width) {
                        uint16_t* dst = &strip_[row * WIDTH + art_ox];
                        if (art_pb_ramp) {
                            for (uint16_t ax = 0; ax < art_hdr.width; ++ax) {
                                dst[ax] = pipboy_filter_pixel(art_line[ax], art_pb_ramp);
                            }
                        } else {
                            std::memcpy(dst, art_line, art_hdr.width * 2);
                        }
                    }
                    ++art_next_row;
                }
            }
        } else if (info.art_loading) {
            draw_art_box(92, fetch_lbl, p.accent, p.accent);
        } else if (theme_ == UiTheme::Mascot) {
            draw_sprite_4bpp_in_strip(sy, 212 + (144 - mascot::kCardW) / 2, 42,
                                      mascot::kCardW, mascot::kCardH,
                                      mascot::kCard4bpp, mascot::kPalette);
            draw_art_box(114, no_art_lbl, p.border, p.dim);
            draw_wifi_off_hint(144);
        } else if (const auto* t_art = get_theme_art(theme_, pipboy_color_)) {
            draw_sprite_4bpp_scaled_in_strip(sy, 212 + (144 - theme_art::kIconW * 2) / 2, 38,
                                             theme_art::kIconW, theme_art::kIconH,
                                             t_art->icon32_4bpp, t_art->palette, 2);
            draw_art_box(114, no_art_lbl, p.border, p.dim);
            draw_wifi_off_hint(144);
        } else {
            draw_art_box(88, no_art_lbl, p.border, p.dim);
            draw_wifi_off_hint(118);
        }

        // Bottom caption inside Box Art card: raw ROM header title + CRC32
        fill_rect_in_strip(sy, 215, 179, 138, 1, p.border);
        if (hpx > 0) {
            draw_text_px_in_strip(sy, 212 + (144 - hpx) / 2, 184, info.header_title.c_str(), p.text, hpx + 2);
        }
        if (cpx > 0) {
            draw_text_px_in_strip(sy, 212 + (144 - cpx) / 2, 198, info.crc_text.c_str(), p.accent, cpx + 2);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_rom_cheats(hal::FpgaBus& fpga,
                                     const std::string& rom_title,
                                     size_t enabled_cnt,
                                     size_t ready_cnt,
                                     const std::vector<InGameMenuRow>& rows,
                                     int selected_idx,
                                     int window_start,
                                     int total_override) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const std::string badge = TRF("%u/%u ON",
                                  static_cast<unsigned>(enabled_cnt),
                                  static_cast<unsigned>(ready_cnt));
    const int bpx = std::min(measure_text_px(badge), 16 * 8);

    const char* hdr_txt   = TRW("CHEATS", 24);
    const char* empty_txt = TRW("No cheats found in file.", 40);
    const char* ftr_txt   = TRW("A:Toggle  X:AllOff  START:Play  B:Back", 43);

    constexpr int kVis = 10;
    const bool paged = (total_override >= 0);
    const int total  = paged ? total_override : static_cast<int>(rows.size());
    int scroll_top   = paged ? std::max(0, window_start) : 0;
    if (!paged) {
        if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
        if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);
    }
    const int vis_cnt = paged
                            ? std::min<int>(static_cast<int>(rows.size()), kVis)
                            : std::min<int>(std::max(0, total - scroll_top), kVis);

    std::string vis_labels[kVis];
    int vis_lbl_px[kVis]{};
    int vis_val_px[kVis]{};
    for (int vis = 0; vis < vis_cnt; ++vis) {
        const int idx  = scroll_top + vis;
        const int ridx = paged ? vis : idx;
        const auto& r  = rows[static_cast<size_t>(ridx)];
        const int vpx  = r.value.empty() ? 0 : std::min(measure_text_px(r.value), 120);
        const int vx   = 342 - vpx;
        const int lmax_px = r.value.empty() ? 324 : std::max(80, vx - 24);
        vis_val_px[vis] = vpx;
        vis_lbl_px[vis] = lmax_px;
        if (idx == selected_idx) {
            configure_marquee(r.label, 18, lmax_px, 48 + vis * 16 + 2, p.sel_text, p.sel_dk);
        } else {
            vis_labels[vis] = truncate_text_end_px(r.label, lmax_px);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_px_in_strip(sy, 8, 7, hdr_txt, p.accent, std::max(80, WIDTH - 10 - bpx - 16));
        draw_text_px_in_strip(sy, WIDTH - 10 - bpx, 7, badge.c_str(),
                              enabled_cnt > 0 ? p.wifi_on : p.dim, bpx + 4);

        // ROM Title bar
        fill_rect_in_strip(sy, 10, 25, 340, 17, p.panel);
        fill_rect_in_strip(sy, 10, 25, 3, 17, p.accent2);
        draw_text_in_strip(sy, 18, 29, rom_title.c_str(), p.text, 41);

        if (total <= 0 || vis_cnt <= 0) {
            draw_text_in_strip(sy, 24, 96, empty_txt, p.dim, 40);
        } else {
            for (int vis = 0; vis < vis_cnt; ++vis) {
                const int idx  = scroll_top + vis;
                const int ridx = paged ? vis : idx;
                const int ry   = 48 + vis * 16;
                const bool sel = (idx == selected_idx);
                const auto& r  = rows[static_cast<size_t>(ridx)];

                if (sel) {
                    fill_rect_in_strip(sy, 10, ry - 1, 336, 14, p.sel_dk);
                    fill_rect_in_strip(sy, 10, ry - 1, 3, 14, r.is_accent ? p.sel_good : p.sel_bar);
                }

                const int vpx = vis_val_px[vis];
                const int vx  = 342 - vpx;
                const int lmax_px = vis_lbl_px[vis];

                const uint16_t lcol = sel ? p.sel_text : (r.is_accent ? p.wifi_on : p.dim);
                const uint16_t vcol = sel ? (r.is_accent ? p.sel_good : p.sel_accent)
                                          : (r.is_accent ? p.wifi_on : p.dim);

                if (sel) {
                    draw_text_clipped_in_strip(sy, 18, lmax_px, 18 - active_marquee_offset(),
                                               ry + 2, r.label.c_str(), lcol);
                } else {
                    draw_text_px_in_strip(sy, 18, ry + 2, vis_labels[vis].c_str(), lcol, lmax_px);
                }
                if (vpx > 0) {
                    draw_text_px_in_strip(sy, vx, ry + 2, r.value.c_str(), vcol, vpx + 2);
                }
            }

            // Minimal right-edge scrollbar when list exceeds one page
            if (total > kVis) {
                const int track_y = 48;
                const int track_h = kVis * 16 - 2;
                fill_rect_in_strip(sy, 350, track_y, 3, track_h, p.panel);
                const int thumb_h = std::max(14, (track_h * kVis) / total);
                const int max_top = std::max(1, total - kVis);
                const int thumb_y = track_y + ((track_h - thumb_h) * scroll_top) / max_top;
                fill_rect_in_strip(sy, 350, thumb_y, 3, thumb_h, p.accent);
            }
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_cheat_sources(hal::FpgaBus& fpga,
                                        const std::string& subtitle,
                                        const std::vector<InGameMenuRow>& rows,
                                        int selected_idx,
                                        const std::string& selected_full_name) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    const int total = static_cast<int>(rows.size());
    char count_buf[24];
    if (total > 0) {
        std::snprintf(count_buf, sizeof(count_buf), "%d/%d", selected_idx + 1, total);
    } else {
        std::snprintf(count_buf, sizeof(count_buf), "0");
    }
    const int cpx = measure_text_px(count_buf);

    const char* hdr_txt = TRW("SELECT CHEAT SOURCE", 34);
    const char* ftr_txt = TRW("A:Download  X:Search  L/R:Page  B:Back", 43);

    constexpr int kVis = 8;
    int scroll_top = 0;
    if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
    if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);

    std::string vis_labels[kVis];
    int vis_lbl_px[kVis]{};
    int vis_val_px[kVis]{};
    for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
        const int idx = scroll_top + vis;
        const auto& r = rows[static_cast<size_t>(idx)];
        const int vpx = r.value.empty() ? 0 : std::min(measure_text_px(r.value), 144);
        const int vx  = 342 - vpx;
        const int lmax_px = r.value.empty() ? 324 : std::max(80, vx - 24);
        vis_val_px[vis] = vpx;
        vis_lbl_px[vis] = lmax_px;
        if (idx == selected_idx) {
            configure_marquee(r.label, 18, lmax_px, 46 + vis * 16 + 2, p.sel_text, p.sel_dk);
        } else {
            vis_labels[vis] = truncate_text_end_px(r.label, lmax_px);
        }
    }

    // Split selected_full_name cleanly across up to 2 lines (41 cols = 328 px each, UTF-8 safe)
    std::string line1, line2;
    wrap_two_lines_px(selected_full_name, 41 * 8, line1, line2);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg_dark);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, p.bar_dk);
        draw_header_divider(sy, 21, p.accent, p.accent2);
        draw_text_px_in_strip(sy, 8, 7, hdr_txt, p.accent, std::max(80, WIDTH - 10 - cpx - 16));
        draw_text_px_in_strip(sy, WIDTH - 10 - cpx, 7, count_buf, p.dim, cpx + 4);

        // Context / CRC bar
        fill_rect_in_strip(sy, 10, 25, 340, 17, p.panel);
        fill_rect_in_strip(sy, 10, 25, 3, 17, p.accent2);
        draw_text_in_strip(sy, 18, 29, subtitle.c_str(), p.text, 41);

        for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
            const int idx = scroll_top + vis;
            const int ry  = 46 + vis * 16;
            const bool sel = (idx == selected_idx);
            const auto& r  = rows[static_cast<size_t>(idx)];

            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 1, 336, 14, p.sel_dk);
                fill_rect_in_strip(sy, 10, ry - 1, 3, 14, r.is_accent ? p.sel_good : p.sel_bar);
            }

            const int vpx = vis_val_px[vis];
            const int vx  = 342 - vpx;
            const int lmax_px = vis_lbl_px[vis];

            const uint16_t lcol = sel ? p.sel_text : (r.is_accent ? p.wifi_on : p.dim);
            const uint16_t vcol = sel ? (r.is_accent ? p.sel_good : p.sel_accent)
                                      : (r.is_accent ? p.wifi_on : p.dim);

            if (sel) {
                draw_text_clipped_in_strip(sy, 18, lmax_px, 18 - active_marquee_offset(),
                                           ry + 2, r.label.c_str(), lcol);
            } else {
                draw_text_px_in_strip(sy, 18, ry + 2, vis_labels[vis].c_str(), lcol, lmax_px);
            }
            if (vpx > 0) {
                draw_text_px_in_strip(sy, vx, ry + 2, r.value.c_str(), vcol, vpx + 2);
            }
        }

        if (total > kVis) {
            const int track_y = 46;
            const int track_h = kVis * 16 - 2;
            fill_rect_in_strip(sy, 350, track_y, 3, track_h, p.panel);
            const int thumb_h = std::max(14, (track_h * kVis) / total);
            const int max_top = std::max(1, total - kVis);
            const int thumb_y = track_y + ((track_h - thumb_h) * scroll_top) / max_top;
            fill_rect_in_strip(sy, 350, thumb_y, 3, thumb_h, p.accent);
        }

        // Full selected filename preview box (2 lines so long titles & all tags stay readable)
        fill_rect_in_strip(sy, 10, 179, 340, 34, p.panel);
        fill_rect_in_strip(sy, 10, 179, 3, 34, p.accent);
        if (!line1.empty()) {
            draw_text_in_strip(sy, 18, 184, line1.c_str(), p.text, 41);
        }
        if (!line2.empty()) {
            draw_text_in_strip(sy, 18, 198, line2.c_str(), p.accent, 41);
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_settings(hal::FpgaBus& fpga,
                                   int selected_row,
                                   const SettingsViewState& st) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    std::string status_line;
    const auto sel_item = static_cast<SettingsItem>(selected_row);
    const bool show_dock_bar = (sel_item == SettingsItem::DockScreen || sel_item == SettingsItem::DockSwapAbxy);
    if (show_dock_bar) {
        if (st.docked) {
            status_line = TRF("Dock: v%s (%08lX) Pads:%lu",
                              st.dock_fw.empty() ? "?" : st.dock_fw.c_str(),
                              static_cast<unsigned long>(st.dock_serial),
                              static_cast<unsigned long>(st.dock_gamepads));
        } else {
            status_line = TRW("Dock: Not connected (plug into Dock)", 41);
        }
    } else {
        if (st.wifi_state == net::WifiState::Off) {
            status_line = TRW("Wi-Fi: OFF (0 mA Power Save)", 41);
        } else if (st.wifi_state == net::WifiState::Active) {
            status_line = TRF("Wi-Fi: %s (%s)", st.ssid.c_str(), st.ip.c_str());
        } else if (!st.ssid.empty() && st.wifi_parked) {
            status_line = TRF("Wi-Fi: Parked/Idle (%s)", st.ssid.c_str());
        } else if (!st.ssid.empty()) {
            status_line = TRF("Wi-Fi: Connecting to %s...", st.ssid.c_str());
        } else {
            status_line = TRW("Wi-Fi: Idle (Not configured)", 41);
        }
    }

    const std::string hdr_txt = TRF("GEM OS v%s - SETTINGS", GEM_OS_VERSION);
    const char* ftr_txt = TRW("L/R:Adjust  A:Select  SEL:Shot  B:Back", 43);

    constexpr int kTotalRows   = static_cast<int>(SettingsItem::Count);
    constexpr int kVisibleRows = 11;
    int scroll_top = 0;
    if (selected_row >= kVisibleRows) scroll_top = selected_row - kVisibleRows + 1;
    if (scroll_top > kTotalRows - kVisibleRows) scroll_top = kTotalRows - kVisibleRows;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt.c_str(), p.text, 40);

        for (int vis = 0; vis < kVisibleRows && (scroll_top + vis) < kTotalRows; ++vis) {
            int row = scroll_top + vis;
            int ry  = 26 + vis * 15;
            draw_settings_row_in_strip(sy, ry, static_cast<SettingsItem>(row), row == selected_row, st);
        }

        fill_rect_in_strip(sy, 10, 196, 340, 20, p.bar);
        fill_rect_in_strip(sy, 10, 196, 340, 1, p.border);
        draw_text_in_strip(sy, 18, 202, status_line.c_str(), show_dock_bar && st.docked ? p.accent : p.dim, 41);

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_wifi_scan(hal::FpgaBus& fpga,
                                    const std::vector<net::WifiNetwork>& networks,
                                    int selected_idx,
                                    const std::string& status_line) {
    if (!ensure_strip()) return;
    const auto& p = pal();
    constexpr int MAX_ROWS = 11;
    const int total = static_cast<int>(networks.size());
    int start = 0;
    if (selected_idx >= MAX_ROWS) start = selected_idx - MAX_ROWS + 1;

    std::string vis_ssids[MAX_ROWS];
    for (int i = 0; i < MAX_ROWS && (start + i) < total; ++i) {
        const int idx = start + i;
        if (idx == selected_idx) {
            configure_marquee(networks[idx].ssid, 14, 30 * 8, 30 + i * 16, p.sel_text, p.sel);
        } else {
            vis_ssids[i] = format_truncated_end(networks[idx].ssid, 30);
        }
    }

    const char* hdr_txt = TRW("SELECT WI-FI NETWORK", 40);
    const char* ftr_txt = TRW("A:Connect  START:Rescan  B:Back", 43);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, p.bg);
        draw_header_bar(sy, hdr_txt, p.text, 40);

        if (networks.empty()) {
            draw_text_in_strip(sy, 16, 60, status_line.c_str(), p.dim, 41);
        } else {
            for (int i = 0; i < MAX_ROWS && (start + i) < total; ++i) {
                const int idx = start + i;
                const int y = 30 + i * 16;
                const bool sel = (idx == selected_idx);
                if (sel) {
                    fill_rect_in_strip(sy, 8, y - 2, 344, 14, p.sel);
                    draw_text_clipped_in_strip(sy, 14, 30 * 8, 14 - active_marquee_offset(),
                                               y, networks[idx].ssid.c_str(), p.sel_text);
                } else {
                    draw_text_in_strip(sy, 14, y, vis_ssids[i].c_str(), p.text, 30);
                }
                char meta[16];
                std::snprintf(meta, sizeof(meta), "%s %ddBm", networks[idx].secured ? "*" : " ", networks[idx].rssi);
                draw_text_in_strip(sy, 272, y, meta, sel ? p.sel_dim : p.dim, 10);
            }
        }

        draw_footer_bar(sy, ftr_txt);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_osk(hal::FpgaBus& fpga,
                              const std::string& title,
                              const std::string& input_text,
                              int row,
                              int col,
                              bool shift,
                              const std::string& submit_label,
                              bool mono_2bit,
                              bool mask_input) {
    if (!ensure_strip()) return;
    const auto& p = pal();

    static const char* ROWS_LOWER[4] = {
        "1234567890-=",
        "qwertyuiop[]",
        "asdfghjkl;'\\",
        "zxcvbnm,./_ "
    };
    static const char* ROWS_UPPER[4] = {
        "!@#$%^&*()_+",
        "QWERTYUIOP{}",
        "ASDFGHJKL:\"|",
        "ZXCVBNM<>?~ "
    };
    const char** keys = shift ? ROWS_UPPER : ROWS_LOWER;

    std::string disp_input = input_text;
    if (mask_input && disp_input.size() > 1) {
        std::fill(disp_input.begin(), disp_input.end() - 1, '*');
    }
    const std::string shown = truncate_path_tail_px(disp_input + "_", 39 * 8, /*add_ellipsis=*/false);
    const char* sub_txt = submit_label.empty()
                              ? TRW("Done", 12)
                              : (submit_label == "Connect" ? TRW("Connect", 12) : TR(submit_label.c_str()));
    const std::string footer = TRF("A:Type B:Bksp Y:Cancel START:%s", sub_txt);

    const char* acts[4] = {
        shift ? TRW("SHIFT*", 9) : TRW("SHIFT", 9),
        TRW("BKSP", 9),
        TRW("SPACE", 9),
        TRW("DONE", 9)
    };
    int act_px[4];
    for (int a = 0; a < 4; ++a) {
        act_px[a] = std::min(measure_text_px(acts[a]), 72);
    }

    const uint16_t c_bg     = mono_2bit ? osd_theme::BLACK : p.bg;
    const uint16_t c_bar    = mono_2bit ? osd_theme::BLACK : p.bar;
    const uint16_t c_border = mono_2bit ? osd_theme::GRAY  : p.border;
    const uint16_t c_key    = mono_2bit ? osd_theme::GRAY  : p.key;
    const uint16_t c_sel    = mono_2bit ? osd_theme::WHITE : p.sel;
    const uint16_t c_txt    = mono_2bit ? osd_theme::WHITE : p.text;
    const uint16_t c_seltxt = mono_2bit ? osd_theme::BLACK : p.sel_text;
    const uint16_t c_dim    = mono_2bit ? osd_theme::GRAY  : p.dim;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, c_bg);
        if (mono_2bit) {
            fill_rect_in_strip(sy, 0, 0, WIDTH, 21, osd_theme::BLACK);
            fill_rect_in_strip(sy, 0, 21, WIDTH, 1, osd_theme::WHITE);
            draw_text_in_strip(sy, 8, 7, title.c_str(), osd_theme::WHITE, 42);
        } else {
            draw_header_bar(sy, title.c_str(), p.text, 42);
        }

        fill_rect_in_strip(sy, 10, 30, 340, 22, c_bar);
        fill_rect_in_strip(sy, 10, 30, 340, 1, c_border);
        fill_rect_in_strip(sy, 10, 51, 340, 1, c_border);
        if (mono_2bit) {
            fill_rect_in_strip(sy, 10, 30, 1, 22, osd_theme::GRAY);
            fill_rect_in_strip(sy, 349, 30, 1, 22, osd_theme::GRAY);
        }
        draw_text_in_strip(sy, 16, 37, shown.c_str(), c_txt, 39);

        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 12; ++c) {
                int kx = 12 + c * 28;
                int ky = 62 + r * 28;
                bool is_sel = (row == r && col == c);
                fill_rect_in_strip(sy, kx, ky, 24, 22, is_sel ? c_sel : c_key);
                char ch[2] = { keys[r][c], '\0' };
                draw_text_in_strip(sy, kx + 8, ky + 7, ch, is_sel ? c_seltxt : c_txt, 1);
            }
        }

        for (int a = 0; a < 4; ++a) {
            int ax = 12 + a * 85;
            int ay = 178;
            bool is_sel = (row == 4 && col == a);
            fill_rect_in_strip(sy, ax, ay, 78, 22, is_sel ? c_sel : c_key);
            draw_text_px_in_strip(sy, ax + (78 - act_px[a]) / 2, ay + 7, acts[a],
                                  is_sel ? c_seltxt : c_txt, 74);
        }

        if (mono_2bit) {
            fill_rect_in_strip(sy, 0, 218, WIDTH, 22, osd_theme::BLACK);
            fill_rect_in_strip(sy, 0, 218, WIDTH, 1, osd_theme::GRAY);
            draw_text_in_strip(sy, 8, 225, footer.c_str(), c_dim, 43);
            draw_overlays_in_strip(sy, /*mono_2bit=*/true);
        } else {
            draw_footer_bar(sy, footer.c_str());
            draw_overlays_in_strip(sy);
        }
        flush_strip(fpga, sy, !mono_2bit);
    }
}

} // namespace gamebub::ui
