#include "ui/menu_renderer.hpp"
#include "ui/splash_art.hpp"
#include "ui/font8x8.hpp"
#include "core/heatshrink.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"
#include "net/scraper.hpp"
#include "version.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <png.h>

namespace gamebub::ui {

using namespace gamebub::rev4;

static constexpr const char* TAG = "menu_renderer";

namespace theme {
    constexpr uint16_t BG      = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t BG_DARK = rgb888_to_argb1555(10, 13, 22);
    constexpr uint16_t BAR     = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t BAR_DK  = rgb888_to_argb1555(18, 24, 40);
    constexpr uint16_t KEY     = rgb888_to_argb1555(34, 42, 62);
    constexpr uint16_t SEL     = rgb888_to_argb1555(48, 108, 214);
    constexpr uint16_t SEL_DK  = rgb888_to_argb1555(30, 58, 110);
    constexpr uint16_t PANEL   = rgb888_to_argb1555(16, 21, 36);
    constexpr uint16_t BORDER  = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t TRACK   = rgb888_to_argb1555(44, 52, 72);
    constexpr uint16_t TRACK_D = rgb888_to_argb1555(24, 32, 52);
    constexpr uint16_t FILL    = rgb888_to_argb1555(72, 220, 128);
    constexpr uint16_t TEXT    = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t DIM     = rgb888_to_argb1555(145, 155, 175);
    constexpr uint16_t ACCENT  = rgb888_to_argb1555(0, 216, 255);
    constexpr uint16_t ACCENT2 = rgb888_to_argb1555(255, 46, 151);
    constexpr uint16_t WARN    = rgb888_to_argb1555(255, 110, 90);
    constexpr uint16_t AMBER   = rgb888_to_argb1555(255, 202, 74);
    constexpr uint16_t GREEN   = rgb888_to_argb1555(72, 220, 128);
    constexpr uint16_t GB      = rgb888_to_argb1555(120, 216, 132);
    constexpr uint16_t GBC     = rgb888_to_argb1555(214, 112, 255);
    constexpr uint16_t MD      = rgb888_to_argb1555(96, 176, 255);
    constexpr uint16_t WIFI_ON = rgb888_to_argb1555(64, 228, 144);
    constexpr uint16_t WIFI_OF = rgb888_to_argb1555(100, 110, 132);
} // namespace theme

// Game core FPGA bitstreams (gba.bit, gameboy.bit, external cores) compile HandheldTop
// with overlayFullDepth = false, packing the overlay framebuffer into 2 bits per pixel
// keyed solely off R[7:6] (a=0 -> transparent, R 0..63 -> black, R 64..191 -> gray,
// R 192..255 -> white). Blue/cyan colors with R < 64 (ACCENT, SEL, BORDER, TRACK) would
// collapse to black on black, so in-game overlays map GemOS's dark theme onto these
// three hardware levels (which are also GemOS's own BG_DARK / DIM / TEXT neutrals).
namespace osd_theme {
    constexpr uint16_t TRANS = 0x0000;
    constexpr uint16_t BLACK = theme::BG_DARK; // R=10  -> #000000
    constexpr uint16_t GRAY  = theme::DIM;     // R=145 -> #808080
    constexpr uint16_t WHITE = theme::TEXT;    // R=236 -> #FFFFFF
} // namespace osd_theme

MenuRenderer::~MenuRenderer() {
    if (cap_fp_) end_screenshot();
    if (strip_) {
        heap_caps_free(strip_);
        strip_ = nullptr;
    }
}

bool MenuRenderer::init() {
    if (strip_) return true;
    strip_ = static_cast<uint16_t*>(
        heap_caps_calloc(static_cast<size_t>(WIDTH) * STRIP_H, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    return strip_ != nullptr;
}

bool MenuRenderer::begin_screenshot(const std::string& path) {
    if (cap_fp_ || path.empty()) return false;

    cap_final_path_ = path;
    cap_tmp_path_   = path + ".tmp";
    cap_fp_ = std::fopen(cap_tmp_path_.c_str(), "wb");
    if (!cap_fp_) return false;

    cap_row_rgb_ = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(WIDTH) * 3));
    if (!cap_row_rgb_) {
        std::fclose(cap_fp_);
        cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) {
        std::free(cap_row_rgb_); cap_row_rgb_ = nullptr;
        std::fclose(cap_fp_);    cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        std::free(cap_row_rgb_); cap_row_rgb_ = nullptr;
        std::fclose(cap_fp_);    cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::free(cap_row_rgb_); cap_row_rgb_ = nullptr;
        std::fclose(cap_fp_);    cap_fp_ = nullptr;
        std::remove(cap_tmp_path_.c_str());
        return false;
    }

    png_init_io(png, cap_fp_);
    // Low-memory zlib settings (~12 KB temporary heap) safe for 512 KB internal SRAM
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
    if (!cap_fp_) return false;
    auto png  = static_cast<png_structp>(cap_png_);
    auto info = static_cast<png_infop>(cap_info_);

    if (cap_ok_ && png && info) {
        if (setjmp(png_jmpbuf(png))) {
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
            std::remove(cap_tmp_path_.c_str());
            return false;
        }
        ESP_LOGI(TAG, "Saved menu screenshot: %s", cap_final_path_.c_str());
        return true;
    }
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

void MenuRenderer::draw_char_in_strip(int strip_y, int x, int y, char c, uint16_t fg) {
    if (c < 32 || c > 126) c = '?';
    if (y + 8 <= strip_y || y >= strip_y + static_cast<int>(STRIP_H)) return;
    const uint8_t* glyph = FONT_8X8[c - 32];
    for (int row = 0; row < 8; ++row) {
        int py = y + row;
        if (py < strip_y || py >= strip_y + static_cast<int>(STRIP_H)) continue;
        uint8_t bits = glyph[row];
        uint16_t* dst = strip_ + (py - strip_y) * WIDTH;
        for (int col = 0; col < 8; ++col) {
            if (bits & (1u << col)) {
                int px = x + col;
                if (px >= 0 && px < WIDTH) dst[px] = fg;
            }
        }
    }
}

void MenuRenderer::draw_text_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg, int max_chars) {
    for (int i = 0; text[i] && i < max_chars; ++i) draw_char_in_strip(strip_y, x + i * 8, y, text[i], fg);
}

static std::string format_truncated_end(const std::string& text, int max_chars) {
    if (max_chars <= 0) return {};
    if (static_cast<int>(text.size()) <= max_chars) return text;
    if (max_chars <= 3) return text.substr(0, static_cast<size_t>(max_chars));
    return text.substr(0, static_cast<size_t>(max_chars - 2)) + "..";
}

// Preserves the leading title prefix AND trailing disk/system tag + extension (e.g. "Aladdin (1994)..(Disk 2 of 3).adf")
static std::string format_truncated_middle(const std::string& text, int max_chars) {
    if (max_chars <= 0) return {};
    if (static_cast<int>(text.size()) <= max_chars) return text;
    if (max_chars <= 6) return format_truncated_end(text, max_chars);
    const int avail    = max_chars - 2;
    const int tail_len = std::clamp((avail * 55 + 50) / 100, 4, avail - 3);
    const int head_len = avail - tail_len;
    return text.substr(0, static_cast<size_t>(head_len)) + ".." +
           text.substr(text.size() - static_cast<size_t>(tail_len));
}

void MenuRenderer::draw_text_clipped_in_strip(int strip_y, int clip_x, int clip_w,
                                              int text_x, int y, const char* text, uint16_t fg) {
    if (!text || clip_w <= 0) return;
    if (y + 8 <= strip_y || y >= strip_y + static_cast<int>(STRIP_H)) return;
    const int x_min = std::max(0, clip_x);
    const int x_max = std::min<int>(WIDTH, clip_x + clip_w);
    if (x_min >= x_max) return;

    for (int i = 0; text[i]; ++i) {
        const int gx = text_x + i * 8;
        if (gx >= x_max) break;
        if (gx + 8 <= x_min) continue;
        char c = text[i];
        if (c < 32 || c > 126) c = '?';
        const uint8_t* glyph = FONT_8X8[c - 32];
        for (int row = 0; row < 8; ++row) {
            const int py = y + row;
            if (py < strip_y || py >= strip_y + static_cast<int>(STRIP_H)) continue;
            const uint8_t bits = glyph[row];
            if (!bits) continue;
            uint16_t* dst = strip_ + (py - strip_y) * WIDTH;
            for (int col = 0; col < 8; ++col) {
                if (bits & (1u << col)) {
                    const int px = gx + col;
                    if (px >= x_min && px < x_max) dst[px] = fg;
                }
            }
        }
    }
}

void MenuRenderer::configure_marquee(const std::string& text, int clip_x, int clip_w,
                                     int y, uint16_t fg, uint16_t bg) {
    if (cap_fp_) return; // Never perturb live marquee state during screenshot capture
    marquee_frame_armed_ = true;

    // Enforce even pixel alignment for 4-byte DMA-aligned partial scanline writes
    clip_x = std::clamp(clip_x & ~1, 0, static_cast<int>(WIDTH) - 2);
    clip_w = std::clamp(clip_w & ~1, 0, static_cast<int>(WIDTH) - clip_x);

    const int text_px = static_cast<int>(text.size()) * 8;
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
    if (!strip_ || cap_fp_ || !m.active || m.clip_w <= 0) return;
    if (m.clip_x < 0 || m.clip_x + m.clip_w > WIDTH || m.y < 0 || m.y + 8 > HEIGHT) return;

    const int w = m.clip_w;
    for (int i = 0; i < 8 * w; ++i) strip_[i] = m.bg;

    const char* text = m.text.c_str();
    const int text_x = -m.offset_px;
    for (int ci = 0; text[ci]; ++ci) {
        const int gx = text_x + ci * 8;
        if (gx >= w) break;
        if (gx + 8 <= 0) continue;
        char c = text[ci];
        if (c < 32 || c > 126) c = '?';
        const uint8_t* glyph = FONT_8X8[c - 32];
        for (int row = 0; row < 8; ++row) {
            const uint8_t bits = glyph[row];
            if (!bits) continue;
            uint16_t* dst = strip_ + static_cast<size_t>(row) * w;
            for (int col = 0; col < 8; ++col) {
                if (bits & (1u << col)) {
                    const int px = gx + col;
                    if (px >= 0 && px < w) dst[px] = m.fg;
                }
            }
        }
    }

    for (int row = 0; row < 8; ++row) {
        const uint32_t off = (static_cast<uint32_t>(m.y + row) * WIDTH +
                              static_cast<uint32_t>(m.clip_x)) * sizeof(uint16_t);
        fpga.write_overlay(off, {strip_ + static_cast<size_t>(row) * w, static_cast<size_t>(w)});
    }
}

bool MenuRenderer::tick_marquee(hal::FpgaBus& fpga, int64_t now_us) {
    auto& m = marquee_;
    if (!strip_ || cap_fp_ || !m.active || m.finished) return false;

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
    static constexpr int64_t kStepUs      = 45'000; // ~44 px/sec (2 px per 45 ms)
    static constexpr int     kStepPx      = 2;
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
        paint_marquee_box(fpga);
        return true;
    }
    return false;
}

void MenuRenderer::draw_header_bar(int strip_y, const char* title, uint16_t title_col, int max_chars) {
    fill_rect_in_strip(strip_y, 0, 0, WIDTH, 22, theme::BAR);
    fill_rect_in_strip(strip_y, 0, 22, WIDTH, 1, theme::BORDER);
    draw_text_in_strip(strip_y, 8, 7, title, title_col, max_chars);
}

void MenuRenderer::draw_footer_bar(int strip_y, const char* hint, int max_chars) {
    fill_rect_in_strip(strip_y, 0, 220, WIDTH, 20, theme::BAR);
    fill_rect_in_strip(strip_y, 0, 219, WIDTH, 1, theme::BORDER);
    draw_text_in_strip(strip_y, 8, 226, hint, theme::DIM, max_chars);
}

void MenuRenderer::draw_meter_osd_in_strip(int strip_y, const char* prefix, int pct, bool warn_zero, bool mono_2bit) {
    constexpr int OSD_Y = 8;
    constexpr int OSD_H = 24;
    constexpr int OSD_X = 90;
    constexpr int OSD_W = 180;
    if (strip_y >= OSD_Y + OSD_H || strip_y + STRIP_H <= OSD_Y) return;

    pct = std::clamp(pct, 0, 100);
    const uint16_t col_bg     = mono_2bit ? osd_theme::BLACK : theme::BAR_DK;
    const uint16_t col_border = mono_2bit ? osd_theme::WHITE : theme::ACCENT;
    const uint16_t col_text   = mono_2bit ? osd_theme::WHITE : theme::TEXT;
    const uint16_t col_track  = mono_2bit ? osd_theme::GRAY  : theme::TRACK;
    const uint16_t col_fill   = mono_2bit ? osd_theme::WHITE
                                          : ((warn_zero && pct == 0) ? theme::WARN : theme::FILL);

    char label[24];
    std::snprintf(label, sizeof(label), "%s %3d%%", prefix, pct);

    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, OSD_H, col_bg);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, 1, col_border);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y + OSD_H - 1, OSD_W, 1, col_border);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, 1, OSD_H, col_border);
    fill_rect_in_strip(strip_y, OSD_X + OSD_W - 1, OSD_Y, 1, OSD_H, col_border);

    draw_text_in_strip(strip_y, OSD_X + 8, OSD_Y + 8, label, col_text, 9);

    int bar_x = OSD_X + 82;
    int bar_y = OSD_Y + 8;
    int bar_w = 88;
    int bar_h = 8;
    int fill_w = (pct * bar_w) / 100;
    fill_rect_in_strip(strip_y, bar_x, bar_y, bar_w, bar_h, col_track);
    if (fill_w > 0) {
        fill_rect_in_strip(strip_y, bar_x, bar_y, fill_w, bar_h, col_fill);
    }
}

void MenuRenderer::draw_volume_osd_in_strip(int strip_y, uint8_t volume, bool headphones, bool mono_2bit) {
    int pct = (static_cast<int>(volume) * 100 + 127) / 255;
    draw_meter_osd_in_strip(strip_y, headphones ? "HP " : "VOL", pct, true, mono_2bit);
}

void MenuRenderer::draw_brightness_osd_in_strip(int strip_y, float brightness, bool mono_2bit) {
    int pct = static_cast<int>(std::clamp(brightness, 0.0f, 1.0f) * 100.0f + 0.5f);
    draw_meter_osd_in_strip(strip_y, "BRI", pct, false, mono_2bit);
}

void MenuRenderer::draw_toast_in_strip(int strip_y, bool mono_2bit) {
    if (!toast_visible_ || toast_msg_.empty()) return;
    constexpr int TOAST_Y = 188;
    constexpr int TOAST_H = 22;
    if (strip_y >= TOAST_Y + TOAST_H || strip_y + STRIP_H <= TOAST_Y) return;

    int chars = std::min<int>(static_cast<int>(toast_msg_.size()), 38);
    int w = chars * 8 + 20;
    int x = (WIDTH - w) / 2;

    const uint16_t col_bg     = mono_2bit ? osd_theme::BLACK : theme::BAR_DK;
    const uint16_t col_border = mono_2bit ? osd_theme::WHITE : theme::ACCENT;
    const uint16_t col_text   = mono_2bit ? osd_theme::WHITE : theme::TEXT;

    fill_rect_in_strip(strip_y, x, TOAST_Y, w, TOAST_H, col_bg);
    fill_rect_in_strip(strip_y, x, TOAST_Y, w, 1, col_border);
    fill_rect_in_strip(strip_y, x, TOAST_Y + TOAST_H - 1, w, 1, col_border);
    fill_rect_in_strip(strip_y, x, TOAST_Y, 1, TOAST_H, col_border);
    fill_rect_in_strip(strip_y, x + w - 1, TOAST_Y, 1, TOAST_H, col_border);
    draw_text_in_strip(strip_y, x + 10, TOAST_Y + 7, toast_msg_.c_str(), col_text, chars);
}

void MenuRenderer::draw_overlays_in_strip(int strip_y, bool mono_2bit) {
    if (is_capturing_screenshot()) return;
    if (osd_visible_) {
        if (osd_is_bri_) draw_brightness_osd_in_strip(strip_y, osd_bri_, mono_2bit);
        else             draw_volume_osd_in_strip(strip_y, osd_volume_, osd_hp_, mono_2bit);
    }
    if (toast_visible_) draw_toast_in_strip(strip_y, mono_2bit);
}

