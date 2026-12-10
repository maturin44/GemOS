#pragma once

#include <cstdint>

namespace gamebub::ui {

// Bitmask of optional live metrics shown in the minimal in-game diagnostic/performance HUD
namespace perf_metric {
    constexpr uint8_t FPS      = 1u << 0; // Real FPGA VBlank frame rate
    constexpr uint8_t CPU      = 1u << 1; // ESP32-S3 dual-core CPU0/CPU1 usage %
    constexpr uint8_t RAM      = 1u << 2; // Free internal SRAM (KB)
    constexpr uint8_t BATTERY  = 1u << 3; // Battery % and voltage
    constexpr uint8_t CLOCK    = 1u << 4; // Local wall-clock HH:MM
    constexpr uint8_t STALL    = 1u << 5; // FPGA core stall % (GB/GBC/GBA)
    constexpr uint8_t POWER    = 1u << 6; // Real-time battery current draw (mA)
    constexpr uint8_t DEFAULT  = FPS | CPU | RAM | BATTERY | POWER;
} // namespace perf_metric

enum class PerfOsdPosition : uint8_t {
    TopLeft = 0,
    TopRight,
    BottomLeft,
    BottomRight,
    Count
};

enum class PerfOsdStyle : uint8_t {
    MinimalBar = 0, // Single ultra-compact strip
    CompactBox,     // 2-3 line framed corner HUD
    TextOnly,       // Borderless high-contrast floating text
    Count
};

struct PerfOsdConfig {
    bool            enabled{false};
    PerfOsdPosition position{PerfOsdPosition::TopLeft};
    PerfOsdStyle    style{PerfOsdStyle::MinimalBar};
    uint8_t         metrics{perf_metric::DEFAULT};
    uint8_t         refresh_mode{1}; // 0: 0.5s, 1: 1.0s, 2: 2.0s

    bool has_metric(uint8_t bit) const { return (metrics & bit) != 0; }
    void toggle_metric(uint8_t bit)    { metrics ^= bit; }

    int64_t refresh_interval_us() const {
        if (refresh_mode == 0) return 500'000LL;
        if (refresh_mode == 2) return 2'000'000LL;
        return 1'000'000LL;
    }

    static const char* position_label(PerfOsdPosition p) {
        switch (p) {
            case PerfOsdPosition::TopLeft:     return "Top-Left";
            case PerfOsdPosition::TopRight:    return "Top-Right";
            case PerfOsdPosition::BottomLeft:  return "Bot-Left";
            case PerfOsdPosition::BottomRight: return "Bot-Right";
            default:                           return "Top-Left";
        }
    }

    static const char* style_label(PerfOsdStyle s) {
        switch (s) {
            case PerfOsdStyle::MinimalBar: return "Minimal Bar";
            case PerfOsdStyle::CompactBox: return "Compact Box";
            case PerfOsdStyle::TextOnly:   return "Text Only";
            default:                       return "Minimal Bar";
        }
    }

    static const char* refresh_label(uint8_t mode) {
        if (mode == 0) return "0.5s";
        if (mode == 2) return "2.0s";
        return "1.0s";
    }
};

struct PerfOsdSnapshot {
    int      fps_x10{-1};      // e.g. 597 => "59.7", -1 if unavailable
    int      cpu0_pct{-1};
    int      cpu1_pct{-1};
    uint32_t free_ram_kb{0};
    int      batt_pct{-1};
    float    batt_volts{0.0f};
    int      batt_ma{0};       // Signed milliamps (- discharging, + charging)
    int      batt_mw{0};
    bool     batt_charging{false};
    int      stall_pct_x10{-1}; // FPGA core stall % x10 (-1 if unsupported)
    char     clock_str[8]{"--:--"};
};

} // namespace gamebub::ui
