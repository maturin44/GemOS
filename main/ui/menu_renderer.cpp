#include "ui/menu_renderer.hpp"
#include "ui/splash_art.hpp"
#include "core/heatshrink.hpp"
#include <vector>
#include "ui/font8x8.hpp"
#include "hal/board_rev4.hpp"
#include "net/scraper.hpp"

#include <algorithm>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <esp_heap_caps.h>

namespace gamebub::ui {

using namespace gamebub::rev4;

bool MenuRenderer::init() {
    strip_ = static_cast<uint16_t*>(
        heap_caps_calloc(static_cast<size_t>(WIDTH) * STRIP_H, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    return strip_ != nullptr;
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

void MenuRenderer::draw_text_scaled_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg, int scale) {
    for (int i = 0; text[i]; ++i) {
        char c = text[i];
        if (c < 32 || c > 126) c = '?';
        const uint8_t* glyph = FONT_8X8[c - 32];
        int cx = x + i * 8 * scale;
        for (int row = 0; row < 8; ++row) {
            uint8_t bits = glyph[row];
            for (int col = 0; col < 8; ++col) {
                if (bits & (1u << col)) {
                    fill_rect_in_strip(strip_y, cx + col * scale, y + row * scale, scale, scale, fg);
                }
            }
        }
    }
}

void MenuRenderer::draw_volume_osd_in_strip(int strip_y, uint8_t volume, bool headphones) {
    constexpr int OSD_Y = 8;
    constexpr int OSD_H = 24;
    constexpr int OSD_X = 90;
    constexpr int OSD_W = 180;
    if (strip_y >= OSD_Y + OSD_H || strip_y + STRIP_H <= OSD_Y) return;

    constexpr uint16_t COL_BG     = rgb888_to_argb1555(18, 22, 34);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(72, 220, 128);
    constexpr uint16_t COL_TRACK  = rgb888_to_argb1555(44, 52, 72);
    constexpr uint16_t COL_FILL   = rgb888_to_argb1555(72, 220, 128);
    constexpr uint16_t COL_MUTE   = rgb888_to_argb1555(230, 80, 80);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);

    int pct = (static_cast<int>(volume) * 100 + 127) / 255;
    char label[24];
    std::snprintf(label, sizeof(label), "%s %3d%%", headphones ? "HP " : "VOL", pct);

    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, OSD_H, COL_BG);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, OSD_W, 1, COL_BORDER);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y + OSD_H - 1, OSD_W, 1, COL_BORDER);
    fill_rect_in_strip(strip_y, OSD_X, OSD_Y, 1, OSD_H, COL_BORDER);
    fill_rect_in_strip(strip_y, OSD_X + OSD_W - 1, OSD_Y, 1, OSD_H, COL_BORDER);

    draw_text_in_strip(strip_y, OSD_X + 8, OSD_Y + 8, label, COL_TEXT, 9);

    int bar_x = OSD_X + 82;
    int bar_y = OSD_Y + 8;
    int bar_w = 88;
    int bar_h = 8;
    int fill_w = (static_cast<int>(volume) * bar_w) / 255;
    fill_rect_in_strip(strip_y, bar_x, bar_y, bar_w, bar_h, COL_TRACK);
    if (fill_w > 0) {
        fill_rect_in_strip(strip_y, bar_x, bar_y, fill_w, bar_h, (volume == 0) ? COL_MUTE : COL_FILL);
    }
}

void MenuRenderer::flush_strip(hal::FpgaBus& fpga, int sy) {
    for (int row = 0; row < STRIP_H && (sy + row) < HEIGHT; ++row) {
        uint32_t off = static_cast<uint32_t>(sy + row) * WIDTH * sizeof(uint16_t);
        fpga.write_overlay(off, {strip_ + row * WIDTH, WIDTH});
    }
}