void MenuRenderer::flush_strip(hal::FpgaBus& fpga, int sy) {
    if (cap_fp_) {
        if (cap_ok_ && cap_png_ && cap_row_rgb_) {
            auto png = static_cast<png_structp>(cap_png_);
            if (setjmp(png_jmpbuf(png))) {
                cap_ok_ = false;
            } else {
                for (int row = 0; row < STRIP_H && (sy + row) < HEIGHT; ++row) {
                    const uint16_t* src = strip_ + static_cast<size_t>(row) * WIDTH;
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

    if (sy == 0) {
        if (!marquee_frame_armed_) {
            marquee_.active   = false;
            marquee_.finished = false;
        }
        marquee_frame_armed_ = false;
    }

    const int rows = std::min<int>(STRIP_H, static_cast<int>(HEIGHT) - sy);
    if (rows <= 0) return;
    const uint32_t off = static_cast<uint32_t>(sy) * WIDTH * sizeof(uint16_t);
    fpga.write_overlay(off, {strip_, static_cast<size_t>(rows) * WIDTH});
}

void MenuRenderer::render_volume_osd_ingame(hal::FpgaBus& fpga, uint8_t volume, bool headphones, bool clear_transparent) {
    if (!strip_) return;
    for (int sy = 0; sy < 32; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        if (!clear_transparent) {
            draw_volume_osd_in_strip(sy, volume, headphones, /*mono_2bit=*/true);
        }
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_brightness_osd_ingame(hal::FpgaBus& fpga, float brightness, bool clear_transparent) {
    if (!strip_) return;
    for (int sy = 0; sy < 32; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        if (!clear_transparent) {
            draw_brightness_osd_in_strip(sy, brightness, /*mono_2bit=*/true);
        }
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_toast_ingame(hal::FpgaBus& fpga, bool clear_transparent) {
    if (!strip_) return;
    for (int sy = 176; sy < 224; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        if (!clear_transparent) {
            draw_toast_in_strip(sy, /*mono_2bit=*/true);
        }
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::clear_perf_osd_ingame(hal::FpgaBus& fpga) {
    if (!strip_ || last_hud_y0_ < 0 || last_hud_y1_ <= last_hud_y0_) return;
    for (int sy = last_hud_y0_; sy < last_hud_y1_; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
        if (osd_visible_ && sy < 32) {
            if (osd_is_bri_) draw_brightness_osd_in_strip(sy, osd_bri_, true);
            else             draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_, true);
        }
        flush_strip(fpga, sy);
    }
    last_hud_y0_ = -1;
    last_hud_y1_ = -1;
}

void MenuRenderer::render_perf_osd_ingame(hal::FpgaBus& fpga,
                                          const PerfOsdConfig& cfg,
                                          const PerfOsdSnapshot& snap) {
    if (!strip_) return;
    if (!cfg.enabled || cfg.metrics == 0) {
        clear_perf_osd_ingame(fpga);
        return;
    }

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

    int max_chars = 0;
    for (const auto& l : lines) max_chars = std::max(max_chars, static_cast<int>(l.size()));

    const bool is_box  = (cfg.style == PerfOsdStyle::CompactBox);
    const bool is_text = (cfg.style == PerfOsdStyle::TextOnly);
    const int pad_x = is_text ? 2 : 5;
    const int pad_y = is_text ? 2 : 3;
    const int line_h = is_box ? 10 : 8;
    const int box_w = std::min<int>(WIDTH - 8, max_chars * 8 + pad_x * 2);
    const int box_h = static_cast<int>(lines.size()) * line_h + pad_y * 2 - (is_box ? 2 : 0);

    const bool is_right  = (cfg.position == PerfOsdPosition::TopRight || cfg.position == PerfOsdPosition::BottomRight);
    const bool is_bottom = (cfg.position == PerfOsdPosition::BottomLeft || cfg.position == PerfOsdPosition::BottomRight);

    const int box_x = is_right ? (WIDTH - 4 - box_w) : 4;
    const int box_y = is_bottom ? (HEIGHT - 4 - box_h) : 4;

    // Align strip range to 16-row FPGA overlay strips
    const int new_y0 = (box_y / STRIP_H) * STRIP_H;
    const int new_y1 = std::min<int>(HEIGHT, ((box_y + box_h + STRIP_H - 1) / STRIP_H) * STRIP_H);

    // Clear any previously-occupied strips that are no longer part of the new HUD bounds
    if (last_hud_y0_ >= 0 && last_hud_y1_ > last_hud_y0_) {
        for (int sy = last_hud_y0_; sy < last_hud_y1_; sy += STRIP_H) {
            if (sy >= new_y0 && sy < new_y1) continue;
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, osd_theme::TRANS);
            if (osd_visible_ && sy < 32) {
                if (osd_is_bri_) draw_brightness_osd_in_strip(sy, osd_bri_, true);
                else             draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_, true);
            }
            flush_strip(fpga, sy);
        }
    }

    for (int sy = new_y0; sy < new_y1; sy += STRIP_H) {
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
            draw_text_in_strip(sy, box_x + pad_x, ty, lines[i].c_str(), osd_theme::WHITE, max_chars);
        }

        // Preserve Volume / Brightness OSD if currently showing in the top strips
        if (osd_visible_ && sy < 32) {
            if (osd_is_bri_) draw_brightness_osd_in_strip(sy, osd_bri_, true);
            else             draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_, true);
        }
        flush_strip(fpga, sy);
    }

    last_hud_y0_ = new_y0;
    last_hud_y1_ = new_y1;
}

void MenuRenderer::render_splash(hal::FpgaBus& fpga) {
    if (!strip_) return;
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
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_about(hal::FpgaBus& fpga, int scroll_offset, int& out_max_scroll) {
    if (!strip_) return;
    struct AboutLine { const char* text; uint16_t col; };
    static constexpr AboutLine kLines[] = {
        { "GEM OS v" GEM_OS_VERSION,                    theme::ACCENT },
        { "Community Firmware for Game Bub (Rev 4)",    theme::TEXT },
        { "Target: ESP32-S3 + Xilinx XC7A35T FPGA",     theme::DIM },
        { "",                                           theme::DIM },
        { "CREDITS",                                    theme::GREEN },
        { "Created by the Game Bub Community",          theme::TEXT },
        { "Co-developed with Gemini (Google)",          theme::TEXT },
        { "",                                           theme::DIM },
        { "STOCK HARDWARE & FIRMWARE ATTRIBUTION",      theme::GREEN },
        { "Game Bub Open-Source FPGA Handheld",         theme::TEXT },
        { "by Eli Lipsitz (github.com/elipsitz/gamebub)", theme::DIM },
        { "Hardware bring-up, FPGA bus, GB/GBA cores",  theme::DIM },
        { "",                                           theme::DIM },
        { "LIBRARIES & LICENSES",                       theme::GREEN },
        { "SameBoy Boot ROMs & Cult-of-GBA-BIOS - MIT", theme::DIM },
        { "ESP-IDF (Espressif Systems) - Apache-2.0",   theme::DIM },
        { "Heatshrink (Scott Vokes) - ISC License",     theme::DIM },
        { "GEM OS Release License: GPL-3.0-or-later",   theme::TEXT },
    };
    constexpr int kTotalLines = static_cast<int>(sizeof(kLines) / sizeof(kLines[0]));
    constexpr int kVisible    = 13;
    out_max_scroll = (kTotalLines > kVisible) ? (kTotalLines - kVisible) : 0;
    int start = std::clamp(scroll_offset, 0, out_max_scroll);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "ABOUT & CREDITS", theme::ACCENT, 24);

        for (int i = 0; i < kVisible && (start + i) < kTotalLines; ++i) {
            int ry = 28 + i * 14;
            draw_text_in_strip(sy, 12, ry, kLines[start + i].text, kLines[start + i].col, 42);
        }

        draw_footer_bar(sy, "U/D:Scroll  SEL:Shot  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_diagnostics_warning(hal::FpgaBus& fpga) {
    if (!strip_) return;

    constexpr uint16_t COL_WARN_BG = rgb888_to_argb1555(54, 24, 24);
    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "SYSTEM DIAGNOSTICS - NOTICE", theme::AMBER, 34);

        fill_rect_in_strip(sy, 16, 40, 328, 126, COL_WARN_BG);
        fill_rect_in_strip(sy, 16, 40, 328, 2, theme::WARN);
        fill_rect_in_strip(sy, 16, 165, 328, 1, theme::WARN);
        fill_rect_in_strip(sy, 16, 40, 1, 126, theme::WARN);
        fill_rect_in_strip(sy, 343, 40, 1, 126, theme::WARN);

        draw_text_in_strip(sy, 28,  52, "ADVANCED HARDWARE TELEMETRY MENU", theme::AMBER, 38);
        draw_text_in_strip(sy, 28,  72, "Displays live SRAM, CPU load,", theme::TEXT, 38);
        draw_text_in_strip(sy, 28,  86, "battery voltage, power draw,", theme::TEXT, 38);
        draw_text_in_strip(sy, 28, 100, "uptime, Wi-Fi IP, and USB JTAG.", theme::TEXT, 38);
        draw_text_in_strip(sy, 28, 124, "Intended for troubleshooting and", theme::DIM, 38);
        draw_text_in_strip(sy, 28, 138, "hardware performance monitoring.", theme::DIM, 38);

        draw_text_in_strip(sy, 56, 180, "Proceed to System Diagnostics?", theme::ACCENT, 34);

        draw_footer_bar(sy, "A:Continue  B:Cancel");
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
    if (!strip_) return;

    char l_sram[48], l_smin[48], l_lrg[48], l_cpu[48], l_batt[48], l_pwr[48], l_up[48], l_wifi[48], l_dock[48], l_usb[48], l_bld[48];
    std::snprintf(l_sram, sizeof(l_sram), "SRAM Free : %u / %u KB",
                  static_cast<unsigned>(sram_free / 1024), static_cast<unsigned>(sram_total / 1024));
    std::snprintf(l_smin, sizeof(l_smin), "SRAM Min  : %u KB",
                  static_cast<unsigned>(sram_min / 1024));
    std::snprintf(l_lrg,  sizeof(l_lrg),  "LargestBlk: %u KB",
                  static_cast<unsigned>(sram_largest / 1024));

    if (cpu0_pct >= 0 && cpu1_pct >= 0) {
        std::snprintf(l_cpu, sizeof(l_cpu), "CPU Load  : C0 %2d%%  C1 %2d%%",
                      std::clamp(cpu0_pct, 0, 100), std::clamp(cpu1_pct, 0, 100));
    } else {
        std::snprintf(l_cpu, sizeof(l_cpu), "CPU Load  : Sampling...");
    }

    const bool temp_valid = (batt_temp_c >= -30.0f && batt_temp_c <= 110.0f);
    const bool batt_hot   = ((batt_flags & (1u << 15)) != 0) || (temp_valid && batt_temp_c >= 55.0f);
    const bool batt_full  = ((batt_flags & (1u << 9)) != 0);
    const uint16_t batt_col = batt_hot ? theme::WARN : theme::TEXT;

    if (batt_pct >= 0) {
        const char* st_tag = batt_hot      ? "HOT!"
                           : batt_charging ? "CHG"
                           : batt_full     ? "FULL"
                                           : "DIS";
        if (temp_valid) {
            std::snprintf(l_batt, sizeof(l_batt), "Battery   : %d%% %.2fV %.1fC %s",
                          std::clamp(batt_pct, 0, 100), batt_volts, batt_temp_c, st_tag);
        } else {
            std::snprintf(l_batt, sizeof(l_batt), "Battery   : %d%% (%.2fV) %s",
                          std::clamp(batt_pct, 0, 100), batt_volts, st_tag);
        }
        int mw = static_cast<int>(batt_volts * static_cast<float>(batt_ma));
        std::snprintf(l_pwr, sizeof(l_pwr), "Power Draw: %+d mA (%+d mW)", batt_ma, mw);
    } else {
        std::snprintf(l_batt, sizeof(l_batt), "Battery   : N/A");
        std::snprintf(l_pwr,  sizeof(l_pwr),  "Power Draw: N/A");
    }

    unsigned hrs  = uptime_sec / 3600u;
    unsigned mins = (uptime_sec % 3600u) / 60u;
    unsigned secs = uptime_sec % 60u;
    std::snprintf(l_up,   sizeof(l_up),   "Uptime    : %02u:%02u:%02u", hrs, mins, secs);
    std::snprintf(l_wifi, sizeof(l_wifi), "Wi-Fi IP  : %s",
                  wifi_ip.empty() ? "Disconnected" : wifi_ip.c_str());
    std::snprintf(l_dock, sizeof(l_dock), "Dock      : %s",
                  dock_status.empty() ? "Not docked" : dock_status.c_str());
    std::snprintf(l_usb,  sizeof(l_usb),  "USB Mode  : %s",
                  usb_jtag_mode ? "Serial/JTAG (No Dock)" : "Dock+Serial (Auto)");
    std::snprintf(l_bld,  sizeof(l_bld),  "GEM OS v" GEM_OS_VERSION "  SN:%s",
                  hw_serial.empty() ? "--------" : hw_serial.c_str());

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "GEM OS v" GEM_OS_VERSION " - DIAGNOSTICS", theme::GREEN, 30);

        draw_text_in_strip(sy, 14,  26, "MEMORY", theme::ACCENT, 20);
        draw_text_in_strip(sy, 14,  39, l_sram,  theme::TEXT, 40);
        draw_text_in_strip(sy, 14,  52, l_smin,  theme::DIM,  40);
        draw_text_in_strip(sy, 14,  65, l_lrg,   theme::TEXT, 40);

        draw_text_in_strip(sy, 14,  82, "CPU, POWER & USB", theme::ACCENT, 24);
        draw_text_in_strip(sy, 14,  95, l_cpu,   theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 108, l_batt,  batt_col,    40);
        draw_text_in_strip(sy, 14, 121, l_pwr,   theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 134, l_up,    theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 147, l_wifi,  theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 160, l_dock,  theme::ACCENT, 40);
        draw_text_in_strip(sy, 14, 173, l_usb,   usb_jtag_mode ? theme::AMBER : theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 194, l_bld,   theme::DIM, 40);

        draw_footer_bar(sy, "X:USB-JTAG  SEL:Shot  B:Back");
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
    if (!strip_) return;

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

    const char* usb_label = usb_connected ? "Connected (FlashGBX)"
                          : usb_ready     ? "USB Ready (Open FlashGBX)"
                                          : "Waiting for USB cable...";
    const uint16_t usb_col = usb_connected ? theme::GREEN
                           : usb_ready     ? theme::ACCENT
                                           : theme::AMBER;

    char l_usb[48], l_slot[48], l_pwr[48], l_rx[48], l_tx[48];
    std::snprintf(l_usb,  sizeof(l_usb),  "USB Link    : %s", usb_label);
    std::snprintf(l_slot, sizeof(l_slot), "Cart Slot   : %s",
                  is_gb_slot ? "GB / GBC" : "GBA");
    std::snprintf(l_pwr,  sizeof(l_pwr),  "Cart Power  : %s",
                  cart_powered ? "ON (Active)" : "OFF (Standby)");
    std::snprintf(l_rx,   sizeof(l_rx),   "PC -> Cart  : %s", rx_str);
    std::snprintf(l_tx,   sizeof(l_tx),   "Cart -> PC  : %s", tx_str);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        draw_header_bar(sy, "FLASHGBX CARTRIDGE UTILITY", theme::ACCENT, 34);

        // Live Bridge Status panel
        fill_rect_in_strip(sy, 14, 30, 332, 102, theme::PANEL);
        fill_rect_in_strip(sy, 14, 30, 332, 1, theme::BORDER);
        fill_rect_in_strip(sy, 14, 131, 332, 1, theme::BORDER);
        fill_rect_in_strip(sy, 14, 30, 3, 102, usb_col);

        draw_text_in_strip(sy, 24,  38, "BRIDGE STATUS", theme::ACCENT, 24);
        draw_text_in_strip(sy, 24,  54, l_usb,  usb_col, 40);
        draw_text_in_strip(sy, 24,  70, l_slot, is_gb_slot ? theme::GBC : theme::ACCENT, 40);
        draw_text_in_strip(sy, 24,  86, l_pwr,  cart_powered ? theme::GREEN : theme::DIM, 40);
        draw_text_in_strip(sy, 24, 102, l_rx,   theme::TEXT, 40);
        draw_text_in_strip(sy, 24, 116, l_tx,   theme::TEXT, 40);

        // Quick usage panel
        fill_rect_in_strip(sy, 14, 140, 332, 72, theme::PANEL);
        fill_rect_in_strip(sy, 14, 140, 332, 1, theme::BORDER);
        fill_rect_in_strip(sy, 14, 211, 332, 1, theme::BORDER);
        fill_rect_in_strip(sy, 14, 140, 3, 72, theme::ACCENT2);

        draw_text_in_strip(sy, 24, 148, "HOW TO USE", theme::ACCENT2, 24);
        draw_text_in_strip(sy, 24, 164, "1. Connect USB-C cable to your PC", theme::TEXT, 40);
        draw_text_in_strip(sy, 24, 178, "2. Open FlashGBX (v5.0+) -> Game Bub", theme::TEXT, 40);
        draw_text_in_strip(sy, 24, 192, "3. Dump or flash ROMs and saves", theme::DIM, 40);

        draw_footer_bar(sy, "B / HOME: Exit FlashGBX Mode");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_core_select(hal::FpgaBus& fpga,
                                      const std::string& rom_name,
                                      const std::vector<std::string>& core_names,
                                      int selected_idx) {
    if (!strip_) return;
    constexpr int kMaxVis = 9;
    const int total = static_cast<int>(core_names.size());
    int top = 0;
    if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;

    const std::string disp_rom = format_truncated_middle(rom_name, 42);
    std::string vis_names[kMaxVis];
    for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
        const int idx = top + i;
        if (idx == selected_idx) {
            configure_marquee(core_names[idx], 22, 40 * 8, 48 + i * 18 + 1, theme::TEXT, theme::SEL);
        } else {
            vis_names[i] = format_truncated_end(core_names[idx], 40);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "SELECT CORE", theme::ACCENT, 24);
        draw_text_in_strip(sy, 14, 30, disp_rom.c_str(), theme::DIM, 42);

        for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
            const int idx = top + i;
            const int ry  = 48 + i * 18;
            if (idx == selected_idx) {
                fill_rect_in_strip(sy, 12, ry - 3, 336, 15, theme::SEL);
                fill_rect_in_strip(sy, 12, ry - 3, 3, 15, theme::ACCENT);
                draw_text_clipped_in_strip(sy, 22, 40 * 8, 22 - active_marquee_offset(), ry + 1,
                                           core_names[idx].c_str(), theme::TEXT);
            } else {
                draw_text_in_strip(sy, 22, ry + 1, vis_names[i].c_str(), theme::TEXT, 40);
            }
        }

        draw_footer_bar(sy, "A:Launch  Y:Remember Folder  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_launch_core(hal::FpgaBus& fpga,
                                      const std::vector<LaunchCoreViewItem>& items,
                                      int selected_idx) {
    if (!strip_) return;
    constexpr int kMaxVis = 5;
    const int total = static_cast<int>(items.size());
    int top = 0;
    if (total > kMaxVis) {
        if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;
        if (top > total - kMaxVis) top = total - kMaxVis;
        if (top < 0) top = 0;
    }

    char count_buf[32];
    if (total > 0) {
        std::snprintf(count_buf, sizeof(count_buf), "%d/%d",
                      std::clamp(selected_idx + 1, 1, total), total);
    } else {
        std::snprintf(count_buf, sizeof(count_buf), "0 CORES");
    }

    int vis_name_max[kMaxVis]{};
    std::string vis_names[kMaxVis];
    std::string vis_auths[kMaxVis];
    for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
        const int idx = top + i;
        const auto& it = items[idx];
        const int badge_chars = static_cast<int>(std::min<size_t>(it.badge.size(), 10));
        const int badge_w = badge_chars > 0 ? (badge_chars * 8 + 8) : 0;
        const int name_max = badge_w > 0 ? std::max(10, (342 - badge_w - 28) / 8) : 38;
        vis_name_max[i] = name_max;
        if (idx == selected_idx) {
            configure_marquee(it.name, 22, name_max * 8, 28 + i * 36 + 6, theme::TEXT, theme::SEL_DK);
        } else {
            vis_names[i] = format_truncated_end(it.name, name_max);
        }
        vis_auths[i] = format_truncated_end(it.author.empty() ? std::string("Community Core") : it.author, 39);
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::GREEN);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT);
        draw_text_in_strip(sy, 8, 7, "LAUNCH CORE", theme::GREEN, 20);
        const int cw = static_cast<int>(std::strlen(count_buf)) * 8;
        draw_text_in_strip(sy, WIDTH - 10 - cw, 7, count_buf, theme::DIM, 10);

        if (items.empty()) {
            draw_text_in_strip(sy, 24, 96, "No cores found in /sdcard/cores/", theme::DIM, 38);
        } else {
            for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
                const int idx = top + i;
                const auto& it = items[idx];
                const int cy = 28 + i * 36;
                const bool sel = (idx == selected_idx);
                const uint16_t accent = it.is_builtin ? theme::ACCENT : theme::GREEN;

                fill_rect_in_strip(sy, 12, cy, 336, 32, sel ? theme::SEL_DK : theme::PANEL);
                fill_rect_in_strip(sy, 12, cy, 336, sel ? 2 : 1, sel ? accent : theme::BORDER);
                fill_rect_in_strip(sy, 12, cy + 31, 336, 1, sel ? accent : theme::BORDER);
                fill_rect_in_strip(sy, 12, cy, sel ? 4 : 2, 32, accent);
                fill_rect_in_strip(sy, 347, cy, 1, 32, sel ? accent : theme::BORDER);

                const int badge_chars = static_cast<int>(std::min<size_t>(it.badge.size(), 10));
                const int badge_w = badge_chars > 0 ? (badge_chars * 8 + 8) : 0;
                if (badge_w > 0) {
                    const int bx = 342 - badge_w;
                    fill_rect_in_strip(sy, bx, cy + 4, badge_w, 11, theme::TRACK_D);
                    draw_text_in_strip(sy, bx + 4, cy + 6, it.badge.c_str(), accent, 10);
                }

                const int name_max = vis_name_max[i];
                if (sel) {
                    draw_text_clipped_in_strip(sy, 22, name_max * 8, 22 - active_marquee_offset(),
                                               cy + 6, it.name.c_str(), theme::TEXT);
                } else {
                    draw_text_in_strip(sy, 22, cy + 6, vis_names[i].c_str(), accent, name_max);
                }
                draw_text_in_strip(sy, 22, cy + 19, vis_auths[i].c_str(), sel ? theme::TEXT : theme::DIM, 39);
            }
        }

        draw_footer_bar(sy, "A:Open Core   U/D:Move   B:Back");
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
    if (!strip_) return;
    constexpr int kMaxVis = 8;
    const int total = static_cast<int>(rows.size());
    int top = 0;
    if (total > kMaxVis) {
        if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;
        if (top > total - kMaxVis) top = total - kMaxVis;
        if (top < 0) top = 0;
    }

    const uint16_t st_col = ready_to_launch ? theme::GREEN : theme::AMBER;

    std::string vis_labels[kMaxVis];
    std::string vis_values[kMaxVis];
    for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
        const int idx = top + i;
        const auto& r = rows[idx];
        const bool sel = (idx == selected_idx);
        vis_labels[i] = format_truncated_end(r.label, 18);
        if (!r.value.empty()) {
            const uint16_t val_col = r.is_launch  ? (ready_to_launch ? theme::GREEN : theme::AMBER)
                                   : r.is_missing ? theme::ACCENT2
                                   : (r.value == "<None>") ? theme::DIM
                                                           : (sel ? theme::ACCENT : theme::TEXT);
            if (sel && !r.is_launch && r.value.size() > 21) {
                configure_marquee(r.value, 176, 21 * 8, 46 + i * 21 + 3, val_col, theme::SEL_DK);
            } else if (r.value.size() > 21) {
                const bool is_filename = !r.is_launch && !r.is_missing && r.value != "<None>";
                vis_values[i] = is_filename ? format_truncated_middle(r.value, 21)
                                            : format_truncated_end(r.value, 21);
            } else {
                vis_values[i] = r.value;
            }
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::GREEN);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT);
        draw_text_in_strip(sy, 8, 7, core_name.c_str(), theme::TEXT, 32);
        draw_text_in_strip(sy, 286, 7, "SETUP", theme::GREEN, 8);

        // Status banner strip (y = 24..40)
        fill_rect_in_strip(sy, 10, 25, 340, 15, theme::PANEL);
        fill_rect_in_strip(sy, 10, 25, 3, 15, st_col);
        draw_text_in_strip(sy, 18, 29, status_banner.c_str(), st_col, 40);

        for (int i = 0; i < kMaxVis && (top + i) < total; ++i) {
            const int idx = top + i;
            const auto& r = rows[idx];
            const int ry = 46 + i * 21;
            const bool sel = (idx == selected_idx);

            const uint16_t bar_col = r.is_launch ? (ready_to_launch ? theme::GREEN : theme::AMBER)
                                   : r.is_missing ? theme::ACCENT2
                                                  : theme::ACCENT;
            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 18, theme::SEL_DK);
                fill_rect_in_strip(sy, 10, ry - 2, 340, 1, bar_col);
                fill_rect_in_strip(sy, 10, ry + 15, 340, 1, bar_col);
                fill_rect_in_strip(sy, 10, ry - 2, 3, 18, bar_col);
            } else if (r.is_launch) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 18, theme::PANEL);
                fill_rect_in_strip(sy, 10, ry - 2, 2, 18, bar_col);
            }

            const uint16_t lbl_col = r.is_launch ? (ready_to_launch ? theme::GREEN : theme::AMBER)
                                   : r.is_missing ? theme::AMBER
                                                  : theme::TEXT;
            draw_text_in_strip(sy, 18, ry + 3, vis_labels[i].c_str(), lbl_col, 18);

            if (!r.value.empty()) {
                const uint16_t val_col = r.is_launch  ? (ready_to_launch ? theme::GREEN : theme::AMBER)
                                       : r.is_missing ? theme::ACCENT2
                                       : (r.value == "<None>") ? theme::DIM
                                                               : (sel ? theme::ACCENT : theme::TEXT);
                if (sel && !r.is_launch && r.value.size() > 21) {
                    draw_text_clipped_in_strip(sy, 176, 21 * 8, 176 - active_marquee_offset(),
                                               ry + 3, r.value.c_str(), val_col);
                } else {
                    const int vlen = static_cast<int>(vis_values[i].size());
                    const int vx = 344 - vlen * 8;
                    draw_text_in_strip(sy, vx, ry + 3, vis_values[i].c_str(), val_col, 21);
                }
            }
        }

        draw_footer_bar(sy, "A:Pick  X:Clear  START:Run  B:Back");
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
    if (!strip_) return;
    constexpr int kMaxVis = 9;
    const int total = static_cast<int>(entries.size());

    std::string header = "SELECT " + slot_label;
    for (char& ch : header) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));

    std::string shown_dir = display_dir;
    if (shown_dir.size() > 42) {
        shown_dir = "..." + shown_dir.substr(shown_dir.size() - 39);
    }

    std::string vis_names[kMaxVis];
    for (int i = 0; i < kMaxVis && (scroll_top + i) < total; ++i) {
        const int idx = scroll_top + i;
        const auto& e = entries[idx];
        const int max_ch = e.is_none ? 34 : (e.is_dir ? 35 : 33);
        if (idx == cursor_idx) {
            const int clip_x = e.is_none ? 72 : (e.is_dir ? 64 : 16);
            configure_marquee(e.name, clip_x, max_ch * 8, 44 + i * 19 + 2, theme::TEXT, theme::SEL_DK);
        } else {
            vis_names[i] = e.is_none ? format_truncated_end(e.name, max_ch)
                                     : format_truncated_middle(e.name, max_ch);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::GREEN);
        draw_text_in_strip(sy, 8, 7, header.c_str(), theme::ACCENT, 32);

        if (!exts_hint.empty()) {
            const int ew = static_cast<int>(std::min<size_t>(exts_hint.size(), 14)) * 8;
            draw_text_in_strip(sy, WIDTH - 8 - ew, 7, exts_hint.c_str(), theme::AMBER, 14);
        }

        // Current directory sub-bar
        fill_rect_in_strip(sy, 0, 22, WIDTH, 16, theme::PANEL);
        fill_rect_in_strip(sy, 0, 38, WIDTH, 1, theme::BORDER);
        draw_text_in_strip(sy, 8, 26, shown_dir.c_str(), theme::DIM, 42);

        if (entries.empty()) {
            draw_text_in_strip(sy, 24, 98, "No matching files in this folder", theme::DIM, 38);
        } else {
            for (int i = 0; i < kMaxVis && (scroll_top + i) < total; ++i) {
                const int idx = scroll_top + i;
                const auto& e = entries[idx];
                const int ry = 44 + i * 19;
                const bool sel = (idx == cursor_idx);

                if (sel) {
                    fill_rect_in_strip(sy, 8, ry - 2, 344, 17, theme::SEL_DK);
                    fill_rect_in_strip(sy, 8, ry - 2, 3, 17,
                                       e.is_none ? theme::AMBER : (e.is_dir ? theme::ACCENT : theme::GREEN));
                }

                if (e.is_none) {
                    draw_text_in_strip(sy, 16, ry + 2, "[NONE]", theme::AMBER, 6);
                    if (sel) {
                        draw_text_clipped_in_strip(sy, 72, 34 * 8, 72 - active_marquee_offset(),
                                                   ry + 2, e.name.c_str(), theme::TEXT);
                    } else {
                        draw_text_in_strip(sy, 72, ry + 2, vis_names[i].c_str(), theme::AMBER, 34);
                    }
                } else if (e.is_dir) {
                    draw_text_in_strip(sy, 16, ry + 2, "[DIR]", theme::ACCENT, 5);
                    if (sel) {
                        draw_text_clipped_in_strip(sy, 64, 35 * 8, 64 - active_marquee_offset(),
                                                   ry + 2, e.name.c_str(), theme::TEXT);
                    } else {
                        draw_text_in_strip(sy, 64, ry + 2, vis_names[i].c_str(), theme::ACCENT, 35);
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
                    const int sw = static_cast<int>(std::strlen(sz_buf)) * 8;
                    if (sel) {
                        draw_text_clipped_in_strip(sy, 16, 33 * 8, 16 - active_marquee_offset(),
                                                   ry + 2, e.name.c_str(), theme::TEXT);
                    } else {
                        draw_text_in_strip(sy, 16, ry + 2, vis_names[i].c_str(), theme::TEXT, 33);
                    }
                    draw_text_in_strip(sy, 346 - sw, ry + 2, sz_buf, theme::DIM, 8);
                }
            }
        }

        draw_footer_bar(sy, "A:Select  B:Up  Y:Cancel  L/R:Page");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_factory_reset_choice(hal::FpgaBus& fpga, int selected_opt) {
    if (!strip_) return;
    static constexpr const char* kOpts[3] = {
        "Reset OS Only (Keep SD Card)",
        "Reset OS + Wipe SD Card",
        "Cancel"
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "FACTORY RESET", theme::WARN, 24);

        draw_text_in_strip(sy, 16, 38, "Clears saved Wi-Fi, timezone, volume,", theme::DIM, 42);
        draw_text_in_strip(sy, 16, 52, "and brightness from internal flash.", theme::DIM, 42);

        for (int i = 0; i < 3; ++i) {
            int ry = 82 + i * 24;
            bool sel = (i == selected_opt);
            if (sel) {
                fill_rect_in_strip(sy, 14, ry - 4, 332, 18, theme::SEL);
                fill_rect_in_strip(sy, 14, ry - 4, 3, 18, theme::ACCENT);
            }
            uint16_t col = (i == 1 && !sel) ? theme::WARN : theme::TEXT;
            draw_text_in_strip(sy, 24, ry + 1, kOpts[i], col, 38);
        }

        draw_footer_bar(sy, "U/D:Select  A:Continue  B:Cancel");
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
    if (!strip_) return;

    char code_line[32];
    std::snprintf(code_line, sizeof(code_line), "CODE:   %d   %d   %d   %d",
                  target_pin[0], target_pin[1], target_pin[2], target_pin[3]);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "CONFIRM FACTORY RESET", theme::WARN, 28);

        if (wipe_sd) {
            draw_text_in_strip(sy, 16, 36, "MODE: RESET OS + WIPE ENTIRE SD CARD!", theme::WARN, 42);
        } else {
            draw_text_in_strip(sy, 16, 36, "MODE: RESET OS ONLY (SD CARD KEPT)", theme::ACCENT, 42);
        }
        draw_text_in_strip(sy, 16, 54, "Enter this 4-digit code to proceed:", theme::DIM, 42);
        draw_text_in_strip(sy, 76, 76, code_line, theme::TEXT, 28);

        for (int i = 0; i < 4; ++i) {
            int bx = 92 + i * 44;
            int by = 112;
            bool sel = (i == cursor_pos);
            fill_rect_in_strip(sy, bx, by, 30, 28, sel ? theme::SEL : theme::BAR);
            fill_rect_in_strip(sy, bx, by, 30, 1, sel ? theme::ACCENT : theme::BORDER);
            fill_rect_in_strip(sy, bx, by + 27, 30, 1, sel ? theme::ACCENT : theme::BORDER);
            char d[2] = { static_cast<char>('0' + (entered_pin[i] % 10)), '\0' };
            draw_text_in_strip(sy, bx + 11, by + 10, d, theme::TEXT, 1);
            if (sel) {
                draw_text_in_strip(sy, bx + 11, by - 12, "^", theme::ACCENT, 1);
                draw_text_in_strip(sy, bx + 11, by + 32, "v", theme::ACCENT, 1);
            }
        }

        if (mismatch) {
            draw_text_in_strip(sy, 56, 172, "Code mismatch - please try again", theme::WARN, 38);
        }

        draw_footer_bar(sy, "U/D:Digit L/R:Move A:Confirm B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_message(hal::FpgaBus& fpga, const std::string& title, const std::string& subtitle) {
    if (!strip_) return;
    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_text_in_strip(sy, 24, 104, title.c_str(), theme::TEXT, 40);
        draw_text_in_strip(sy, 24, 124, subtitle.c_str(), theme::DIM, 40);
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_loading_progress(hal::FpgaBus& fpga,
                                           const std::string& title,
                                           const std::string& subtitle,
                                           uint8_t pct,
                                           bool bar_only) {
    if (!strip_) return;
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
            draw_text_in_strip(sy, 24, 96,  title.c_str(), osd_theme::WHITE, 40);
            draw_text_in_strip(sy, 24, 116, subtitle.c_str(), osd_theme::GRAY, 40);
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
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_ingame_menu(hal::FpgaBus& fpga,
                                      const std::string& title,
                                      const std::vector<InGameMenuRow>& rows,
                                      int selected_idx,
                                      const std::string& notice,
                                      const std::string& footer_hint) {
    if (!strip_) return;
    last_hud_y0_ = -1;
    last_hud_y1_ = -1;

    constexpr int CARD_W   = 308;
    constexpr int CARD_X   = (WIDTH - CARD_W) / 2;
    constexpr int HEADER_H = 22;
    constexpr int ROW_H    = 18;
    constexpr int FOOTER_H = 18;
    constexpr int MAX_VIS  = 8;

    const int total_rows = static_cast<int>(rows.size());
    const int vis_rows   = std::min(total_rows, MAX_VIS);
    int scroll_top = 0;
    if (total_rows > MAX_VIS) {
        if (selected_idx >= MAX_VIS) scroll_top = selected_idx - MAX_VIS + 1;
        if (scroll_top > total_rows - MAX_VIS) scroll_top = total_rows - MAX_VIS;
        if (scroll_top < 0) scroll_top = 0;
    }

    const int notice_h = notice.empty() ? 0 : 18;
    const int body_h   = vis_rows * ROW_H + 10;
    const int card_h   = HEADER_H + body_h + notice_h + FOOTER_H;
    const int card_y   = std::max(28, (HEIGHT - card_h) / 2);

    const int rows_top = card_y + HEADER_H + 6;
    const int notice_y = rows_top + vis_rows * ROW_H + 4;
    const int footer_y = card_y + card_h - FOOTER_H;
    const char* ftxt   = footer_hint.empty() ? "A:Select L/R:Set B/HOME:Resume" : footer_hint.c_str();

    std::string vis_labels[MAX_VIS];
    int vis_lbl_chars[MAX_VIS]{};
    for (int vi = 0; vi < vis_rows; ++vi) {
        const int i = scroll_top + vi;
        const auto& r = rows[i];
        const int val_chars = r.value.empty() ? 0 : std::min<int>(static_cast<int>(r.value.size()), 18);
        const int lbl_chars = r.value.empty() ? 34 : std::max(12, 33 - val_chars);
        vis_lbl_chars[vi] = lbl_chars;
        if (i == selected_idx) {
            configure_marquee(r.label, CARD_X + 16, lbl_chars * 8,
                              rows_top + vi * ROW_H + 1, osd_theme::BLACK, osd_theme::WHITE);
        } else {
            vis_labels[vi] = format_truncated_end(r.label, lbl_chars);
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

        draw_text_in_strip(sy, CARD_X + 12, card_y + 8, title.c_str(), osd_theme::WHITE, 29);
        if (total_rows > MAX_VIS) {
            char pg[24];
            std::snprintf(pg, sizeof(pg), "%d/%d", selected_idx + 1, total_rows);
            const int pw = static_cast<int>(std::strlen(pg)) * 8;
            draw_text_in_strip(sy, CARD_X + CARD_W - 10 - pw, card_y + 8, pg, osd_theme::GRAY, 8);
        }

        for (int vi = 0; vi < vis_rows; ++vi) {
            const int i = scroll_top + vi;
            const int ry = rows_top + vi * ROW_H;
            const bool sel = (i == selected_idx);
            const auto& r = rows[i];

            if (vi > 0 && r.is_danger) {
                fill_rect_in_strip(sy, CARD_X + 12, ry - 5, CARD_W - 24, 1, osd_theme::GRAY);
            }
            if (sel) {
                fill_rect_in_strip(sy, CARD_X + 8, ry - 3, CARD_W - 16, 15, osd_theme::WHITE);
                fill_rect_in_strip(sy, CARD_X + 8, ry - 3, 3, 15, osd_theme::GRAY);
            }

            const uint16_t fg = sel ? osd_theme::BLACK : osd_theme::WHITE;
            const int lbl_chars = vis_lbl_chars[vi];
            if (sel) {
                draw_text_clipped_in_strip(sy, CARD_X + 16, lbl_chars * 8,
                                           CARD_X + 16 - active_marquee_offset(),
                                           ry + 1, r.label.c_str(), fg);
            } else {
                draw_text_in_strip(sy, CARD_X + 16, ry + 1, vis_labels[vi].c_str(), fg, lbl_chars);
            }
            if (!r.value.empty()) {
                const int val_chars = std::min<int>(static_cast<int>(r.value.size()), 18);
                const int vx = CARD_X + CARD_W - 14 - val_chars * 8;
                if (!sel && val_chars >= 4 && r.value.front() == '<' && r.value.back() == '>') {
                    draw_char_in_strip(sy, vx, ry + 1, '<', osd_theme::GRAY);
                    draw_text_in_strip(sy, vx + 8, ry + 1, r.value.c_str() + 1, osd_theme::WHITE, val_chars - 2);
                    draw_char_in_strip(sy, vx + (val_chars - 1) * 8, ry + 1, '>', osd_theme::GRAY);
                } else {
                    draw_text_in_strip(sy, vx, ry + 1, r.value.c_str(), fg, val_chars);
                }
            }
        }

        if (!notice.empty()) {
            fill_rect_in_strip(sy, CARD_X + 12, notice_y - 4, CARD_W - 24, 1, osd_theme::GRAY);
            draw_text_in_strip(sy, CARD_X + 12, notice_y, notice.c_str(), osd_theme::WHITE, 35);
        }

        fill_rect_in_strip(sy, CARD_X + 1, footer_y, CARD_W - 2, 1, osd_theme::GRAY);
        draw_text_in_strip(sy, CARD_X + 12, footer_y + 5, ftxt, osd_theme::GRAY, 35);

        draw_overlays_in_strip(sy, /*mono_2bit=*/true);
        flush_strip(fpga, sy);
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

static void wifi_pill_spec(net::WifiState st, const char*& out_txt, uint16_t& out_col) {
    switch (st) {
        case net::WifiState::Active:
            out_txt = "NET";
            out_col = theme::WIFI_ON;
            break;
        case net::WifiState::Idle:
            out_txt = "NET-IDLE";
            out_col = theme::AMBER;
            break;
        case net::WifiState::Off:
        default:
            out_txt = "NET-OFF";
            out_col = theme::WIFI_OF;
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
                               const char* art_placeholder) {
    if (!strip_) return;

    const char* ph_txt = (art_placeholder && art_placeholder[0]) ? art_placeholder : "NO ART";
    const int ph_len   = static_cast<int>(std::min<size_t>(std::strlen(ph_txt), 14));
    const int ph_box_w = std::max(80, ph_len * 8 + 20);
    const int ph_box_x = 206 + (148 - ph_box_w) / 2;
    const int ph_txt_x = ph_box_x + (ph_box_w - ph_len * 8) / 2;
    uint16_t  ph_col   = theme::DIM;
    if (std::strcmp(ph_txt, "WAKING...") == 0)       ph_col = theme::AMBER;
    else if (std::strcmp(ph_txt, "LOADING...") == 0) ph_col = theme::ACCENT;

    core::ScopedFile art_file;
    net::ArtHeader art_hdr{};
    int art_ox = 0, art_oy = 0;
    int art_next_row = 0;
    uint16_t art_line[148]{};
    if (show_art_panel && !selected_art_path.empty()) {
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

    const char* wifi_txt = "NET-OFF";
    uint16_t wifi_col = theme::WIFI_OF;
    wifi_pill_spec(wifi_state, wifi_txt, wifi_col);
    const int wifi_len = static_cast<int>(std::strlen(wifi_txt));
    const int wifi_pw  = 13 + wifi_len * 8;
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

    char count_buf[16]{};
    if (total_items > 0) {
        std::snprintf(count_buf, sizeof(count_buf), "%lu/%lu",
                      static_cast<unsigned long>(cursor_idx + 1),
                      static_cast<unsigned long>(total_items));
    }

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
            const uint16_t sel_fg = (r.flags & 0x02) ? theme::DIM : theme::TEXT;
            configure_marquee(nm, 10, max_chars * 8, 28 + static_cast<int>(i) * 14, sel_fg, theme::SEL_DK);
            clean_names.push_back(std::move(nm));
        } else {
            clean_names.push_back(format_truncated_end(nm, max_chars));
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);

        // Top header bar with synthwave dual-tone accent line
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, header_title.c_str(), theme::TEXT, docked ? 15 : 20);

        if (docked) {
            fill_rect_in_strip(sy, 134, 4, 40, 13, theme::TRACK_D);
            draw_text_in_strip(sy, 138, 7, dock_pill, theme::ACCENT, 4);
        }

        if (!clock_str.empty()) {
            draw_text_in_strip(sy, 178, 7, clock_str.c_str(), theme::ACCENT, 5);
        }
        // Battery icon + %
        if (batt_pct >= 0) {
            uint16_t bcol = batt_charging ? theme::ACCENT : (batt_pct <= 15 ? theme::ACCENT2 : theme::WIFI_ON);
            constexpr int bx = 223;
            fill_rect_in_strip(sy, bx, 6, 16, 9, theme::BORDER);
            fill_rect_in_strip(sy, bx + 1, 7, 14, 7, theme::BAR_DK);
            fill_rect_in_strip(sy, bx + 16, 8, 2, 5, theme::BORDER);
            int fill_w = (std::clamp(batt_pct, 0, 100) * 12) / 100;
            if (fill_w > 0) fill_rect_in_strip(sy, bx + 2, 8, fill_w, 5, bcol);
            char bbuf[16];
            std::snprintf(bbuf, sizeof(bbuf), "%d%%", std::clamp(batt_pct, 0, 100));
            draw_text_in_strip(sy, bx + 20, 7, bbuf, bcol, 4);
        }
        // 3-state Wi-Fi status pill (green NET / yellow NET-IDLE / red NET-OFF)
        fill_rect_in_strip(sy, wifi_px, 4, wifi_pw, 13, theme::TRACK_D);
        fill_rect_in_strip(sy, wifi_px + 3, 8, 4, 5, wifi_col);
        draw_text_in_strip(sy, wifi_px + 10, 7, wifi_txt, wifi_col, wifi_len);

        // ROM / Folder list
        for (uint32_t i = 0; i < clean_names.size(); ++i) {
            int row_y = 28 + static_cast<int>(i) * 14;
            bool is_sel = (i == selected_in_window);
            bool is_dir = (visible_rows[i].flags & 0x01) != 0;
            bool is_hid = (visible_rows[i].flags & 0x02) != 0;
            if (is_sel) {
                fill_rect_in_strip(sy, 4, row_y - 2, list_w, 13, theme::SEL_DK);
                fill_rect_in_strip(sy, 4, row_y - 2, 3, 13, theme::ACCENT);
            }
            char ext_tag[4] = {' ', ' ', ' ', '\0'};
            const char* tag = ext_tag;
            uint16_t tag_col = theme::DIM;
            uint16_t name_col = is_sel ? theme::TEXT : theme::DIM;
            if (is_hid) {
                tag = "HID";
                tag_col = theme::ACCENT2;
                name_col = theme::DIM;
            } else if (is_dir) {
                tag = "DIR";
                tag_col = theme::AMBER;
                name_col = is_sel ? theme::TEXT : theme::AMBER;
            } else {
                auto sys = static_cast<core::SystemType>(visible_rows[i].system);
                if (sys == core::SystemType::GB)        { tag = "GB "; tag_col = theme::GB; }
                else if (sys == core::SystemType::GBC)  { tag = "GBC"; tag_col = theme::GBC; }
                else if (sys == core::SystemType::GBA)  { tag = "GBA"; tag_col = theme::ACCENT; }
                else if (sys == core::SystemType::NES)  { tag = "NES"; tag_col = theme::ACCENT2; }
                else if (sys == core::SystemType::SNES)      { tag = "SFC"; tag_col = theme::AMBER; }
                else if (sys == core::SystemType::N64)       { tag = "N64"; tag_col = theme::ACCENT; }
                else if (sys == core::SystemType::MegaDrive) { tag = "MD "; tag_col = theme::MD; }
                else {
                    const char* fn = visible_rows[i].filename;
                    const char* dot = std::strrchr(fn, '.');
                    if (dot && dot[1] != '\0') {
                        int k = 0;
                        for (const char* p = dot + 1; *p && k < 3; ++p, ++k) {
                            ext_tag[k] = static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
                        }
                        while (k < 3) ext_tag[k++] = ' ';
                        ext_tag[3] = '\0';
                    }
                    tag = ext_tag;
                    tag_col = theme::DIM;
                }
            }
            if (is_sel) {
                draw_text_clipped_in_strip(sy, 10, max_chars * 8, 10 - active_marquee_offset(),
                                           row_y, clean_names[i].c_str(), name_col);
            } else {
                draw_text_in_strip(sy, 10, row_y, clean_names[i].c_str(), name_col, max_chars);
            }
            fill_rect_in_strip(sy, pill_x, row_y - 1, 28, 10, is_sel ? theme::BAR_DK : theme::TRACK_D);
            draw_text_in_strip(sy, pill_x + 2, row_y, tag, tag_col, 3);
        }

        // Slim vertical scrollbar
        fill_rect_in_strip(sy, scrollbar_x, SB_TOP, 3, SB_H, theme::TRACK_D);
        fill_rect_in_strip(sy, scrollbar_x, thumb_y, 3, thumb_h, theme::ACCENT);

        // Framed box-art card (only rendered for scraper-supported systems)
        if (show_art_panel) {
            fill_rect_in_strip(sy, 206, 28, 148, 184, theme::PANEL);
            fill_rect_in_strip(sy, 206, 28, 148, 1, theme::BORDER);
            fill_rect_in_strip(sy, 206, 211, 148, 1, theme::BORDER);
            fill_rect_in_strip(sy, 206, 28, 1, 184, theme::BORDER);
            fill_rect_in_strip(sy, 353, 28, 1, 184, theme::BORDER);
            fill_rect_in_strip(sy, 206, 28, 148, 2, theme::ACCENT);

            if (art_file) {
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
                            std::memcpy(dst, art_line, art_hdr.width * 2);
                        }
                        ++art_next_row;
                    }
                }
            } else {
                fill_rect_in_strip(sy, ph_box_x, 108, ph_box_w, 24, theme::TRACK_D);
                fill_rect_in_strip(sy, ph_box_x, 108, ph_box_w, 1, theme::BORDER);
                fill_rect_in_strip(sy, ph_box_x, 131, ph_box_w, 1, theme::BORDER);
                draw_text_in_strip(sy, ph_txt_x, 116, ph_txt, ph_col, ph_len);
            }
        }

        // Bottom footer bar with item counter
        fill_rect_in_strip(sy, 0, 218, WIDTH, 22, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 218, WIDTH, 1, theme::BORDER);
        draw_text_in_strip(sy, 8, 225, footer_status.c_str(), theme::DIM, 34);
        if (count_buf[0]) {
            int cx = WIDTH - static_cast<int>(std::strlen(count_buf)) * 8 - 8;
            draw_text_in_strip(sy, cx, 225, count_buf, theme::ACCENT, 12);
        }

        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::draw_settings_row_in_strip(int sy, int ry, SettingsItem item, bool sel, const SettingsViewState& st) {
    if (sel) {
        fill_rect_in_strip(sy, 10, ry - 2, 340, 14, theme::SEL_DK);
        fill_rect_in_strip(sy, 10, ry - 2, 3, 14, theme::ACCENT);
    }

    int vol_pct = (static_cast<int>(st.volume) * 100 + 127) / 255;
    int bri_pct = static_cast<int>(st.brightness * 100.0f + 0.5f);
    char buf[40];

    switch (item) {
        case SettingsItem::Volume:
            draw_text_in_strip(sy, 18, ry + 1, "Volume", theme::TEXT, 14);
            fill_rect_in_strip(sy, 150, ry + 1, 130, 8, theme::TRACK);
            fill_rect_in_strip(sy, 150, ry + 1, (vol_pct * 130) / 100, 8, theme::FILL);
            std::snprintf(buf, sizeof(buf), "%3d%%", vol_pct);
            draw_text_in_strip(sy, 292, ry + 1, buf, theme::TEXT, 6);
            break;
        case SettingsItem::Brightness:
            draw_text_in_strip(sy, 18, ry + 1, "Brightness", theme::TEXT, 14);
            fill_rect_in_strip(sy, 150, ry + 1, 130, 8, theme::TRACK);
            fill_rect_in_strip(sy, 150, ry + 1, (bri_pct * 130) / 100, 8, theme::FILL);
            std::snprintf(buf, sizeof(buf), "%3d%%", bri_pct);
            draw_text_in_strip(sy, 292, ry + 1, buf, theme::TEXT, 6);
            break;
        case SettingsItem::AutoDim:
            draw_text_in_strip(sy, 18, ry + 1, "Auto-Dim LCD", theme::TEXT, 15);
            std::snprintf(buf, sizeof(buf), "< %s >", st.auto_dim_label.c_str());
            draw_text_in_strip(sy, 166, ry + 1, buf, theme::TEXT, 22);
            break;
        case SettingsItem::PerfHudConfig:
            draw_text_in_strip(sy, 18, ry + 1, "In-Game HUD...", theme::ACCENT, 16);
            draw_text_in_strip(sy, 166, ry + 1,
                               st.perf_osd_enabled ? st.perf_osd_summary.c_str() : "[ OFF ]",
                               st.perf_osd_enabled ? theme::FILL : theme::DIM, 22);
            break;
        case SettingsItem::HomeStyle:
            draw_text_in_strip(sy, 18, ry + 1, "Home UI Style", theme::TEXT, 15);
            draw_text_in_strip(sy, 166, ry + 1,
                               st.ui_classic ? "< Classic >" : "< Modern >",
                               st.ui_classic ? theme::AMBER : theme::ACCENT, 16);
            break;
        case SettingsItem::TimeZone:
            draw_text_in_strip(sy, 18, ry + 1, "Time Zone", theme::TEXT, 14);
            std::snprintf(buf, sizeof(buf), "< %s >", st.tz_label.c_str());
            draw_text_in_strip(sy, 166, ry + 1, buf, theme::TEXT, 22);
            break;
        case SettingsItem::DmgPalette:
            draw_text_in_strip(sy, 18, ry + 1, "DMG Palette", theme::TEXT, 14);
            std::snprintf(buf, sizeof(buf), "< %s >", st.dmg_pal_label.c_str());
            draw_text_in_strip(sy, 166, ry + 1, buf, theme::TEXT, 22);
            break;
        case SettingsItem::ColorProfile:
            draw_text_in_strip(sy, 18, ry + 1, "Color Profile", theme::TEXT, 14);
            std::snprintf(buf, sizeof(buf), "< %s >", st.color_prof_label.c_str());
            draw_text_in_strip(sy, 166, ry + 1, buf, theme::TEXT, 22);
            break;
        case SettingsItem::GbaGbp:
            draw_text_in_strip(sy, 18, ry + 1, "GBA GB Player", theme::TEXT, 15);
            draw_text_in_strip(sy, 166, ry + 1, st.gba_gbp ? "[ ON  ]" : "[ OFF ]",
                               st.gba_gbp ? theme::FILL : theme::DIM, 10);
            break;
        case SettingsItem::DockScreen:
            draw_text_in_strip(sy, 18, ry + 1, "Dock Display", theme::TEXT, 15);
            draw_text_in_strip(sy, 166, ry + 1,
                               st.dock_use_builtin ? "< Built-in >" : "< TV (HDMI) >",
                               st.docked ? theme::ACCENT : theme::TEXT, 18);
            break;
        case SettingsItem::DockSwapAbxy:
            draw_text_in_strip(sy, 18, ry + 1, "Dock Swap ABXY", theme::TEXT, 15);
            draw_text_in_strip(sy, 166, ry + 1, st.dock_swap_abxy ? "[ ON  ]" : "[ OFF ]",
                               st.dock_swap_abxy ? theme::FILL : theme::DIM, 10);
            break;
        case SettingsItem::PowerOnHold:
            draw_text_in_strip(sy, 18, ry + 1, "1s Power Hold", theme::TEXT, 15);
            draw_text_in_strip(sy, 166, ry + 1, st.power_on_hold ? "[ ON  ]" : "[ OFF ]",
                               st.power_on_hold ? theme::FILL : theme::DIM, 10);
            break;
        case SettingsItem::WifiRadio: {
            draw_text_in_strip(sy, 18, ry + 1, "Wi-Fi Radio", theme::TEXT, 14);
            const char* wlbl = (st.wifi_state == net::WifiState::Off)    ? "[ OFF ]"
                             : (st.wifi_state == net::WifiState::Active) ? "[ ON  ]"
                                                                         : "[IDLE ]";
            const uint16_t wcol = (st.wifi_state == net::WifiState::Off)    ? theme::WIFI_OF
                                : (st.wifi_state == net::WifiState::Active) ? theme::FILL
                                                                            : theme::AMBER;
            draw_text_in_strip(sy, 166, ry + 1, wlbl, wcol, 10);
            break;
        }
        case SettingsItem::WifiScan:
            draw_text_in_strip(sy, 18, ry + 1, "Scan Wi-Fi Networks...", theme::TEXT, 26);
            break;
        case SettingsItem::FileManager:
            draw_text_in_strip(sy, 18, ry + 1, "Open File Manager...", theme::GBC, 26);
            break;
        case SettingsItem::LaunchCore:
            draw_text_in_strip(sy, 18, ry + 1, "Launch Core (Pick Files)...", theme::GREEN, 30);
            break;
        case SettingsItem::BootCart:
            draw_text_in_strip(sy, 18, ry + 1, "Boot Physical Cartridge", theme::TEXT, 26);
            break;
        case SettingsItem::CartOptions:
            draw_text_in_strip(sy, 18, ry + 1, "Cartridge Cheats & Info...", theme::ACCENT, 28);
            break;
        case SettingsItem::FlashGbx:
            draw_text_in_strip(sy, 18, ry + 1, "FlashGBX Cart Utility...",
                               st.docked ? theme::DIM : theme::GBC, 28);
            break;
        case SettingsItem::BatchScrape:
            draw_text_in_strip(sy, 18, ry + 1, "Scrape Active Folder", theme::TEXT, 26);
            break;
        case SettingsItem::UsbMsc:
            draw_text_in_strip(sy, 18, ry + 1, "Mount SD Card over USB",
                               st.docked ? theme::DIM : theme::TEXT, 26);
            break;
        case SettingsItem::Diagnostics:
            draw_text_in_strip(sy, 18, ry + 1, "System Diagnostics...", theme::AMBER, 26);
            break;
        case SettingsItem::Reboot:
            draw_text_in_strip(sy, 18, ry + 1, "Reboot System", theme::TEXT, 26);
            break;
        case SettingsItem::PowerOff:
            draw_text_in_strip(sy, 18, ry + 1, "Power Off", theme::TEXT, 26);
            break;
        case SettingsItem::About:
            draw_text_in_strip(sy, 18, ry + 1, "About & Credits...", theme::ACCENT, 26);
            break;
        case SettingsItem::FactoryReset:
            draw_text_in_strip(sy, 18, ry + 1, "Factory Reset...", theme::WARN, 26);
            break;
        default:
            break;
    }
}

void MenuRenderer::render_home(hal::FpgaBus& fpga, int selected_tile, const HomeViewState& st) {
    if (!strip_) return;

    const char* wifi_txt = "NET-OFF";
    uint16_t wifi_col = theme::WIFI_OF;
    wifi_pill_spec(st.wifi_state, wifi_txt, wifi_col);
    const int wifi_len = static_cast<int>(std::strlen(wifi_txt));
    const int wifi_pw  = 13 + wifi_len * 8;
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

    char hero_sub[48];
    if (st.docked) {
        std::snprintf(hero_sub, sizeof(hero_sub), "DOCKED %s | %u CORES",
                      st.dock_use_builtin ? "LCD" : "HDMI",
                      static_cast<unsigned>(2 + st.ext_core_count));
    } else {
        std::snprintf(hero_sub, sizeof(hero_sub), "%s | %u CORES READY",
                      st.sd_mounted ? "SD READY" : "NO SD CARD",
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
        { 12,  68, 164, 45, "PLAY GAMES",   "ROM Library & Art",   theme::ACCENT,  false },
        {184,  68, 164, 45, "LAUNCH CORE",  "Pick Core & Disks",   theme::GREEN,   false },
        { 12, 117, 164, 45, "FILE MANAGER", "Move, Rename, Del",   theme::GBC,     false },
        {184, 117, 164, 45, "SETTINGS",     "Audio, Dock, Wi-Fi",  theme::AMBER,   false },
        { 12, 166, 336, 44, "POWER & CARTRIDGE",
          st.is_gb_cart ? "GB/GBC Cart, FlashGBX, Sleep, Power"
                        : "GBA Cart, FlashGBX, Sleep, Power",      theme::ACCENT2, true  },
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);

        // 1. Top status bar with dual-tone synthwave divider
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, "GEM OS", theme::ACCENT, 6);
        if (!st.docked) {
            draw_text_in_strip(sy, 60, 7, "v" GEM_OS_VERSION, theme::DIM, 14);
        }

        if (st.docked) {
            fill_rect_in_strip(sy, 134, 4, 40, 13, theme::TRACK_D);
            draw_text_in_strip(sy, 138, 7, dock_pill, theme::ACCENT, 4);
        }
        if (!st.clock_str.empty()) {
            draw_text_in_strip(sy, 178, 7, st.clock_str.c_str(), theme::ACCENT, 5);
        }
        if (st.batt_pct >= 0) {
            uint16_t bcol = st.batt_charging ? theme::ACCENT : (st.batt_pct <= 15 ? theme::ACCENT2 : theme::WIFI_ON);
            constexpr int bx = 223;
            fill_rect_in_strip(sy, bx, 6, 16, 9, theme::BORDER);
            fill_rect_in_strip(sy, bx + 1, 7, 14, 7, theme::BAR_DK);
            fill_rect_in_strip(sy, bx + 16, 8, 2, 5, theme::BORDER);
            int fill_w = (std::clamp(st.batt_pct, 0, 100) * 12) / 100;
            if (fill_w > 0) fill_rect_in_strip(sy, bx + 2, 8, fill_w, 5, bcol);
            char bbuf[16];
            std::snprintf(bbuf, sizeof(bbuf), "%d%%", std::clamp(st.batt_pct, 0, 100));
            draw_text_in_strip(sy, bx + 20, 7, bbuf, bcol, 4);
        }
        fill_rect_in_strip(sy, wifi_px, 4, wifi_pw, 13, theme::TRACK_D);
        fill_rect_in_strip(sy, wifi_px + 3, 8, 4, 5, wifi_col);
        draw_text_in_strip(sy, wifi_px + 10, 7, wifi_txt, wifi_col, wifi_len);

        // 2. Retro Synthwave Hero Banner (y = 25..63)
        fill_rect_in_strip(sy, 12, 25, 336, 39, theme::PANEL);
        fill_rect_in_strip(sy, 13, 26, 334, 9,  theme::BG_DARK);
        fill_rect_in_strip(sy, 13, 35, 334, 8,  theme::BAR_DK);
        fill_rect_in_strip(sy, 13, 43, 334, 7,  rgb888_to_argb1555(36, 20, 56));
        // Sliced synthwave sunset sun on the right
        fill_rect_in_strip(sy, 294, 28, 24, 4, theme::AMBER);
        fill_rect_in_strip(sy, 288, 32, 36, 4, theme::AMBER);
        fill_rect_in_strip(sy, 284, 37, 44, 4, rgb888_to_argb1555(255, 128, 72));
        fill_rect_in_strip(sy, 282, 42, 48, 3, theme::ACCENT2);
        fill_rect_in_strip(sy, 282, 46, 48, 3, theme::ACCENT2);
        // Horizon neon bar + retro floor grid lines
        fill_rect_in_strip(sy, 13, 50, 334, 1, theme::ACCENT2);
        fill_rect_in_strip(sy, 13, 54, 334, 1, theme::TRACK_D);
        fill_rect_in_strip(sy, 13, 59, 334, 1, theme::BORDER);
        for (int gx = 38; gx <= 326; gx += 36) {
            fill_rect_in_strip(sy, gx, 51, 1, 12, theme::TRACK_D);
        }
        // Outer neon banner frame
        fill_rect_in_strip(sy, 12, 25, 336, 1, theme::BORDER);
        fill_rect_in_strip(sy, 12, 63, 336, 1, theme::ACCENT);
        fill_rect_in_strip(sy, 12, 25, 1, 39, theme::BORDER);
        fill_rect_in_strip(sy, 347, 25, 1, 39, theme::BORDER);
        // Hero banner branding text
        draw_text_in_strip(sy, 22, 29, "GAME BUB // GEM OS", theme::TEXT, 24);
        draw_text_in_strip(sy, 22, 40, "v" GEM_OS_VERSION, theme::AMBER, 20);
        draw_text_in_strip(sy, 22, 52, hero_sub, theme::ACCENT, 34);

        // 3. 5 Interactive Synthwave Tiles (2x2 + full-width bottom bar)
        for (int i = 0; i < 5; ++i) {
            const auto& t = tiles[i];
            const bool sel = (i == selected_tile);
            const uint16_t bg     = sel ? theme::SEL_DK : theme::PANEL;
            const uint16_t border = sel ? t.accent      : theme::BORDER;

            fill_rect_in_strip(sy, t.x, t.y, t.w, t.h, bg);
            fill_rect_in_strip(sy, t.x, t.y, t.w, sel ? 2 : 1, border);
            fill_rect_in_strip(sy, t.x, t.y + t.h - 1, t.w, 1, border);
            fill_rect_in_strip(sy, t.x, t.y, sel ? 3 : 1, t.h, border);
            fill_rect_in_strip(sy, t.x + t.w - 1, t.y, 1, t.h, border);

            // Pixel-art icon badge box (26x22)
            const int ix = t.x + 8;
            const int iy = t.wide ? (t.y + 11) : (t.y + 5);
            fill_rect_in_strip(sy, ix, iy, 26, 22, theme::BG_DARK);
            fill_rect_in_strip(sy, ix, iy, 26, 1, t.accent);
            fill_rect_in_strip(sy, ix, iy + 21, 26, 1, theme::BORDER);

            if (i == 0) {
                // Gamepad pixel icon
                fill_rect_in_strip(sy, ix + 3, iy + 6, 20, 10, t.accent);
                fill_rect_in_strip(sy, ix + 5, iy + 8, 6, 2, theme::BG_DARK);
                fill_rect_in_strip(sy, ix + 7, iy + 6, 2, 6, theme::BG_DARK);
                fill_rect_in_strip(sy, ix + 17, iy + 8, 2, 2, theme::ACCENT2);
                fill_rect_in_strip(sy, ix + 20, iy + 10, 2, 2, theme::AMBER);
            } else if (i == 1) {
                // FPGA Core microchip pixel icon
                fill_rect_in_strip(sy, ix + 6, iy + 5, 14, 12, t.accent);
                fill_rect_in_strip(sy, ix + 9, iy + 8, 8, 6, theme::BG_DARK);
                fill_rect_in_strip(sy, ix + 11, iy + 10, 4, 2, theme::ACCENT);
                fill_rect_in_strip(sy, ix + 3, iy + 7, 3, 2, theme::DIM);
                fill_rect_in_strip(sy, ix + 3, iy + 13, 3, 2, theme::DIM);
                fill_rect_in_strip(sy, ix + 20, iy + 7, 3, 2, theme::DIM);
                fill_rect_in_strip(sy, ix + 20, iy + 13, 3, 2, theme::DIM);
            } else if (i == 2) {
                // Folder pixel icon
                fill_rect_in_strip(sy, ix + 3, iy + 4, 9, 3, t.accent);
                fill_rect_in_strip(sy, ix + 3, iy + 7, 20, 11, t.accent);
                fill_rect_in_strip(sy, ix + 5, iy + 10, 16, 6, theme::BG_DARK);
                fill_rect_in_strip(sy, ix + 7, iy + 12, 12, 2, theme::TEXT);
            } else if (i == 3) {
                // Sliders / Settings pixel icon
                fill_rect_in_strip(sy, ix + 4, iy + 5, 18, 2, theme::BORDER);
                fill_rect_in_strip(sy, ix + 13, iy + 3, 4, 6, t.accent);
                fill_rect_in_strip(sy, ix + 4, iy + 11, 18, 2, theme::BORDER);
                fill_rect_in_strip(sy, ix + 7, iy + 9, 4, 6, theme::ACCENT);
                fill_rect_in_strip(sy, ix + 4, iy + 17, 18, 2, theme::BORDER);
                fill_rect_in_strip(sy, ix + 16, iy + 15, 4, 6, theme::ACCENT2);
            } else {
                // Cartridge / Power pixel icon
                fill_rect_in_strip(sy, ix + 6, iy + 3, 14, 16, t.accent);
                fill_rect_in_strip(sy, ix + 8, iy + 5, 10, 6, theme::BG_DARK);
                fill_rect_in_strip(sy, ix + 9, iy + 14, 8, 3, theme::AMBER);
            }

            if (t.wide) {
                draw_text_in_strip(sy, t.x + 42, t.y + 9,  t.title, sel ? theme::TEXT : t.accent, 28);
                draw_text_in_strip(sy, t.x + 42, t.y + 24, t.subtitle, sel ? theme::TEXT : theme::DIM, 36);
            } else {
                draw_text_in_strip(sy, t.x + 40, t.y + 12, t.title, sel ? theme::TEXT : t.accent, 15);
                draw_text_in_strip(sy, t.x + 10, t.y + 32, t.subtitle, sel ? theme::TEXT : theme::DIM, 18);
            }
        }

        // 4. Footer bar
        fill_rect_in_strip(sy, 0, 218, WIDTH, 22, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 218, WIDTH, 1, theme::BORDER);
        draw_text_in_strip(sy, 8, 225, "D-Pad:Move  A:Open  X:Cores  START:Set", theme::DIM, 42);

        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_power_menu(hal::FpgaBus& fpga, int selected_row, bool is_gb_cart) {
    if (!strip_) return;

    struct PowerOpt {
        const char* title;
        const char* desc;
        uint16_t    accent;
    };
    const PowerOpt opts[6] = {
        { "Boot Physical Cartridge", is_gb_cart ? "Slot: GB/GBC Mode  (X: Cheats)" : "Slot: GBA Mode  (X: Cheats)", theme::ACCENT  },
        { "Cartridge Cheats & Info", "Identify cart, download & toggle cheats",                                        theme::WIFI_ON },
        { "FlashGBX Cart Utility",   "Dump/flash GB, GBC & GBA carts over USB",                                        theme::GBC     },
        { "Sleep Mode",              "Low-power standby (Wake: POWER)",                                                 theme::AMBER   },
        { "Reboot System",           "Clean restart of GemOS firmware",                                                 theme::AMBER   },
        { "Power Off",               "Clean shutdown (Hold POWER to boot)",                                             theme::ACCENT2 },
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, "POWER & CARTRIDGE", theme::ACCENT2, 28);

        for (int i = 0; i < 6; ++i) {
            const int cy = 27 + i * 31;
            const bool sel = (i == selected_row);
            fill_rect_in_strip(sy, 14, cy, 332, 27, sel ? theme::SEL_DK : theme::PANEL);
            fill_rect_in_strip(sy, 14, cy, 332, sel ? 2 : 1, sel ? opts[i].accent : theme::BORDER);
            fill_rect_in_strip(sy, 14, cy + 26, 332, 1, sel ? opts[i].accent : theme::BORDER);
            fill_rect_in_strip(sy, 14, cy, sel ? 4 : 2, 27, opts[i].accent);
            fill_rect_in_strip(sy, 345, cy, 1, 27, sel ? opts[i].accent : theme::BORDER);

            draw_text_in_strip(sy, 26, cy + 4,  opts[i].title, sel ? theme::TEXT : opts[i].accent, 34);
            draw_text_in_strip(sy, 26, cy + 15, opts[i].desc,  sel ? theme::TEXT : theme::DIM, 39);
        }

        draw_footer_bar(sy, "A:Confirm   X:Cart Cheats   B:Home");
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
    if (!strip_) return;
    if (in_game) {
        last_hud_y0_ = -1;
        last_hud_y1_ = -1;
    }

    const char* cancel_desc = !in_game          ? "Dismiss power menu"
                            : over_ingame_menu  ? "Return to game menu"
                                                : "Return to game";
    struct DialogOpt {
        const char* title;
        const char* desc;
        uint16_t    accent;
    };
    const DialogOpt opts[4] = {
        { "Sleep Mode",    "Low-power standby (Wake: POWER)",                         theme::ACCENT  },
        { "Reboot System", in_game ? "Save game & cleanly restart" : "Clean restart", theme::AMBER   },
        { "Power Off",     in_game ? "Save game & shut down" : "Clean shutdown",      theme::ACCENT2 },
        { "Cancel",        cancel_desc,                                               theme::WIFI_ON },
    };

    char batt_buf[16]{};
    if (batt_pct >= 0) {
        const int clamped_pct = std::clamp(batt_pct, 0, 100);
        std::snprintf(batt_buf, sizeof(batt_buf), "%s%d%%", batt_charging ? "CHG " : "BAT ", clamped_pct);
    } else {
        std::snprintf(batt_buf, sizeof(batt_buf), "PWR");
    }
    const int batt_w = static_cast<int>(std::strlen(batt_buf)) * 8;

    constexpr int CX = 28, CY = 20, CW = 304, CH = 200;
    constexpr int HDR_H = 24;
    constexpr int FTR_H = 18;
    constexpr int ROW_X = CX + 12;
    constexpr int ROW_W = CW - 24;
    constexpr int ROW_H = 31;
    constexpr int ROW_STEP = 36;
    constexpr int ROWS_Y = CY + HDR_H + 9;
    constexpr int FTR_Y = CY + CH - FTR_H;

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

            draw_text_in_strip(sy, CX + 12, CY + 8, "POWER MENU", osd_theme::WHITE, 20);
            draw_text_in_strip(sy, CX + CW - 12 - batt_w, CY + 8, batt_buf, osd_theme::GRAY, 12);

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
                draw_text_in_strip(sy, ROW_X + 12, ry + 5,  opts[i].title, tcol, 32);
                draw_text_in_strip(sy, ROW_X + 12, ry + 18, opts[i].desc,  dcol, 32);
            }

            fill_rect_in_strip(sy, CX + 1, FTR_Y, CW - 2, 1, osd_theme::GRAY);
            const char* ig_ftr = over_ingame_menu ? "U/D:Pick A:Select B/PWR:Back"
                                                  : "U/D:Pick A:Select B/PWR:Resume";
            draw_text_in_strip(sy, CX + 12, FTR_Y + 5, ig_ftr, osd_theme::GRAY, 35);
            draw_overlays_in_strip(sy, /*mono_2bit=*/true);
        } else {
            // Full retro synthwave neon modal on OS menus (ARGB1555)
            fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
            // Subtle synthwave horizon grid accent lines framing the modal
            fill_rect_in_strip(sy, 0, 10, WIDTH, 1, theme::TRACK_D);
            fill_rect_in_strip(sy, 0, 229, WIDTH, 1, theme::TRACK_D);

            // Floating midnight card with dual cyan/magenta synthwave top beam
            fill_rect_in_strip(sy, CX, CY, CW, CH, theme::PANEL);
            fill_rect_in_strip(sy, CX, CY, CW, HDR_H, theme::BAR_DK);
            fill_rect_in_strip(sy, CX, CY, CW / 2, 2, theme::ACCENT);
            fill_rect_in_strip(sy, CX + CW / 2, CY, CW - CW / 2, 2, theme::ACCENT2);
            fill_rect_in_strip(sy, CX, CY + HDR_H - 1, CW / 2, 1, theme::ACCENT);
            fill_rect_in_strip(sy, CX + CW / 2, CY + HDR_H - 1, CW - CW / 2, 1, theme::ACCENT2);
            fill_rect_in_strip(sy, CX, CY + 2, 1, CH - 2, theme::BORDER);
            fill_rect_in_strip(sy, CX + CW - 1, CY + 2, 1, CH - 2, theme::BORDER);
            fill_rect_in_strip(sy, CX, CY + CH - 1, CW, 1, theme::ACCENT2);

            draw_text_in_strip(sy, CX + 12, CY + 8, "POWER MENU", theme::ACCENT, 20);
            const uint16_t bcol = (batt_pct >= 0 && batt_pct <= 20 && !batt_charging)
                                      ? theme::WARN
                                      : (batt_charging ? theme::WIFI_ON : theme::ACCENT2);
            draw_text_in_strip(sy, CX + CW - 12 - batt_w, CY + 8, batt_buf, bcol, 12);

            for (int i = 0; i < 4; ++i) {
                const int ry = ROWS_Y + i * ROW_STEP;
                const bool sel = (i == selected_row);
                fill_rect_in_strip(sy, ROW_X, ry, ROW_W, ROW_H, sel ? theme::SEL_DK : theme::BAR);
                fill_rect_in_strip(sy, ROW_X, ry, ROW_W, sel ? 2 : 1, sel ? opts[i].accent : theme::BORDER);
                fill_rect_in_strip(sy, ROW_X, ry + ROW_H - 1, ROW_W, 1, sel ? opts[i].accent : theme::BORDER);
                fill_rect_in_strip(sy, ROW_X, ry, sel ? 4 : 2, ROW_H, opts[i].accent);
                fill_rect_in_strip(sy, ROW_X + ROW_W - 1, ry, 1, ROW_H, sel ? opts[i].accent : theme::BORDER);

                draw_text_in_strip(sy, ROW_X + 12, ry + 5,  opts[i].title, sel ? theme::TEXT : opts[i].accent, 32);
                draw_text_in_strip(sy, ROW_X + 12, ry + 18, opts[i].desc,  sel ? theme::TEXT : theme::DIM, 32);
            }

            fill_rect_in_strip(sy, CX + 1, FTR_Y, CW - 2, FTR_H - 1, theme::BAR_DK);
            fill_rect_in_strip(sy, CX + 1, FTR_Y, CW - 2, 1, theme::BORDER);
            draw_text_in_strip(sy, CX + 12, FTR_Y + 5, "U/D:Pick  A:Confirm  B/PWR:Back", theme::DIM, 35);
            draw_overlays_in_strip(sy);
        }
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_settings_hub(hal::FpgaBus& fpga, int selected_cat, const SettingsViewState& st) {
    if (!strip_) return;

    char disp_sub[40], dock_sub[40], net_sub[40];
    std::snprintf(disp_sub, sizeof(disp_sub), "Vol %d%% | Bri %d%% | HUD %s | %s",
                  (static_cast<int>(st.volume) * 100 + 127) / 255,
                  static_cast<int>(st.brightness * 100.0f + 0.5f),
                  st.perf_osd_enabled ? "ON" : "OFF",
                  st.ui_classic ? "Classic" : "Modern");
    if (st.docked) {
        std::snprintf(dock_sub, sizeof(dock_sub), "Docked (%s) | Pads: %lu",
                      st.dock_use_builtin ? "LCD" : "HDMI",
                      static_cast<unsigned long>(st.dock_gamepads));
    } else {
        std::snprintf(dock_sub, sizeof(dock_sub), "Screen: %s | Swap ABXY: %s",
                      st.dock_use_builtin ? "LCD" : "HDMI",
                      st.dock_swap_abxy ? "ON" : "OFF");
    }
    if (st.wifi_state == net::WifiState::Off) {
        std::snprintf(net_sub, sizeof(net_sub), "%s",
                      st.ui_classic ? "Wi-Fi OFF | File Mgr | USB SD"
                                    : "Wi-Fi OFF | USB SD | Time Zone");
    } else if (st.wifi_state == net::WifiState::Active) {
        std::snprintf(net_sub, sizeof(net_sub),
                      st.ui_classic ? "Wi-Fi: %s | Files | USB SD"
                                    : "Wi-Fi: %s | USB SD | TZ",
                      st.ssid.c_str());
    } else {
        std::snprintf(net_sub, sizeof(net_sub), "%s",
                      st.ui_classic ? "Wi-Fi IDLE (Save) | Files | USB"
                                    : "Wi-Fi IDLE (Save) | USB SD | TZ");
    }

    struct CatSpec {
        const char* name;
        const char* sub;
        uint16_t    accent;
    };
    const CatSpec cats[5] = {
        { "Display & Audio",      disp_sub,                                 theme::ACCENT  },
        { "Emulation & Cores",    st.ui_classic ? "Palette, GBP, Cart, FlashGBX, Art"
                                                : "DMG Palette, Color, GBP, Box Art", theme::GBC },
        { "Dock & Controllers",   dock_sub,                                 theme::WIFI_ON },
        { "Network & Storage",    net_sub,                                  theme::AMBER   },
        { "System & Maintenance", "Power Hold, Diagnostics, About, Reset",  theme::ACCENT2 },
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, "SETTINGS  v" GEM_OS_VERSION, theme::TEXT, 32);

        for (int i = 0; i < 5; ++i) {
            const int cy = 29 + i * 36;
            const bool sel = (i == selected_cat);
            fill_rect_in_strip(sy, 14, cy, 332, 30, sel ? theme::SEL_DK : theme::PANEL);
            fill_rect_in_strip(sy, 14, cy, 332, sel ? 2 : 1, sel ? cats[i].accent : theme::BORDER);
            fill_rect_in_strip(sy, 14, cy + 29, 332, 1, sel ? cats[i].accent : theme::BORDER);
            fill_rect_in_strip(sy, 14, cy, sel ? 4 : 2, 30, cats[i].accent);
            fill_rect_in_strip(sy, 345, cy, 1, 30, sel ? cats[i].accent : theme::BORDER);

            draw_text_in_strip(sy, 26, cy + 5,  cats[i].name, sel ? theme::TEXT : cats[i].accent, 30);
            draw_text_in_strip(sy, 26, cy + 17, cats[i].sub,  sel ? theme::TEXT : theme::DIM, 37);
            draw_text_in_strip(sy, 330, cy + 11, ">", sel ? cats[i].accent : theme::DIM, 1);
        }

        draw_footer_bar(sy, "A:Open Category  SEL:Shot  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_settings_category(hal::FpgaBus& fpga,
                                            SettingsCategory cat,
                                            const std::vector<SettingsItem>& items,
                                            int selected_row,
                                            const SettingsViewState& st) {
    if (!strip_) return;

    const char* title = "SETTINGS";
    uint16_t accent = theme::ACCENT;
    switch (cat) {
        case SettingsCategory::DisplayAudio:   title = "SETTINGS > DISPLAY & AUDIO";   accent = theme::ACCENT;  break;
        case SettingsCategory::Emulation:      title = "SETTINGS > EMULATION & CORES"; accent = theme::GBC;     break;
        case SettingsCategory::DockInput:      title = "SETTINGS > DOCK & INPUT";      accent = theme::WIFI_ON; break;
        case SettingsCategory::NetworkStorage: title = "SETTINGS > NETWORK & STORAGE"; accent = theme::AMBER;   break;
        case SettingsCategory::System:         title = "SETTINGS > SYSTEM";            accent = theme::ACCENT2; break;
        default: break;
    }

    char info_line[64]{};
    if (cat == SettingsCategory::DockInput) {
        if (st.docked) {
            std::snprintf(info_line, sizeof(info_line), "Dock: v%s (%08lX) Pads:%lu",
                          st.dock_fw.empty() ? "?" : st.dock_fw.c_str(),
                          static_cast<unsigned long>(st.dock_serial),
                          static_cast<unsigned long>(st.dock_gamepads));
        } else {
            std::snprintf(info_line, sizeof(info_line), "Dock: Not connected (plug into Dock)");
        }
    } else if (cat == SettingsCategory::NetworkStorage) {
        if (st.wifi_state == net::WifiState::Off) {
            std::snprintf(info_line, sizeof(info_line), "Wi-Fi: OFF (0 mA Power Save)");
        } else if (st.wifi_state == net::WifiState::Active) {
            std::snprintf(info_line, sizeof(info_line), "Wi-Fi: %s (%s)", st.ssid.c_str(), st.ip.c_str());
        } else if (!st.ssid.empty() && st.wifi_parked) {
            std::snprintf(info_line, sizeof(info_line), "Wi-Fi: Parked/Idle (%s)", st.ssid.c_str());
        } else if (!st.ssid.empty()) {
            std::snprintf(info_line, sizeof(info_line), "Wi-Fi: Connecting to %s...", st.ssid.c_str());
        } else {
            std::snprintf(info_line, sizeof(info_line), "Wi-Fi: Idle (Not configured)");
        }
    } else if (cat == SettingsCategory::DisplayAudio) {
        std::snprintf(info_line, sizeof(info_line), "Home Style switches Modern / Classic UI");
    } else if (cat == SettingsCategory::System) {
        if (st.usb_jtag_mode) {
            std::snprintf(info_line, sizeof(info_line), "USB JTAG override ON (toggle in Diag)");
        } else {
            std::snprintf(info_line, sizeof(info_line), "1s Power Hold: Require 1s hold to boot");
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH, 1, accent);
        draw_text_in_strip(sy, 8, 7, title, accent, 42);

        for (size_t i = 0; i < items.size() && i < 8; ++i) {
            const int ry = 32 + static_cast<int>(i) * 20;
            draw_settings_row_in_strip(sy, ry, items[i], static_cast<int>(i) == selected_row, st);
        }

        if (info_line[0]) {
            fill_rect_in_strip(sy, 10, 194, 340, 20, theme::PANEL);
            fill_rect_in_strip(sy, 10, 194, 340, 1, theme::BORDER);
            draw_text_in_strip(sy, 18, 200, info_line,
                               (cat == SettingsCategory::DockInput && st.docked) ? theme::ACCENT : theme::DIM, 40);
        }

        draw_footer_bar(sy, "L/R:Adjust  A:Select  SEL:Shot  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_hud_config(hal::FpgaBus& fpga, const PerfOsdConfig& cfg, int selected_row) {
    if (!strip_) return;

    struct HudRow {
        const char* label;
        std::string value;
        bool        is_on;
    };
    const HudRow rows[11] = {
        { "In-Game HUD",   cfg.enabled ? "[ ON  ]" : "[ OFF ]",                                         cfg.enabled },
        { "Position",      std::string("< ") + PerfOsdConfig::position_label(cfg.position) + " >",       true },
        { "Style",         std::string("< ") + PerfOsdConfig::style_label(cfg.style) + " >",             true },
        { "Refresh Rate",  std::string("< ") + PerfOsdConfig::refresh_label(cfg.refresh_mode) + " >",    true },
        { "Show FPS",      cfg.has_metric(perf_metric::FPS)     ? "[ ON  ]" : "[ OFF ]", cfg.has_metric(perf_metric::FPS) },
        { "Show CPU %",    cfg.has_metric(perf_metric::CPU)     ? "[ ON  ]" : "[ OFF ]", cfg.has_metric(perf_metric::CPU) },
        { "Show Free RAM", cfg.has_metric(perf_metric::RAM)     ? "[ ON  ]" : "[ OFF ]", cfg.has_metric(perf_metric::RAM) },
        { "Show Battery",  cfg.has_metric(perf_metric::BATTERY) ? "[ ON  ]" : "[ OFF ]", cfg.has_metric(perf_metric::BATTERY) },
        { "Power Draw mA", cfg.has_metric(perf_metric::POWER)   ? "[ ON  ]" : "[ OFF ]", cfg.has_metric(perf_metric::POWER) },
        { "Show Clock",    cfg.has_metric(perf_metric::CLOCK)   ? "[ ON  ]" : "[ OFF ]", cfg.has_metric(perf_metric::CLOCK) },
        { "FPGA Stall %",  cfg.has_metric(perf_metric::STALL)   ? "[ ON  ]" : "[ OFF ]", cfg.has_metric(perf_metric::STALL) },
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, "IN-GAME PERFORMANCE HUD", theme::ACCENT, 34);

        for (int i = 0; i < 11; ++i) {
            const int ry = 26 + i * 17;
            const bool sel = (i == selected_row);
            if (sel) {
                fill_rect_in_strip(sy, 12, ry - 2, 336, 14, theme::SEL_DK);
                fill_rect_in_strip(sy, 12, ry - 2, 3, 14, theme::ACCENT);
            }
            draw_text_in_strip(sy, 22, ry + 1, rows[i].label, theme::TEXT, 18);
            const uint16_t vcol = (i >= 1 && i <= 3) ? theme::ACCENT : (rows[i].is_on ? theme::FILL : theme::DIM);
            draw_text_in_strip(sy, 184, ry + 1, rows[i].value.c_str(), vcol, 19);
        }

        draw_footer_bar(sy, "A/L/R:Toggle or Cycle   B:Back");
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
    if (!strip_) return;

    std::string shown_path = cur_path;
    if (shown_path.size() > 35) {
        shown_path = "..." + shown_path.substr(shown_path.size() - 32);
    }
    const bool has_clip = !clipboard_banner.empty();
    const int list_top  = has_clip ? 42 : 26;
    const int max_vis   = has_clip ? 11 : 12;

    char count_buf[24]{};
    if (!entries.empty()) {
        std::snprintf(count_buf, sizeof(count_buf), "%d/%d",
                      cursor_idx + 1, static_cast<int>(entries.size()));
    }

    std::string vis_names[12];
    for (int vi = 0; vi < max_vis && (scroll_top + vi) < static_cast<int>(entries.size()); ++vi) {
        const int idx = scroll_top + vi;
        const auto& e = entries[idx];
        if (idx == cursor_idx) {
            configure_marquee(e.name, 14, 33 * 8, list_top + vi * 15 + 1, theme::TEXT, theme::SEL_DK);
        } else {
            vis_names[vi] = format_truncated_middle(e.name, 33);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::GBC);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT);
        draw_text_in_strip(sy, 8, 7, "FILES:", theme::GBC, 6);
        draw_text_in_strip(sy, 60, 7, shown_path.c_str(), theme::TEXT, 36);

        if (has_clip) {
            fill_rect_in_strip(sy, 6, 24, 348, 14, theme::TRACK_D);
            fill_rect_in_strip(sy, 6, 24, 3, 14, theme::AMBER);
            draw_text_in_strip(sy, 14, 27, clipboard_banner.c_str(), theme::AMBER, 41);
        }

        if (entries.empty()) {
            draw_text_in_strip(sy, 20, 96, "Folder is empty", theme::DIM, 24);
            draw_text_in_strip(sy, 20, 114, "Press Y for New Folder or Paste", theme::ACCENT, 36);
        } else {
            for (int vi = 0; vi < max_vis && (scroll_top + vi) < static_cast<int>(entries.size()); ++vi) {
                const int idx = scroll_top + vi;
                const auto& e = entries[idx];
                const int ry  = list_top + vi * 15;
                const bool sel = (idx == cursor_idx);

                if (sel) {
                    fill_rect_in_strip(sy, 6, ry - 2, 348, 14, theme::SEL_DK);
                    fill_rect_in_strip(sy, 6, ry - 2, 3, 14, theme::GBC);
                }

                uint16_t name_col = sel ? theme::TEXT : (e.is_dir ? theme::ACCENT : (e.is_rom ? theme::WIFI_ON : theme::DIM));
                if (sel) {
                    draw_text_clipped_in_strip(sy, 14, 33 * 8, 14 - active_marquee_offset(),
                                               ry + 1, e.name.c_str(), name_col);
                } else {
                    draw_text_in_strip(sy, 14, ry + 1, vis_names[vi].c_str(), name_col, 33);
                }

                if (e.is_dir) {
                    draw_text_in_strip(sy, 304, ry + 1, "[DIR]", theme::ACCENT, 5);
                } else {
                    char sbuf[24];
                    format_file_size(e.size_bytes, sbuf, sizeof(sbuf));
                    int sx = 348 - static_cast<int>(std::strlen(sbuf)) * 8;
                    draw_text_in_strip(sy, sx, ry + 1, sbuf, sel ? theme::TEXT : theme::DIM, 8);
                }
            }
        }

        fill_rect_in_strip(sy, 0, 218, WIDTH, 22, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 218, WIDTH, 1, theme::BORDER);
        draw_text_in_strip(sy, 8, 225, footer_hint.c_str(), theme::DIM, 35);
        if (count_buf[0]) {
            int cx = WIDTH - static_cast<int>(std::strlen(count_buf)) * 8 - 8;
            draw_text_in_strip(sy, cx, 225, count_buf, theme::GBC, 10);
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
    if (!strip_) return;

    const int n = static_cast<int>(actions.size());
    const int card_w = 276;
    const int card_x = (WIDTH - card_w) / 2;
    const int card_h = std::min(198, 46 + n * 18 + 18);
    const int card_y = (HEIGHT - card_h) / 2;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, card_x, card_y, card_w, card_h, theme::PANEL);
        fill_rect_in_strip(sy, card_x, card_y, card_w, 2, theme::GBC);
        fill_rect_in_strip(sy, card_x, card_y + card_h - 1, card_w, 1, theme::BORDER);
        fill_rect_in_strip(sy, card_x, card_y, 1, card_h, theme::BORDER);
        fill_rect_in_strip(sy, card_x + card_w - 1, card_y, 1, card_h, theme::BORDER);

        draw_text_in_strip(sy, card_x + 12, card_y + 8,  is_dir ? "FOLDER ACTIONS" : "FILE ACTIONS", theme::GBC, 24);
        draw_text_in_strip(sy, card_x + 12, card_y + 22, item_name.c_str(), theme::DIM, 31);
        fill_rect_in_strip(sy, card_x + 8, card_y + 34, card_w - 16, 1, theme::BORDER);

        for (int i = 0; i < n; ++i) {
            const int ry = card_y + 42 + i * 18;
            const bool sel = (i == selected_idx);
            const bool is_del = (actions[i].find("Delete") != std::string::npos);
            if (sel) {
                fill_rect_in_strip(sy, card_x + 8, ry - 2, card_w - 16, 14, theme::SEL_DK);
                fill_rect_in_strip(sy, card_x + 8, ry - 2, 3, 14, is_del ? theme::WARN : theme::ACCENT);
            }
            uint16_t col = is_del ? theme::WARN : (sel ? theme::TEXT : theme::DIM);
            draw_text_in_strip(sy, card_x + 18, ry + 1, actions[i].c_str(), col, 30);
        }

        draw_text_in_strip(sy, card_x + 12, card_y + card_h - 14, "A:Select   B:Cancel", theme::DIM, 28);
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
    if (!strip_) return;

    const uint16_t accent = is_danger ? theme::WARN : theme::ACCENT;
    constexpr int CX = 12, CY = 40, CW = 336, CH = 152;
    constexpr int BW = 144, BH = 28;
    constexpr int BX_L = CX + 16;
    constexpr int BX_R = CX + 176;
    constexpr int BY   = CY + 104;

    const std::string& left_lbl = cancel_label.empty() ? std::string("Cancel") : cancel_label;
    const int llen = std::min<int>(static_cast<int>(left_lbl.size()), 17);
    const int rlen = std::min<int>(static_cast<int>(confirm_label.size()), 17);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, CX, CY, CW, CH, theme::PANEL);
        fill_rect_in_strip(sy, CX, CY, CW, 2, accent);
        fill_rect_in_strip(sy, CX, CY + CH - 1, CW, 1, accent);
        fill_rect_in_strip(sy, CX, CY, 1, CH, accent);
        fill_rect_in_strip(sy, CX + CW - 1, CY, 1, CH, accent);

        draw_text_in_strip(sy, CX + 12, CY + 12, title.c_str(), accent, 39);
        fill_rect_in_strip(sy, CX + 10, CY + 26, CW - 20, 1, theme::BORDER);

        draw_text_in_strip(sy, CX + 12, CY + 36, line1.c_str(), theme::TEXT, 39);
        draw_text_in_strip(sy, CX + 12, CY + 52, line2.c_str(), theme::DIM,  39);
        if (!line3.empty()) {
            draw_text_in_strip(sy, CX + 12, CY + 68, line3.c_str(),
                               is_danger ? theme::TEXT : theme::ACCENT, 39);
        }

        // Two wide symmetric buttons: Cancel/Left and Confirm/Right
        const uint16_t lbg = !confirm_selected ? theme::SEL : theme::KEY;
        const uint16_t rbg =  confirm_selected ? (is_danger ? theme::WARN : theme::SEL) : theme::KEY;
        fill_rect_in_strip(sy, BX_L, BY, BW, BH, lbg);
        fill_rect_in_strip(sy, BX_R, BY, BW, BH, rbg);
        if (!confirm_selected) {
            fill_rect_in_strip(sy, BX_L, BY, BW, 2, theme::ACCENT);
        } else {
            fill_rect_in_strip(sy, BX_R, BY, BW, 2, is_danger ? theme::TEXT : theme::ACCENT);
        }

        draw_text_in_strip(sy, BX_L + std::max(4, (BW - llen * 8) / 2), BY + 10,
                           left_lbl.c_str(), theme::TEXT, llen);
        draw_text_in_strip(sy, BX_R + std::max(4, (BW - rlen * 8) / 2), BY + 10,
                           confirm_label.c_str(), theme::TEXT, rlen);

        draw_footer_bar(sy, "L/R:Choose   A:Confirm   B:Cancel");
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
    if (!strip_) return;

    constexpr int kVis = 7;
    const int total = static_cast<int>(rows.size());
    int scroll_top = 0;
    if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
    if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, (header_title && header_title[0]) ? header_title : "ROM OPTIONS", theme::ACCENT, 24);
        draw_text_in_strip(sy, WIDTH - 44, 7, sys_tag.c_str(), theme::ACCENT2, 4);

        // ROM Title & Cheat status header card
        fill_rect_in_strip(sy, 12, 28, 336, 36, theme::PANEL);
        fill_rect_in_strip(sy, 12, 28, 336, 1, theme::BORDER);
        fill_rect_in_strip(sy, 12, 63, 336, 1, theme::BORDER);
        fill_rect_in_strip(sy, 12, 28, 3, 36, theme::ACCENT);
        draw_text_in_strip(sy, 22, 34, rom_title.c_str(), theme::TEXT, 38);
        draw_text_in_strip(sy, 22, 49, cheat_status.c_str(), cheat_ready ? theme::WIFI_ON : theme::DIM, 38);

        for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
            const int idx = scroll_top + vis;
            const int ry = 74 + vis * 19;
            const bool sel = (idx == selected_idx);
            const auto& r = rows[static_cast<size_t>(idx)];

            if (sel) {
                fill_rect_in_strip(sy, 12, ry - 2, 336, 15, theme::SEL_DK);
                fill_rect_in_strip(sy, 12, ry - 2, 3, 15, r.is_danger ? theme::WARN : theme::ACCENT);
            }
            const uint16_t lcol = r.is_danger ? theme::WARN : (r.is_accent ? theme::ACCENT : (sel ? theme::TEXT : theme::DIM));
            if (r.value.empty()) {
                draw_text_in_strip(sy, 22, ry + 1, r.label.c_str(), lcol, 38);
            } else {
                draw_text_in_strip(sy, 22, ry + 1, r.label.c_str(), lcol, 22);
                int vlen = std::min<int>(static_cast<int>(r.value.size()), 16);
                int vx = 340 - vlen * 8;
                draw_text_in_strip(sy, vx, ry + 1, r.value.c_str(), sel ? theme::TEXT : theme::ACCENT, vlen);
            }
        }

        draw_footer_bar(sy, "A:Select   L/R:Change   B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_cart_options(hal::FpgaBus& fpga,
                                       const CartInfoView& info,
                                       const std::vector<InGameMenuRow>& rows,
                                       int selected_idx) {
    if (!strip_) return;

    // Open cached .raw GBAR box art (if available) for zero-copy strip streaming
    core::ScopedFile art_file;
    net::ArtHeader art_hdr{};
    int art_ox = 0, art_oy = 0;
    int art_next_row = 0;
    uint16_t art_line[148]{};
    if (!info.art_path.empty()) {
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

    // Wrap game title cleanly across up to 2 lines (24 chars each)
    std::string tline1, tline2;
    bool tline2_is_sub = false;
    if (info.display_title.size() <= 24) {
        tline1 = info.display_title;
        if (!info.subtitle.empty()) {
            tline2 = info.subtitle;
            tline2_is_sub = true;
        }
    } else {
        size_t brk = info.display_title.rfind(' ', 24);
        if (brk == std::string::npos || brk < 10) brk = 24;
        tline1 = info.display_title.substr(0, brk);
        size_t s2 = (brk < info.display_title.size() && info.display_title[brk] == ' ') ? (brk + 1) : brk;
        tline2 = info.display_title.substr(s2);
    }

    uint16_t sys_col = theme::ACCENT;
    if (info.sys_badge == "GB")       sys_col = theme::GB;
    else if (info.sys_badge == "GBC") sys_col = theme::GBC;

    constexpr int kVis = 7;
    const int total = static_cast<int>(rows.size());
    int scroll_top = 0;
    if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
    if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);

    const int hlen = std::min<int>(static_cast<int>(info.header_title.size()), 16);
    const int clen = std::min<int>(static_cast<int>(info.crc_text.size()), 16);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);

        // Top header bar
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, sys_col);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, "CARTRIDGE INFO & CHEATS", theme::ACCENT, 24);

        if (info.cheat_mode) {
            fill_rect_in_strip(sy, 260, 4, 52, 13, theme::TRACK_D);
            draw_text_in_strip(sy, 266, 7, "CHEAT", theme::WIFI_ON, 5);
        }
        const int blen = std::min<int>(static_cast<int>(info.sys_badge.size()), 4);
        const int bpw  = std::max(28, blen * 8 + 10);
        const int bpx  = WIDTH - 6 - bpw;
        fill_rect_in_strip(sy, bpx, 4, bpw, 13, theme::TRACK_D);
        draw_text_in_strip(sy, bpx + (bpw - blen * 8) / 2, 7, info.sys_badge.c_str(), sys_col, blen);

        // Left Info Card (x=4..205, y=26..83)
        fill_rect_in_strip(sy, 4, 26, 202, 58, theme::PANEL);
        fill_rect_in_strip(sy, 4, 26, 202, 1, theme::BORDER);
        fill_rect_in_strip(sy, 4, 83, 202, 1, theme::BORDER);
        fill_rect_in_strip(sy, 205, 26, 1, 58, theme::BORDER);
        fill_rect_in_strip(sy, 4, 26, 3, 58, sys_col);

        draw_text_in_strip(sy, 11, 30, tline1.c_str(), theme::TEXT, 24);
        if (!tline2.empty()) {
            draw_text_in_strip(sy, 11, 41, tline2.c_str(), tline2_is_sub ? theme::DIM : theme::TEXT, 24);
        }
        draw_text_in_strip(sy, 11, 55, info.hw_spec.c_str(), theme::ACCENT, 24);
        const uint16_t scol = info.cheat_ready ? theme::WIFI_ON : (info.cheat_mode ? theme::AMBER : theme::DIM);
        draw_text_in_strip(sy, 11, 69, info.cheat_status.c_str(), scol, 24);

        // Left Action List (x=4..205, y=89..214, up to 7 visible rows)
        for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
            const int idx = scroll_top + vis;
            const int ry  = 91 + vis * 18;
            const bool sel = (idx == selected_idx);
            const auto& r  = rows[static_cast<size_t>(idx)];

            if (sel) {
                fill_rect_in_strip(sy, 4, ry - 2, 201, 14, theme::SEL_DK);
                fill_rect_in_strip(sy, 4, ry - 2, 3, 14, r.is_danger ? theme::WARN : theme::ACCENT);
            }
            const uint16_t lcol = r.is_danger ? theme::WARN
                                : (r.is_accent ? (sel ? theme::TEXT : theme::ACCENT)
                                               : (sel ? theme::TEXT : theme::DIM));
            if (r.value.empty()) {
                draw_text_in_strip(sy, 11, ry + 1, r.label.c_str(), lcol, 24);
            } else {
                const int vlen = std::min<int>(static_cast<int>(r.value.size()), 13);
                const int vx   = 202 - vlen * 8;
                const int max_l = std::max(6, (vx - 15) / 8);
                draw_text_in_strip(sy, 11, ry + 1, r.label.c_str(), lcol, max_l);
                draw_text_in_strip(sy, vx, ry + 1, r.value.c_str(), sel ? theme::TEXT : theme::ACCENT, vlen);
            }
        }

        if (total > kVis) {
            constexpr int track_y = 89;
            constexpr int track_h = 124;
            fill_rect_in_strip(sy, 207, track_y, 3, track_h, theme::PANEL);
            const int thumb_h = std::max(16, (track_h * kVis) / total);
            const int max_top = std::max(1, total - kVis);
            const int thumb_y = track_y + ((track_h - thumb_h) * scroll_top) / max_top;
            fill_rect_in_strip(sy, 207, thumb_y, 3, thumb_h, theme::ACCENT);
        }

        // Right Box-Art + Raw Header/CRC Card (x=212..355, y=26..213)
        fill_rect_in_strip(sy, 212, 26, 144, 188, theme::PANEL);
        fill_rect_in_strip(sy, 212, 26, 144, 2, info.cheat_mode ? theme::WIFI_ON : theme::ACCENT);
        fill_rect_in_strip(sy, 212, 213, 144, 1, theme::BORDER);
        fill_rect_in_strip(sy, 212, 26, 1, 188, theme::BORDER);
        fill_rect_in_strip(sy, 355, 26, 1, 188, theme::BORDER);

        if (art_file) {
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
                        std::memcpy(&strip_[row * WIDTH + art_ox], art_line, art_hdr.width * 2);
                    }
                    ++art_next_row;
                }
            }
        } else if (info.art_loading) {
            fill_rect_in_strip(sy, 222, 92, 124, 22, theme::TRACK_D);
            fill_rect_in_strip(sy, 222, 92, 124, 1, theme::ACCENT);
            fill_rect_in_strip(sy, 222, 113, 124, 1, theme::ACCENT);
            draw_text_in_strip(sy, 228, 99, "FETCHING ART...", theme::ACCENT, 15);
        } else {
            fill_rect_in_strip(sy, 234, 88, 100, 22, theme::TRACK_D);
            fill_rect_in_strip(sy, 234, 88, 100, 1, theme::BORDER);
            fill_rect_in_strip(sy, 234, 109, 100, 1, theme::BORDER);
            draw_text_in_strip(sy, 244, 95, "NO BOX ART", theme::DIM, 10);
            if (info.wifi_off) {
                draw_text_in_strip(sy, 248, 118, "Wi-Fi OFF", theme::WIFI_OF, 9);
            }
        }

        // Bottom caption inside Box Art card: raw ROM header title + CRC32
        fill_rect_in_strip(sy, 215, 179, 138, 1, theme::BORDER);
        if (hlen > 0) {
            draw_text_in_strip(sy, 212 + (144 - hlen * 8) / 2, 184, info.header_title.c_str(), theme::TEXT, hlen);
        }
        if (clen > 0) {
            draw_text_in_strip(sy, 212 + (144 - clen * 8) / 2, 198, info.crc_text.c_str(), theme::ACCENT, clen);
        }

        draw_footer_bar(sy, "A:Select  L/R:Set  SEL:Shot  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_rom_cheats(hal::FpgaBus& fpga,
                                     const std::string& rom_title,
                                     size_t enabled_cnt,
                                     size_t ready_cnt,
                                     const std::vector<InGameMenuRow>& rows,
                                     int selected_idx) {
    if (!strip_) return;

    char badge_buf[32];
    std::snprintf(badge_buf, sizeof(badge_buf), "%u/%u ON",
                  static_cast<unsigned>(enabled_cnt),
                  static_cast<unsigned>(ready_cnt));
    const int blen = static_cast<int>(std::strlen(badge_buf));

    constexpr int kVis = 10;
    const int total = static_cast<int>(rows.size());
    int scroll_top = 0;
    if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
    if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);

    std::string vis_labels[kVis];
    int vis_max_lchars[kVis]{};
    for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
        const int idx = scroll_top + vis;
        const auto& r = rows[static_cast<size_t>(idx)];
        const int vlen = std::min<int>(static_cast<int>(r.value.size()), 12);
        const int vx   = 342 - vlen * 8;
        const int max_lchars = std::max(8, (vx - 24) / 8);
        vis_max_lchars[vis] = max_lchars;
        if (idx == selected_idx) {
            configure_marquee(r.label, 18, max_lchars * 8, 48 + vis * 16 + 2, theme::TEXT, theme::SEL_DK);
        } else {
            vis_labels[vis] = format_truncated_end(r.label, max_lchars);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, "CHEATS", theme::ACCENT, 10);
        draw_text_in_strip(sy, WIDTH - 10 - blen * 8, 7, badge_buf,
                           enabled_cnt > 0 ? theme::WIFI_ON : theme::DIM, blen);

        // ROM Title bar
        fill_rect_in_strip(sy, 10, 25, 340, 17, theme::PANEL);
        fill_rect_in_strip(sy, 10, 25, 3, 17, theme::ACCENT2);
        draw_text_in_strip(sy, 18, 29, rom_title.c_str(), theme::TEXT, 40);

        if (rows.empty()) {
            draw_text_in_strip(sy, 24, 96, "No cheats found in file.", theme::DIM, 36);
        } else {
            for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
                const int idx = scroll_top + vis;
                const int ry  = 48 + vis * 16;
                const bool sel = (idx == selected_idx);
                const auto& r  = rows[static_cast<size_t>(idx)];

                if (sel) {
                    fill_rect_in_strip(sy, 10, ry - 1, 336, 14, theme::SEL_DK);
                    fill_rect_in_strip(sy, 10, ry - 1, 3, 14, r.is_accent ? theme::WIFI_ON : theme::ACCENT);
                }

                const int vlen = std::min<int>(static_cast<int>(r.value.size()), 12);
                const int vx   = 342 - vlen * 8;
                const int max_lchars = vis_max_lchars[vis];

                const uint16_t lcol = sel ? theme::TEXT : (r.is_accent ? theme::WIFI_ON : theme::DIM);
                const uint16_t vcol = r.is_accent ? theme::WIFI_ON : (sel ? theme::ACCENT : theme::DIM);

                if (sel) {
                    draw_text_clipped_in_strip(sy, 18, max_lchars * 8, 18 - active_marquee_offset(),
                                               ry + 2, r.label.c_str(), lcol);
                } else {
                    draw_text_in_strip(sy, 18, ry + 2, vis_labels[vis].c_str(), lcol, max_lchars);
                }
                if (vlen > 0) {
                    draw_text_in_strip(sy, vx, ry + 2, r.value.c_str(), vcol, vlen);
                }
            }

            // Minimal right-edge scrollbar when list exceeds one page
            if (total > kVis) {
                const int track_y = 48;
                const int track_h = kVis * 16 - 2;
                fill_rect_in_strip(sy, 350, track_y, 3, track_h, theme::PANEL);
                const int thumb_h = std::max(14, (track_h * kVis) / total);
                const int max_top = std::max(1, total - kVis);
                const int thumb_y = track_y + ((track_h - thumb_h) * scroll_top) / max_top;
                fill_rect_in_strip(sy, 350, thumb_y, 3, thumb_h, theme::ACCENT);
            }
        }

        draw_footer_bar(sy, "A:Toggle  X:AllOff  START:Play  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_cheat_sources(hal::FpgaBus& fpga,
                                        const std::string& subtitle,
                                        const std::vector<InGameMenuRow>& rows,
                                        int selected_idx,
                                        const std::string& selected_full_name) {
    if (!strip_) return;

    const int total = static_cast<int>(rows.size());
    char count_buf[24];
    if (total > 0) {
        std::snprintf(count_buf, sizeof(count_buf), "%d/%d", selected_idx + 1, total);
    } else {
        std::snprintf(count_buf, sizeof(count_buf), "0");
    }
    const int clen = static_cast<int>(std::strlen(count_buf));

    constexpr int kVis = 8;
    int scroll_top = 0;
    if (selected_idx >= kVis) scroll_top = selected_idx - kVis + 1;
    if (scroll_top > std::max(0, total - kVis)) scroll_top = std::max(0, total - kVis);

    std::string vis_labels[kVis];
    int vis_max_lchars[kVis]{};
    for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
        const int idx = scroll_top + vis;
        const auto& r = rows[static_cast<size_t>(idx)];
        const int vlen = std::min<int>(static_cast<int>(r.value.size()), 16);
        const int vx   = 342 - vlen * 8;
        const int max_lchars = std::max(8, (vx - 24) / 8);
        vis_max_lchars[vis] = max_lchars;
        if (idx == selected_idx) {
            configure_marquee(r.label, 18, max_lchars * 8, 46 + vis * 16 + 2, theme::TEXT, theme::SEL_DK);
        } else {
            vis_labels[vis] = format_truncated_end(r.label, max_lchars);
        }
    }

    // Split selected_full_name cleanly across up to 2 lines (41 chars each) for the preview box
    std::string line1, line2;
    if (selected_full_name.size() <= 41) {
        line1 = selected_full_name;
    } else {
        size_t brk = selected_full_name.rfind(' ', 41);
        if (brk == std::string::npos || brk < 16) brk = 41;
        line1 = selected_full_name.substr(0, brk);
        size_t start2 = (brk < selected_full_name.size() && selected_full_name[brk] == ' ') ? (brk + 1) : brk;
        line2 = selected_full_name.substr(start2);
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, "SELECT CHEAT SOURCE", theme::ACCENT, 24);
        draw_text_in_strip(sy, WIDTH - 10 - clen * 8, 7, count_buf, theme::DIM, clen);

        // Context / CRC bar
        fill_rect_in_strip(sy, 10, 25, 340, 17, theme::PANEL);
        fill_rect_in_strip(sy, 10, 25, 3, 17, theme::ACCENT2);
        draw_text_in_strip(sy, 18, 29, subtitle.c_str(), theme::TEXT, 40);

        for (int vis = 0; vis < kVis && (scroll_top + vis) < total; ++vis) {
            const int idx = scroll_top + vis;
            const int ry  = 46 + vis * 16;
            const bool sel = (idx == selected_idx);
            const auto& r  = rows[static_cast<size_t>(idx)];

            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 1, 336, 14, theme::SEL_DK);
                fill_rect_in_strip(sy, 10, ry - 1, 3, 14, r.is_accent ? theme::WIFI_ON : theme::ACCENT);
            }

            const int vlen = std::min<int>(static_cast<int>(r.value.size()), 16);
            const int vx   = 342 - vlen * 8;
            const int max_lchars = vis_max_lchars[vis];

            const uint16_t lcol = sel ? theme::TEXT : (r.is_accent ? theme::WIFI_ON : theme::DIM);
            const uint16_t vcol = r.is_accent ? theme::WIFI_ON : (sel ? theme::ACCENT : theme::DIM);

            if (sel) {
                draw_text_clipped_in_strip(sy, 18, max_lchars * 8, 18 - active_marquee_offset(),
                                           ry + 2, r.label.c_str(), lcol);
            } else {
                draw_text_in_strip(sy, 18, ry + 2, vis_labels[vis].c_str(), lcol, max_lchars);
            }
            if (vlen > 0) {
                draw_text_in_strip(sy, vx, ry + 2, r.value.c_str(), vcol, vlen);
            }
        }

        if (total > kVis) {
            const int track_y = 46;
            const int track_h = kVis * 16 - 2;
            fill_rect_in_strip(sy, 350, track_y, 3, track_h, theme::PANEL);
            const int thumb_h = std::max(14, (track_h * kVis) / total);
            const int max_top = std::max(1, total - kVis);
            const int thumb_y = track_y + ((track_h - thumb_h) * scroll_top) / max_top;
            fill_rect_in_strip(sy, 350, thumb_y, 3, thumb_h, theme::ACCENT);
        }

        // Full selected filename preview box (2 lines so long titles & all tags stay readable)
        fill_rect_in_strip(sy, 10, 179, 340, 34, theme::PANEL);
        fill_rect_in_strip(sy, 10, 179, 3, 34, theme::ACCENT);
        if (!line1.empty()) {
            draw_text_in_strip(sy, 18, 184, line1.c_str(), theme::TEXT, 41);
        }
        if (!line2.empty()) {
            draw_text_in_strip(sy, 18, 198, line2.c_str(), theme::ACCENT, 41);
        }

        draw_footer_bar(sy, "A:Download  X:Search  L/R:Page  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_settings(hal::FpgaBus& fpga,
                                   int selected_row,
                                   const SettingsViewState& st) {
    if (!strip_) return;

    char status_line_buf[64];
    const auto sel_item = static_cast<SettingsItem>(selected_row);
    const bool show_dock_bar = (sel_item == SettingsItem::DockScreen || sel_item == SettingsItem::DockSwapAbxy);
    if (show_dock_bar) {
        if (st.docked) {
            std::snprintf(status_line_buf, sizeof(status_line_buf), "Dock: v%s (%08lX) Pads:%lu",
                          st.dock_fw.empty() ? "?" : st.dock_fw.c_str(),
                          static_cast<unsigned long>(st.dock_serial),
                          static_cast<unsigned long>(st.dock_gamepads));
        } else {
            std::snprintf(status_line_buf, sizeof(status_line_buf), "Dock: Not connected (plug into Dock)");
        }
    } else {
        if (st.wifi_state == net::WifiState::Off) {
            std::snprintf(status_line_buf, sizeof(status_line_buf), "Wi-Fi: OFF (0 mA Power Save)");
        } else if (st.wifi_state == net::WifiState::Active) {
            std::snprintf(status_line_buf, sizeof(status_line_buf), "Wi-Fi: %s (%s)", st.ssid.c_str(), st.ip.c_str());
        } else if (!st.ssid.empty() && st.wifi_parked) {
            std::snprintf(status_line_buf, sizeof(status_line_buf), "Wi-Fi: Parked/Idle (%s)", st.ssid.c_str());
        } else if (!st.ssid.empty()) {
            std::snprintf(status_line_buf, sizeof(status_line_buf), "Wi-Fi: Connecting to %s...", st.ssid.c_str());
        } else {
            std::snprintf(status_line_buf, sizeof(status_line_buf), "Wi-Fi: Idle (Not configured)");
        }
    }

    constexpr int kTotalRows   = static_cast<int>(SettingsItem::Count);
    constexpr int kVisibleRows = 11;
    int scroll_top = 0;
    if (selected_row >= kVisibleRows) scroll_top = selected_row - kVisibleRows + 1;
    if (scroll_top > kTotalRows - kVisibleRows) scroll_top = kTotalRows - kVisibleRows;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "GEM OS v" GEM_OS_VERSION " - SETTINGS", theme::TEXT, 32);

        for (int vis = 0; vis < kVisibleRows && (scroll_top + vis) < kTotalRows; ++vis) {
            int row = scroll_top + vis;
            int ry  = 26 + vis * 15;
            draw_settings_row_in_strip(sy, ry, static_cast<SettingsItem>(row), row == selected_row, st);
        }

        fill_rect_in_strip(sy, 10, 196, 340, 20, theme::BAR);
        fill_rect_in_strip(sy, 10, 196, 340, 1, theme::BORDER);
        draw_text_in_strip(sy, 18, 202, status_line_buf, show_dock_bar && st.docked ? theme::ACCENT : theme::DIM, 40);

        draw_footer_bar(sy, "L/R:Adjust  A:Select  SEL:Shot  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_wifi_scan(hal::FpgaBus& fpga,
                                    const std::vector<net::WifiNetwork>& networks,
                                    int selected_idx,
                                    const std::string& status_line) {
    if (!strip_) return;
    constexpr int MAX_ROWS = 11;
    const int total = static_cast<int>(networks.size());
    int start = 0;
    if (selected_idx >= MAX_ROWS) start = selected_idx - MAX_ROWS + 1;

    std::string vis_ssids[MAX_ROWS];
    for (int i = 0; i < MAX_ROWS && (start + i) < total; ++i) {
        const int idx = start + i;
        if (idx == selected_idx) {
            configure_marquee(networks[idx].ssid, 14, 30 * 8, 30 + i * 16, theme::TEXT, theme::SEL);
        } else {
            vis_ssids[i] = format_truncated_end(networks[idx].ssid, 30);
        }
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "SELECT WI-FI NETWORK", theme::TEXT, 30);

        if (networks.empty()) {
            draw_text_in_strip(sy, 16, 60, status_line.c_str(), theme::DIM, 40);
        } else {
            for (int i = 0; i < MAX_ROWS && (start + i) < total; ++i) {
                const int idx = start + i;
                const int y = 30 + i * 16;
                const bool sel = (idx == selected_idx);
                if (sel) {
                    fill_rect_in_strip(sy, 8, y - 2, 344, 14, theme::SEL);
                    draw_text_clipped_in_strip(sy, 14, 30 * 8, 14 - active_marquee_offset(),
                                               y, networks[idx].ssid.c_str(), theme::TEXT);
                } else {
                    draw_text_in_strip(sy, 14, y, vis_ssids[i].c_str(), theme::TEXT, 30);
                }
                char meta[16];
                std::snprintf(meta, sizeof(meta), "%s %ddBm", networks[idx].secured ? "*" : " ", networks[idx].rssi);
                draw_text_in_strip(sy, 272, y, meta, theme::DIM, 10);
            }
        }

        draw_footer_bar(sy, "A:Connect  START:Rescan  B:Back");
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
                              bool mono_2bit) {
    if (!strip_) return;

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

    std::string shown = input_text + "_";
    if (shown.size() > 38) shown = shown.substr(shown.size() - 38);
    const std::string footer = "A:Type B:Bksp Y:Cancel START:" + (submit_label.empty() ? std::string("Done") : submit_label);

    const uint16_t c_bg     = mono_2bit ? osd_theme::BLACK : theme::BG;
    const uint16_t c_bar    = mono_2bit ? osd_theme::BLACK : theme::BAR;
    const uint16_t c_border = mono_2bit ? osd_theme::GRAY  : theme::BORDER;
    const uint16_t c_key    = mono_2bit ? osd_theme::GRAY  : theme::KEY;
    const uint16_t c_sel    = mono_2bit ? osd_theme::WHITE : theme::SEL;
    const uint16_t c_txt    = mono_2bit ? osd_theme::WHITE : theme::TEXT;
    const uint16_t c_seltxt = mono_2bit ? osd_theme::BLACK : theme::TEXT;
    const uint16_t c_dim    = mono_2bit ? osd_theme::GRAY  : theme::DIM;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, c_bg);
        if (mono_2bit) {
            fill_rect_in_strip(sy, 0, 0, WIDTH, 21, osd_theme::BLACK);
            fill_rect_in_strip(sy, 0, 21, WIDTH, 1, osd_theme::WHITE);
            draw_text_in_strip(sy, 8, 7, title.c_str(), osd_theme::WHITE, 42);
        } else {
            draw_header_bar(sy, title.c_str(), theme::TEXT, 42);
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

        const char* acts[4] = { shift ? "SHIFT*" : "SHIFT ", "BKSP", "SPACE", "DONE" };
        for (int a = 0; a < 4; ++a) {
            int ax = 12 + a * 85;
            int ay = 178;
            bool is_sel = (row == 4 && col == a);
            fill_rect_in_strip(sy, ax, ay, 78, 22, is_sel ? c_sel : c_key);
            draw_text_in_strip(sy, ax + 14, ay + 7, acts[a], is_sel ? c_seltxt : c_txt, 8);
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
        flush_strip(fpga, sy);
    }
}

} // namespace gamebub::ui
