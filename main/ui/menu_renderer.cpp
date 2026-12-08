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
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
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
    constexpr uint16_t WIFI_ON = rgb888_to_argb1555(64, 228, 144);
    constexpr uint16_t WIFI_OF = rgb888_to_argb1555(100, 110, 132);
} // namespace theme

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

void MenuRenderer::draw_volume_osd_in_strip(int strip_y, uint8_t volume, bool headphones) {
    constexpr int OSD_Y = 8;
    constexpr int OSD_H = 24;
    constexpr int OSD_X = 90;
    constexpr int OSD_W = 180;
    if (strip_y >= OSD_Y + OSD_H || strip_y + STRIP_H <= OSD_Y) return;

    constexpr uint16_t COL_BG   = rgb888_to_argb1555(18, 22, 34);
    constexpr uint16_t COL_MUTE = rgb888_to_argb1555(230, 80, 80);

    int pct = (static_cast<int>(volume) * 100 + 127) / 255;
    char label[24];
    std::snprintf(label, sizeof(label), "%s %3d%%", headphones ? "HP " : "VOL", pct);

    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, OSD_H, COL_BG);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, 1, theme::GREEN);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y + OSD_H - 1, OSD_W, 1, theme::GREEN);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, 1, OSD_H, theme::GREEN);
    fill_rect_in_strip(strip_y, OSD_X + OSD_W - 1, OSD_Y, 1, OSD_H, theme::GREEN);

    draw_text_in_strip(strip_y, OSD_X + 8, OSD_Y + 8, label, theme::TEXT, 9);

    int bar_x = OSD_X + 82;
    int bar_y = OSD_Y + 8;
    int bar_w = 88;
    int bar_h = 8;
    int fill_w = (static_cast<int>(volume) * bar_w) / 255;
    fill_rect_in_strip(strip_y, bar_x, bar_y, bar_w, bar_h, theme::TRACK);
    if (fill_w > 0) {
        fill_rect_in_strip(strip_y, bar_x, bar_y, fill_w, bar_h, (volume == 0) ? COL_MUTE : theme::FILL);
    }
}

void MenuRenderer::draw_toast_in_strip(int strip_y) {
    if (!toast_visible_ || toast_msg_.empty()) return;
    constexpr int TOAST_Y = 188;
    constexpr int TOAST_H = 22;
    if (strip_y >= TOAST_Y + TOAST_H || strip_y + STRIP_H <= TOAST_Y) return;

    int chars = std::min<int>(static_cast<int>(toast_msg_.size()), 38);
    int w = chars * 8 + 20;
    int x = (WIDTH - w) / 2;

    constexpr uint16_t COL_TOAST_BG = rgb888_to_argb1555(16, 24, 42);
    fill_rect_in_strip(strip_y, x, TOAST_Y, w, TOAST_H, COL_TOAST_BG);
    fill_rect_in_strip(strip_y, x, TOAST_Y, w, 1, theme::ACCENT);
    fill_rect_in_strip(strip_y, x, TOAST_Y + TOAST_H - 1, w, 1, theme::ACCENT);
    fill_rect_in_strip(strip_y, x, TOAST_Y, 1, TOAST_H, theme::ACCENT);
    fill_rect_in_strip(strip_y, x + w - 1, TOAST_Y, 1, TOAST_H, theme::ACCENT);
    draw_text_in_strip(strip_y, x + 10, TOAST_Y + 7, toast_msg_.c_str(), theme::TEXT, chars);
}

void MenuRenderer::draw_overlays_in_strip(int strip_y) {
    if (is_capturing_screenshot()) return;
    if (osd_visible_) draw_volume_osd_in_strip(strip_y, osd_volume_, osd_hp_);
    if (toast_visible_) draw_toast_in_strip(strip_y);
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

    for (int row = 0; row < STRIP_H && (sy + row) < HEIGHT; ++row) {
        uint32_t off = static_cast<uint32_t>(sy + row) * WIDTH * sizeof(uint16_t);
        fpga.write_overlay(off, {strip_ + row * WIDTH, WIDTH});
    }
}