void MenuRenderer::render_boot_splash(hal::FpgaBus& fpga, int progress_pct) {
    if (!strip_) return;
    constexpr uint16_t COL_BG      = rgb888_to_argb1555(10, 12, 20);
    constexpr uint16_t COL_GRID    = rgb888_to_argb1555(20, 26, 44);
    constexpr uint16_t COL_CYAN    = rgb888_to_argb1555(56, 224, 245);
    constexpr uint16_t COL_MAGENTA = rgb888_to_argb1555(235, 72, 168);
    constexpr uint16_t COL_WHITE   = rgb888_to_argb1555(240, 244, 252);
    constexpr uint16_t COL_DIM     = rgb888_to_argb1555(130, 145, 175);
    constexpr uint16_t COL_TRACK   = rgb888_to_argb1555(28, 34, 54);

    int clamped = std::clamp(progress_pct, 0, 100);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        // Subtle synthwave horizon lines at top and bottom
        for (int gy = 16; gy < 40; gy += 8) fill_rect_in_strip(sy, 0, gy, WIDTH, 1, COL_GRID);
        for (int gy = 200; gy < 232; gy += 8) fill_rect_in_strip(sy, 0, gy, WIDTH, 1, COL_GRID);

        // Neon accent bars
        fill_rect_in_strip(sy, 40, 58, 280, 2, COL_CYAN);
        fill_rect_in_strip(sy, 40, 142, 280, 2, COL_MAGENTA);

        // Big 3x scaled title: "GAME BUB"
        draw_text_scaled_in_strip(sy, 84, 72, "GAME BUB", COL_WHITE, 3);
        // Shadow/accent offset for "OS"
        draw_text_scaled_in_strip(sy, 114, 106, "CUSTOM OS", COL_CYAN, 2);

        // Subtitle
        draw_text_in_strip(sy, 88, 154, "FPGA HANDHELD  //  C++20", COL_DIM, 26);

        // Animated progress bar
        constexpr int BX = 70, BY = 176, BW = 220, BH = 8;
        fill_rect_in_strip(sy, BX, BY, BW, BH, COL_TRACK);
        int fw = (BW * clamped) / 100;
        if (fw > 0) fill_rect_in_strip(sy, BX, BY, fw, BH, COL_CYAN);

        flush_strip(fpga, sy);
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
    FILE* f = fmemopen(const_cast<uint8_t*>(kSplashLogoHs), kSplashHsByteCount, "rb");
    if (!f) return;

    core::HeatshrinkStream hs(f);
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

    std::fclose(f);
}

void MenuRenderer::render_about(hal::FpgaBus& fpga, int scroll_offset, int& out_max_scroll) {
    if (!strip_) return;
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);
    constexpr uint16_t COL_ACCENT = rgb888_to_argb1555(0, 216, 255);
    constexpr uint16_t COL_GREEN  = rgb888_to_argb1555(72, 220, 128);

    struct AboutLine { const char* text; uint16_t col; };
    static constexpr AboutLine kLines[] = {
        { "GEM OS v1.0",                                COL_ACCENT },
        { "Community Firmware for Game Bub (Rev 4)",    COL_TEXT },
        { "Target: ESP32-S3 + Xilinx XC7A35T FPGA",     COL_DIM },
        { "",                                           COL_DIM },
        { "CREDITS",                                    COL_GREEN },
        { "Created by the Game Bub Community",          COL_TEXT },
        { "Co-developed with Gemini (Google)",          COL_TEXT },
        { "",                                           COL_DIM },
        { "STOCK HARDWARE & FIRMWARE ATTRIBUTION",      COL_GREEN },
        { "Game Bub Open-Source FPGA Handheld",         COL_TEXT },
        { "by Eli Lipsitz (github.com/elipsitz/gamebub)", COL_DIM },
        { "Hardware bring-up, FPGA bus, GB/GBA cores",  COL_DIM },

        { "",                                           COL_DIM },
        { "LIBRARIES & LICENSES",                       COL_GREEN },
        { "ESP-IDF (Espressif Systems) - Apache-2.0",   COL_DIM },
        { "Heatshrink (Scott Vokes) - ISC License",     COL_DIM },
        { "GEM OS Release License: GPL-3.0-or-later",   COL_TEXT },
    };
    constexpr int kTotalLines = static_cast<int>(sizeof(kLines) / sizeof(kLines[0]));
    constexpr int kVisible    = 13;
    out_max_scroll = (kTotalLines > kVisible) ? (kTotalLines - kVisible) : 0;
    int start = std::clamp(scroll_offset, 0, out_max_scroll);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, "ABOUT & CREDITS", COL_ACCENT, 24);

        for (int i = 0; i < kVisible && (start + i) < kTotalLines; ++i) {
            int ry = 28 + i * 14;
            draw_text_in_strip(sy, 12, ry, kLines[start + i].text, kLines[start + i].col, 42);
        }

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, "U/D:Scroll  B:Back", COL_DIM, 42);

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
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);
    constexpr uint16_t COL_ACCENT = rgb888_to_argb1555(0, 216, 255);
    constexpr uint16_t COL_GREEN  = rgb888_to_argb1555(72, 220, 128);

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

    unsigned hrs = uptime_sec / 3600u;
    unsigned mins = (uptime_sec % 3600u) / 60u;
    unsigned secs = uptime_sec % 60u;
    std::snprintf(l_up,   sizeof(l_up),   "Uptime    : %02u:%02u:%02u", hrs, mins, secs);
    std::snprintf(l_wifi, sizeof(l_wifi), "Wi-Fi IP  : %s",
                  wifi_ip.empty() ? "Disconnected" : wifi_ip.c_str());

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, "GEM OS v1.0 - DIAGNOSTICS", COL_GREEN, 30);

        draw_text_in_strip(sy, 14,  30, "MEMORY", COL_ACCENT, 20);
        draw_text_in_strip(sy, 14,  44, l_sram,  COL_TEXT, 40);
        draw_text_in_strip(sy, 14,  58, l_smin,  COL_DIM,  40);
        draw_text_in_strip(sy, 14,  72, l_lrg,   COL_TEXT, 40);

        draw_text_in_strip(sy, 14,  92, "CPU & POWER", COL_ACCENT, 20);
        draw_text_in_strip(sy, 14, 106, l_cpu,   COL_TEXT, 40);
        draw_text_in_strip(sy, 14, 120, l_batt,  COL_TEXT, 40);
        draw_text_in_strip(sy, 14, 134, l_pwr,   COL_TEXT, 40);
        draw_text_in_strip(sy, 14, 148, l_up,    COL_TEXT, 40);
        draw_text_in_strip(sy, 14, 162, l_wifi,  COL_TEXT, 40);
        if (dfu_confirm) {
            fill_rect_in_strip(sy, 12, 182, 336, 26, rgb888_to_argb1555(110, 30, 24));
            fill_rect_in_strip(sy, 12, 182, 336, 1, rgb888_to_argb1555(255, 110, 90));
            draw_text_in_strip(sy, 20, 191, "REBOOT TO DFU?  A:Confirm  B:Cancel", COL_TEXT, 40);
        } else {
            draw_text_in_strip(sy, 14, 184, "Build: GEM OS v1.0 (C++20 / ESP32-S3)", COL_DIM, 40);
        }

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, dfu_confirm ? "A:Reboot to DFU  B:Cancel" : "X:Reboot to DFU  B:Back", COL_DIM, 42);

        flush_strip(fpga, sy);
    }
}


void MenuRenderer::render_core_select(hal::FpgaBus& fpga,
                                      const std::string& rom_name,
                                      const std::vector<std::string>& core_names,
                                      int selected_idx) {
    if (!strip_) return;
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_SEL    = rgb888_to_argb1555(48, 108, 214);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);
    constexpr uint16_t COL_ACCENT = rgb888_to_argb1555(0, 216, 255);

    constexpr int kMaxVis = 9;
    int top = 0;
    if (selected_idx >= kMaxVis) top = selected_idx - kMaxVis + 1;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, "SELECT CORE", COL_ACCENT, 24);

        draw_text_in_strip(sy, 14, 30, rom_name.c_str(), COL_DIM, 42);

        for (int i = 0; i < kMaxVis && (top + i) < static_cast<int>(core_names.size()); ++i) {
            int idx = top + i;
            int ry  = 48 + i * 18;
            if (idx == selected_idx) {
                fill_rect_in_strip(sy, 12, ry - 3, 336, 15, COL_SEL);
                fill_rect_in_strip(sy, 12, ry - 3, 3, 15, COL_ACCENT);
            }
            draw_text_in_strip(sy, 22, ry + 1, core_names[idx].c_str(), COL_TEXT, 40);
        }

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, "A:Launch  Y:Remember Folder  B:Back", COL_DIM, 42);

        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_factory_reset_choice(hal::FpgaBus& fpga, int selected_opt) {
    if (!strip_) return;
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_SEL    = rgb888_to_argb1555(48, 108, 214);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);
    constexpr uint16_t COL_WARN   = rgb888_to_argb1555(255, 110, 90);
    constexpr uint16_t COL_ACCENT = rgb888_to_argb1555(0, 216, 255);

    const char* opts[3] = {
        "Reset OS Only (Keep SD Card)",
        "Reset OS + Wipe SD Card",
        "Cancel"
    };

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, "FACTORY RESET", COL_WARN, 24);

        draw_text_in_strip(sy, 16, 38, "Clears saved Wi-Fi, timezone, volume,", COL_DIM, 42);
        draw_text_in_strip(sy, 16, 52, "and brightness from internal flash.", COL_DIM, 42);

        for (int i = 0; i < 3; ++i) {
            int ry = 82 + i * 24;
            bool sel = (i == selected_opt);
            if (sel) {
                fill_rect_in_strip(sy, 14, ry - 4, 332, 18, COL_SEL);
                fill_rect_in_strip(sy, 14, ry - 4, 3, 18, COL_ACCENT);
            }
            uint16_t col = (i == 1 && !sel) ? COL_WARN : COL_TEXT;
            draw_text_in_strip(sy, 24, ry + 1, opts[i], col, 38);
        }

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, "U/D:Select  A:Continue  B:Cancel", COL_DIM, 42);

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
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_SEL    = rgb888_to_argb1555(48, 108, 214);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);
    constexpr uint16_t COL_WARN   = rgb888_to_argb1555(255, 110, 90);
    constexpr uint16_t COL_ACCENT = rgb888_to_argb1555(0, 216, 255);

    char code_line[32];
    std::snprintf(code_line, sizeof(code_line), "CODE:   %d   %d   %d   %d",
                  target_pin[0], target_pin[1], target_pin[2], target_pin[3]);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, "CONFIRM FACTORY RESET", COL_WARN, 28);

        if (wipe_sd) {
            draw_text_in_strip(sy, 16, 36, "MODE: RESET OS + WIPE ENTIRE SD CARD!", COL_WARN, 42);
        } else {
            draw_text_in_strip(sy, 16, 36, "MODE: RESET OS ONLY (SD CARD KEPT)", COL_ACCENT, 42);
        }
        draw_text_in_strip(sy, 16, 54, "Enter this 4-digit code to proceed:", COL_DIM, 42);
        draw_text_in_strip(sy, 76, 76, code_line, COL_TEXT, 28);

        for (int i = 0; i < 4; ++i) {
            int bx = 92 + i * 44;
            int by = 112;
            bool sel = (i == cursor_pos);
            fill_rect_in_strip(sy, bx, by, 30, 28, sel ? COL_SEL : COL_BAR);
            fill_rect_in_strip(sy, bx, by, 30, 1, sel ? COL_ACCENT : COL_BORDER);
            fill_rect_in_strip(sy, bx, by + 27, 30, 1, sel ? COL_ACCENT : COL_BORDER);
            char d[2] = { static_cast<char>('0' + (entered_pin[i] % 10)), '\0' };
            draw_text_in_strip(sy, bx + 11, by + 10, d, COL_TEXT, 1);
            if (sel) {
                draw_text_in_strip(sy, bx + 11, by - 12, "^", COL_ACCENT, 1);
                draw_text_in_strip(sy, bx + 11, by + 32, "v", COL_ACCENT, 1);
            }
        }

        if (mismatch) {
            draw_text_in_strip(sy, 56, 172, "Code mismatch - please try again", COL_WARN, 38);
        }

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, "U/D:Digit L/R:Move A:Confirm B:Back", COL_DIM, 42);

        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_message(hal::FpgaBus& fpga, const std::string& title, const std::string& subtitle) {
    if (!strip_) return;
    constexpr uint16_t COL_BG   = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_TEXT = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM  = rgb888_to_argb1555(145, 155, 175);

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);
        draw_text_in_strip(sy, 24, 104, title.c_str(), COL_TEXT, 40);
        draw_text_in_strip(sy, 24, 124, subtitle.c_str(), COL_DIM, 40);
        flush_strip(fpga, sy);
    }
}