void MenuRenderer::render_volume_osd_ingame(hal::FpgaBus& fpga, uint8_t volume, bool headphones, bool clear_transparent) {
    if (!strip_) return;
    constexpr uint16_t COL_TRANS = 0x0000;
    for (int sy = 0; sy < 32; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_TRANS);
        if (!clear_transparent) {
            draw_volume_osd_in_strip(sy, volume, headphones);
        }
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_splash(hal::FpgaBus& fpga) {
    if (!strip_) return;
    core::ScopedFile f(fmemopen(const_cast<uint8_t*>(kSplashLogoHs), kSplashHsByteCount, "rb"));
    if (!f) return;

    core::HeatshrinkStream hs(f.get());
    uint16_t run_rem = 0;
    uint16_t run_col = 0x8000u; // opaque black
    bool stream_ok   = true;

    auto next_pixel_argb1555 = [&]() -> uint16_t {
        if (run_rem == 0 && stream_ok) {
            uint8_t raw[4];
            if (hs.read_exact(raw, 4)) {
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

        draw_text_in_strip(sy, 28,  52, "ADVANCED HARDWARE & FIRMWARE MENU", theme::AMBER, 38);
        draw_text_in_strip(sy, 28,  72, "Displays live SRAM, CPU, battery,", theme::TEXT, 38);
        draw_text_in_strip(sy, 28,  86, "and power telemetry, and includes", theme::TEXT, 38);
        draw_text_in_strip(sy, 28, 100, "UF2 Flash Mode for USB updates.", theme::TEXT, 38);
        draw_text_in_strip(sy, 28, 124, "Only use UF2 Flash Mode when", theme::DIM, 38);
        draw_text_in_strip(sy, 28, 138, "updating firmware over USB.", theme::DIM, 38);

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
                                      bool dfu_confirm) {
    if (!strip_) return;

    char l_sram[48], l_smin[48], l_lrg[48], l_cpu[48], l_batt[48], l_pwr[48], l_up[48], l_wifi[48];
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

    if (batt_pct >= 0) {
        std::snprintf(l_batt, sizeof(l_batt), "Battery   : %d%% (%.2fV) %s",
                      std::clamp(batt_pct, 0, 100), batt_volts, batt_charging ? "CHG" : "DIS");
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

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "GEM OS v" GEM_OS_VERSION " - DIAGNOSTICS", theme::GREEN, 30);

        draw_text_in_strip(sy, 14,  30, "MEMORY", theme::ACCENT, 20);
        draw_text_in_strip(sy, 14,  44, l_sram,  theme::TEXT, 40);
        draw_text_in_strip(sy, 14,  58, l_smin,  theme::DIM,  40);
        draw_text_in_strip(sy, 14,  72, l_lrg,   theme::TEXT, 40);

        draw_text_in_strip(sy, 14,  90, "CPU & POWER", theme::ACCENT, 20);
        draw_text_in_strip(sy, 14, 104, l_cpu,   theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 118, l_batt,  theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 132, l_pwr,   theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 146, l_up,    theme::TEXT, 40);
        draw_text_in_strip(sy, 14, 160, l_wifi,  theme::TEXT, 40);
        if (dfu_confirm) {
            constexpr uint16_t COL_BOX_BG = rgb888_to_argb1555(24, 48, 76);
            fill_rect_in_strip(sy, 10, 174, 340, 38, COL_BOX_BG);
            fill_rect_in_strip(sy, 10, 174, 340, 1, theme::ACCENT);
            fill_rect_in_strip(sy, 10, 211, 340, 1, theme::ACCENT);
            draw_text_in_strip(sy, 18, 181, "ENTER UF2 FLASH MODE? (Press A)", theme::ACCENT, 40);
            draw_text_in_strip(sy, 18, 196, "Mounts GAME BUB drive (no buttons held)", theme::TEXT, 40);
        } else {
            draw_text_in_strip(sy, 14, 184, "Build: GEM OS v" GEM_OS_VERSION " (C++20 / ESP32-S3)", theme::DIM, 40);
        }

        draw_footer_bar(sy, dfu_confirm
                                ? "A:UF2 Drive  Y:WebUSB DFU  B:Cancel"
                                : "X:UF2 Flash Mode  SEL:Shot  B:Back");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_uf2_flash(hal::FpgaBus& fpga,
                                    int phase,
                                    uint32_t blocks_rx,
                                    uint32_t blocks_total,
                                    const std::string& error_msg) {
    if (!strip_) return;

    const int pct = (blocks_total > 0u)
                  ? std::clamp(static_cast<int>((static_cast<uint64_t>(blocks_rx) * 100u) / blocks_total), 0, 100)
                  : 0;
    char prog_line[48]{};
    if (blocks_total > 0u) {
        std::snprintf(prog_line, sizeof(prog_line), "Blocks: %lu / %lu (%d%%)",
                      static_cast<unsigned long>(blocks_rx),
                      static_cast<unsigned long>(blocks_total),
                      pct);
    }

    constexpr uint16_t COL_ALERT_BG = rgb888_to_argb1555(78, 22, 22);
    constexpr uint16_t COL_OK_BG    = rgb888_to_argb1555(18, 46, 36);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);

        if (phase == 0) {
            // Waiting for .uf2 file
            draw_header_bar(sy, "GEM OS - UF2 FLASH MODE", theme::GBC, 30);

            fill_rect_in_strip(sy, 16, 36, 328, 30, COL_OK_BG);
            fill_rect_in_strip(sy, 16, 36, 328, 1, theme::GREEN);
            fill_rect_in_strip(sy, 16, 65, 328, 1, theme::GREEN);
            draw_text_in_strip(sy, 26, 47, "USB DRIVE MOUNTED: GAME BUB", theme::GREEN, 38);

            draw_text_in_strip(sy, 20,  84, "1. Connect USB-C cable to your PC.", theme::TEXT, 40);
            draw_text_in_strip(sy, 20, 102, "2. Drag-and-drop any Game Bub Rev 4", theme::TEXT, 40);
            draw_text_in_strip(sy, 20, 116, "   .uf2 file onto the GAME BUB drive.", theme::TEXT, 40);
            draw_text_in_strip(sy, 20, 134, "3. Device verifies, flashes & reboots.", theme::TEXT, 40);

            draw_text_in_strip(sy, 20, 164, "No buttons need to be held.", theme::ACCENT, 40);
            draw_text_in_strip(sy, 20, 180, "Hardware failsafe (Power+VOL-) intact.", theme::DIM, 40);

            draw_footer_bar(sy, "Drop .uf2 on GAME BUB drive  |  B:Exit");
        } else if (phase == 1) {
            // Receiving & staging blocks
            draw_header_bar(sy, "UF2 FLASH - RECEIVING", theme::ACCENT, 30);

            draw_text_in_strip(sy, 24, 58, "RECEIVING FIRMWARE OVER USB...", theme::ACCENT, 38);
            draw_text_in_strip(sy, 24, 80, prog_line, theme::TEXT, 38);

            // Progress bar
            constexpr int BX = 24, BY = 106, BW = 312, BH = 22;
            fill_rect_in_strip(sy, BX, BY, BW, BH, theme::TRACK);
            fill_rect_in_strip(sy, BX, BY, BW, 1, theme::BORDER);
            fill_rect_in_strip(sy, BX, BY + BH - 1, BW, 1, theme::BORDER);
            int fill_w = ((BW - 4) * pct) / 100;
            if (fill_w > 0) {
                fill_rect_in_strip(sy, BX + 2, BY + 2, fill_w, BH - 4, theme::FILL);
            }

            draw_text_in_strip(sy, 24, 146, "Staging safely to upper flash...", theme::DIM, 38);
            draw_text_in_strip(sy, 24, 164, "Do not unplug the USB cable!", theme::AMBER, 38);

            draw_footer_bar(sy, "Transferring firmware... please wait");
        } else if (phase == 2) {
            // Phase 2: IRAM commit in progress
            draw_header_bar(sy, "UF2 FLASH - APPLYING", theme::WARN, 30);

            fill_rect_in_strip(sy, 16, 46, 328, 118, COL_ALERT_BG);
            fill_rect_in_strip(sy, 16, 46, 328, 2, theme::WARN);
            fill_rect_in_strip(sy, 16, 163, 328, 1, theme::WARN);
            fill_rect_in_strip(sy, 16, 46, 1, 118, theme::WARN);
            fill_rect_in_strip(sy, 343, 46, 1, 118, theme::WARN);

            draw_text_in_strip(sy, 28,  64, "APPLYING VERIFIED UPDATE...", theme::AMBER, 38);
            draw_text_in_strip(sy, 28,  88, "DO NOT POWER OFF!", theme::WARN, 38);
            draw_text_in_strip(sy, 28, 114, "Writing internal flash with readback", theme::TEXT, 38);
            draw_text_in_strip(sy, 28, 128, "verification. Purple LED will pulse.", theme::TEXT, 38);
            draw_text_in_strip(sy, 28, 146, "Device will reboot automatically.", theme::GREEN, 38);

            draw_footer_bar(sy, "Flashing internal memory - do not power off");
        } else {
            // Error state
            draw_header_bar(sy, "UF2 FLASH - ERROR", theme::WARN, 30);

            fill_rect_in_strip(sy, 16, 46, 328, 96, COL_ALERT_BG);
            fill_rect_in_strip(sy, 16, 46, 328, 2, theme::WARN);
            fill_rect_in_strip(sy, 16, 141, 328, 1, theme::WARN);
            fill_rect_in_strip(sy, 16, 46, 1, 96, theme::WARN);
            fill_rect_in_strip(sy, 343, 46, 1, 96, theme::WARN);

            draw_text_in_strip(sy, 28,  62, "UF2 UPDATE REJECTED:", theme::WARN, 38);
            draw_text_in_strip(sy, 28,  84, error_msg.empty() ? "Invalid UF2 file" : error_msg.c_str(), theme::TEXT, 38);
            draw_text_in_strip(sy, 28, 114, "Existing GEM OS was NOT modified.", theme::GREEN, 38);

            draw_text_in_strip(sy, 24, 164, "Press A to retry or B to exit.", theme::DIM, 38);

            draw_footer_bar(sy, "A:Retry (Clear Error)  B:Exit");
        }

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
    int top = 0;
    if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "SELECT CORE", theme::ACCENT, 24);
        draw_text_in_strip(sy, 14, 30, rom_name.c_str(), theme::DIM, 42);

        for (int i = 0; i < kMaxVis && (top + i) < static_cast<int>(core_names.size()); ++i) {
            int idx = top + i;
            int ry  = 48 + i * 18;
            if (idx == selected_idx) {
                fill_rect_in_strip(sy, 12, ry - 3, 336, 15, theme::SEL);
                fill_rect_in_strip(sy, 12, ry - 3, 3, 15, theme::ACCENT);
            }
            draw_text_in_strip(sy, 22, ry + 1, core_names[idx].c_str(), theme::TEXT, 40);
        }

        draw_footer_bar(sy, "A:Launch  Y:Remember Folder  B:Back");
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

void MenuRenderer::render_menu(hal::FpgaBus& fpga,
                               const std::string& header_title,
                               const std::string& footer_status,
                               bool wifi_enabled,
                               bool wifi_connected,
                               const std::vector<core::RomEntry>& visible_rows,
                               uint32_t selected_in_window,
                               bool show_art_panel,
                               const std::string& selected_art_path,
                               const std::string& clock_str,
                               uint32_t cursor_idx,
                               uint32_t total_items,
                               int batt_pct,
                               bool batt_charging) {
    if (!strip_) return;

    core::ScopedFile art_file;
    net::ArtHeader art_hdr{};
    int art_ox = 0, art_oy = 0;
    int art_next_row = 0;
    std::vector<uint16_t> art_line;
    if (show_art_panel && !selected_art_path.empty()) {
        art_file = core::ScopedFile(std::fopen(selected_art_path.c_str(), "rb"));
        if (art_file) {
            if (std::fread(&art_hdr, sizeof(art_hdr), 1, art_file.get()) == 1 &&
                std::memcmp(art_hdr.magic, "GBAR", 4) == 0 &&
                art_hdr.width <= 148 && art_hdr.height <= 190) {
                art_ox = 209 + (142 - static_cast<int>(art_hdr.width)) / 2;
                art_oy = 36  + (170 - static_cast<int>(art_hdr.height)) / 2;
                art_line.resize(art_hdr.width);
            } else {
                art_file = core::ScopedFile();
            }
        }
    }

    const char* wifi_txt = !wifi_enabled ? "OFF" : (wifi_connected ? "NET" : "...");
    uint16_t wifi_col = !wifi_enabled ? theme::WIFI_OF : (wifi_connected ? theme::WIFI_ON : theme::AMBER);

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

    // Pre-clean visible display names once per frame
    std::vector<std::string> clean_names;
    clean_names.reserve(visible_rows.size());
    for (const auto& r : visible_rows) {
        clean_names.push_back((r.flags & 0x01) ? std::string(r.display_name) : clean_display_name(r.display_name));
    }

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG_DARK);

        // Top header bar with synthwave dual-tone accent line
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, theme::BAR_DK);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, theme::ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, theme::ACCENT2);
        draw_text_in_strip(sy, 8, 7, header_title.c_str(), theme::TEXT, 22);

        if (!clock_str.empty()) {
            draw_text_in_strip(sy, WIDTH - 156, 7, clock_str.c_str(), theme::ACCENT, 5);
        }
        // Battery icon + %
        if (batt_pct >= 0) {
            uint16_t bcol = batt_charging ? theme::ACCENT : (batt_pct <= 15 ? theme::ACCENT2 : theme::WIFI_ON);
            int bx = WIDTH - 108;
            fill_rect_in_strip(sy, bx, 6, 16, 9, theme::BORDER);
            fill_rect_in_strip(sy, bx + 1, 7, 14, 7, theme::BAR_DK);
            fill_rect_in_strip(sy, bx + 16, 8, 2, 5, theme::BORDER);
            int fill_w = (std::clamp(batt_pct, 0, 100) * 12) / 100;
            if (fill_w > 0) fill_rect_in_strip(sy, bx + 2, 8, fill_w, 5, bcol);
            char bbuf[16];
            std::snprintf(bbuf, sizeof(bbuf), "%d%%", std::clamp(batt_pct, 0, 100));
            draw_text_in_strip(sy, bx + 20, 7, bbuf, bcol, 4);
        }
        // Wi-Fi status pill
        fill_rect_in_strip(sy, WIDTH - 48, 4, 42, 13, theme::TRACK_D);
        fill_rect_in_strip(sy, WIDTH - 44, 8, 5, 5, wifi_col);
        draw_text_in_strip(sy, WIDTH - 36, 7, wifi_txt, wifi_col, 3);

        // ROM / Folder list
        for (uint32_t i = 0; i < visible_rows.size() && i < 13; ++i) {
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
                else if (sys == core::SystemType::SNES) { tag = "SFC"; tag_col = theme::AMBER; }
                else if (sys == core::SystemType::N64)  { tag = "N64"; tag_col = theme::ACCENT; }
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
            draw_text_in_strip(sy, 10, row_y, clean_names[i].c_str(), name_col, max_chars);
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
                        if (std::fread(art_line.data(), 2, art_hdr.width, art_file.get()) == art_hdr.width) {
                            uint16_t* dst = &strip_[row * WIDTH + art_ox];
                            std::memcpy(dst, art_line.data(), art_hdr.width * 2);
                        }
                        ++art_next_row;
                    }
                }
            } else {
                fill_rect_in_strip(sy, 240, 108, 80, 24, theme::TRACK_D);
                fill_rect_in_strip(sy, 240, 108, 80, 1, theme::BORDER);
                fill_rect_in_strip(sy, 240, 131, 80, 1, theme::BORDER);
                draw_text_in_strip(sy, 256, 116, "NO ART", theme::DIM, 6);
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

void MenuRenderer::render_settings(hal::FpgaBus& fpga,
                                   int selected_row,
                                   uint8_t volume,
                                   float brightness,
                                   bool wifi_enabled,
                                   bool wifi_connected,
                                   const std::string& ssid,
                                   const std::string& ip,
                                   const std::string& tz_label,
                                   const std::string& dmg_pal_label,
                                   const std::string& color_prof_label) {
    if (!strip_) return;

    int vol_pct = (static_cast<int>(volume) * 100 + 127) / 255;
    int bri_pct = static_cast<int>(brightness * 100.0f + 0.5f);
    char vol_buf[16], bri_buf[16], wifi_info[48], tz_buf[32], pal_buf[32], col_buf[32], wifi_line_buf[64];
    std::snprintf(vol_buf, sizeof(vol_buf), "%3d%%", vol_pct);
    std::snprintf(bri_buf, sizeof(bri_buf), "%3d%%", bri_pct);
    std::snprintf(tz_buf,  sizeof(tz_buf),  "< %s >", tz_label.c_str());
    std::snprintf(pal_buf, sizeof(pal_buf), "< %s >", dmg_pal_label.c_str());
    std::snprintf(col_buf, sizeof(col_buf), "< %s >", color_prof_label.c_str());

    if (!wifi_enabled) {
        std::snprintf(wifi_info, sizeof(wifi_info), "Radio OFF (Power Save)");
    } else if (wifi_connected) {
        std::snprintf(wifi_info, sizeof(wifi_info), "%s (%s)", ssid.c_str(), ip.c_str());
    } else if (!ssid.empty()) {
        std::snprintf(wifi_info, sizeof(wifi_info), "Connecting to %s...", ssid.c_str());
    } else {
        std::snprintf(wifi_info, sizeof(wifi_info), "Not configured");
    }
    std::snprintf(wifi_line_buf, sizeof(wifi_line_buf), "Wi-Fi: %s", wifi_info);

    constexpr int kTotalRows   = static_cast<int>(SettingsItem::Count);
    constexpr int kVisibleRows = 12;
    int scroll_top = 0;
    if (selected_row >= kVisibleRows) scroll_top = selected_row - kVisibleRows + 1;
    if (scroll_top > kTotalRows - kVisibleRows) scroll_top = kTotalRows - kVisibleRows;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "GEM OS v" GEM_OS_VERSION " - SETTINGS", theme::TEXT, 26);

        for (int vis = 0; vis < kVisibleRows && (scroll_top + vis) < kTotalRows; ++vis) {
            int row = scroll_top + vis;
            int ry  = 26 + vis * 14;
            bool sel = (row == selected_row);
            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 12, theme::SEL);
                fill_rect_in_strip(sy, 10, ry - 2, 3, 12, theme::ACCENT);
            }
            switch (static_cast<SettingsItem>(row)) {
                case SettingsItem::Volume:
                    draw_text_in_strip(sy, 18, ry, "Volume", theme::TEXT, 14);
                    fill_rect_in_strip(sy, 150, ry, 130, 8, theme::TRACK);
                    fill_rect_in_strip(sy, 150, ry, (static_cast<int>(volume) * 130) / 255, 8, theme::FILL);
                    draw_text_in_strip(sy, 292, ry, vol_buf, theme::TEXT, 6);
                    break;
                case SettingsItem::Brightness:
                    draw_text_in_strip(sy, 18, ry, "Brightness", theme::TEXT, 14);
                    fill_rect_in_strip(sy, 150, ry, 130, 8, theme::TRACK);
                    fill_rect_in_strip(sy, 150, ry, static_cast<int>(brightness * 130.0f), 8, theme::FILL);
                    draw_text_in_strip(sy, 292, ry, bri_buf, theme::TEXT, 6);
                    break;
                case SettingsItem::TimeZone:
                    draw_text_in_strip(sy, 18, ry, "Time Zone", theme::TEXT, 14);
                    draw_text_in_strip(sy, 146, ry, tz_buf, theme::TEXT, 24);
                    break;
                case SettingsItem::DmgPalette:
                    draw_text_in_strip(sy, 18, ry, "DMG Palette", theme::TEXT, 14);
                    draw_text_in_strip(sy, 146, ry, pal_buf, theme::TEXT, 24);
                    break;
                case SettingsItem::ColorProfile:
                    draw_text_in_strip(sy, 18, ry, "Color Profile", theme::TEXT, 14);
                    draw_text_in_strip(sy, 146, ry, col_buf, theme::TEXT, 24);
                    break;
                case SettingsItem::WifiRadio:
                    draw_text_in_strip(sy, 18, ry, "Wi-Fi Radio", theme::TEXT, 14);
                    draw_text_in_strip(sy, 150, ry, wifi_enabled ? "[ ON  ]" : "[ OFF ]",
                                       wifi_enabled ? theme::FILL : theme::DIM, 10);
                    break;
                case SettingsItem::WifiScan:
                    draw_text_in_strip(sy, 18, ry, "Scan Wi-Fi Networks...", theme::TEXT, 26);
                    break;
                case SettingsItem::BootCart:
                    draw_text_in_strip(sy, 18, ry, "Boot Physical Cartridge", theme::TEXT, 26);
                    break;
                case SettingsItem::BatchScrape:
                    draw_text_in_strip(sy, 18, ry, "Scrape Active Folder", theme::TEXT, 26);
                    break;
                case SettingsItem::UsbMsc:
                    draw_text_in_strip(sy, 18, ry, "Mount SD Card over USB", theme::TEXT, 26);
                    break;
                case SettingsItem::Diagnostics:
                    draw_text_in_strip(sy, 18, ry, "System Diagnostics...", theme::AMBER, 26);
                    break;
                case SettingsItem::Reboot:
                    draw_text_in_strip(sy, 18, ry, "Reboot System", theme::TEXT, 26);
                    break;
                case SettingsItem::PowerOff:
                    draw_text_in_strip(sy, 18, ry, "Power Off", theme::TEXT, 26);
                    break;
                case SettingsItem::About:
                    draw_text_in_strip(sy, 18, ry, "About & Credits...", theme::ACCENT, 26);
                    break;
                case SettingsItem::FactoryReset:
                    draw_text_in_strip(sy, 18, ry, "Factory Reset...", theme::WARN, 26);
                    break;
                default:
                    break;
            }
        }

        fill_rect_in_strip(sy, 10, 196, 340, 20, theme::BAR);
        fill_rect_in_strip(sy, 10, 196, 340, 1, theme::BORDER);
        draw_text_in_strip(sy, 18, 202, wifi_line_buf, theme::DIM, 40);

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
    int start = 0;
    if (selected_idx >= MAX_ROWS) start = selected_idx - MAX_ROWS + 1;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, "SELECT WI-FI NETWORK", theme::TEXT, 30);

        if (networks.empty()) {
            draw_text_in_strip(sy, 16, 60, status_line.c_str(), theme::DIM, 40);
        } else {
            for (int i = 0; i < MAX_ROWS && (start + i) < static_cast<int>(networks.size()); ++i) {
                int idx = start + i;
                int y = 30 + i * 16;
                if (idx == selected_idx) fill_rect_in_strip(sy, 8, y - 2, 344, 14, theme::SEL);
                draw_text_in_strip(sy, 14, y, networks[idx].ssid.c_str(), theme::TEXT, 30);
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
                              bool shift) {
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

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, theme::BG);
        draw_header_bar(sy, title.c_str(), theme::TEXT, 42);

        fill_rect_in_strip(sy, 10, 30, 340, 22, theme::BAR);
        fill_rect_in_strip(sy, 10, 30, 340, 1, theme::BORDER);
        fill_rect_in_strip(sy, 10, 51, 340, 1, theme::BORDER);
        draw_text_in_strip(sy, 16, 37, shown.c_str(), theme::TEXT, 39);

        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 12; ++c) {
                int kx = 12 + c * 28;
                int ky = 62 + r * 28;
                bool is_sel = (row == r && col == c);
                fill_rect_in_strip(sy, kx, ky, 24, 22, is_sel ? theme::SEL : theme::KEY);
                char ch[2] = { keys[r][c], '\0' };
                draw_text_in_strip(sy, kx + 8, ky + 7, ch, theme::TEXT, 1);
            }
        }

        const char* acts[4] = { shift ? "SHIFT*" : "SHIFT ", "BKSP", "SPACE", "DONE" };
        for (int a = 0; a < 4; ++a) {
            int ax = 12 + a * 85;
            int ay = 178;
            bool is_sel = (row == 4 && col == a);
            fill_rect_in_strip(sy, ax, ay, 78, 22, is_sel ? theme::SEL : theme::KEY);
            draw_text_in_strip(sy, ax + 14, ay + 7, acts[a], theme::TEXT, 8);
        }

        draw_footer_bar(sy, "A:Type  B:Bksp  START:Connect");
        draw_overlays_in_strip(sy);
        flush_strip(fpga, sy);
    }
}

} // namespace gamebub::ui