static std::string clean_display_name(const char* raw) {
    std::string s(raw ? raw : "");
    // Strip common ROM extensions
    for (const char* ext : {".gba", ".gbc", ".gb", ".nes", ".fds", ".sfc", ".smc", ".GBA", ".GBC", ".GB", ".NES", ".FDS", ".SFC", ".SMC"}) {
        size_t elen = std::strlen(ext);
        if (s.size() > elen && s.compare(s.size() - elen, elen, ext) == 0) {
            s.erase(s.size() - elen);
            break;
        }
    }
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
                               const std::string& selected_art_path,
                               const std::string& clock_str,
                               uint32_t cursor_idx,
                               uint32_t total_items,
                               int batt_pct,
                               bool batt_charging) {
    if (!strip_) return;

    constexpr uint16_t COL_BG      = rgb888_to_argb1555(10, 13, 22);
    constexpr uint16_t COL_BAR     = rgb888_to_argb1555(18, 24, 40);
    constexpr uint16_t COL_ACCENT  = rgb888_to_argb1555(0, 216, 255);
    constexpr uint16_t COL_ACCENT2 = rgb888_to_argb1555(255, 46, 151);
    constexpr uint16_t COL_SEL     = rgb888_to_argb1555(30, 58, 110);
    constexpr uint16_t COL_PANEL   = rgb888_to_argb1555(16, 21, 36);
    constexpr uint16_t COL_BORDER  = rgb888_to_argb1555(44, 56, 86);
    constexpr uint16_t COL_TRACK   = rgb888_to_argb1555(24, 32, 52);
    constexpr uint16_t COL_TEXT    = rgb888_to_argb1555(240, 244, 252);
    constexpr uint16_t COL_DIM     = rgb888_to_argb1555(132, 146, 174);
    constexpr uint16_t COL_DIR     = rgb888_to_argb1555(255, 202, 74);
    constexpr uint16_t COL_GB      = rgb888_to_argb1555(120, 216, 132);
    constexpr uint16_t COL_GBC     = rgb888_to_argb1555(214, 112, 255);
    constexpr uint16_t COL_GBA     = rgb888_to_argb1555(0, 216, 255);
    constexpr uint16_t COL_WIFI_ON = rgb888_to_argb1555(64, 228, 144);
    constexpr uint16_t COL_WIFI_WT = rgb888_to_argb1555(255, 202, 74);
    constexpr uint16_t COL_WIFI_OF = rgb888_to_argb1555(100, 110, 132);

    FILE* art_file = nullptr;
    net::ArtHeader art_hdr{};
    int art_ox = 0, art_oy = 0;
    std::vector<uint16_t> art_line;
    if (!selected_art_path.empty()) {
        art_file = std::fopen(selected_art_path.c_str(), "rb");
        if (art_file) {
            if (std::fread(&art_hdr, sizeof(art_hdr), 1, art_file) == 1 &&
                std::memcmp(art_hdr.magic, "GBAR", 4) == 0 &&
                art_hdr.width <= 148 && art_hdr.height <= 190) {
                art_ox = 209 + (142 - static_cast<int>(art_hdr.width)) / 2;
                art_oy = 36  + (170 - static_cast<int>(art_hdr.height)) / 2;
                art_line.resize(art_hdr.width);
            } else {
                std::fclose(art_file);
                art_file = nullptr;
            }
        }
    }

    const char* wifi_txt = !wifi_enabled ? "OFF" : (wifi_connected ? "NET" : "...");
    uint16_t wifi_col = !wifi_enabled ? COL_WIFI_OF : (wifi_connected ? COL_WIFI_ON : COL_WIFI_WT);

    char count_buf[16]{};
    if (total_items > 0) {
        std::snprintf(count_buf, sizeof(count_buf), "%lu/%lu",
                      static_cast<unsigned long>(cursor_idx + 1),
                      static_cast<unsigned long>(total_items));
    }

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
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        // Top header bar with synthwave dual-tone accent line
        fill_rect_in_strip(sy, 0, 0, WIDTH, 21, COL_BAR);
        fill_rect_in_strip(sy, 0, 21, WIDTH / 2, 1, COL_ACCENT);
        fill_rect_in_strip(sy, WIDTH / 2, 21, WIDTH - WIDTH / 2, 1, COL_ACCENT2);
        draw_text_in_strip(sy, 8, 7, header_title.c_str(), COL_TEXT, 22);

        if (!clock_str.empty()) {
            draw_text_in_strip(sy, WIDTH - 156, 7, clock_str.c_str(), COL_ACCENT, 5);
        }
        // Battery icon + %
        if (batt_pct >= 0) {
            uint16_t bcol = batt_charging ? COL_ACCENT : (batt_pct <= 15 ? COL_ACCENT2 : COL_WIFI_ON);
            int bx = WIDTH - 108;
            fill_rect_in_strip(sy, bx, 6, 16, 9, COL_BORDER);
            fill_rect_in_strip(sy, bx + 1, 7, 14, 7, COL_BAR);
            fill_rect_in_strip(sy, bx + 16, 8, 2, 5, COL_BORDER);
            int fill_w = (std::clamp(batt_pct, 0, 100) * 12) / 100;
            if (fill_w > 0) fill_rect_in_strip(sy, bx + 2, 8, fill_w, 5, bcol);
            char bbuf[16];
            std::snprintf(bbuf, sizeof(bbuf), "%d%%", std::clamp(batt_pct, 0, 100));
            draw_text_in_strip(sy, bx + 20, 7, bbuf, bcol, 4);
        }
        // Wi-Fi status pill
        fill_rect_in_strip(sy, WIDTH - 48, 4, 42, 13, COL_TRACK);
        fill_rect_in_strip(sy, WIDTH - 44, 8, 5, 5, wifi_col);
        draw_text_in_strip(sy, WIDTH - 36, 7, wifi_txt, wifi_col, 3);

        // ROM / Folder list (name left-aligned, system/DIR badge right-aligned)
        for (uint32_t i = 0; i < visible_rows.size() && i < 13; ++i) {
            int row_y = 28 + static_cast<int>(i) * 14;
            bool is_sel = (i == selected_in_window);
            bool is_dir = (visible_rows[i].flags & 0x01) != 0;
            bool is_hid = (visible_rows[i].flags & 0x02) != 0;
            if (is_sel) {
                fill_rect_in_strip(sy, 4, row_y - 2, 192, 13, COL_SEL);
                fill_rect_in_strip(sy, 4, row_y - 2, 3, 13, COL_ACCENT);
            }
            char ext_tag[4] = {' ', ' ', ' ', '\0'};
            const char* tag = ext_tag;
            uint16_t tag_col = COL_DIM;
            uint16_t name_col = is_sel ? COL_TEXT : COL_DIM;
            if (is_hid) {
                tag = "HID";
                tag_col = COL_ACCENT2;
                name_col = COL_DIM;
            } else if (is_dir) {
                tag = "DIR";
                tag_col = COL_DIR;
                name_col = is_sel ? COL_TEXT : COL_DIR;
            } else {
                auto sys = static_cast<core::SystemType>(visible_rows[i].system);
                if (sys == core::SystemType::GB)        { tag = "GB "; tag_col = COL_GB; }
                else if (sys == core::SystemType::GBC)  { tag = "GBC"; tag_col = COL_GBC; }
                else if (sys == core::SystemType::GBA)  { tag = "GBA"; tag_col = COL_GBA; }
                else if (sys == core::SystemType::NES)  { tag = "NES"; tag_col = COL_ACCENT2; }
                else if (sys == core::SystemType::SNES) { tag = "SFC"; tag_col = COL_DIR; }
                else if (sys == core::SystemType::N64)  { tag = "N64"; tag_col = COL_ACCENT; }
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
                    tag_col = COL_DIM;
                }
            }
            // Name: x=10..162 (19 chars * 8px = 152px), 4px gap, Pill: x=166..194 (28px wide)
            draw_text_in_strip(sy, 10, row_y, clean_names[i].c_str(), name_col, 19);
            fill_rect_in_strip(sy, 166, row_y - 1, 28, 10, is_sel ? COL_BAR : COL_TRACK);
            draw_text_in_strip(sy, 168, row_y, tag, tag_col, 3);
        }

        // Slim vertical scrollbar
        fill_rect_in_strip(sy, 199, SB_TOP, 3, SB_H, COL_TRACK);
        fill_rect_in_strip(sy, 199, thumb_y, 3, thumb_h, COL_ACCENT);

        // Framed box-art card
        fill_rect_in_strip(sy, 206, 28, 148, 184, COL_PANEL);
        fill_rect_in_strip(sy, 206, 28, 148, 1, COL_BORDER);
        fill_rect_in_strip(sy, 206, 211, 148, 1, COL_BORDER);
        fill_rect_in_strip(sy, 206, 28, 1, 184, COL_BORDER);
        fill_rect_in_strip(sy, 353, 28, 1, 184, COL_BORDER);
        fill_rect_in_strip(sy, 206, 28, 148, 2, COL_ACCENT);

        if (art_file) {
            for (int row = 0; row < STRIP_H; ++row) {
                int y = sy + row;
                int ay = y - art_oy;
                if (ay >= 0 && ay < static_cast<int>(art_hdr.height)) {
                    long offset = static_cast<long>(sizeof(art_hdr)) +
                                  static_cast<long>(ay) * static_cast<long>(art_hdr.width) * 2L;
                    std::fseek(art_file, offset, SEEK_SET);
                    if (std::fread(art_line.data(), 2, art_hdr.width, art_file) == art_hdr.width) {
                        uint16_t* dst = &strip_[row * WIDTH + art_ox];
                        std::memcpy(dst, art_line.data(), art_hdr.width * 2);
                    }
                }
            }
        } else {
            fill_rect_in_strip(sy, 240, 108, 80, 24, COL_TRACK);
            fill_rect_in_strip(sy, 240, 108, 80, 1, COL_BORDER);
            fill_rect_in_strip(sy, 240, 131, 80, 1, COL_BORDER);
            draw_text_in_strip(sy, 256, 116, "NO ART", COL_DIM, 6);
        }

        // Bottom footer bar with item counter
        fill_rect_in_strip(sy, 0, 218, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 218, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 225, footer_status.c_str(), COL_DIM, 34);
        if (count_buf[0]) {
            int cx = WIDTH - static_cast<int>(std::strlen(count_buf)) * 8 - 8;
            draw_text_in_strip(sy, cx, 225, count_buf, COL_ACCENT, 12);
        }

        if (osd_visible_) draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_);
        flush_strip(fpga, sy);
    }

    if (art_file) std::fclose(art_file);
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
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_SEL    = rgb888_to_argb1555(48, 108, 214);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TRACK  = rgb888_to_argb1555(44, 52, 72);
    constexpr uint16_t COL_FILL   = rgb888_to_argb1555(72, 220, 128);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);
    constexpr uint16_t COL_ACCENT = rgb888_to_argb1555(0, 216, 255);
    constexpr uint16_t COL_WARN   = rgb888_to_argb1555(255, 110, 90);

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

    constexpr int kTotalRows   = 14;
    constexpr int kVisibleRows = 12;
    int scroll_top = 0;
    if (selected_row >= kVisibleRows) scroll_top = selected_row - kVisibleRows + 1;
    if (scroll_top > kTotalRows - kVisibleRows) scroll_top = kTotalRows - kVisibleRows;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, "GEM OS v1.0 - SETTINGS", COL_TEXT, 26);

        for (int vis = 0; vis < kVisibleRows; ++vis) {
            int row = scroll_top + vis;
            int ry  = 26 + vis * 14;
            bool sel = (row == selected_row);
            if (sel) {
                fill_rect_in_strip(sy, 10, ry - 2, 340, 12, COL_SEL);
                fill_rect_in_strip(sy, 10, ry - 2, 3, 12, COL_ACCENT);
            }
            switch (row) {
                case 0:
                    draw_text_in_strip(sy, 18, ry, "Volume", COL_TEXT, 14);
                    fill_rect_in_strip(sy, 150, ry, 130, 8, COL_TRACK);
                    fill_rect_in_strip(sy, 150, ry, (static_cast<int>(volume) * 130) / 255, 8, COL_FILL);
                    draw_text_in_strip(sy, 292, ry, vol_buf, COL_TEXT, 6);
                    break;
                case 1:
                    draw_text_in_strip(sy, 18, ry, "Brightness", COL_TEXT, 14);
                    fill_rect_in_strip(sy, 150, ry, 130, 8, COL_TRACK);
                    fill_rect_in_strip(sy, 150, ry, static_cast<int>(brightness * 130.0f), 8, COL_FILL);
                    draw_text_in_strip(sy, 292, ry, bri_buf, COL_TEXT, 6);
                    break;
                case 2:
                    draw_text_in_strip(sy, 18, ry, "Time Zone", COL_TEXT, 14);
                    draw_text_in_strip(sy, 146, ry, tz_buf, COL_TEXT, 24);
                    break;
                case 3:
                    draw_text_in_strip(sy, 18, ry, "DMG Palette", COL_TEXT, 14);
                    draw_text_in_strip(sy, 146, ry, pal_buf, COL_TEXT, 24);
                    break;
                case 4:
                    draw_text_in_strip(sy, 18, ry, "Color Profile", COL_TEXT, 14);
                    draw_text_in_strip(sy, 146, ry, col_buf, COL_TEXT, 24);
                    break;
                case 5:
                    draw_text_in_strip(sy, 18, ry, "Wi-Fi Radio", COL_TEXT, 14);
                    draw_text_in_strip(sy, 150, ry, wifi_enabled ? "[ ON  ]" : "[ OFF ]",
                                       wifi_enabled ? COL_FILL : COL_DIM, 10);
                    break;
                case 6:
                    draw_text_in_strip(sy, 18, ry, "Scan Wi-Fi Networks...", COL_TEXT, 26);
                    break;
                case 7:
                    draw_text_in_strip(sy, 18, ry, "Boot Physical Cartridge", COL_TEXT, 26);
                    break;
                case 8:
                    draw_text_in_strip(sy, 18, ry, "Scrape Active Folder", COL_TEXT, 26);
                    break;
                case 9:
                    draw_text_in_strip(sy, 18, ry, "Mount SD Card over USB", COL_TEXT, 26);
                    break;
                case 10:
                    draw_text_in_strip(sy, 18, ry, "Reboot System", COL_TEXT, 26);
                    break;
                case 11:
                    draw_text_in_strip(sy, 18, ry, "Power Off", COL_TEXT, 26);
                    break;
                case 12:
                    draw_text_in_strip(sy, 18, ry, "About & Credits...", COL_ACCENT, 26);
                    break;
                case 13:
                    draw_text_in_strip(sy, 18, ry, "Factory Reset...", COL_WARN, 26);
                    break;
            }
        }

        fill_rect_in_strip(sy, 10, 196, 340, 20, COL_BAR);
        fill_rect_in_strip(sy, 10, 196, 340, 1, COL_BORDER);
        draw_text_in_strip(sy, 18, 202, wifi_line_buf, COL_DIM, 40);

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, "L/R:Adjust  A:Select  B:Back", COL_DIM, 42);

        if (osd_visible_) draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_);
        flush_strip(fpga, sy);
    }
}

void MenuRenderer::render_wifi_scan(hal::FpgaBus& fpga,
                                    const std::vector<net::WifiNetwork>& networks,
                                    int selected_idx,
                                    const std::string& status_line) {
    if (!strip_) return;
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_SEL    = rgb888_to_argb1555(48, 108, 214);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);

    constexpr int MAX_ROWS = 11;
    int start = 0;
    if (selected_idx >= MAX_ROWS) start = selected_idx - MAX_ROWS + 1;

    for (int sy = 0; sy < HEIGHT; sy += STRIP_H) {
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, "SELECT WI-FI NETWORK", COL_TEXT, 30);

        if (networks.empty()) {
            draw_text_in_strip(sy, 16, 60, status_line.c_str(), COL_DIM, 40);
        } else {
            for (int i = 0; i < MAX_ROWS && (start + i) < static_cast<int>(networks.size()); ++i) {
                int idx = start + i;
                int y = 30 + i * 16;
                if (idx == selected_idx) fill_rect_in_strip(sy, 8, y - 2, 344, 14, COL_SEL);
                draw_text_in_strip(sy, 14, y, networks[idx].ssid.c_str(), COL_TEXT, 30);
                char meta[16];
                std::snprintf(meta, sizeof(meta), "%s %ddBm", networks[idx].secured ? "*" : " ", networks[idx].rssi);
                draw_text_in_strip(sy, 272, y, meta, COL_DIM, 10);
            }
        }

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, "A:Connect  START:Rescan  B:Back", COL_DIM, 42);

        if (osd_visible_) draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_);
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
    constexpr uint16_t COL_BG     = rgb888_to_argb1555(16, 19, 27);
    constexpr uint16_t COL_BAR    = rgb888_to_argb1555(28, 34, 50);
    constexpr uint16_t COL_KEY    = rgb888_to_argb1555(34, 42, 62);
    constexpr uint16_t COL_SEL    = rgb888_to_argb1555(48, 108, 214);
    constexpr uint16_t COL_BORDER = rgb888_to_argb1555(52, 62, 88);
    constexpr uint16_t COL_TEXT   = rgb888_to_argb1555(236, 240, 248);
    constexpr uint16_t COL_DIM    = rgb888_to_argb1555(145, 155, 175);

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
        fill_rect_in_strip(sy, 0, sy, WIDTH, STRIP_H, COL_BG);

        fill_rect_in_strip(sy, 0, 0, WIDTH, 22, COL_BAR);
        fill_rect_in_strip(sy, 0, 22, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 7, title.c_str(), COL_TEXT, 42);

        fill_rect_in_strip(sy, 10, 30, 340, 22, COL_BAR);
        fill_rect_in_strip(sy, 10, 30, 340, 1, COL_BORDER);
        fill_rect_in_strip(sy, 10, 51, 340, 1, COL_BORDER);
        draw_text_in_strip(sy, 16, 37, shown.c_str(), COL_TEXT, 39);

        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 12; ++c) {
                int kx = 12 + c * 28;
                int ky = 62 + r * 28;
                bool is_sel = (row == r && col == c);
                fill_rect_in_strip(sy, kx, ky, 24, 22, is_sel ? COL_SEL : COL_KEY);
                char ch[2] = { keys[r][c], '\0' };
                draw_text_in_strip(sy, kx + 8, ky + 7, ch, COL_TEXT, 1);
            }
        }

        const char* acts[4] = { shift ? "SHIFT*" : "SHIFT ", "BKSP", "SPACE", "DONE" };
        for (int a = 0; a < 4; ++a) {
            int ax = 12 + a * 85;
            int ay = 178;
            bool is_sel = (row == 4 && col == a);
            fill_rect_in_strip(sy, ax, ay, 78, 22, is_sel ? COL_SEL : COL_KEY);
            draw_text_in_strip(sy, ax + 14, ay + 7, acts[a], COL_TEXT, 8);
        }

        fill_rect_in_strip(sy, 0, 220, WIDTH, 20, COL_BAR);
        fill_rect_in_strip(sy, 0, 219, WIDTH, 1, COL_BORDER);
        draw_text_in_strip(sy, 8, 226, "A:Type  B:Bksp  START:Connect", COL_DIM, 42);

        if (osd_visible_) draw_volume_osd_in_strip(sy, osd_volume_, osd_hp_);
        flush_strip(fpga, sy);
    }
}

} // namespace gamebub::ui
