#include "core/core_launcher.hpp"
#include "core/cart_crc_probes.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace gamebub::core {

using namespace gamebub::rev4;
static constexpr const char* TAG = "core_launcher";

namespace cmd {
    constexpr uint32_t GET_STATUS       = 0x0000;
    constexpr uint32_t CORE_RUN         = 0x0100;
    constexpr uint32_t CORE_HALT        = 0x0101;
    constexpr uint32_t SETUP_COMPLETE   = 0x0102;
    constexpr uint32_t NOTIFY_FOCUS     = 0x0200;
    constexpr uint32_t FILE_WRITE_START = 0x0300;
    constexpr uint32_t FILE_WRITE_END   = 0x0301;
    constexpr uint32_t FILE_READ_START  = 0x0302;
    constexpr uint32_t FILE_READ_END    = 0x0303;

    // Core -> Host on-demand file requests (v1.1.0)
    constexpr uint32_t FILE_GET_SIZE    = 0x0400;
    constexpr uint32_t FILE_SET_SIZE    = 0x0401;
    constexpr uint32_t FILE_READ        = 0x0402;
    constexpr uint32_t FILE_WRITE       = 0x0403;
    constexpr uint32_t FILE_FLUSH       = 0x0404;

    constexpr uint32_t STATUS_SETUP     = 2;
    constexpr uint32_t STATUS_CORE_HALT = 3;

    constexpr uint32_t FILE_STATUS_OK               = 0;
    constexpr uint32_t FILE_STATUS_ERR_INVALID_FILE = 1;
    constexpr uint32_t FILE_STATUS_ERR_IO           = 2;
    constexpr uint32_t FILE_STATUS_ERR_BOUNDS       = 3;
}


static uint8_t enc_bcd(int v) {
    v = std::clamp(v, 0, 99);
    return static_cast<uint8_t>(((v / 10) << 4) | (v % 10));
}

static int dec_bcd(uint8_t b) {
    int hi = (b >> 4) & 0x0F;
    int lo = b & 0x0F;
    if (hi > 9 || lo > 9) return -1;
    return hi * 10 + lo;
}

// Howard Hinnant civil-date algorithms (timezone-independent UTC epoch <-> Y/M/D)
static int64_t days_from_civil(int y, int m, int d) {
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * static_cast<unsigned>(m + (m > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(d) - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

static void civil_from_days(int64_t z, int& y, int& m, int& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    y = static_cast<int>(yoe) + static_cast<int>(era * 400);
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp  = (5u * doy + 2u) / 153u;
    d = static_cast<int>(doy - (153u * mp + 2u) / 5u + 1u);
    m = static_cast<int>(mp + (mp < 10u ? 3u : -9u));
    y += (m <= 2) ? 1 : 0;
}

static int days_in_month(int y, int m) {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 0;
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) return 29;
    return kDays[m - 1];
}

struct GbaRtcState {
    uint8_t year{0}, month{1}, day{1}, weekday{0};
    uint8_t hour{0}, minute{0}, second{0}, status{0x40};

    static GbaRtcState from_disk(const uint8_t* p) {
        return {p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]};
    }

    void to_fpga(uint32_t& lo, uint32_t& hi) const {
        lo = static_cast<uint32_t>(year)
           | (static_cast<uint32_t>(month) << 8)
           | (static_cast<uint32_t>(day) << 16)
           | (static_cast<uint32_t>(weekday) << 24);
        hi = static_cast<uint32_t>(hour)
           | (static_cast<uint32_t>(minute) << 8)
           | (static_cast<uint32_t>(second) << 16)
           | (static_cast<uint32_t>(status) << 24);
    }

    bool to_epoch_and_sunday_offset(int64_t& out_epoch, uint8_t& out_sunday_offset) const {
        const int yr = dec_bcd(year);
        const int mo = dec_bcd(month);
        const int dy = dec_bcd(day);
        const int wd = dec_bcd(weekday);
        int hr = dec_bcd(static_cast<uint8_t>(hour & 0x3Fu));
        if ((status & 0x40u) == 0 && (hour & 0x80u) != 0 && hr >= 0 && hr < 12) {
            hr += 12;
        }
        const int mn = dec_bcd(minute);
        const int sc = dec_bcd(second);
        if (yr < 0 || mo < 1 || mo > 12 || dy < 1 || dy > days_in_month(2000 + yr, mo)) return false;
        if (wd < 0 || wd > 6 || hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 59) return false;

        const int64_t days = days_from_civil(2000 + yr, mo, dy);
        // 1970-01-01 was Thursday (4)
        const int actual_wday = static_cast<int>(((days + 4) % 7 + 7) % 7);
        out_sunday_offset = static_cast<uint8_t>((wd + 7 - actual_wday) % 7);
        out_epoch = days * 86400 + hr * 3600 + mn * 60 + sc;
        return true;
    }

    static GbaRtcState from_epoch(int64_t epoch, uint8_t sunday_offset) {
        int64_t days = epoch / 86400;
        int64_t rem  = epoch % 86400;
        if (rem < 0) { rem += 86400; --days; }
        int y = 2000, m = 1, d = 1;
        civil_from_days(days, y, m, d);
        const int actual_wday = static_cast<int>(((days + 4) % 7 + 7) % 7);
        GbaRtcState s{};
        s.year    = enc_bcd(std::clamp(y - 2000, 0, 99));
        s.month   = enc_bcd(m);
        s.day     = enc_bcd(d);
        s.weekday = enc_bcd((actual_wday + sunday_offset) % 7);
        s.hour    = enc_bcd(static_cast<int>(rem / 3600));
        s.minute  = enc_bcd(static_cast<int>((rem % 3600) / 60));
        s.second  = enc_bcd(static_cast<int>(rem % 60));
        s.status  = 0x40; // STATUS_24H
        return s;
    }
};

struct GbRtcState {
    uint8_t  sec{0}, min{0}, hour{0};
    uint16_t days{0};
    bool     overflow{false}, halt{false};

    static GbRtcState from_fpga(uint32_t d) {
        return {
            static_cast<uint8_t>((d >> 0) & 0x3F),
            static_cast<uint8_t>((d >> 6) & 0x3F),
            static_cast<uint8_t>((d >> 12) & 0x1F),
            static_cast<uint16_t>((d >> 17) & 0x1FF),
            ((d >> 26) & 1) != 0,
            ((d >> 27) & 1) != 0
        };
    }
    uint32_t to_fpga() const {
        return (static_cast<uint32_t>(sec & 0x3F) << 0)
             | (static_cast<uint32_t>(min & 0x3F) << 6)
             | (static_cast<uint32_t>(hour & 0x1F) << 12)
             | (static_cast<uint32_t>(days & 0x1FF) << 17)
             | (overflow ? (1u << 26) : 0u)
             | (halt ? (1u << 27) : 0u);
    }
    static GbRtcState from_disk(const uint8_t* p) {
        auto r32 = [&](int off) {
            uint32_t v = 0;
            std::memcpy(&v, p + off, 4);
            return v;
        };
        uint32_t w0 = r32(0), w1 = r32(4), w2 = r32(8), w3 = r32(12), w4 = r32(16);
        return {
            static_cast<uint8_t>(w0 & 0x3F),
            static_cast<uint8_t>(w1 & 0x3F),
            static_cast<uint8_t>(w2 & 0x1F),
            static_cast<uint16_t>((w3 & 0xFF) | ((w4 & 1) << 8)),
            ((w4 >> 7) & 1) != 0,
            ((w4 >> 6) & 1) != 0
        };
    }
    void to_disk(uint8_t* p) const {
        uint32_t w[5] = {
            sec, min, hour, static_cast<uint32_t>(days & 0xFF),
            static_cast<uint32_t>(((days & 0x100) >> 8) | (halt ? (1u << 6) : 0u) | (overflow ? (1u << 7) : 0u))
        };
        std::memcpy(p, w, 20);
    }
    void advance(uint64_t secs) {
        if (halt) return;
        uint64_t t = secs + sec; sec = static_cast<uint8_t>(t % 60); t /= 60;
        t += min;  min  = static_cast<uint8_t>(t % 60); t /= 60;
        t += hour; hour = static_cast<uint8_t>(t % 24); t /= 24;
        t += days;
        if (t >= 512) overflow = true;
        days = static_cast<uint16_t>(t % 512);
    }
};

struct GbaDbEntry {
    char     code[5];
    uint32_t save_code;
    uint32_t save_size;
    bool     has_rtc;
    bool     has_rumble;
    bool     has_accel;
    bool     has_gyro;
};

static const GbaDbEntry GBA_DB[] = {
    {"AXPJ", 0b0110, 128*1024, true, false, false, false}, {"AXPE", 0b0110, 128*1024, true, false, false, false},
    {"AXPP", 0b0110, 128*1024, true, false, false, false}, {"AXPI", 0b0110, 128*1024, true, false, false, false},
    {"AXPS", 0b0110, 128*1024, true, false, false, false}, {"AXPD", 0b0110, 128*1024, true, false, false, false},
    {"AXPF", 0b0110, 128*1024, true, false, false, false},
    {"AXVJ", 0b0110, 128*1024, true, false, false, false}, {"AXVP", 0b0110, 128*1024, true, false, false, false},
    {"AXVE", 0b0110, 128*1024, true, false, false, false}, {"AXVI", 0b0110, 128*1024, true, false, false, false},
    {"AXVS", 0b0110, 128*1024, true, false, false, false}, {"AXVD", 0b0110, 128*1024, true, false, false, false},
    {"AXVF", 0b0110, 128*1024, true, false, false, false},
    {"BPEJ", 0b0110, 128*1024, true, false, false, false}, {"BPEE", 0b0110, 128*1024, true, false, false, false},
    {"BPEP", 0b0110, 128*1024, true, false, false, false}, {"BPEI", 0b0110, 128*1024, true, false, false, false},
    {"BPES", 0b0110, 128*1024, true, false, false, false}, {"BPED", 0b0110, 128*1024, true, false, false, false},
    {"BPEF", 0b0110, 128*1024, true, false, false, false},
    {"BKAJ", 0b0110, 128*1024, true, false, false, false},
    {"BLJJ", 0b0010,  64*1024, true, false, false, false}, {"BLJK", 0b0010,  64*1024, true, false, false, false},
    {"BLVJ", 0b0010,  64*1024, true, false, false, false}, {"BR4J", 0b0010,  64*1024, true, false, false, false},
    {"U3IJ", 0b1011,   8*1024, true, false, false, false}, {"U3IE", 0b1011,   8*1024, true, false, false, false},
    {"U3IP", 0b1011,   8*1024, true, false, false, false}, {"U32J", 0b1011,   8*1024, true, false, false, false},
    {"U32E", 0b1011,   8*1024, true, false, false, false}, {"U32P", 0b1011,   8*1024, true, false, false, false},
    {"U33J", 0b1011,   8*1024, true, false, false, false},
    {"KHPJ", 0b1011,   8*1024, false, false, true,  false},
    {"KYGJ", 0b1011,   8*1024, false, false, true,  false}, {"KYGE", 0b1011,   8*1024, false, false, true,  false},
    {"KYGP", 0b1011,   8*1024, false, false, true,  false},
    {"RZWJ", 0b0001,  32*1024, false, true,  false, true }, {"RZWE", 0b0001,  32*1024, false, true,  false, true },
    {"V49J", 0b0001,  32*1024, false, true,  false, false}, {"V49E", 0b0001,  32*1024, false, true,  false, false},
    {"V49P", 0b0001,  32*1024, false, true,  false, false},
    {"2GBP", 0b0001,  32*1024, false, true,  false, false}, {"2ATE", 0b0001,  32*1024, false, true,  false, false},
};

static const GbaDbEntry* lookup_gba_db(const uint8_t* code4) {
    for (const auto& e : GBA_DB) {
        if (std::memcmp(e.code, code4, 4) == 0) return &e;
    }
    return nullptr;
}

static void write_gba_rtc_from_localtime(hal::FpgaBus& fpga) {
    time_t now = std::time(nullptr);
    struct tm lt{};
    localtime_r(&now, &lt);
    int yr = (lt.tm_year + 1900) % 100;
    uint32_t lo = (static_cast<uint32_t>(enc_bcd(yr)) << 0)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_mon + 1)) << 8)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_mday)) << 16)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_wday)) << 24); // Sunday = 0
    uint32_t hi = (static_cast<uint32_t>(enc_bcd(lt.tm_hour)) << 0)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_min)) << 8)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_sec)) << 16)
                | (0x40u << 24); // STATUS_24H
    fpga.write_u32(0x0000'0200, lo);
    fpga.write_u32(0x0000'0204, hi);
}

static bool file_exists(const std::string& p) {
    struct stat st{};
    return (stat(p.c_str(), &st) == 0) && S_ISREG(st.st_mode);
}

static std::string make_ext_path(const std::string& rom_path, const char* new_ext) {
    size_t dot = rom_path.find_last_of('.');
    size_t slash = rom_path.find_last_of('/');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        return rom_path.substr(0, dot) + new_ext;
    }
    return rom_path + new_ext;
}

static std::string make_sav_path(const std::string& rom_path) {
    return make_ext_path(rom_path, ".sav");
}

static std::string make_rom_title(const std::string& rom_path) {
    size_t slash = rom_path.find_last_of('/');
    const char* base = (slash != std::string::npos) ? (rom_path.c_str() + slash + 1) : rom_path.c_str();
    char clean[88]{};
    RomIndex::make_display_name(base, clean, sizeof(clean));
    return clean[0] ? std::string(clean) : std::string(base);
}

CoreLauncher::CoreLauncher(hal::FpgaBus& fpga, hal::LcdIli9806e& lcd, hal::Backlight& bl)
    : fpga_(fpga), lcd_(lcd), bl_(bl) {
    overrides_.load();
}

std::string CoreLauncher::resolve_system_file(const char* filename) {
    std::string sd = std::string("/sdcard/system/") + filename;
    if (file_exists(sd)) return sd;
    return std::string("/system/") + filename;
}

void CoreLauncher::apply_dock_fpga_reg() {
    const bool use_internal = docked_ && (display_mode_ == DisplayMode::Internal);
    fpga_.set_dock_state(docked_, use_internal);
}

void CoreLauncher::set_dock_state(bool docked, bool use_builtin_screen) {
    docked_ = docked;
    dock_use_builtin_screen_ = use_builtin_screen;

    const DisplayMode target = (docked_ && !dock_use_builtin_screen_)
                                   ? DisplayMode::External
                                   : DisplayMode::Internal;
    const DisplayMode old = display_mode_;
    if (old == target) {
        apply_dock_fpga_reg();
        return;
    }

    ESP_LOGI(TAG, "Display mode: %s (docked=%d builtin=%d)",
             target == DisplayMode::External ? "External (HDMI)" : "Internal (LCD)",
             docked_ ? 1 : 0, dock_use_builtin_screen_ ? 1 : 0);

    if (old == DisplayMode::Internal) {
        if (dac_) dac_->set_power_down(1, true);
        bl_.set_enabled(false);
        if (lcd_awake_) {
            lcd_.enter_sleep();
            lcd_awake_ = false;
        }
        backlight_deferred_ = false;
    }

    display_mode_ = target;
    apply_dock_fpga_reg();

    if (target == DisplayMode::Internal) {
        if (!lcd_awake_) {
            lcd_.exit_sleep();
            lcd_awake_ = true;
            lcd_wake_us_ = esp_timer_get_time();
        }
        vTaskDelay(pdMS_TO_TICKS(200));
        bl_.set_enabled(true);
        backlight_deferred_ = false;
        if (dac_) dac_->set_power_down(1, false);
    }
}

esp_err_t CoreLauncher::reprogram_with_lcd_guard(const std::string& bit_path, uint32_t sysclk_hz,
                                                 bool defer_backlight) {
    if (display_mode_ == DisplayMode::None) {
        display_mode_ = (docked_ && !dock_use_builtin_screen_)
                            ? DisplayMode::External
                            : DisplayMode::Internal;
    }

    const bool internal_display = (display_mode_ == DisplayMode::Internal);
    if (internal_display && lcd_awake_) {
        bl_.set_enabled(false);
        lcd_.enter_sleep();
        lcd_awake_ = false;
        backlight_deferred_ = false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_err_t err = fpga_.program_from_file(bit_path.c_str());
    if (err != ESP_OK) {
        return err;
    }

    fpga_.set_system_clock_hz(sysclk_hz);
    apply_dock_fpga_reg();
    fpga_.write_u32(reg::CTRL_IRQ_ENABLE, reg::irq::BUTTON);
    if (bit_path.find("boot.bit") != std::string::npos) {
        // Push stock GameBub logo off-screen before LCD/HDMI shows menu
        fpga_.write_u32(0x0000'0000, 0u);   // REG_LOGO_ANIM = 0
        fpga_.write_u32(0x0000'0004, 480u); // REG_LOGO_Y = 480 (hidden)
    }

    drew_progress_ = false;
    if (internal_display) {
        lcd_.exit_sleep();
        lcd_awake_ = true;
        lcd_wake_us_ = esp_timer_get_time();

        if (defer_backlight) {
            // Overlap the 200 ms panel wake settle time with ROM loading; backlight turns on
            // automatically once either loading finishes or the progress bar appears.
            backlight_deferred_ = true;
        } else {
            vTaskDelay(pdMS_TO_TICKS(200)); // Stock empirical LCD stabilize delay
            bl_.set_enabled(true);
            backlight_deferred_ = false;
        }
    } else {
        // External HDMI output stays active without touching the sleeping internal LCD
        lcd_wake_us_ = 0;
        backlight_deferred_ = false;
    }
    return ESP_OK;
}

void CoreLauncher::ensure_lcd_backlight_ready() {
    if (!backlight_deferred_ || display_mode_ != DisplayMode::Internal) {
        backlight_deferred_ = false;
        return;
    }
    const int64_t elapsed_us = esp_timer_get_time() - lcd_wake_us_;
    if (elapsed_us < 200'000) {
        const int64_t rem_ms = (200'000 - elapsed_us + 999) / 1000;
        vTaskDelay(pdMS_TO_TICKS(rem_ms));
    }
    bl_.set_enabled(true);
    backlight_deferred_ = false;
}

void CoreLauncher::clear_overlay_fast() {
    constexpr uint32_t TOTAL_PIXELS = 360u * 240u; // ARGB1555 360x240 overlay
    size_t chunk_px = 4096; // 8 KiB
    auto* zeros = static_cast<uint16_t*>(
        heap_caps_calloc(chunk_px, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!zeros) {
        chunk_px = 2048;
        zeros = static_cast<uint16_t*>(
            heap_caps_calloc(chunk_px, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
    if (!zeros) return;

    uint32_t px = 0;
    while (px < TOTAL_PIXELS) {
        size_t n = std::min<size_t>(chunk_px, TOTAL_PIXELS - px);
        fpga_.write_overlay(px * sizeof(uint16_t), {zeros, n});
        px += static_cast<uint32_t>(n);
    }
    heap_caps_free(zeros);
}

esp_err_t CoreLauncher::load_boot_menu() {
    if (imu_) {
        if (active_has_accel_) imu_->enable_accel(false);
        if (active_has_gyro_)  imu_->enable_gyro(false);
    }
    close_on_demand_file();
    on_demand_files_.clear();
    active_ext_core_id_.clear();
    active_ext_settings_.clear();
    active_ext_setting_vals_.clear();
    gpio_set_level(PIN_CART_POWER, 0);

    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    active_has_rumble_ = false;
    active_default_rtc_ = false;
    active_rtc_override_ = RtcOverride::Auto;
    active_cart_cfg_base_ = 0;
    active_is_physical_cart_ = false;
    active_phys_cart_ = {};
    active_gb_phys_hook_ = {};
    active_gb_phys_low_.clear();
    active_rom_path_.clear();
    active_rom_title_.clear();
    active_rom_size_ = 0;
    active_rom_sdram_base_ = 0x3000'0000;
    vblank_irq_enabled_ = false;
    has_prev_stats_ = false;
    cheats_.clear();
    running_ = false;
    active_sys_ = SystemType::Unknown;
    esp_err_t err = reprogram_with_lcd_guard(resolve_system_file("boot.bit.hs"), 8 * 1024 * 1024, false);
    if (err == ESP_OK) {
        sync_hw_sysclk_and_runtime_info();
    }
    return err;
}

esp_err_t CoreLauncher::run_cmd(std::span<const uint32_t> req, std::span<uint32_t> resp, uint32_t timeout_ms) {
    // Wait for any previous command handshake to finish clearing
    int64_t wait_t0 = esp_timer_get_time();
    uint32_t pre_status = 0;
    int pre_polls = 0;
    while ((esp_timer_get_time() - wait_t0) < 50'000) {
        fpga_.read_u32(reg::CTRL_CMD_HOST, pre_status);
        if ((pre_status & 0b0011) == 0) break;
        if (pre_polls++ < 10) esp_rom_delay_us(100);
        else vTaskDelay(pdMS_TO_TICKS(1));
    }

    for (size_t i = 0; i < req.size(); ++i) {
        fpga_.write_u32(reg::CMD_HOST_BASE + static_cast<uint32_t>(i * 4), req[i]);
    }
    fpga_.write_u32(reg::CTRL_CMD_HOST, 0b1000);

    int64_t t0 = esp_timer_get_time();
    uint32_t status = 0;
    int polls = 0;
    while (true) {
        if ((esp_timer_get_time() - t0) > static_cast<int64_t>(timeout_ms) * 1000) {
            ESP_LOGE(TAG, "Core cmd 0x%04lX timed out (CTRL_CMD_HOST=0x%08lX)",
                     static_cast<unsigned long>(req[0]), static_cast<unsigned long>(status));
            fpga_.write_u32(reg::CTRL_CMD_HOST, 0);
            return ESP_ERR_TIMEOUT;
        }
        fpga_.read_u32(reg::CTRL_CMD_HOST, status);
        if (status & 0b0011) break;
        if (polls++ < 10) esp_rom_delay_us(100);
        else vTaskDelay(pdMS_TO_TICKS(1));
    }

    for (size_t i = 0; i < resp.size(); ++i) {
        fpga_.read_u32(reg::CMD_HOST_BASE + static_cast<uint32_t>(i * 4), resp[i]);
    }
    fpga_.write_u32(reg::CTRL_CMD_HOST, 0);
    for (int i = 0; i < 20; ++i) {
        uint32_t clr = 0;
        fpga_.read_u32(reg::CTRL_CMD_HOST, clr);
        if ((clr & 0b0011) == 0) break;
        esp_rom_delay_us(100);
    }
    if (status & 0b0001) {
        ESP_LOGW(TAG, "Core cmd 0x%04lX failed (CTRL_CMD_HOST=0x%08lX)",
                 static_cast<unsigned long>(req[0]), static_cast<unsigned long>(status));
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t CoreLauncher::poll_status(uint32_t expected, uint32_t timeout_ms) {
    int64_t t0 = esp_timer_get_time();
    uint32_t last_st = 0xFFFFFFFFu;
    while ((esp_timer_get_time() - t0) <= static_cast<int64_t>(timeout_ms) * 1000) {
        uint32_t req[1] = {cmd::GET_STATUS};
        uint32_t st[1]  = {0};
        esp_err_t rc = run_cmd(req, st, 250);
        if (rc == ESP_OK) {
            last_st = st[0];
            if (st[0] == expected) return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_LOGW(TAG, "poll_status timeout waiting for %lu (last status=%lu)",
             static_cast<unsigned long>(expected), static_cast<unsigned long>(last_st));
    return ESP_ERR_TIMEOUT;
}

esp_err_t CoreLauncher::start_core_execution(uint32_t setup_timeout_ms, bool already_running) {
    // Clear stale IRQ latches and enable core IRQs before completing setup
    const uint32_t irq_mask = reg::irq::BUTTON | reg::irq::CORE_REQUEST
                            | (vblank_irq_enabled_ ? reg::irq::CORE_VBLANK : 0u);
    fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::BUTTON | reg::irq::CORE_REQUEST | reg::irq::CORE_VBLANK);
    fpga_.write_u32(reg::CTRL_IRQ_ENABLE, irq_mask);
    has_prev_stats_ = false;

    esp_err_t err = ESP_OK;
    if (!already_running) {
        uint32_t setup_done[1] = {cmd::SETUP_COMPLETE};
        err = run_cmd(setup_done, {}, setup_timeout_ms);
        if (err != ESP_OK) return err;
        if ((err = poll_status(cmd::STATUS_CORE_HALT, setup_timeout_ms)) != ESP_OK) return err;

        // Cores with async post-upload ROM unpackers (e.g. jeremy.NES NesRomLoader) finish unpacking
        // into live SDRAM (0x3000_0000) before STATUS_CORE_HALT is reported. Re-apply pre-enabled
        // NES ROM patches now while the core is still held in reset so they are never overwritten.
        if (cheats_.enabled_count() > 0 && cheats_.system() == SystemType::NES &&
            active_rom_writes_supported_live()) {
            cheats_.reapply_hardware_cheats(fpga_);
        }
    }

    // Clear the overlay cleanly before the core begins rendering frames
    clear_overlay_fast();
    drew_progress_ = false;

    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);
    fpga_.write_u32(reg::CTRL_VIBRATE, 1);

    if (!already_running) {
        uint32_t run_req[1] = {cmd::CORE_RUN};
        if ((err = run_cmd(run_req, {}, 500)) != ESP_OK) return err;
    }
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    if ((err = run_cmd(focus_req, {}, 500)) != ESP_OK) return err;

    ensure_lcd_backlight_ready();
    return ESP_OK;
}

namespace {

struct ScopedFd {
    int fd{-1};
    explicit ScopedFd(int f) : fd(f) {}
    ~ScopedFd() { if (fd >= 0) ::close(fd); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
};

struct AsyncReadState {
    int               fd{-1};
    uint8_t*          buf[2]{nullptr, nullptr};
    size_t            chunk_sz{0};
    uint32_t          max_bytes{0};
    size_t            filled_len[2]{0, 0};
    bool              eof[2]{false, false};
    bool              io_err[2]{false, false};
    std::atomic<bool> abort{false};
    SemaphoreHandle_t empty_sem[2]{nullptr, nullptr};
    SemaphoreHandle_t full_sem[2]{nullptr, nullptr};
    SemaphoreHandle_t done_sem{nullptr};
};

void async_reader_task(void* arg) {
    auto* st = static_cast<AsyncReadState*>(arg);
    int slot = 0;
    uint32_t read_total = 0;

    while (!st->abort.load(std::memory_order_acquire)) {
        xSemaphoreTake(st->empty_sem[slot], portMAX_DELAY);
        if (st->abort.load(std::memory_order_acquire)) break;

        size_t to_read = st->chunk_sz;
        if (st->max_bytes > 0) {
            if (read_total >= st->max_bytes) {
                st->filled_len[slot] = 0;
                st->eof[slot]        = true;
                st->io_err[slot]     = false;
                xSemaphoreGive(st->full_sem[slot]);
                break;
            }
            to_read = std::min<size_t>(to_read, st->max_bytes - read_total);
        }

        size_t got = 0;
        bool err = false;
        while (got < to_read) {
            ssize_t r = ::read(st->fd, st->buf[slot] + got, to_read - got);
            if (r < 0) { err = true; break; }
            if (r == 0) break;
            got += static_cast<size_t>(r);
        }

        st->filled_len[slot] = got;
        st->eof[slot]        = (got == 0 && !err);
        st->io_err[slot]     = err;
        read_total += static_cast<uint32_t>(got);
        xSemaphoreGive(st->full_sem[slot]);

        if (got == 0 || err) break;
        slot ^= 1;
    }

    xSemaphoreGive(st->done_sem);
    vTaskDelete(nullptr);
}

} // namespace

esp_err_t CoreLauncher::load_file_to_fpga(uint16_t file_id, const std::string& path,
                                          uint32_t addr, uint32_t max_hz, hal::WordSize ws,
                                          uint32_t* out_size,
                                          void (*chunk_cb)(void*, const uint8_t*, size_t),
                                          void* cb_ctx,
                                          uint32_t max_bytes,
                                          bool show_progress,
                                          const std::vector<std::pair<uint32_t, uint8_t>>* rom_overrides) {
    ScopedFd fd(::open(path.c_str(), O_RDONLY));
    if (fd.fd < 0) return ESP_ERR_NOT_FOUND;

    struct stat st_buf{};
    uint32_t file_size = 0;
    if (::fstat(fd.fd, &st_buf) == 0 && st_buf.st_size > 0) {
        file_size = static_cast<uint32_t>(st_buf.st_size);
    }
    const uint32_t expected_total = (max_bytes > 0 && (file_size == 0 || file_size > max_bytes))
                                        ? max_bytes
                                        : file_size;

    // Apply pre-enabled ROM cheat overrides strictly in volatile RAM before QSPI upload (SD untouched)
    auto apply_overrides = [&](uint8_t* chunk_buf, uint32_t chunk_off, size_t chunk_len) {
        if (!rom_overrides || rom_overrides->empty() || chunk_len == 0) return;
        const uint32_t chunk_end = chunk_off + static_cast<uint32_t>(chunk_len);
        auto it = std::lower_bound(
            rom_overrides->begin(), rom_overrides->end(), chunk_off,
            [](const std::pair<uint32_t, uint8_t>& p, uint32_t off) { return p.first < off; });
        for (; it != rom_overrides->end() && it->first < chunk_end; ++it) {
            chunk_buf[it->first - chunk_off] = it->second;
        }
    };

    uint32_t cur_hz = max_hz;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            if (::lseek(fd.fd, 0, SEEK_SET) < 0) return ESP_FAIL;
            cur_hz = std::max<uint32_t>(4'000'000u, cur_hz / 2u);
            ESP_LOGW(TAG, "Retrying file %u load at %lu Hz", file_id, static_cast<unsigned long>(cur_hz));
        }

        // Clear any stale FPGA SPI FIFO overflow/underflow flag before streaming
        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW | reg::irq::SPI_RESP_UNDERFLOW);

        uint32_t start_req[2] = {cmd::FILE_WRITE_START, file_id};
        esp_err_t err = run_cmd(start_req, {}, 1000);
        if (err != ESP_OK) return err;

        int64_t t_start = esp_timer_get_time();
        int64_t last_prog_us = 0;
        uint8_t last_pct = 255;
        auto* active_cb = (attempt == 0) ? chunk_cb : nullptr;

        auto maybe_progress = [&](uint32_t loaded) {
            if (!show_progress || !progress_cb_ || expected_total == 0) return;
            const int64_t now = esp_timer_get_time();
            // Keep backlight off for fast ROMs (<200 ms) so they boot straight into the game;
            // once the LCD panel is awake (>200 ms) and loading continues, show live progress.
            if (!drew_progress_ && (now - lcd_wake_us_) < 200'000) return;
            const uint8_t pct = static_cast<uint8_t>(std::min<uint64_t>(
                100u, (static_cast<uint64_t>(loaded) * 100u) / expected_total));
            if (!drew_progress_) {
                progress_cb_(pct, false);
                if (backlight_deferred_) {
                    bl_.set_enabled(true);
                    backlight_deferred_ = false;
                }
                drew_progress_ = true;
                last_prog_us = now;
                last_pct = pct;
            } else if ((pct != last_pct && (now - last_prog_us) >= 100'000) ||
                       (pct == 100 && last_pct != 100)) {
                progress_cb_(pct, true);
                last_prog_us = now;
                last_pct = pct;
            }
        };

        uint32_t total = 0;
        uint32_t next_yield_bytes = 4 * 1024 * 1024;
        bool used_async = false;

        // For large files (>= 128 KiB), overlap Core 0 SDMMC reads with Core 1 QSPI writes
        // via a double-buffered ping-pong DMA pipeline (matching stock background_io).
        if (expected_total >= 128 * 1024) {
            const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
            size_t chunk_sz = (largest >= 96 * 1024) ? (32 * 1024) : (16 * 1024);

            AsyncReadState ast{};
            ast.fd        = fd.fd;
            ast.chunk_sz  = chunk_sz;
            ast.max_bytes = max_bytes;
            ast.buf[0]    = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            ast.buf[1]    = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (!ast.buf[0] || !ast.buf[1]) {
                heap_caps_free(ast.buf[0]);
                heap_caps_free(ast.buf[1]);
                ast.buf[0] = ast.buf[1] = nullptr;
                if (chunk_sz > 16 * 1024) {
                    chunk_sz = 16 * 1024;
                    ast.chunk_sz = chunk_sz;
                    ast.buf[0] = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                    ast.buf[1] = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                }
            }

            if (ast.buf[0] && ast.buf[1]) {
                ast.empty_sem[0] = xSemaphoreCreateBinary();
                ast.empty_sem[1] = xSemaphoreCreateBinary();
                ast.full_sem[0]  = xSemaphoreCreateBinary();
                ast.full_sem[1]  = xSemaphoreCreateBinary();
                ast.done_sem     = xSemaphoreCreateBinary();

                if (ast.empty_sem[0] && ast.empty_sem[1] &&
                    ast.full_sem[0]  && ast.full_sem[1]  && ast.done_sem) {
                    xSemaphoreGive(ast.empty_sem[0]);
                    xSemaphoreGive(ast.empty_sem[1]);

                    if (xTaskCreatePinnedToCore(&async_reader_task, "rom_io", 5120, &ast, 4, nullptr, 0) == pdPASS) {
                        used_async = true;
                        int slot = 0;
                        while (true) {
                            xSemaphoreTake(ast.full_sem[slot], portMAX_DELAY);
                            if (ast.io_err[slot]) { err = ESP_FAIL; break; }
                            size_t n = ast.filled_len[slot];
                            if (n == 0 || ast.eof[slot]) break;

                            apply_overrides(ast.buf[slot], total, n);
                            err = fpga_.write_block(cur_hz, ws, addr + total, {ast.buf[slot], n});
                            if (err == ESP_OK && active_cb) active_cb(cb_ctx, ast.buf[slot], n);
                            total += static_cast<uint32_t>(n);

                            xSemaphoreGive(ast.empty_sem[slot]);
                            if (err != ESP_OK) break;

                            maybe_progress(total);
                            if (total >= next_yield_bytes) {
                                next_yield_bytes += 4 * 1024 * 1024;
                                vTaskDelay(1); // Keep IDLE1 WDT fed on fast SD cards
                            }
                            slot ^= 1;
                        }

                        ast.abort.store(true, std::memory_order_release);
                        xSemaphoreGive(ast.empty_sem[0]);
                        xSemaphoreGive(ast.empty_sem[1]);
                        xSemaphoreTake(ast.done_sem, portMAX_DELAY);
                    }
                }

                if (ast.empty_sem[0]) vSemaphoreDelete(ast.empty_sem[0]);
                if (ast.empty_sem[1]) vSemaphoreDelete(ast.empty_sem[1]);
                if (ast.full_sem[0])  vSemaphoreDelete(ast.full_sem[0]);
                if (ast.full_sem[1])  vSemaphoreDelete(ast.full_sem[1]);
                if (ast.done_sem)     vSemaphoreDelete(ast.done_sem);
            }
            heap_caps_free(ast.buf[0]);
            heap_caps_free(ast.buf[1]);
        }

        if (!used_async) {
            size_t chunk_sz = (expected_total >= 32 * 1024) ? (32 * 1024) : (16 * 1024);
            auto* buf = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (!buf && chunk_sz > 16 * 1024) {
                chunk_sz = 16 * 1024;
                buf = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            }
            if (!buf) return ESP_ERR_NO_MEM;

            while (true) {
                size_t to_read = chunk_sz;
                if (max_bytes > 0) {
                    if (total >= max_bytes) break;
                    to_read = std::min<size_t>(chunk_sz, max_bytes - total);
                }
                size_t got = 0;
                while (got < to_read) {
                    ssize_t r = ::read(fd.fd, buf + got, to_read - got);
                    if (r < 0) { err = ESP_FAIL; break; }
                    if (r == 0) break;
                    got += static_cast<size_t>(r);
                }
                if (err != ESP_OK || got == 0) break;

                apply_overrides(buf, total, got);
                err = fpga_.write_block(cur_hz, ws, addr + total, {buf, got});
                if (err != ESP_OK) break;
                if (active_cb) active_cb(cb_ctx, buf, got);
                total += static_cast<uint32_t>(got);
                maybe_progress(total);
                if (total >= next_yield_bytes) {
                    next_yield_bytes += 4 * 1024 * 1024;
                    vTaskDelay(1);
                }
            }
            heap_caps_free(buf);
        }

        if (err != ESP_OK) return err;

        uint32_t end_req[4] = {cmd::FILE_WRITE_END, file_id, total, 0};
        err = run_cmd(end_req, {}, 1000);
        if (err != ESP_OK) return err;

        uint32_t irq_pending = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
            (irq_pending & reg::irq::SPI_REQ_OVERFLOW)) {
            ESP_LOGE(TAG, "FPGA SPI request FIFO overflow on file %u @ %lu Hz (IRQ=0x%08lX)",
                     file_id, static_cast<unsigned long>(cur_hz), static_cast<unsigned long>(irq_pending));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
            if (attempt == 0) continue;
            return ESP_FAIL;
        }

        if (out_size) *out_size = total;
        const int64_t ms = std::max<int64_t>(1, (esp_timer_get_time() - t_start) / 1000);
        const float mbps = (static_cast<float>(total) / (1024.0f * 1024.0f)) / (static_cast<float>(ms) / 1000.0f);
        ESP_LOGI(TAG, "Loaded file %u (%lu bytes) from %s in %lld ms (%.1f MB/s%s)",
                 file_id, static_cast<unsigned long>(total), path.c_str(),
                 static_cast<long long>(ms), mbps, used_async ? ", async" : "");
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t CoreLauncher::clear_file_slot(uint16_t file_id, uint32_t addr, uint32_t len,
                                        uint32_t max_hz, hal::WordSize ws) {
    constexpr size_t CHUNK = 8 * 1024;
    auto* buf = static_cast<uint8_t*>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!buf) return ESP_ERR_NO_MEM;
    std::memset(buf, 0xFF, CHUNK);

    uint32_t cur_hz = max_hz;
    esp_err_t final_err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            cur_hz = std::max<uint32_t>(4'000'000u, cur_hz / 2u);
        }
        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);

        uint32_t start_req[2] = {cmd::FILE_WRITE_START, file_id};
        esp_err_t err = run_cmd(start_req, {}, 1000);
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t pos = 0;
        while (pos < len) {
            size_t n = std::min<size_t>(CHUNK, len - pos);
            err = fpga_.write_block(cur_hz, ws, addr + pos, {buf, n});
            if (err != ESP_OK) break;
            pos += static_cast<uint32_t>(n);
        }
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t end_req[4] = {cmd::FILE_WRITE_END, file_id, len, 0};
        err = run_cmd(end_req, {}, 1000);
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t irq_pending = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
            (irq_pending & reg::irq::SPI_REQ_OVERFLOW)) {
            ESP_LOGE(TAG, "FPGA SPI FIFO overflow clearing slot %u @ %lu Hz",
                     file_id, static_cast<unsigned long>(cur_hz));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
            final_err = ESP_FAIL;
            continue;
        }
        final_err = ESP_OK;
        break;
    }
    heap_caps_free(buf);
    return final_err;
}

void CoreLauncher::sync_hw_sysclk_and_runtime_info() {
    uint32_t hw_clk = 0;
    if (fpga_.read_u32(reg::INFO_SYSCLK_HZ, hw_clk) == ESP_OK &&
        hw_clk >= 1'000'000u && hw_clk <= 100'000'000u) {
        fpga_.set_system_clock_hz(hw_clk);
    }
    uint32_t fw = 0, caps = 0;
    if (fpga_.read_u32(reg::INFO_FRAMEWORK_VER, fw) == ESP_OK) {
        framework_ver_ = fw;
    } else {
        framework_ver_ = 0;
    }
    if (framework_ver_ >= 0xB000'0003u && fpga_.read_u32(reg::INFO_INPUT_CAPS, caps) == ESP_OK) {
        input_caps_ = caps;
    } else {
        input_caps_ = 0;
    }
}

esp_err_t CoreLauncher::verify_rom_in_sdram(const std::string& rom_path, uint32_t rom_size) {
    if (rom_size < 64) return ESP_OK;

    // Sample header (0x00), midpoint, and tail of ROM in SDRAM (< 0.5 ms total)
    struct CheckSpan { uint32_t off; uint32_t len; };
    CheckSpan spans[3] = {
        { 0u, std::min<uint32_t>(192u, rom_size & ~3u) },
        { (rom_size / 2u) & ~3u, 64u },
        { (rom_size - 64u) & ~3u, 64u },
    };

    ScopedFile f(std::fopen(rom_path.c_str(), "rb"));
    if (!f) return ESP_OK;

    uint8_t expect[192]{};
    auto* actual = static_cast<uint8_t*>(
        heap_caps_malloc(192, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!actual) return ESP_OK;

    esp_err_t res = ESP_OK;
    for (const auto& sp : spans) {
        if (sp.len < 4 || sp.off + sp.len > rom_size) continue;
        if (std::fseek(f.get(), static_cast<long>(sp.off), SEEK_SET) != 0 ||
            std::fread(expect, 1, sp.len, f.get()) != sp.len) {
            continue;
        }
        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
        if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, 0x3000'0000u + sp.off, {actual, sp.len}) != ESP_OK) {
            ESP_LOGE(TAG, "SDRAM readback error at 0x%08lX", static_cast<unsigned long>(sp.off));
            res = ESP_FAIL;
            break;
        }
        uint32_t irq_p = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK && (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
            ESP_LOGW(TAG, "SPI response underflow verifying SDRAM at 0x%08lX", static_cast<unsigned long>(sp.off));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            continue;
        }
        if (std::memcmp(expect, actual, sp.len) != 0) {
            size_t bad = 0;
            while (bad < sp.len && expect[bad] == actual[bad]) ++bad;
            const size_t w = bad & ~size_t(3);
            ESP_LOGE(TAG, "SDRAM ROM mismatch at 0x%08lX: expect %02X %02X %02X %02X, got %02X %02X %02X %02X",
                     static_cast<unsigned long>(sp.off + bad),
                     expect[w], expect[w + 1], expect[w + 2], expect[w + 3],
                     actual[w], actual[w + 1], actual[w + 2], actual[w + 3]);
            res = ESP_FAIL;
            break;
        }
    }
    heap_caps_free(actual);
    return res;
}

bool CoreLauncher::read_physical_gb_cart(PhysicalCartInfo& out_cart, uint8_t out_low[0x900]) {
    out_cart = {};
    if (!out_low) return false;
    std::memset(out_low, 0, 0x900);

    // boot.bit.hs (HandheldBoot.scala) PicoRV32 memory map:
    //   0x0400_0000: REG_CPU_RESET_N (0 = reset, 1 = run)
    //   0x0400_0004: REG_CPU_TRAP    (1 when ebreak/halt)
    //   0x0500_0000: 64 KiB dual-port BRAM (probe @ 0x0000, cart_low @ 0x2000, mailbox @ 0x3000)
    constexpr uint32_t kRegCpuResetN = 0x0400'0000u;
    constexpr uint32_t kMemBase      = 0x0500'0000u;
    constexpr uint32_t kCartLowOff   = 0x0000'2000u;
    constexpr uint32_t kMailboxOff   = 0x0000'3000u;

    struct PicoMailbox {
        uint32_t magic;
        uint32_t crc32;
        uint32_t rom_size;
        uint32_t banks_done;
        uint32_t banks_total;
        uint32_t header_ok;
        uint32_t cart_type;
        uint32_t cgb_flag;
        uint32_t cmd;
        uint32_t xfer_ready;
        uint32_t xfer_ack;
        uint32_t xfer_len;
        uint32_t expected_hdr_crc;
        uint32_t sram_size;
    };

    constexpr size_t kProbeBytes = sizeof(cart_probes::kPicoGbCartProbe);
    constexpr size_t kDmaSz      = 4096u; // Fits probe (<= 6 KiB uploaded in chunks), mailbox, and cart_low (2304 B)
    auto* dma = static_cast<uint8_t*>(
        heap_caps_calloc(kDmaSz, 1, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma) return false;

    // 1. Hold PicoRV32 in reset, clear mailbox (cmd=0 -> CMD_PROBE_CRC), and upload RV32IMC probe into BRAM
    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);
    fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff, {dma, sizeof(PicoMailbox)});

    const auto* probe_bytes = reinterpret_cast<const uint8_t*>(cart_probes::kPicoGbCartProbe);
    for (size_t off = 0; off < kProbeBytes; off += kDmaSz) {
        const size_t n = std::min(kDmaSz, kProbeBytes - off);
        std::memcpy(dma, probe_bytes + off, n);
        if (fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase + static_cast<uint32_t>(off), {dma, n}) != ESP_OK) {
            heap_caps_free(dma);
            return false;
        }
    }

    // 2. Power cartridge slot and release PicoRV32
    gpio_set_level(PIN_CART_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(25));
    fpga_.write_u32(kRegCpuResetN, 1u);

    PicoMailbox mb{};
    bool done_ok = false;
    int  last_pct = -1;
    int64_t last_prog_us = 0;
    const int64_t deadline = esp_timer_get_time() + 25'000'000; // Up to 25s (handles 8 MiB GBC carts)

    while (esp_timer_get_time() < deadline) {
        if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff,
                             {dma, sizeof(PicoMailbox)}) == ESP_OK) {
            std::memcpy(&mb, dma, sizeof(PicoMailbox));
            if (mb.magic == 0x5A5AA5A5u) {
                done_ok = (mb.header_ok != 0);
                break;
            }
            if (mb.magic == 0xDEAD0001u) {
                break;
            }
            if (progress_cb_ && mb.banks_total > 0) {
                const uint8_t pct = static_cast<uint8_t>(
                    std::min<uint32_t>(100u, (mb.banks_done * 100u) / mb.banks_total));
                const int64_t now = esp_timer_get_time();
                if (last_pct < 0) {
                    progress_cb_(pct, false);
                    drew_progress_ = true;
                    last_pct = pct;
                    last_prog_us = now;
                } else if (pct != last_pct && (now - last_prog_us) >= 80'000) {
                    progress_cb_(pct, true);
                    last_pct = pct;
                    last_prog_us = now;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (progress_cb_ && done_ok && last_pct >= 0 && last_pct < 100) {
        progress_cb_(100, true);
    }

    // 3. Always stop PicoRV32 cleanly and power down cart slot before FPGA reprogramming
    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);

    bool valid = false;
    if (done_ok) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, kMemBase + kCartLowOff,
                                 {dma, 0x900u}) != ESP_OK) {
                continue;
            }
            uint32_t irq_p = 0;
            if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
                fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                continue;
            }
            std::memcpy(out_low, dma, 0x900u);
            valid = true;
            break;
        }
    }

    heap_caps_free(dma);

    if (!valid) {
        ESP_LOGW(TAG, "Physical GB/GBC CRC32 probe did not detect a valid cart (magic=0x%08lX)",
                 static_cast<unsigned long>(mb.magic));
        return false;
    }

    const uint8_t cgb_flag = out_low[0x0143];
    const bool is_cgb = (cgb_flag == 0x80u || cgb_flag == 0xC0u);
    out_cart.sys       = is_cgb ? SystemType::GBC : SystemType::GB;
    out_cart.cgb_flag  = cgb_flag;
    out_cart.rev       = out_low[0x014C];
    out_cart.crc32     = mb.crc32;
    out_cart.rom_size  = mb.rom_size;
    out_cart.has_crc32 = true;

    // Parse GB/GBC ASCII title (0x0134..0x0142; CGB games with manufacturer code stop at 0x013E or 0x00)
    const int title_end = is_cgb ? 0x0143 : 0x0144;
    std::string t;
    for (int i = 0x0134; i < title_end; ++i) {
        uint8_t ch = out_low[i];
        if (ch == 0) break;
        if (ch >= 0x20u && ch <= 0x7Eu) t.push_back(static_cast<char>(ch));
    }
    while (!t.empty() && t.back() == ' ') t.pop_back();
    out_cart.title = std::move(t);

    ESP_LOGI(TAG, "Physical %s cart identified: title='%s' rev=%u size=%luKB sram=%luB crc32=%08lX (mbc=0x%02lX)",
             is_cgb ? "GBC" : "GB",
             out_cart.title.c_str(),
             static_cast<unsigned>(out_cart.rev),
             static_cast<unsigned long>(out_cart.rom_size / 1024u),
             static_cast<unsigned long>(mb.sram_size),
             static_cast<unsigned long>(out_cart.crc32),
             static_cast<unsigned long>(mb.cart_type));
    return true;
}

static constexpr const char* kCartShadowDir     = "/sdcard/.gemos";
static constexpr const char* kCartShadowRomPath = "/sdcard/.gemos/_cart_shadow.gb";
static constexpr const char* kCartShadowSavPath = "/sdcard/.gemos/_cart_shadow.sav";

void CoreLauncher::cleanup_ephemeral_cart_shadow() {
    std::remove(kCartShadowRomPath);
    std::remove(kCartShadowSavPath);
    std::remove((std::string(kCartShadowSavPath) + ".tmp").c_str());
}

bool CoreLauncher::dump_physical_gb_cart_rom(const std::string& dst_path,
                                             uint32_t expected_crc32,
                                             uint32_t& out_rom_size,
                                             uint32_t& out_sram_size) {
    out_rom_size  = 0;
    out_sram_size = 0;

    constexpr uint32_t kRegCpuResetN = 0x0400'0000u;
    constexpr uint32_t kMemBase      = 0x0500'0000u;
    constexpr uint32_t kMailboxOff   = 0x0000'3000u;
    constexpr uint32_t kBankBufOff   = 0x0000'4000u;
    constexpr uint32_t kBankBytes    = 16384u;

    struct PicoMailbox {
        uint32_t magic, crc32, rom_size, banks_done, banks_total, header_ok, cart_type, cgb_flag;
        uint32_t cmd, xfer_ready, xfer_ack, xfer_len, expected_hdr_crc, sram_size;
    };

    mkdir(kCartShadowDir, 0755);
    ScopedFile out_f(std::fopen(dst_path.c_str(), "wb"));
    if (!out_f) {
        ESP_LOGE(TAG, "Cannot open shadow ROM temp file: %s", dst_path.c_str());
        return false;
    }

    auto* dma = static_cast<uint8_t*>(
        heap_caps_calloc(kBankBytes, 1, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma) {
        out_f.reset();
        std::remove(dst_path.c_str());
        return false;
    }

    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);

    PicoMailbox init_mb{};
    init_mb.cmd = 1u; // CMD_DUMP_ROM
    std::memcpy(dma, &init_mb, sizeof(init_mb));
    fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff, {dma, sizeof(init_mb)});

    constexpr size_t kProbeBytes = sizeof(cart_probes::kPicoGbCartProbe);
    std::memcpy(dma, cart_probes::kPicoGbCartProbe, kProbeBytes);
    if (fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase, {dma, kProbeBytes}) != ESP_OK) {
        heap_caps_free(dma);
        out_f.reset();
        std::remove(dst_path.c_str());
        return false;
    }

    gpio_set_level(PIN_CART_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(25));
    fpga_.write_u32(kRegCpuResetN, 1u);

    PicoMailbox mb{};
    uint32_t next_seq     = 1u;
    uint32_t esp_crc      = 0u;
    uint32_t total_written = 0u;
    bool     ok           = false;
    bool     write_err    = false;
    int      last_pct     = -1;
    int64_t  last_prog_us = 0;
    const int64_t deadline = esp_timer_get_time() + 35'000'000;

    while (esp_timer_get_time() < deadline) {
        if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff,
                             {dma, sizeof(PicoMailbox)}) == ESP_OK) {
            std::memcpy(&mb, dma, sizeof(PicoMailbox));
            if (mb.xfer_ready == next_seq && mb.xfer_len > 0 && mb.xfer_len <= kBankBytes) {
                bool read_ok = false;
                for (int attempt = 0; attempt < 2; ++attempt) {
                    fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                    if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, kMemBase + kBankBufOff,
                                         {dma, mb.xfer_len}) != ESP_OK) {
                        continue;
                    }
                    uint32_t irq_p = 0;
                    if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                        (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
                        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                        continue;
                    }
                    read_ok = true;
                    break;
                }
                if (!read_ok || std::fwrite(dma, 1, mb.xfer_len, out_f.get()) != mb.xfer_len) {
                    write_err = true;
                    break;
                }
                esp_crc = esp_rom_crc32_le(esp_crc, dma, mb.xfer_len);
                total_written += mb.xfer_len;

                const uint32_t ack_addr = kMemBase + kMailboxOff + static_cast<uint32_t>(offsetof(PicoMailbox, xfer_ack));
                fpga_.write_u32(ack_addr, next_seq);
                ++next_seq;

                if (progress_cb_ && mb.banks_total > 0) {
                    const uint8_t pct = static_cast<uint8_t>(
                        std::min<uint32_t>(100u, (mb.banks_done * 100u) / mb.banks_total));
                    const int64_t now = esp_timer_get_time();
                    if (last_pct < 0) {
                        progress_cb_(pct, false);
                        drew_progress_ = true;
                        last_pct = pct;
                        last_prog_us = now;
                    } else if (pct != last_pct && (now - last_prog_us) >= 80'000) {
                        progress_cb_(pct, true);
                        last_pct = pct;
                        last_prog_us = now;
                    }
                }
                continue;
            }
            if (mb.magic == 0x5A5AA5A5u) {
                ok = (mb.header_ok != 0 && total_written == mb.rom_size && esp_crc == mb.crc32 &&
                      (expected_crc32 == 0 || esp_crc == expected_crc32));
                break;
            }
            if (mb.magic == 0xDEAD0001u || mb.magic == 0xDEAD0002u) {
                break;
            }
        }
        vTaskDelay(1);
    }

    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);
    heap_caps_free(dma);

    if (ok && !write_err && std::fflush(out_f.get()) == 0) {
        out_rom_size  = mb.rom_size;
        out_sram_size = mb.sram_size;
        if (progress_cb_ && last_pct >= 0 && last_pct < 100) progress_cb_(100, true);
        ESP_LOGI(TAG, "Shadow-dumped physical GB/GBC ROM (%lu KB, SRAM=%lu B, CRC=%08lX verified)",
                 static_cast<unsigned long>(out_rom_size / 1024u),
                 static_cast<unsigned long>(out_sram_size),
                 static_cast<unsigned long>(esp_crc));
        return true;
    }

    ESP_LOGE(TAG, "Shadow ROM dump failed (ok=%d write_err=%d written=%lu/%lu esp_crc=%08lX pico_crc=%08lX exp=%08lX)",
             ok ? 1 : 0, write_err ? 1 : 0,
             static_cast<unsigned long>(total_written), static_cast<unsigned long>(mb.rom_size),
             static_cast<unsigned long>(esp_crc), static_cast<unsigned long>(mb.crc32),
             static_cast<unsigned long>(expected_crc32));
    out_f.reset();
    std::remove(dst_path.c_str());
    return false;
}

bool CoreLauncher::read_physical_gb_cart_sram(const std::string& dst_path,
                                              uint32_t expected_sram_size,
                                              uint32_t& out_sram_crc) {
    out_sram_crc = 0;
    if (expected_sram_size == 0) return true;

    constexpr uint32_t kRegCpuResetN = 0x0400'0000u;
    constexpr uint32_t kMemBase      = 0x0500'0000u;
    constexpr uint32_t kMailboxOff   = 0x0000'3000u;
    constexpr uint32_t kBankBufOff   = 0x0000'4000u;
    constexpr uint32_t kMaxChunk     = 8192u;

    struct PicoMailbox {
        uint32_t magic, crc32, rom_size, banks_done, banks_total, header_ok, cart_type, cgb_flag;
        uint32_t cmd, xfer_ready, xfer_ack, xfer_len, expected_hdr_crc, sram_size;
    };

    mkdir(kCartShadowDir, 0755);
    ScopedFile out_f(std::fopen(dst_path.c_str(), "wb"));
    if (!out_f) return false;

    auto* dma = static_cast<uint8_t*>(
        heap_caps_calloc(kMaxChunk, 1, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma) {
        out_f.reset();
        std::remove(dst_path.c_str());
        return false;
    }

    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);

    PicoMailbox init_mb{};
    init_mb.cmd = 2u; // CMD_READ_SRAM
    std::memcpy(dma, &init_mb, sizeof(init_mb));
    fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff, {dma, sizeof(init_mb)});

    constexpr size_t kProbeBytes = sizeof(cart_probes::kPicoGbCartProbe);
    std::memcpy(dma, cart_probes::kPicoGbCartProbe, kProbeBytes);
    if (fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase, {dma, kProbeBytes}) != ESP_OK) {
        heap_caps_free(dma);
        out_f.reset();
        std::remove(dst_path.c_str());
        return false;
    }

    gpio_set_level(PIN_CART_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(25));
    fpga_.write_u32(kRegCpuResetN, 1u);

    PicoMailbox mb{};
    uint32_t next_seq      = 1u;
    uint32_t esp_crc       = 0u;
    uint32_t total_written = 0u;
    bool     ok            = false;
    bool     write_err     = false;
    const int64_t deadline = esp_timer_get_time() + 10'000'000;

    while (esp_timer_get_time() < deadline) {
        if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff,
                             {dma, sizeof(PicoMailbox)}) == ESP_OK) {
            std::memcpy(&mb, dma, sizeof(PicoMailbox));
            if (mb.xfer_ready == next_seq && mb.xfer_len > 0 && mb.xfer_len <= kMaxChunk) {
                bool read_ok = false;
                for (int attempt = 0; attempt < 2; ++attempt) {
                    fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                    if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, kMemBase + kBankBufOff,
                                         {dma, mb.xfer_len}) != ESP_OK) {
                        continue;
                    }
                    uint32_t irq_p = 0;
                    if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                        (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
                        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                        continue;
                    }
                    read_ok = true;
                    break;
                }
                if (!read_ok || std::fwrite(dma, 1, mb.xfer_len, out_f.get()) != mb.xfer_len) {
                    write_err = true;
                    break;
                }
                esp_crc = esp_rom_crc32_le(esp_crc, dma, mb.xfer_len);
                total_written += mb.xfer_len;

                const uint32_t ack_addr = kMemBase + kMailboxOff + static_cast<uint32_t>(offsetof(PicoMailbox, xfer_ack));
                fpga_.write_u32(ack_addr, next_seq);
                ++next_seq;
                continue;
            }
            if (mb.magic == 0x5A5AA5A5u) {
                ok = (mb.header_ok != 0 && total_written == expected_sram_size && esp_crc == mb.crc32);
                break;
            }
            if (mb.magic == 0xDEAD0001u || mb.magic == 0xDEAD0002u) {
                break;
            }
        }
        vTaskDelay(1);
    }

    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);
    heap_caps_free(dma);

    if (ok && !write_err && std::fflush(out_f.get()) == 0) {
        out_sram_crc = esp_crc;
        ESP_LOGI(TAG, "Read physical cart SRAM (%lu B, CRC=%08lX)",
                 static_cast<unsigned long>(total_written), static_cast<unsigned long>(esp_crc));
        return true;
    }

    ESP_LOGE(TAG, "Failed reading physical cart SRAM (written=%lu/%lu)",
             static_cast<unsigned long>(total_written), static_cast<unsigned long>(expected_sram_size));
    out_f.reset();
    std::remove(dst_path.c_str());
    return false;
}

bool CoreLauncher::write_physical_gb_cart_sram(const std::string& src_path,
                                               uint32_t expected_hdr_crc,
                                               uint32_t expected_sram_size) {
    if (expected_sram_size == 0) return true;

    constexpr uint32_t kRegCpuResetN = 0x0400'0000u;
    constexpr uint32_t kMemBase      = 0x0500'0000u;
    constexpr uint32_t kMailboxOff   = 0x0000'3000u;
    constexpr uint32_t kBankBufOff   = 0x0000'4000u;
    constexpr uint32_t kMaxChunk     = 8192u;

    struct PicoMailbox {
        uint32_t magic, crc32, rom_size, banks_done, banks_total, header_ok, cart_type, cgb_flag;
        uint32_t cmd, xfer_ready, xfer_ack, xfer_len, expected_hdr_crc, sram_size;
    };

    ScopedFile in_f(std::fopen(src_path.c_str(), "rb"));
    if (!in_f) return false;

    auto* dma = static_cast<uint8_t*>(
        heap_caps_calloc(kMaxChunk, 1, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma) return false;

    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);

    PicoMailbox init_mb{};
    init_mb.cmd              = 3u; // CMD_WRITE_SRAM
    init_mb.expected_hdr_crc = expected_hdr_crc;
    std::memcpy(dma, &init_mb, sizeof(init_mb));
    fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff, {dma, sizeof(init_mb)});

    constexpr size_t kProbeBytes = sizeof(cart_probes::kPicoGbCartProbe);
    std::memcpy(dma, cart_probes::kPicoGbCartProbe, kProbeBytes);
    if (fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase, {dma, kProbeBytes}) != ESP_OK) {
        heap_caps_free(dma);
        return false;
    }

    gpio_set_level(PIN_CART_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(25));
    fpga_.write_u32(kRegCpuResetN, 1u);

    PicoMailbox mb{};
    uint32_t next_seq   = 1u;
    uint32_t total_sent = 0u;
    bool     ok         = false;
    const int64_t deadline = esp_timer_get_time() + 15'000'000;

    while (esp_timer_get_time() < deadline) {
        if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, kMemBase + kMailboxOff,
                             {dma, sizeof(PicoMailbox)}) == ESP_OK) {
            std::memcpy(&mb, dma, sizeof(PicoMailbox));
            if (mb.xfer_ready == next_seq && mb.xfer_len > 0 && mb.xfer_len <= kMaxChunk) {
                if (std::fread(dma, 1, mb.xfer_len, in_f.get()) != mb.xfer_len) {
                    break;
                }
                if (fpga_.write_block(8'000'000, hal::WordSize::Bits32, kMemBase + kBankBufOff,
                                      {dma, mb.xfer_len}) != ESP_OK) {
                    break;
                }
                total_sent += mb.xfer_len;
                const uint32_t ack_addr = kMemBase + kMailboxOff + static_cast<uint32_t>(offsetof(PicoMailbox, xfer_ack));
                fpga_.write_u32(ack_addr, next_seq);
                ++next_seq;
                continue;
            }
            if (mb.magic == 0x5A5AA5A5u) {
                ok = (mb.header_ok != 0 && total_sent == expected_sram_size);
                break;
            }
            if (mb.magic == 0xDEAD0001u || mb.magic == 0xDEAD0002u) {
                break;
            }
        }
        vTaskDelay(1);
    }

    fpga_.write_u32(kRegCpuResetN, 0u);
    gpio_set_level(PIN_CART_POWER, 0);
    heap_caps_free(dma);

    if (ok) {
        ESP_LOGI(TAG, "Synced & byte-verified %lu B SRAM back to physical cart (CRC=%08lX)",
                 static_cast<unsigned long>(total_sent), static_cast<unsigned long>(mb.crc32));
        return true;
    }
    ESP_LOGW(TAG, "Physical cart SRAM write-back aborted/failed (magic=0x%08lX sent=%lu/%lu)",
             static_cast<unsigned long>(mb.magic),
             static_cast<unsigned long>(total_sent),
             static_cast<unsigned long>(expected_sram_size));
    return false;
}

bool CoreLauncher::read_physical_gba_cart(uint8_t out_hdr[192], PhysicalCartInfo& out_cart) {
    out_cart = {};
    if (!out_hdr) return false;
    std::memset(out_hdr, 0, 192);

    struct GbaMailbox {
        uint32_t magic;
        uint32_t rom_size;
        uint32_t bytes_done;
        uint32_t crc32_primary;
        uint32_t crc32_trimmed;
        uint32_t trimmed_size;
    };

    constexpr size_t kProbeBytes = sizeof(cart_probes::kGbaCartCrcProbe);
    constexpr size_t kEwramClear = 192u + sizeof(GbaMailbox);
    constexpr size_t kDmaSz      = (kProbeBytes > kEwramClear) ? kProbeBytes : kEwramClear;
    auto* dma = static_cast<uint8_t*>(
        heap_caps_calloc(kDmaSz, 1, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma) return false;

    // 1. Clear EWRAM header + mailbox area (FPGA 0x4004_0000..0x4004_00D7, 16-bit SRAM window)
    fpga_.write_block(10'000'000, hal::WordSize::Bits16, 0x4004'0000u, {dma, kEwramClear});

    // 2. Upload ARM7TDMI full-ROM CRC32 + header probe into GBA BIOS BRAM (FPGA 0x1000_0000)
    std::memcpy(dma, cart_probes::kGbaCartCrcProbe, kProbeBytes);
    if (fpga_.write_block(10'000'000, hal::WordSize::Bits32, 0x1000'0000u, {dma, kProbeBytes}) != ESP_OK) {
        heap_caps_free(dma);
        return false;
    }

    // 3. Run ARM7TDMI probe without taking display focus (CTRL_FOCUS stays 0)
    uint32_t setup_req[1]   = {cmd::SETUP_COMPLETE};
    uint32_t run_req[1]     = {cmd::CORE_RUN};
    uint32_t focus_on[2]    = {cmd::NOTIFY_FOCUS, 1};
    uint32_t focus_off[2]   = {cmd::NOTIFY_FOCUS, 0};
    uint32_t halt_req[1]    = {cmd::CORE_HALT};

    GbaMailbox mb{};
    bool crc_ok   = false;
    bool bad_hdr  = false;
    int  last_pct = -1;
    int64_t last_prog_us = 0;

    if (run_cmd(setup_req, {}, 500) == ESP_OK &&
        run_cmd(run_req, {}, 500) == ESP_OK &&
        run_cmd(focus_on, {}, 500) == ESP_OK) {
        const int64_t deadline = esp_timer_get_time() + 25'000'000; // Up to 25s (handles 32 MiB carts)
        while (esp_timer_get_time() < deadline) {
            if (fpga_.read_block(4'000'000, hal::WordSize::Bits16, 0x4004'00C0u,
                                 {dma, sizeof(GbaMailbox)}) == ESP_OK) {
                std::memcpy(&mb, dma, sizeof(GbaMailbox));
                if (mb.magic == 0x5A5AA5A5u) {
                    crc_ok = true;
                    break;
                }
                if (mb.magic == 0xDEAD0001u) {
                    bad_hdr = true;
                    break;
                }
                if (progress_cb_ && mb.magic == 0x5A5AA501u && mb.rom_size > 0) {
                    const uint8_t pct = static_cast<uint8_t>(
                        std::min<uint32_t>(100u, (mb.bytes_done * 100u) / mb.rom_size));
                    const int64_t now = esp_timer_get_time();
                    if (last_pct < 0) {
                        progress_cb_(pct, false);
                        if (backlight_deferred_) {
                            ensure_lcd_backlight_ready();
                            backlight_deferred_ = false;
                        }
                        drew_progress_ = true;
                        last_pct = pct;
                        last_prog_us = now;
                    } else if (pct != last_pct && (now - last_prog_us) >= 80'000) {
                        progress_cb_(pct, true);
                        last_pct = pct;
                        last_prog_us = now;
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(25));
        }
    }

    if (progress_cb_ && crc_ok && last_pct >= 0 && last_pct < 100) {
        progress_cb_(100, true);
    }

    // 4. Always halt & reset GBA core cleanly before reading EWRAM and loading real BIOS
    run_cmd(focus_off, {}, 500);
    run_cmd(halt_req, {}, 500);
    vTaskDelay(pdMS_TO_TICKS(2));

    bool valid = false;
    if (!bad_hdr) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            if (fpga_.read_block(4'000'000, hal::WordSize::Bits16, 0x4004'0000u, {dma, 192}) != ESP_OK) {
                continue;
            }
            uint32_t irq_p = 0;
            if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
                fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                continue;
            }
            std::memcpy(out_hdr, dma, 192);
            if (out_hdr[0xB2] == 0x96u) {
                uint8_t chk = 0;
                for (int i = 0xA0; i <= 0xBC; ++i) {
                    chk = static_cast<uint8_t>(chk - out_hdr[i]);
                }
                chk = static_cast<uint8_t>(chk - 0x19u);
                if (chk == out_hdr[0xBD]) {
                    valid = true;
                }
            }
            break;
        }
    }

    // 5. Restore EWRAM 0x0200_0000..0x0200_00D7 to zero before real boot
    std::memset(dma, 0, kEwramClear);
    fpga_.write_block(10'000'000, hal::WordSize::Bits16, 0x4004'0000u, {dma, kEwramClear});
    heap_caps_free(dma);

    if (!valid) return false;

    out_cart.sys = SystemType::GBA;
    out_cart.rev = out_hdr[0xBC];
    std::string t;
    for (int i = 0; i < 12; ++i) {
        uint8_t ch = out_hdr[0xA0 + i];
        if (ch == 0) break;
        if (ch >= 0x20u && ch <= 0x7Eu) t.push_back(static_cast<char>(ch));
    }
    while (!t.empty() && t.back() == ' ') t.pop_back();
    out_cart.title = std::move(t);

    std::string code;
    for (int i = 0; i < 4; ++i) {
        unsigned char ch = out_hdr[0xAC + i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            code.push_back(static_cast<char>(ch));
        }
    }
    if (code.size() == 4) out_cart.code = std::move(code);

    if (crc_ok && mb.rom_size > 0) {
        out_cart.crc32     = mb.crc32_primary;
        out_cart.rom_size  = mb.rom_size;
        out_cart.has_crc32 = true;
        if (mb.trimmed_size > 0) {
            out_cart.crc32_fallback     = mb.crc32_trimmed;
            out_cart.has_crc32_fallback = true;
        }
    }

    ESP_LOGI(TAG, "Physical GBA cart identified: title='%s' code='%s' rev=%u size=%luKB crc32=%08lX (ok=%d)",
             out_cart.title.c_str(), out_cart.code.c_str(),
             static_cast<unsigned>(out_cart.rev),
             static_cast<unsigned long>(out_cart.rom_size / 1024u),
             static_cast<unsigned long>(out_cart.crc32),
             out_cart.has_crc32 ? 1 : 0);
    return true;
}

bool CoreLauncher::boot_physical_gb_with_bios_hook(const uint8_t cart_low[0x900], bool is_cgb) {
    if (!cart_low) return false;
    const std::string bios_path = resolve_system_file(is_cgb ? "gameboy.bios-cgb.bin" : "gameboy.bios-dmg.bin");
    const size_t bios_len       = is_cgb ? 0x900u : 0x100u;
    const uint32_t fpga_base    = is_cgb ? 0x1000'0100u : 0x1000'0000u;

    auto* dma = static_cast<uint8_t*>(
        heap_caps_malloc(bios_len, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma) return false;

    bool loaded = false;
    if (ScopedFile f(std::fopen(bios_path.c_str(), "rb")); f) {
        loaded = (std::fread(dma, 1, bios_len, f.get()) == bios_len);
    }
    // Verify expected fast-boot ROM tail (0x00FE: LDH ($50), A) before patching
    if (!loaded || dma[0x00FE] != 0xE0u || dma[0x00FF] != 0x50u) {
        heap_caps_free(dma);
        return false;
    }

    // Patch boot ROM so it keeps bootRomMapped=1, saves post-boot registers, jumps to HRAM 0xFF80,
    // and waits until ESP32 replaces BIOS BRAM with the physical cartridge's own 0x0000..0x00FF (+0x0200..0x08FF).
    const uint8_t sentinel = static_cast<uint8_t>(cart_low[0x00FD] ^ 0x5Au);
    static constexpr uint8_t kStage0[20] = {
        0xF5u,             // 00C0: PUSH AF
        0xC5u,             // 00C1: PUSH BC
        0xD5u,             // 00C2: PUSH DE
        0xE5u,             // 00C3: PUSH HL
        0x21u, 0xD8u, 0x00u, // 00C4: LD HL, 0x00D8
        0x0Eu, 0x80u,      // 00C7: LD C, 0x80
        0x06u, 0x0Eu,      // 00C9: LD B, 14
        0x2Au,             // 00CB: LD A, (HL+)
        0xE2u,             // 00CC: LD ($FF00+C), A
        0x0Cu,             // 00CD: INC C
        0x05u,             // 00CE: DEC B
        0x20u, 0xFAu,      // 00CF: JR NZ, 0x00CB
        0xC3u, 0x80u, 0xFFu, // 00D1: JP 0xFF80
    };
    const uint8_t kHramTramp[14] = {
        0xFAu, 0xFDu, 0x00u, // FF80: LD A, (0x00FD)
        0xFEu, sentinel,     // FF83: CP sentinel
        0x28u, 0xF9u,        // FF85: JR Z, 0xFF80
        0xE1u,               // FF87: POP HL
        0xD1u,               // FF88: POP DE
        0xC1u,               // FF89: POP BC
        0xF1u,               // FF8A: POP AF
        0xC3u, 0x00u, 0x01u, // FF8B: JP 0x0100
    };

    std::memcpy(dma + 0x00C0, kStage0, sizeof(kStage0));
    std::memcpy(dma + 0x00D8, kHramTramp, sizeof(kHramTramp));
    dma[0x00FD] = sentinel;
    dma[0x00FE] = 0x18u; // JR 0x00C0 (skip LDH ($50), A so BIOS BRAM stays mapped for VBlank WRAM cheats)
    dma[0x00FF] = 0xC0u;

    if (fpga_.write_block(10'000'000, hal::WordSize::Bits8, fpga_base, {dma, bios_len}) != ESP_OK) {
        heap_caps_free(dma);
        return false;
    }

    // Run authentic fast boot ROM until SM83 reaches 0x00FE -> kStage0 -> HRAM 0xFF80 spinloop.
    // Exact measured execution times at 4.194304 MHz:
    //   DMG (gameboy.bios-dmg.bin): 268,304 T-cycles =  63.97 ms (~537k 8.39 MHz statRegCycles)
    //   CGB (gameboy.bios-cgb.bin): 925,404 T-cycles = 220.63 ms (~1.85M 8.39 MHz statRegCycles)
    // Waiting >= 2.2x (DMG: ~145 ms, hidden inside the 200 ms LCD wake window) or >= 1.6x (CGB: ~360 ms)
    // guarantees completion even if a flash cart briefly holds nRST (pin 30) low after power-on.
    constexpr uint32_t kRegStatCycles = 0x0000'1004u;
    fpga_.write_u32(kRegStatCycles, 0u);

    uint32_t setup_req[1] = {cmd::SETUP_COMPLETE};
    uint32_t run_req[1]   = {cmd::CORE_RUN};
    uint32_t focus_on[2]  = {cmd::NOTIFY_FOCUS, 1};
    uint32_t focus_off[2] = {cmd::NOTIFY_FOCUS, 0};

    bool ok = (run_cmd(setup_req, {}, 500) == ESP_OK &&
               poll_status(cmd::STATUS_CORE_HALT, 500) == ESP_OK &&
               run_cmd(run_req, {}, 500) == ESP_OK &&
               run_cmd(focus_on, {}, 500) == ESP_OK);
    if (ok) {
        const uint32_t target_cycles = is_cgb ? 3'000'000u : 1'200'000u; // ~358 ms CGB / ~143 ms DMG @ 8.39 MHz
        const int64_t  min_wait_us   = is_cgb ? 350'000    : 140'000;
        const int64_t  start_us      = esp_timer_get_time();
        const int64_t  deadline_us   = start_us + (is_cgb ? 900'000 : 500'000);
        uint32_t       cycles        = 0;
        bool           boot_done     = false;

        while (esp_timer_get_time() < deadline_us) {
            vTaskDelay(pdMS_TO_TICKS(10));
            if (fpga_.read_u32(kRegStatCycles, cycles) == ESP_OK &&
                cycles >= target_cycles &&
                (esp_timer_get_time() - start_us) >= min_wait_us) {
                boot_done = true;
                break;
            }
        }
        if (!boot_done) {
            ESP_LOGW(TAG, "Physical %s BIOS hook boot wait timed out (cycles=%lu/%lu)",
                     is_cgb ? "GBC" : "GB",
                     static_cast<unsigned long>(cycles),
                     static_cast<unsigned long>(target_cycles));
            ok = false;
        }
        if (run_cmd(focus_off, {}, 500) != ESP_OK) ok = false;
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    // Replace BIOS BRAM with the physical cartridge's real 0x0000..0x00FF (+0x0200..0x08FF for CGB).
    // Because cart_low[0x00FD] != sentinel, the parked HRAM loop exits immediately upon resume.
    if (ok) {
        std::memcpy(dma, cart_low, bios_len);
        ok = (fpga_.write_block(10'000'000, hal::WordSize::Bits8, fpga_base, {dma, bios_len}) == ESP_OK);
    }

    // Step SM83 briefly (~300 us >> 23 us trampoline exit) so it pops AF/BC/DE/HL and jumps to 0x0100
    // BEFORE any pre-enabled cheat stub can overwrite 0x00FD inside the low-page cave.
    if (ok) {
        ok = (run_cmd(focus_on, {}, 500) == ESP_OK);
        if (ok) {
            esp_rom_delay_us(300);
            ok = (run_cmd(focus_off, {}, 500) == ESP_OK);
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }

    heap_caps_free(dma);
    if (!ok) {
        run_cmd(focus_off, {}, 500);
        uint32_t halt_req[1] = {cmd::CORE_HALT};
        run_cmd(halt_req, {}, 500);
        return false;
    }
    ESP_LOGI(TAG, "Physical %s BIOS-BRAM VBlank hook armed (0x0040..0x%04X mirrored live)",
             is_cgb ? "GBC" : "GB", static_cast<unsigned>(bios_len - 1));
    return true;
}

void CoreLauncher::write_gb_rtc_from_save_or_localtime() {
    GbRtcState st{}, latched{};
    bool loaded_rtc = false;
    if (!active_sav_path_.empty()) {
        if (ScopedFile rf(std::fopen(active_sav_path_.c_str(), "rb")); rf) {
            if (std::fseek(rf.get(), static_cast<long>(active_sav_size_), SEEK_SET) == 0) {
                uint8_t rbuf[48]{};
                if (std::fread(rbuf, 1, 48, rf.get()) == 48) {
                    st = GbRtcState::from_disk(rbuf);
                    latched = GbRtcState::from_disk(rbuf + 20);
                    uint64_t saved_ts = 0;
                    std::memcpy(&saved_ts, rbuf + 40, 8);
                    time_t now = std::time(nullptr);
                    if (now > static_cast<time_t>(saved_ts)) {
                        st.advance(static_cast<uint64_t>(now - static_cast<time_t>(saved_ts)));
                    }
                    loaded_rtc = true;
                }
            }
        }
    }
    if (!loaded_rtc) {
        time_t now = std::time(nullptr);
        struct tm lt{};
        localtime_r(&now, &lt);
        st.sec  = static_cast<uint8_t>(lt.tm_sec);
        st.min  = static_cast<uint8_t>(lt.tm_min);
        st.hour = static_cast<uint8_t>(lt.tm_hour);
        st.days = static_cast<uint16_t>(lt.tm_yday);
        latched = st;
    }
    fpga_.write_u32(0x0000'0018, st.to_fpga());
    fpga_.write_u32(0x0000'001C, latched.to_fpga());
}

void CoreLauncher::write_gba_rtc_from_save_or_localtime() {
    if (active_has_rtc_ && !active_sav_path_.empty() && active_sav_size_ > 0) {
        if (ScopedFile rf(std::fopen(active_sav_path_.c_str(), "rb")); rf) {
            if (std::fseek(rf.get(), static_cast<long>(active_sav_size_), SEEK_SET) == 0) {
                uint8_t rbuf[16]{};
                if (std::fread(rbuf, 1, 16, rf.get()) == 16) {
                    GbaRtcState saved = GbaRtcState::from_disk(rbuf);
                    uint64_t saved_ts = 0;
                    std::memcpy(&saved_ts, rbuf + 8, 8);
                    int64_t base_epoch = 0;
                    uint8_t sunday_off = 0;
                    if (saved.to_epoch_and_sunday_offset(base_epoch, sunday_off)) {
                        const int64_t now_ts = static_cast<int64_t>(std::time(nullptr));
                        const int64_t elapsed = (now_ts > static_cast<int64_t>(saved_ts))
                                                    ? (now_ts - static_cast<int64_t>(saved_ts))
                                                    : 0;
                        GbaRtcState advanced = GbaRtcState::from_epoch(base_epoch + elapsed, sunday_off);
                        uint32_t lo = 0, hi = 0;
                        advanced.to_fpga(lo, hi);
                        fpga_.write_u32(0x0000'0200, lo);
                        fpga_.write_u32(0x0000'0204, hi);
                        ESP_LOGI(TAG, "Loaded GBA RTC from save (+%lld s)", static_cast<long long>(elapsed));
                        return;
                    }
                    ESP_LOGW(TAG, "Saved GBA RTC trailer invalid, falling back to system clock");
                }
            }
        }
    }
    write_gba_rtc_from_localtime(fpga_);
}

void CoreLauncher::apply_active_cart_cfg_and_rtc(bool init_rtc) {
    if (active_is_physical_cart_ && !active_gb_shadow_mode_) return;
    if (active_sys_ == SystemType::GBA) {
        const bool has_gpio = active_has_rtc_ || active_has_rumble_ || active_has_gyro_;
        const uint32_t cart_cfg = active_cart_cfg_base_
                                | ((has_gpio       ? 1u : 0u) << 5)
                                | ((active_has_rtc_ ? 1u : 0u) << 7);
        fpga_.write_u32(0x0000'0000, cart_cfg);
        if (init_rtc) {
            write_gba_rtc_from_save_or_localtime();
        }
    } else if (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) {
        if (init_rtc && active_has_rtc_) {
            write_gb_rtc_from_save_or_localtime();
        }
        const uint32_t cart_cfg = active_cart_cfg_base_
                                | ((active_has_rtc_ ? 1u : 0u) << 5);
        fpga_.write_u32(0x0000'0004, cart_cfg);
    }
}

esp_err_t CoreLauncher::write_dmg_palette(int palette_idx) {
    // Stock mGBA DMG palettes from dmg_palette.rs
    static constexpr uint16_t kPalettes[3][4] = {
        { 0x0000, 0x294A, 0x56B5, 0x7FFF }, // Grayscale
        { 0x0CA1, 0x1504, 0x25A6, 0x4689 }, // DMG Green
        { 0x0CA4, 0x258A, 0x4270, 0x52D4 }, // GB Pocket
    };
    const int idx = std::clamp(palette_idx, 0, 2);
    auto* pal = static_cast<uint16_t*>(
        heap_caps_malloc(16 * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!pal) return ESP_ERR_NO_MEM;
    for (int i = 0; i < 16; ++i) pal[i] = kPalettes[idx][i & 3];

    esp_err_t err = fpga_.write_block(10'000'000, hal::WordSize::Bits16, 0x2000'0000,
                                      {reinterpret_cast<const uint8_t*>(pal), 16 * sizeof(uint16_t)});
    heap_caps_free(pal);
    if (err != ESP_OK) return err;
    return fpga_.write_u32(0x0000'0030, static_cast<uint32_t>(kPalettes[idx][3]));
}

esp_err_t CoreLauncher::write_color_correction(uint32_t base_addr, int profile_idx) {
    // Stock Pokefan531 / hunterk presets from color_correction.rs
    struct ColorProfile {
        float in_gamma;
        float out_gamma;
        float luminance;
        float matrix[9];
    };
    static constexpr ColorProfile kProfiles[6] = {
        { 1.0f, 1.0f, 1.0f,   { 1.0f, 0.0f, 0.0f,     0.0f, 1.0f, 0.0f,      0.0f, 0.0f, 1.0f } },
        { 2.2f, 2.2f, 0.91f,  { 0.905f, 0.195f, -0.1f, 0.1f, 0.65f, 0.25f,   0.1575f, 0.1425f, 0.7f } },
        { 2.2f, 2.2f, 0.935f, { 0.96f, 0.11f, -0.07f,  0.0325f, 0.89f, 0.0775f, 0.001f, -0.03f, 1.029f } },
        { 2.2f, 2.2f, 0.905f, { 0.835f, 0.27f, -0.105f, 0.10f, 0.6375f, 0.2625f, 0.105f, 0.175f, 0.72f } },
        { 2.2f, 2.2f, 0.935f, { 0.93f, 0.14f, -0.07f,  0.025f, 0.90f, 0.075f, 0.008f, -0.03f, 1.022f } },
        { 3.0f, 2.2f, 1.0f,   { 0.865f, 0.1225f, 0.0125f, 0.0575f, 0.925f, 0.0125f, 0.0575f, 0.1225f, 0.82f } },
    };

    const auto& p = kProfiles[std::clamp(profile_idx, 0, 5)];
    constexpr size_t CHUNK_ELEMS = 64;
    auto* dma_chunk = static_cast<uint16_t*>(
        heap_caps_malloc(CHUNK_ELEMS * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma_chunk) return ESP_ERR_NO_MEM;

    auto send_chunk = [&](uint32_t reg_off, size_t count) -> esp_err_t {
        esp_err_t err = fpga_.write_block(
            10'000'000,
            hal::WordSize::Bits16,
            base_addr | reg_off,
            {reinterpret_cast<const uint8_t*>(dma_chunk), count * sizeof(uint16_t)});
        if (err == ESP_OK) {
            // Color-correction LUT crosses into clockDisplay; keep stock 1 ms pacing
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        return err;
    };

    esp_err_t err = ESP_OK;

    // 1. 3x3 color matrix @ +0x0000
    for (size_t i = 0; i < 9; ++i) {
        dma_chunk[i] = static_cast<uint16_t>(static_cast<int16_t>(p.matrix[i] * 4096.0f));
    }
    if ((err = send_chunk(0x0000, 9)) != ESP_OK) { heap_caps_free(dma_chunk); return err; }

    // 2. 32-entry input gamma LUT @ +0x4000
    for (size_t i = 0; i < 32; ++i) {
        float normal = static_cast<float>(i) / 31.0f;
        float screen = std::pow(normal, p.in_gamma) * p.luminance;
        int v = static_cast<int>(screen * 4096.0f);
        dma_chunk[i] = static_cast<uint16_t>(std::clamp(v, 0, 4095));
    }
    if ((err = send_chunk(0x4000, 32)) != ESP_OK) { heap_caps_free(dma_chunk); return err; }

    // 3. 1024-entry output gamma LUT @ +0x8000 (streamed in 64-entry DMA chunks, zero 2 KiB stack array)
    const float inv_out = 1.0f / p.out_gamma;
    for (size_t base_i = 0; base_i < 1024; base_i += CHUNK_ELEMS) {
        for (size_t j = 0; j < CHUNK_ELEMS; ++j) {
            float normal = static_cast<float>(base_i + j) / 1023.0f;
            float screen = std::pow(normal, inv_out);
            int v = static_cast<int>(screen * 256.0f);
            dma_chunk[j] = static_cast<uint16_t>(std::clamp(v, 0, 255));
        }
        if ((err = send_chunk(0x8000u + static_cast<uint32_t>(base_i * sizeof(uint16_t)), CHUNK_ELEMS)) != ESP_OK) {
            heap_caps_free(dma_chunk);
            return err;
        }
    }

    heap_caps_free(dma_chunk);
    return ESP_OK;
}

esp_err_t CoreLauncher::launch_gb(const std::string& rom_path, bool is_dmg) {
    uint8_t hdr[0x150]{};
    {
        ScopedFile f(std::fopen(rom_path.c_str(), "rb"));
        if (!f) return ESP_ERR_NOT_FOUND;
        if (std::fread(hdr, 1, sizeof(hdr), f.get()) < sizeof(hdr)) return ESP_ERR_INVALID_SIZE;
    }

    uint8_t ct = hdr[0x147];
    uint32_t mbc = 0;
    bool has_ram = false, has_rtc = false, has_rumble = false;
    switch (ct) {
        case 0x00: mbc = 0; break;
        case 0x01: mbc = 1; break;
        case 0x02: case 0x03: mbc = 1; has_ram = true; break;
        case 0x05: case 0x06: mbc = 2; has_ram = true; break;
        case 0x08: case 0x09: mbc = 0; has_ram = true; break;
        case 0x0F: mbc = 3; has_rtc = true; break;
        case 0x10: mbc = 3; has_rtc = true; has_ram = true; break;
        case 0x11: mbc = 3; break;
        case 0x12: case 0x13: mbc = 3; has_ram = true; break;
        case 0x19: mbc = 4; break;
        case 0x1A: case 0x1B: mbc = 4; has_ram = true; break;
        case 0x1C: mbc = 4; has_rumble = true; break;
        case 0x1D: case 0x1E: mbc = 4; has_rumble = true; has_ram = true; break;
        case 0x22: mbc = 5; has_ram = true; break; // MBC7 tilt (256-byte EEPROM)
        default: mbc = 4; has_ram = true; break;
    }

    uint32_t rom_size = (32u * 1024u) << std::min<uint8_t>(hdr[0x148], 8);
    uint32_t ram_size = 0;
    if (mbc == 2) ram_size = 512;
    else if (mbc == 5) ram_size = 256;
    else {
        switch (hdr[0x149]) {
            case 2: ram_size = 8 * 1024; break;
            case 3: ram_size = 32 * 1024; break;
            case 4: ram_size = 128 * 1024; break;
            case 5: ram_size = 64 * 1024; break;
            default: ram_size = 0; break;
        }
    }

    esp_err_t err = reprogram_with_lcd_guard(resolve_system_file("gameboy.bit.hs"), 8 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 500)) != ESP_OK) return err;
    sync_hw_sysclk_and_runtime_info();

    uint32_t loaded_rom_size = 0;
    if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 20'000'000, hal::WordSize::Bits32,
                                 &loaded_rom_size, nullptr, nullptr, 0, true)) != ESP_OK) return err;
    if (verify_rom_in_sdram(rom_path, loaded_rom_size) != ESP_OK) {
        ESP_LOGW(TAG, "GB SDRAM verify failed @ 20 MHz, reloading ROM @ 10 MHz");
        if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 10'000'000, hal::WordSize::Bits32,
                                     &loaded_rom_size, nullptr, nullptr, 0, true)) != ESP_OK) return err;
        if ((err = verify_rom_in_sdram(rom_path, loaded_rom_size)) != ESP_OK) return err;
    }

    active_sav_path_      = make_sav_path(rom_path);
    active_sav_size_      = ram_size;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits16;
    active_sav_max_hz_    = 10'000'000;
    if (ram_size > 0) {
        if (file_exists(active_sav_path_)) {
            if ((err = load_file_to_fpga(1, active_sav_path_, 0x4000'0000, 10'000'000,
                                         hal::WordSize::Bits16, nullptr, nullptr, nullptr, ram_size)) != ESP_OK) return err;
        } else {
            if ((err = clear_file_slot(1, 0x4000'0000, ram_size, 10'000'000, hal::WordSize::Bits16)) != ESP_OK) return err;
        }
    }

    if ((err = load_file_to_fpga(2, resolve_system_file("gameboy.bios-cgb.bin"), 0x1000'0100, 10'000'000, hal::WordSize::Bits8)) != ESP_OK) return err;
    if ((err = load_file_to_fpga(3, resolve_system_file("gameboy.bios-dmg.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits8)) != ESP_OK) return err;

    const bool default_rtc   = has_rtc;
    const RtcOverride rtc_ov = overrides_.get_rtc(rom_path);
    const bool eff_has_rtc   = (rtc_ov == RtcOverride::ForceOn)  ? true
                             : (rtc_ov == RtcOverride::ForceOff) ? false
                             : default_rtc;

    active_sys_              = is_dmg ? SystemType::GB : SystemType::GBC;
    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_rom_sdram_base_   = 0x3000'0000u;
    active_rom_size_         = loaded_rom_size;
    active_is_physical_cart_ = false;
    active_has_rumble_       = has_rumble;
    active_default_rtc_      = default_rtc;
    active_rtc_override_     = rtc_ov;
    active_has_rtc_          = eff_has_rtc;
    active_cart_cfg_base_    = 1u | (mbc << 1) | ((has_ram ? 1u : 0u) << 4)
                             | ((has_rumble ? 1u : 0u) << 6);

    // Load MBC3 RTC state & emulated cartridge config BEFORE core execution starts
    fpga_.write_u32(0x0000'0000, is_dmg ? 0u : 1u);
    apply_active_cart_cfg_and_rtc(/*init_rtc=*/true);
    fpga_.write_u32(0x0000'0008, 0);
    fpga_.write_u32(0x0000'000C, rom_size - 1);
    fpga_.write_u32(0x0000'0010, 0);
    fpga_.write_u32(0x0000'0014, ram_size ? (ram_size - 1) : 0);

    if (is_dmg) {
        write_dmg_palette(dmg_palette_);
    }
    // Use identity color correction in DMG mode by default so DMG palettes are not double-filtered;
    // users can still adjust color correction live via the in-game Home menu.
    active_color_profile_ = is_dmg ? 0 : color_profile_;
    write_color_correction(0x5000'0000, active_color_profile_);

    cheats_.load_for_rom(active_sys_, rom_path, active_rom_sdram_base_, active_rom_size_, ram_size, !is_dmg, nullptr);
    apply_pending_cheats_before_start(rom_path);

    if ((err = start_core_execution(500)) != ESP_OK) return err;

    active_has_accel_ = (ct == 0x22);
    active_has_gyro_  = false;
    if (active_has_accel_ && imu_) imu_->enable_accel(true);
    running_ = true;
    return ESP_OK;
}

struct GbaSaveDetect {
    static constexpr size_t OVERLAP = 16;
    uint32_t save_code{0};
    uint32_t save_size{0};
    uint8_t  tail[OVERLAP]{};
    size_t   tail_len{0};
};

static bool gba_scan_buffer(const uint8_t* data, size_t len, GbaSaveDetect* d) {
    constexpr uint32_t TAG_FLAS = 0x53414C46u; // "FLAS"
    constexpr uint32_t TAG_SRAM = 0x4D415253u; // "SRAM"
    constexpr uint32_t TAG_EEPR = 0x52504545u; // "EEPR"
    for (size_t i = 0; i + 4 <= len; i += 4) {
        uint32_t w = 0;
        std::memcpy(&w, data + i, 4);
        const size_t rem = len - (i + 4);
        if (w == TAG_FLAS) {
            if (rem >= 5 && std::memcmp(data + i + 4, "H1M_V", 5) == 0)  { d->save_code = 0b0110; d->save_size = 128 * 1024; return true; }
            if ((rem >= 6 && std::memcmp(data + i + 4, "H512_V", 6) == 0) ||
                (rem >= 3 && std::memcmp(data + i + 4, "H_V", 3) == 0))  { d->save_code = 0b0010; d->save_size = 64 * 1024; return true; }
        } else if (w == TAG_SRAM) {
            if ((rem >= 4 && std::memcmp(data + i + 4, "_F_V", 4) == 0) ||
                (rem >= 2 && std::memcmp(data + i + 4, "_V", 2) == 0))   { d->save_code = 0b0001; d->save_size = 32 * 1024; return true; }
        } else if (w == TAG_EEPR) {
            if (rem >= 4 && std::memcmp(data + i + 4, "OM_V", 4) == 0)   { d->save_code = 0b1011; d->save_size = 8 * 1024; return true; }
        }
    }
    return false;
}

static void gba_scan_chunk(void* ctx, const uint8_t* data, size_t len) {
    auto* d = static_cast<GbaSaveDetect*>(ctx);
    if (d->save_code != 0 || len == 0) return;

    // Check cross-chunk boundary seam (up to 16 B from previous chunk + 16 B from current chunk)
    if (d->tail_len > 0) {
        uint8_t seam[GbaSaveDetect::OVERLAP * 2];
        const size_t prefix = std::min<size_t>(len, GbaSaveDetect::OVERLAP);
        std::memcpy(seam, d->tail, d->tail_len);
        std::memcpy(seam + d->tail_len, data, prefix);
        if (gba_scan_buffer(seam, d->tail_len + prefix, d)) return;
    }

    if (gba_scan_buffer(data, len, d)) return;

    // Preserve 4-byte-aligned trailing overlap bytes for the next chunk
    const size_t start = (len > GbaSaveDetect::OVERLAP)
                             ? ((len - GbaSaveDetect::OVERLAP) & ~size_t(3))
                             : 0;
    d->tail_len = std::min<size_t>(len - start, GbaSaveDetect::OVERLAP);
    std::memcpy(d->tail, data + start, d->tail_len);
}

esp_err_t CoreLauncher::launch_gba(const std::string& rom_path) {
    // Check official Game Bub per-ROM <rom>.json override before DB lookup
    GbaRomJsonConfig json_cfg{};
    const bool has_json = load_gba_rom_json(make_ext_path(rom_path, ".json"), json_cfg);

    // Read GBA header so DB overrides (save size/type, RTC, gyro, accel) apply before loading .sav
    uint8_t gba_hdr[0xC0]{};
    if (ScopedFile hf(std::fopen(rom_path.c_str(), "rb")); hf) {
        std::fread(gba_hdr, 1, sizeof(gba_hdr), hf.get());
    }
    const GbaDbEntry* db = has_json ? nullptr : lookup_gba_db(gba_hdr + 0xAC);

    esp_err_t err = reprogram_with_lcd_guard(resolve_system_file("gba.bit.hs"), 16 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 500)) != ESP_OK) return err;
    sync_hw_sysclk_and_runtime_info();

    const bool need_save_scan = has_json ? json_cfg.save_autodetect : (db == nullptr);
    GbaSaveDetect det{};
    uint32_t rom_size = 0;
    // Load GBA ROM at 20 MHz QSPI (10 MB/s, clean 50% duty cycle on GPIO matrix,
    // well below GBA SDRAM's ~22 MB/s drain rate so fifoRequest never backs up).
    if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 20'000'000, hal::WordSize::Bits32,
                                 &rom_size, need_save_scan ? &gba_scan_chunk : nullptr, &det, 0, true)) != ESP_OK) return err;
    if (verify_rom_in_sdram(rom_path, rom_size) != ESP_OK) {
        ESP_LOGW(TAG, "GBA SDRAM verify failed @ 20 MHz, reloading ROM @ 10 MHz");
        if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 10'000'000, hal::WordSize::Bits32,
                                     &rom_size, nullptr, nullptr, 0, true)) != ESP_OK) return err;
        if ((err = verify_rom_in_sdram(rom_path, rom_size)) != ESP_OK) return err;
    }

    const uint32_t save_code = need_save_scan ? det.save_code : (has_json ? json_cfg.save_code : db->save_code);
    const uint32_t save_size = need_save_scan ? det.save_size : (has_json ? json_cfg.save_size : db->save_size);
    active_sav_path_      = make_sav_path(rom_path);
    active_sav_size_      = save_size;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits16;
    active_sav_max_hz_    = 10'000'000;
    if (save_size > 0) {
        if (file_exists(active_sav_path_)) {
            if ((err = load_file_to_fpga(1, active_sav_path_, 0x4000'0000, 10'000'000,
                                         hal::WordSize::Bits16, nullptr, nullptr, nullptr, save_size)) != ESP_OK) return err;
        } else {
            if ((err = clear_file_slot(1, 0x4000'0000, save_size, 10'000'000, hal::WordSize::Bits16)) != ESP_OK) return err;
        }
    }

    // 16 KiB BIOS at 10 MHz takes ~3 ms with huge timing margin
    const std::string gba_bios_path = resolve_system_file("gba.bios.bin");
    if ((err = load_file_to_fpga(2, gba_bios_path, 0x1000'0000, 10'000'000, hal::WordSize::Bits32)) != ESP_OK) return err;

    const bool default_rtc   = has_json ? json_cfg.has_rtc    : (db ? db->has_rtc    : false);
    const RtcOverride rtc_ov = overrides_.get_rtc(rom_path);
    const bool has_rtc       = (rtc_ov == RtcOverride::ForceOn)  ? true
                             : (rtc_ov == RtcOverride::ForceOff) ? false
                             : default_rtc;
    const bool has_rumble    = has_json ? json_cfg.has_rumble : (db ? db->has_rumble : false);
    const bool has_accel     = has_json ? json_cfg.has_accel  : (db ? db->has_accel  : false);
    const bool has_gyro      = has_json ? json_cfg.has_gyro   : (db ? db->has_gyro   : false);

    active_sys_              = SystemType::GBA;
    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_rom_sdram_base_   = 0x3000'0000u;
    active_rom_size_         = rom_size;
    active_is_physical_cart_ = false;
    active_has_rumble_       = has_rumble;
    active_default_rtc_      = default_rtc;
    active_rtc_override_     = rtc_ov;
    active_has_rtc_          = has_rtc;
    active_has_accel_        = has_accel;
    active_has_gyro_         = has_gyro;
    active_cart_cfg_base_    = 1u | (save_code << 1)
                             | ((has_rumble ? 1u : 0u) << 6)
                             | ((has_accel  ? 1u : 0u) << 8)
                             | ((has_gyro   ? 1u : 0u) << 9);

    apply_active_cart_cfg_and_rtc(/*init_rtc=*/true);
    const uint32_t rom_mask = rom_size ? (rom_size - 1) : 0;
    fpga_.write_u32(0x0000'0004, rom_mask);
    fpga_.write_u32(0x0000'0008, gba_gbp_ ? 1u : 0u);

    // Verify cartridge config & ROM size mask latched cleanly in FPGA registers
    const uint32_t expected_cfg = active_cart_cfg_base_
                                | (((has_rtc || has_rumble || has_gyro) ? 1u : 0u) << 5)
                                | ((has_rtc ? 1u : 0u) << 7);
    uint32_t rb_cfg = 0, rb_mask = 0;
    if (fpga_.read_u32(0x0000'0000, rb_cfg) != ESP_OK || rb_cfg != expected_cfg) {
        ESP_LOGW(TAG, "GBA cart_cfg mismatch (wrote 0x%08lX, read 0x%08lX), rewriting",
                 static_cast<unsigned long>(expected_cfg), static_cast<unsigned long>(rb_cfg));
        fpga_.write_u32(0x0000'0000, expected_cfg);
    }
    if (fpga_.read_u32(0x0000'0004, rb_mask) != ESP_OK || rb_mask != rom_mask) {
        ESP_LOGW(TAG, "GBA rom_mask mismatch (wrote 0x%08lX, read 0x%08lX), rewriting",
                 static_cast<unsigned long>(rom_mask), static_cast<unsigned long>(rb_mask));
        fpga_.write_u32(0x0000'0004, rom_mask);
    }

    char code_str[5]{};
    for (int i = 0; i < 4; ++i) {
        uint8_t c = gba_hdr[0xAC + i];
        code_str[i] = (c >= 32 && c <= 126) ? static_cast<char>(c) : '?';
    }
    ESP_LOGI(TAG, "GBA ready: code=%s json=%d rom=%luB save=%luB(code=%lu) rtc=%d(ov=%d) gbp=%d cfg=0x%08lX",
             code_str, has_json ? 1 : 0, static_cast<unsigned long>(rom_size),
             static_cast<unsigned long>(save_size), static_cast<unsigned long>(save_code),
             has_rtc ? 1 : 0, static_cast<int>(rtc_ov), gba_gbp_ ? 1 : 0,
             static_cast<unsigned long>(expected_cfg));

    active_color_profile_ = color_profile_;
    write_color_correction(0x5000'0000, active_color_profile_);
    if (imu_) {
        if (has_accel) imu_->enable_accel(true);
        if (has_gyro)  imu_->enable_gyro(true);
    }

    const GbaBiosHookInfo gba_bios_info = CheatEngine::inspect_gba_bios(gba_bios_path);
    cheats_.load_for_rom(SystemType::GBA, rom_path, active_rom_sdram_base_, active_rom_size_, save_size, false, &gba_bios_info);
    apply_pending_cheats_before_start(rom_path);

    if ((err = start_core_execution(500)) != ESP_OK) return err;

    running_ = true;
    return ESP_OK;
}


static std::string resolve_core_bitstream(const char* core_dir, const char* filename) {
    const std::string candidates[] = {
        std::string("/sdcard/cores/") + core_dir + "/" + filename,
        std::string("/sdcard/cores/") + core_dir + "/" + filename + ".hs",
        std::string("/sdcard/cores/") + filename,
        std::string("/sdcard/cores/") + filename + ".hs",
        std::string("/sdcard/system/") + filename,
        std::string("/sdcard/system/") + filename + ".hs",
        std::string("/system/") + filename,
    };
    for (const auto& p : candidates) {
        if (file_exists(p)) return p;
    }
    return {};
}

esp_err_t CoreLauncher::launch_nes(const std::string& rom_path) {
    esp_err_t err = ESP_OK;
    std::string bit = resolve_core_bitstream("jeremy.NES", "nes_rev4.bit");
    if (bit.empty()) {
        ESP_LOGE(TAG, "NES core not found in /sdcard/cores/");
        return ESP_ERR_NOT_FOUND;
    }
    err = reprogram_with_lcd_guard(bit, 10 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 2000)) != ESP_OK) return err;
    sync_hw_sysclk_and_runtime_info();

    // Pre-load cheats and collect pre-enabled ROM patches for volatile in-RAM stream patching
    struct stat rst{};
    const uint32_t rom_file_sz = (stat(rom_path.c_str(), &rst) == 0 && rst.st_size > 0)
                                     ? static_cast<uint32_t>(rst.st_size)
                                     : 0;
    std::vector<std::pair<uint32_t, uint8_t>> rom_overrides;
    prepare_stream_rom_cheats(SystemType::NES, rom_path, 0x3000'0000u, rom_file_sz, 0, false, rom_overrides);

    // File 0: ROM @ 0x30400000 (jeremy.NES stages raw iNES here and unpacks PRG-ROM to 0x3000_0000)
    uint32_t loaded_rom_size = 0;
    if ((err = load_file_to_fpga(0, rom_path, 0x3040'0000, 20'000'000, hal::WordSize::Bits32,
                                 &loaded_rom_size, nullptr, nullptr, 0, true,
                                 rom_overrides.empty() ? nullptr : &rom_overrides)) != ESP_OK) return err;

    // File 1: Optional FDS BIOS @ 0x303B0000
    std::string fds_bios = resolve_core_bitstream("jeremy.NES", "fds_bios.bin");
    if (file_exists(fds_bios)) {
        load_file_to_fpga(1, fds_bios, 0x303B'0000, 10'000'000, hal::WordSize::Bits32);
    }

    // File 2: Save (.sav) @ 0x303C0000 (max 256 KB)
    active_sav_path_      = make_ext_path(rom_path, ".sav");
    active_sav_size_      = 0x40000;
    active_sav_file_id_   = 2;
    active_sav_addr_      = 0x303C'0000;
    active_sav_word_size_ = hal::WordSize::Bits32;
    active_sav_max_hz_    = 10'000'000;
    if (file_exists(active_sav_path_)) {
        if ((err = load_file_to_fpga(2, active_sav_path_, 0x303C'0000, 10'000'000,
                                     hal::WordSize::Bits32, nullptr, nullptr, nullptr, active_sav_size_)) != ESP_OK) return err;
    } else {
        if ((err = clear_file_slot(2, 0x303C'0000, active_sav_size_, 10'000'000, hal::WordSize::Bits32)) != ESP_OK) return err;
    }

    // Apply jeremy.NES defaults (Mask Edges Auto=0xC0, CRT defaults=0x26, Aspect 4:3=0)
    fpga_.write_u32(0x0000'0000, 0x0000'00C0u);
    fpga_.write_u32(0x0000'0018, 0u);
    fpga_.write_u32(0x0000'0028, 0x0000'0026u);
    fpga_.write_u32(0x0000'002C, 0u);

    active_rom_sdram_base_ = 0x3000'0000u;
    active_rom_size_       = loaded_rom_size;

    if ((err = start_core_execution(1000)) != ESP_OK) return err;

    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_phys_cart_        = {};
    active_cart_cfg_base_    = 0;
    active_has_rumble_       = false;
    active_default_rtc_      = false;
    active_rtc_override_     = RtcOverride::Auto;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    running_ = true;
    active_sys_ = SystemType::NES;
    return ESP_OK;
}

esp_err_t CoreLauncher::launch_snes(const std::string& rom_path) {
    esp_err_t err = ESP_OK;
    std::string bit = resolve_core_bitstream("jeremy.SNES", "snes_rev4.bit");
    if (bit.empty()) {
        ESP_LOGE(TAG, "SNES core not found in /sdcard/cores/");
        return ESP_ERR_NOT_FOUND;
    }
    err = reprogram_with_lcd_guard(bit, 10 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 2000)) != ESP_OK) return err;
    sync_hw_sysclk_and_runtime_info();

    // Pre-load cheats (with jeremy.SNES direct WRAM support) & stream-patch pre-enabled ROM codes
    struct stat rst{};
    const uint32_t rom_file_sz = (stat(rom_path.c_str(), &rst) == 0 && rst.st_size > 0)
                                     ? static_cast<uint32_t>(rst.st_size)
                                     : 0;
    std::vector<std::pair<uint32_t, uint8_t>> rom_overrides;
    prepare_stream_rom_cheats(SystemType::SNES, rom_path, 0x3000'0000u, rom_file_sz, 0,
                              /*snes_wram_direct=*/true, rom_overrides);

    // File 0: ROM @ 0x30000000
    uint32_t loaded_rom_size = 0;
    if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 20'000'000, hal::WordSize::Bits32,
                                 &loaded_rom_size, nullptr, nullptr, 0, true,
                                 rom_overrides.empty() ? nullptr : &rom_overrides)) != ESP_OK) return err;

    // File 1: Save (.srm) @ 0x40000000 (max 256 KB)
    active_sav_path_      = make_ext_path(rom_path, ".srm");
    active_sav_size_      = 0x40000;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits32;
    active_sav_max_hz_    = 10'000'000;
    if (file_exists(active_sav_path_)) {
        if ((err = load_file_to_fpga(1, active_sav_path_, 0x4000'0000, 10'000'000,
                                     hal::WordSize::Bits32, nullptr, nullptr, nullptr, active_sav_size_)) != ESP_OK) return err;
    } else {
        if ((err = clear_file_slot(1, 0x4000'0000, active_sav_size_, 10'000'000, hal::WordSize::Bits32)) != ESP_OK) return err;
    }

    // Apply jeremy.SNES defaults (Region Auto=0x8000 | reset bits 0x1804, CRT=0x26, Aspect 4:3=0)
    fpga_.write_u32(0x0000'0000, 0x0000'9804u);
    fpga_.write_u32(0x0000'0018, 0u);
    fpga_.write_u32(0x0000'0028, 0x0000'0026u);
    fpga_.write_u32(0x0000'002C, 0u);

    active_rom_sdram_base_ = 0x3000'0000u;
    active_rom_size_       = loaded_rom_size;

    if ((err = start_core_execution(1000)) != ESP_OK) return err;

    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_phys_cart_        = {};
    active_cart_cfg_base_    = 0;
    active_has_rumble_       = false;
    active_default_rtc_      = false;
    active_rtc_override_     = RtcOverride::Auto;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    running_ = true;
    active_sys_ = SystemType::SNES;
    return ESP_OK;
}


esp_err_t CoreLauncher::launch_external_core(const ExternalCoreInfo& core, const std::string& rom_path) {
    if (running_) exit_game();
    if (core.bitstream_path.empty() || !file_exists(core.bitstream_path)) {
        ESP_LOGE(TAG, "Bitstream missing for core %s", core.id.c_str());
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = reprogram_with_lcd_guard(core.bitstream_path, 10 * 1024 * 1024, true);
    if (err != ESP_OK) { load_boot_menu(); return err; }
    if ((err = poll_status(cmd::STATUS_SETUP, 2000)) != ESP_OK) { load_boot_menu(); return err; }
    sync_hw_sysclk_and_runtime_info();

    if (core.cartridge_enable == CoreCartridgeMode::Yes) {
        gpio_set_level(PIN_CART_POWER, 1);
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    close_on_demand_file();
    on_demand_files_.clear();
    active_sav_path_.clear();
    active_sav_size_      = 0;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0;
    active_sav_word_size_ = hal::WordSize::Bits32;
    active_sav_max_hz_    = 10'000'000;
    active_rom_sdram_base_ = 0x3000'0000u;
    active_rom_size_       = 0;
    active_ext_core_id_    = core.id;
    active_phys_cart_      = {};
    cheats_.clear();

    const SystemType eff_sys     = CheatEngine::infer_system(SystemType::External, rom_path);
    const bool       snes_wram   = (core.id == "jeremy.SNES");
    uint32_t         est_sav_sz  = 0;
    for (const auto& s : core.files) {
        if (!s.on_demand && s.dependent_on_0 && !s.read_only && !s.extensions.empty()) {
            est_sav_sz = s.max_size ? s.max_size : s.exact_size;
            break;
        }
    }

    for (const auto& slot : core.files) {
        // files.json max_transfer_speed is in KB/s; QSPI transfers 4 bits/clk -> clock = KB/s * 2000 Hz
        const uint64_t hz64 = static_cast<uint64_t>(slot.max_transfer_khz) * 2000ULL;
        const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 20'000'000ULL));

        std::string resolved_path;
        if (slot.id == 0) {
            resolved_path = rom_path;
        } else if (!slot.filename.empty()) {
            resolved_path = core.dir_path + "/" + slot.filename;
        } else if (slot.dependent_on_0 && !slot.extensions.empty()) {
            resolved_path = make_ext_path(rom_path, slot.extensions[0].c_str());
        } else if (slot.optional && !slot.label.empty()) {
            std::string candidate = core.dir_path + "/" + slot.label;
            if (file_exists(candidate)) resolved_path = std::move(candidate);
        }

        // v1.1.0 On-demand files are served dynamically via CORE_REQUEST commands, not preloaded
        if (slot.on_demand) {
            if (!slot.optional && slot.read_only && (resolved_path.empty() || !file_exists(resolved_path))) {
                ESP_LOGE(TAG, "Missing required on-demand file '%s' (%s)",
                         slot.label.c_str(), resolved_path.c_str());
                load_boot_menu();
                return ESP_ERR_NOT_FOUND;
            }
            if (!resolved_path.empty()) {
                on_demand_files_.push_back({
                    slot.id,
                    resolved_path,
                    slot.read_only,
                    slot.exact_size,
                    slot.max_size,
                    slot.max_transfer_khz,
                });
            }
            continue;
        }

        if (slot.id == 0) {
            if (core.id == "jeremy.NES" ||
                (eff_sys == SystemType::NES && slot.address == 0x3040'0000u)) {
                // jeremy.NES stages the raw iNES file at 0x3040_0000 and unpacks PRG-ROM to 0x3000_0000
                active_rom_sdram_base_ = 0x3000'0000u;
            } else {
                active_rom_sdram_base_ = slot.address;
            }

            // Stream-patch pre-enabled ROM cheats in volatile RAM during upload so both
            // jeremy.* and danisla (regRomLoading-gated) cores boot cleanly with cheats active
            struct stat rst{};
            const uint32_t rom_file_sz = (stat(rom_path.c_str(), &rst) == 0 && rst.st_size > 0)
                                             ? static_cast<uint32_t>(rst.st_size)
                                             : 0;
            std::vector<std::pair<uint32_t, uint8_t>> rom_overrides;
            if (rom_file_sz > 0) {
                prepare_stream_rom_cheats(eff_sys, rom_path, active_rom_sdram_base_,
                                          rom_file_sz, est_sav_sz, snes_wram, rom_overrides);
            }

            uint32_t loaded_sz = 0;
            if ((err = load_file_to_fpga(0, rom_path, slot.address, max_hz, slot.word_size,
                                         &loaded_sz, nullptr, nullptr, 0, true,
                                         rom_overrides.empty() ? nullptr : &rom_overrides)) != ESP_OK) {
                load_boot_menu();
                return err;
            }
            active_rom_size_ = loaded_sz;
        } else if (!slot.filename.empty()) {
            if (file_exists(resolved_path)) {
                uint32_t slot_len = slot.max_size ? slot.max_size : slot.exact_size;
                if ((err = load_file_to_fpga(slot.id, resolved_path, slot.address, max_hz,
                                             slot.word_size, nullptr, nullptr, nullptr, slot_len)) != ESP_OK) {
                    load_boot_menu();
                    return err;
                }
            } else if (!slot.optional) {
                ESP_LOGE(TAG, "Missing required core asset: %s", resolved_path.c_str());
                load_boot_menu();
                return ESP_ERR_NOT_FOUND;
            } else if (slot.initialize) {
                uint32_t slot_len = slot.max_size ? slot.max_size : slot.exact_size;
                if (slot_len > 0) {
                    clear_file_slot(slot.id, slot.address, slot_len, max_hz, slot.word_size);
                }
            }
        } else if (slot.dependent_on_0 && !slot.extensions.empty()) {
            uint32_t slot_len = slot.max_size ? slot.max_size : slot.exact_size;
            if (!slot.read_only) {
                active_sav_path_      = resolved_path;
                active_sav_size_      = slot_len;
                active_sav_file_id_   = slot.id;
                active_sav_addr_      = slot.address;
                active_sav_word_size_ = slot.word_size;
                active_sav_max_hz_    = std::min<uint32_t>(max_hz, 10'000'000u);
            }
            if (file_exists(resolved_path)) {
                if ((err = load_file_to_fpga(slot.id, resolved_path, slot.address, max_hz,
                                             slot.word_size, nullptr, nullptr, nullptr, slot_len)) != ESP_OK) {
                    load_boot_menu();
                    return err;
                }
            } else if (slot.initialize && slot_len > 0) {
                if ((err = clear_file_slot(slot.id, slot.address, slot_len, max_hz, slot.word_size)) != ESP_OK) {
                    load_boot_menu();
                    return err;
                }
            }
        } else if (!resolved_path.empty() && file_exists(resolved_path)) {
            load_file_to_fpga(slot.id, resolved_path, slot.address, max_hz, slot.word_size);
        }
    }

    // Load and apply v1.1.0 settings.json (with fallback to legacy hardcoded defaults if absent)
    active_ext_settings_ = core.settings;
    active_ext_setting_vals_.clear();
    if (!active_ext_settings_.empty()) {
        load_external_core_settings(core, active_ext_setting_vals_);
        for (size_t i = 0; i < active_ext_settings_.size() && i < active_ext_setting_vals_.size(); ++i) {
            if (active_ext_settings_[i].kind == CoreSettingKind::Action) continue;
            send_external_setting(active_ext_settings_[i], active_ext_setting_vals_[i].second);
        }
    } else if (core.id == "jeremy.NES") {
        fpga_.write_u32(0x0000'0000, 0x0000'00C0u);
        fpga_.write_u32(0x0000'0018, 0u);
        fpga_.write_u32(0x0000'0028, 0x0000'0026u);
        fpga_.write_u32(0x0000'002C, 0u);
    } else if (core.id == "jeremy.SNES") {
        fpga_.write_u32(0x0000'0000, 0x0000'9804u);
        fpga_.write_u32(0x0000'0018, 0u);
        fpga_.write_u32(0x0000'0028, 0x0000'0026u);
        fpga_.write_u32(0x0000'002C, 0u);
    }

    if (active_rom_size_ == 0) {
        cheats_.clear();
    }

    if ((err = start_core_execution(1000)) != ESP_OK) { load_boot_menu(); return err; }

    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_cart_cfg_base_    = 0;
    active_has_rumble_       = false;
    active_default_rtc_      = false;
    active_rtc_override_     = RtcOverride::Auto;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    running_ = true;
    active_sys_ = SystemType::External;
    return ESP_OK;
}

esp_err_t CoreLauncher::launch_rom(SystemType sys, const std::string& rom_path) {
    if (running_) exit_game();
    ESP_LOGI(TAG, "Launching ROM: %s", rom_path.c_str());
    active_phys_cart_     = {};
    active_ext_core_id_.clear();
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits16;
    active_sav_max_hz_    = 10'000'000;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    if (sys == SystemType::GB)        err = launch_gb(rom_path, true);
    else if (sys == SystemType::GBC)  err = launch_gb(rom_path, false);
    else if (sys == SystemType::GBA)  err = launch_gba(rom_path);
    else if (sys == SystemType::NES)  err = launch_nes(rom_path);
    else if (sys == SystemType::SNES) err = launch_snes(rom_path);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Launch failed (%s), returning to boot menu", esp_err_to_name(err));
        load_boot_menu();
    }
    return err;
}


bool CoreLauncher::probe_physical_cart(bool is_gb_cart, PhysicalCartProbeResult& out) {
    out = {};
    out.is_gb_slot = is_gb_cart;
    if (running_) return false;

    gpio_set_level(PIN_CART_POWER, 0);

    if (is_gb_cart) {
        // boot.bit.hs (PicoRV32) is already running in OS menu — no FPGA reload needed!
        out.gb_cart_low.resize(0x900u);
        const bool ok = read_physical_gb_cart(out.cart, out.gb_cart_low.data());
        gpio_set_level(PIN_CART_POWER, 0);
        if (ok && out.cart.valid()) {
            const bool is_cgb = (out.cart.sys == SystemType::GBC);
            out.gb_hook = CheatEngine::inspect_gb_physical_hook(out.gb_cart_low.data(), is_cgb);
            out.valid   = true;
            return true;
        }
        out.gb_cart_low.clear();
        return false;
    }

    // GBA probe runs on gba.bit.hs ARM7TDMI, then restores boot.bit.hs so the OS menu stays interactive
    esp_err_t err = reprogram_with_lcd_guard(resolve_system_file("gba.bit.hs"), 16 * 1024 * 1024, false);
    if (err == ESP_OK) {
        err = poll_status(cmd::STATUS_SETUP, 2000);
        if (err != ESP_OK) {
            uint32_t req[1] = {cmd::GET_STATUS};
            uint32_t st[1]  = {0};
            if (run_cmd(req, st, 250) == ESP_OK &&
                (st[0] == cmd::STATUS_CORE_HALT || st[0] == cmd::STATUS_SETUP)) {
                err = ESP_OK;
            }
        }
    }
    if (err == ESP_OK) {
        sync_hw_sysclk_and_runtime_info();
        gpio_set_level(PIN_CART_POWER, 1);
        vTaskDelay(pdMS_TO_TICKS(50));
        fpga_.write_u32(0x0000'0000, 0u); // Physical cartridge mode

        uint8_t cart_hdr[192]{};
        if (read_physical_gba_cart(cart_hdr, out.cart) && out.cart.valid()) {
            out.valid = true;
        }
    }

    gpio_set_level(PIN_CART_POWER, 0);
    load_boot_menu();
    return out.valid;
}

esp_err_t CoreLauncher::launch_physical_cart(
    bool is_gb_cart,
    const PhysicalCartProbeResult* preprobed,
    const std::function<std::vector<uint16_t>(const std::string&)>& session_lookup) {
    if (running_) exit_game();
    ESP_LOGI(TAG, "Launching physical cartridge (%s, preprobed=%d)",
             is_gb_cart ? "GB/GBC" : "GBA",
             (preprobed && preprobed->valid) ? 1 : 0);

    // Ensure cartridge slot power stays off while FPGA bitstream loads
    gpio_set_level(PIN_CART_POWER, 0);

    esp_err_t err = ESP_OK;
    PhysicalCartInfo detected_cart{};
    GbPhysicalHookInfo detected_gb_hook{};
    std::vector<uint8_t> gb_cart_low;
    bool gb_probe_ok          = false;
    bool gb_is_cgb_boot       = true;
    bool gb_already_running   = false;
    bool gb_shadow_active     = false;
    uint32_t shadow_rom_size  = 0;
    uint32_t shadow_sram_size = 0;
    uint32_t shadow_hdr_crc   = 0;
    uint32_t shadow_sram_crc  = 0;
    uint32_t shadow_cart_cfg  = 0;
    bool     shadow_has_rumble = false;
    std::string gba_bios_path;

    if (is_gb_cart) {
        // Step 1: Reuse cached pre-launch probe if available, otherwise run PicoRV32 full-ROM CRC32 probe
        if (preprobed && preprobed->valid && preprobed->is_gb_slot &&
            preprobed->gb_cart_low.size() == 0x900u) {
            detected_cart    = preprobed->cart;
            gb_cart_low      = preprobed->gb_cart_low;
            detected_gb_hook = preprobed->gb_hook;
            gb_probe_ok      = true;
            gb_is_cgb_boot   = (detected_cart.sys == SystemType::GBC);
        } else {
            gb_cart_low.resize(0x900u);
            gb_probe_ok = read_physical_gb_cart(detected_cart, gb_cart_low.data());
            if (gb_probe_ok) {
                gb_is_cgb_boot = (detected_cart.sys == SystemType::GBC);
            } else {
                gb_cart_low.clear();
                gb_is_cgb_boot = true;
            }
        }

        if (gb_probe_ok && !detected_gb_hook.available) {
            detected_gb_hook = CheatEngine::inspect_gb_physical_hook(gb_cart_low.data(), gb_is_cgb_boot);
        }

        // Step 1b: For 100%-packed carts (e.g. Donkey Kong Land III) whose 00-FF has zero hook space,
        // dump the physical ROM + battery SRAM via PicoRV32 while boot.bit.hs is still active,
        // then run in authentic gameboy.bit.hs SDRAM Shadow Mode (with verified SRAM write-back on exit).
        if (gb_probe_ok && detected_gb_hook.available && detected_gb_hook.use_sdram_shadow) {
            cleanup_ephemeral_cart_shadow();
            shadow_hdr_crc = esp_rom_crc32_le(0, gb_cart_low.data() + 0x0104, 0x0150u - 0x0104u);
            if (dump_physical_gb_cart_rom(kCartShadowRomPath, detected_cart.crc32,
                                          shadow_rom_size, shadow_sram_size)) {
                bool sram_ok = true;
                if (shadow_sram_size > 0) {
                    sram_ok = read_physical_gb_cart_sram(kCartShadowSavPath, shadow_sram_size, shadow_sram_crc);
                }
                if (sram_ok) {
                    gb_shadow_active = true;
                } else {
                    cleanup_ephemeral_cart_shadow();
                    detected_gb_hook = {};
                    std::snprintf(detected_gb_hook.fail_reason, sizeof(detected_gb_hook.fail_reason),
                                  "Cart SRAM read failed");
                }
            } else {
                cleanup_ephemeral_cart_shadow();
                detected_gb_hook = {};
                std::snprintf(detected_gb_hook.fail_reason, sizeof(detected_gb_hook.fail_reason),
                              "Shadow dump failed (need SD)");
            }
        }

        // Step 2: Load gameboy.bit.hs
        err = reprogram_with_lcd_guard(resolve_system_file("gameboy.bit.hs"), 8 * 1024 * 1024, true);
        if (err == ESP_OK) {
            err = poll_status(cmd::STATUS_SETUP, 2000);
            if (err != ESP_OK) {
                uint32_t req[1] = {cmd::GET_STATUS};
                uint32_t st[1]  = {0};
                if (run_cmd(req, st, 250) == ESP_OK) {
                    ESP_LOGI(TAG, "Post-program status=%lu", static_cast<unsigned long>(st[0]));
                    if (st[0] == cmd::STATUS_CORE_HALT || st[0] == cmd::STATUS_SETUP) err = ESP_OK;
                }
            }
        }
        if (err == ESP_OK && gb_shadow_active) {
            sync_hw_sysclk_and_runtime_info();
            gpio_set_level(PIN_CART_POWER, 0); // Keep physical cart pins powered down while running from SDRAM

            uint32_t loaded_rom_size = 0;
            err = load_file_to_fpga(0, kCartShadowRomPath, 0x3000'0000, 20'000'000, hal::WordSize::Bits32,
                                    &loaded_rom_size, nullptr, nullptr, 0, true);
            if (err == ESP_OK && verify_rom_in_sdram(kCartShadowRomPath, loaded_rom_size) != ESP_OK) {
                ESP_LOGW(TAG, "Shadow GB SDRAM verify failed @ 20 MHz, reloading @ 10 MHz");
                err = load_file_to_fpga(0, kCartShadowRomPath, 0x3000'0000, 10'000'000, hal::WordSize::Bits32,
                                        &loaded_rom_size, nullptr, nullptr, 0, true);
                if (err == ESP_OK) {
                    err = verify_rom_in_sdram(kCartShadowRomPath, loaded_rom_size);
                }
            }
            if (err == ESP_OK && shadow_sram_size > 0) {
                err = load_file_to_fpga(1, kCartShadowSavPath, 0x4000'0000, 10'000'000,
                                        hal::WordSize::Bits16, nullptr, nullptr, nullptr, shadow_sram_size);
            }
            if (err == ESP_OK) {
                err = load_file_to_fpga(2, resolve_system_file("gameboy.bios-cgb.bin"), 0x1000'0100, 10'000'000, hal::WordSize::Bits8);
            }
            if (err == ESP_OK) {
                err = load_file_to_fpga(3, resolve_system_file("gameboy.bios-dmg.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits8);
            }
            if (err == ESP_OK) {
                const uint8_t ct = gb_cart_low[0x0147u];
                uint32_t mbc = 0;
                bool has_ram = false;
                switch (ct) {
                    case 0x00: mbc = 0; break;
                    case 0x01: mbc = 1; break;
                    case 0x02: case 0x03: mbc = 1; has_ram = true; break;
                    case 0x05: case 0x06: mbc = 2; has_ram = true; break;
                    case 0x08: case 0x09: mbc = 0; has_ram = true; break;
                    case 0x11: mbc = 3; break;
                    case 0x12: case 0x13: mbc = 3; has_ram = true; break;
                    case 0x19: mbc = 4; break;
                    case 0x1A: case 0x1B: mbc = 4; has_ram = true; break;
                    case 0x1C: mbc = 4; shadow_has_rumble = true; break;
                    case 0x1D: case 0x1E: mbc = 4; shadow_has_rumble = true; has_ram = true; break;
                    default:   mbc = 4; has_ram = (shadow_sram_size > 0); break;
                }
                shadow_cart_cfg = 1u | (mbc << 1) | ((has_ram ? 1u : 0u) << 4)
                                | ((shadow_has_rumble ? 1u : 0u) << 6);
                shadow_rom_size = loaded_rom_size;

                fpga_.write_u32(0x0000'0000, gb_is_cgb_boot ? 1u : 0u);
                fpga_.write_u32(0x0000'0004, shadow_cart_cfg);
                fpga_.write_u32(0x0000'0008, 0u);
                fpga_.write_u32(0x0000'000C, shadow_rom_size > 0 ? (shadow_rom_size - 1u) : 0u);
                fpga_.write_u32(0x0000'0010, 0u);
                fpga_.write_u32(0x0000'0014, shadow_sram_size > 0 ? (shadow_sram_size - 1u) : 0u);

                if (!gb_is_cgb_boot) {
                    write_dmg_palette(dmg_palette_);
                }
                active_color_profile_ = gb_is_cgb_boot ? color_profile_ : 0;
                write_color_correction(0x5000'0000, active_color_profile_);
            }
        } else if (err == ESP_OK) {
            sync_hw_sysclk_and_runtime_info();
            gpio_set_level(PIN_CART_POWER, 1);
            vTaskDelay(pdMS_TO_TICKS(50));

            fpga_.write_u32(0x0000'0000, gb_is_cgb_boot ? 1u : 0u);
            fpga_.write_u32(0x0000'0004, 0u); // Physical cartridge mode
            write_dmg_palette(dmg_palette_);
            active_color_profile_ = gb_is_cgb_boot ? color_profile_ : 0;
            write_color_correction(0x5000'0000, active_color_profile_);

            // Step 3: Arm live BIOS-BRAM IRQ WRAM+HRAM cheat hook whenever cart has a hookable vector + cave
            if (detected_gb_hook.available && !detected_gb_hook.use_sdram_shadow &&
                boot_physical_gb_with_bios_hook(gb_cart_low.data(), gb_is_cgb_boot)) {
                gb_already_running = true;
            } else {
                if (detected_gb_hook.available) {
                    ESP_LOGW(TAG, "Physical GB/GBC BIOS hook boot handoff failed; falling back to standard BIOS");
                    detected_gb_hook = {};
                    std::snprintf(detected_gb_hook.fail_reason, sizeof(detected_gb_hook.fail_reason),
                                  "BIOS hook handoff failed");
                }
                gb_cart_low.clear();
                err = load_file_to_fpga(2, resolve_system_file("gameboy.bios-cgb.bin"), 0x1000'0100, 10'000'000, hal::WordSize::Bits8);
                if (err == ESP_OK) {
                    err = load_file_to_fpga(3, resolve_system_file("gameboy.bios-dmg.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits8);
                }
            }
        }
    } else {
        err = reprogram_with_lcd_guard(resolve_system_file("gba.bit.hs"), 16 * 1024 * 1024, true);
        if (err == ESP_OK) {
            err = poll_status(cmd::STATUS_SETUP, 2000);
            if (err != ESP_OK) {
                uint32_t req[1] = {cmd::GET_STATUS};
                uint32_t st[1]  = {0};
                if (run_cmd(req, st, 250) == ESP_OK) {
                    ESP_LOGI(TAG, "Post-program status=%lu", static_cast<unsigned long>(st[0]));
                    if (st[0] == cmd::STATUS_CORE_HALT || st[0] == cmd::STATUS_SETUP) err = ESP_OK;
                }
            }
        }
        if (err == ESP_OK) {
            sync_hw_sysclk_and_runtime_info();
            gpio_set_level(PIN_CART_POWER, 1);
            vTaskDelay(pdMS_TO_TICKS(50));
            fpga_.write_u32(0x0000'0000, 0u); // Physical cartridge mode

            // Reuse cached pre-launch GBA probe if available, otherwise run ARM7TDMI header + CRC32 probe
            if (preprobed && preprobed->valid && !preprobed->is_gb_slot) {
                detected_cart = preprobed->cart;
            } else {
                uint8_t cart_hdr[192]{};
                if (!read_physical_gba_cart(cart_hdr, detected_cart)) {
                    ESP_LOGW(TAG, "Physical GBA CRC32 probe did not detect a valid cartridge header");
                }
            }

            gba_bios_path = resolve_system_file("gba.bios.bin");
            err = load_file_to_fpga(2, gba_bios_path, 0x1000'0000, 10'000'000, hal::WordSize::Bits32);
        }
        if (err == ESP_OK) {
            fpga_.write_u32(0x0000'0000, 0u);
            fpga_.write_u32(0x0000'0008, gba_gbp_ ? 1u : 0u);
            active_color_profile_ = color_profile_;
            write_color_correction(0x5000'0000, active_color_profile_);
        }
    }

    cheats_.clear();
    if (err == ESP_OK && detected_cart.valid()) {
        const std::string cart_key = CheatEngine::physical_cart_cheat_path(detected_cart);
        const std::string cart_cht = CheatEngine::resolve_physical_cart_cheat_path(detected_cart);
        if (!cart_cht.empty()) {
            if (!is_gb_cart) {
                const GbaBiosHookInfo gba_bios_info = CheatEngine::inspect_gba_bios(gba_bios_path);
                cheats_.load_for_rom(SystemType::GBA, "", 0x3000'0000u, 0, 0, false,
                                     &gba_bios_info, false, cart_cht);
            } else if (gb_shadow_active) {
                cheats_.load_for_rom(detected_cart.sys, kCartShadowRomPath, 0x3000'0000u,
                                     shadow_rom_size, shadow_sram_size, gb_is_cgb_boot,
                                     nullptr, false, cart_cht, nullptr);
            } else if (detected_gb_hook.available) {
                cheats_.load_for_rom(detected_cart.sys, "", 0x3000'0000u, 0, 0, gb_is_cgb_boot,
                                     nullptr, false, cart_cht, &detected_gb_hook);
            }
            if (cheats_.has_cheats()) {
                if (pending_cheat_rom_ == cart_key && !pending_cheat_indices_.empty()) {
                    apply_pending_cheats_before_start(cart_key);
                } else if (session_lookup) {
                    auto indices = session_lookup(cart_key);
                    if (!indices.empty()) {
                        const size_t applied = cheats_.apply_enabled_indices(&fpga_, indices);
                        if (applied > 0) {
                            ESP_LOGI(TAG, "Applied %u pre-enabled physical cart session cheats before boot",
                                     static_cast<unsigned>(applied));
                        }
                    }
                    pending_cheat_rom_.clear();
                    pending_cheat_indices_.clear();
                } else {
                    pending_cheat_rom_.clear();
                    pending_cheat_indices_.clear();
                }
            }
        } else {
            pending_cheat_rom_.clear();
            pending_cheat_indices_.clear();
        }
    }

    if (err == ESP_OK) err = start_core_execution(1000, gb_already_running);

    if (err == ESP_OK) {
        active_rom_path_              = gb_shadow_active ? std::string(kCartShadowRomPath) : std::string{};
        active_phys_cart_             = detected_cart;
        active_gb_phys_hook_          = detected_gb_hook;
        active_gb_phys_low_           = (detected_gb_hook.available && !gb_shadow_active)
                                            ? std::move(gb_cart_low)
                                            : std::vector<uint8_t>{};
        active_gb_shadow_mode_        = gb_shadow_active;
        active_gb_shadow_hdr_crc_     = shadow_hdr_crc;
        active_gb_shadow_init_sram_crc_ = shadow_sram_crc;
        active_gb_shadow_sram_size_   = shadow_sram_size;

        if (!detected_cart.title.empty()) {
            active_rom_title_ = detected_cart.title;
        } else if (!detected_cart.code.empty()) {
            active_rom_title_ = "GBA: " + detected_cart.code;
        } else {
            active_rom_title_ = is_gb_cart ? "GB / GBC Cartridge" : "GBA Cartridge";
        }
        active_rom_sdram_base_   = 0x3000'0000u;
        active_rom_size_         = gb_shadow_active ? shadow_rom_size : detected_cart.rom_size;
        active_is_physical_cart_ = true;
        active_cart_cfg_base_    = gb_shadow_active ? shadow_cart_cfg : 0u;
        active_has_rumble_       = gb_shadow_active ? shadow_has_rumble : false;
        active_default_rtc_      = false;
        active_rtc_override_     = RtcOverride::Auto;
        active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
        if (gb_shadow_active && shadow_sram_size > 0) {
            active_sav_path_      = kCartShadowSavPath;
            active_sav_size_      = shadow_sram_size;
            active_sav_file_id_   = 1;
            active_sav_addr_      = 0x4000'0000;
            active_sav_word_size_ = hal::WordSize::Bits16;
            active_sav_max_hz_    = 10'000'000;
        } else {
            active_sav_path_.clear();
            active_sav_size_ = 0;
        }
        running_ = true;
        active_sys_ = is_gb_cart ? (gb_is_cgb_boot ? SystemType::GBC : SystemType::GB) : SystemType::GBA;
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Physical cart launch failed (%s), returning to boot menu", esp_err_to_name(err));
    if (gb_shadow_active) cleanup_ephemeral_cart_shadow();
    gpio_set_level(PIN_CART_POWER, 0);
    load_boot_menu();
    return err;
}

esp_err_t CoreLauncher::exit_game() {
    if (!running_) return ESP_OK;

    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);

    uint32_t halt_req[1] = {cmd::CORE_HALT};
    run_cmd(halt_req, {}, 500);

    if (active_sav_size_ > 0 && !active_sav_path_.empty()) {
        uint32_t rstart[2] = {cmd::FILE_READ_START, active_sav_file_id_};
        uint32_t reported_sz[1] = {0};
        if (run_cmd(rstart, reported_sz, 1000) == ESP_OK) {
            uint32_t save_len = active_sav_size_;
            if (active_sys_ != SystemType::GB &&
                active_sys_ != SystemType::GBC &&
                active_sys_ != SystemType::GBA &&
                reported_sz[0] > 0 && reported_sz[0] <= active_sav_size_) {
                save_len = reported_sz[0];
            }

            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);

            const std::string tmp_sav = active_sav_path_ + ".tmp";
            bool save_ok = false;
            {
                ScopedFile f(std::fopen(tmp_sav.c_str(), "wb"));
                if (f) {
                    constexpr size_t CHUNK = 8 * 1024;
                    auto* buf = static_cast<uint8_t*>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                    if (buf) {
                        save_ok = true;
                        uint32_t pos = 0;
                        while (pos < save_len) {
                            size_t n = std::min<size_t>(CHUNK, save_len - pos);
                            if (fpga_.read_block(active_sav_max_hz_, active_sav_word_size_, active_sav_addr_ + pos, {buf, n}) != ESP_OK ||
                                std::fwrite(buf, 1, n, f.get()) != n) {
                                save_ok = false;
                                break;
                            }
                            pos += static_cast<uint32_t>(n);
                        }
                        heap_caps_free(buf);
                    }
                    uint32_t irq_pending = 0;
                    if (save_ok &&
                        fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
                        (irq_pending & reg::irq::SPI_RESP_UNDERFLOW)) {
                        ESP_LOGE(TAG, "FPGA SPI response underflow while saving %s", active_sav_path_.c_str());
                        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                        save_ok = false;
                    }
                    if (save_ok && active_has_rtc_) {
                        if (active_sys_ == SystemType::GBA) {
                            uint32_t lo = 0, hi = 0;
                            fpga_.read_u32(0x0000'0200, lo);
                            fpga_.read_u32(0x0000'0204, hi);
                            uint8_t rbuf[16]{};
                            std::memcpy(rbuf, &lo, 4);
                            std::memcpy(rbuf + 4, &hi, 4);
                            uint64_t ts = static_cast<uint64_t>(std::time(nullptr));
                            std::memcpy(rbuf + 8, &ts, 8);
                            if (std::fwrite(rbuf, 1, 16, f.get()) != 16) save_ok = false;
                        } else if (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) {
                            uint32_t s = 0, l = 0;
                            fpga_.read_u32(0x0000'0018, s);
                            fpga_.read_u32(0x0000'001C, l);
                            uint8_t rbuf[48]{};
                            GbRtcState::from_fpga(s).to_disk(rbuf);
                            GbRtcState::from_fpga(l).to_disk(rbuf + 20);
                            uint64_t ts = static_cast<uint64_t>(std::time(nullptr));
                            std::memcpy(rbuf + 40, &ts, 8);
                            if (std::fwrite(rbuf, 1, 48, f.get()) != 48) save_ok = false;
                        }
                    }
                    if (save_ok && std::fflush(f.get()) != 0) save_ok = false;
                }
            }
            if (save_ok) {
                std::remove(active_sav_path_.c_str());
                if (std::rename(tmp_sav.c_str(), active_sav_path_.c_str()) == 0) {
                    ESP_LOGI(TAG, "Saved %lu bytes to %s",
                             static_cast<unsigned long>(save_len), active_sav_path_.c_str());
                } else {
                    ESP_LOGE(TAG, "Failed to finalize save %s", active_sav_path_.c_str());
                    std::remove(tmp_sav.c_str());
                }
            } else {
                ESP_LOGE(TAG, "Save read/write error for %s (preserved previous save)", active_sav_path_.c_str());
                std::remove(tmp_sav.c_str());
            }
            uint32_t rend[2] = {cmd::FILE_READ_END, active_sav_file_id_};
            run_cmd(rend, {}, 500);
        }
    }

    if (imu_) {
        imu_->enable_accel(false);
        imu_->enable_gyro(false);
    }
    if (!active_ext_core_id_.empty() && !active_ext_setting_vals_.empty()) {
        save_external_core_settings(active_ext_core_id_, active_ext_setting_vals_);
    }
    close_on_demand_file();
    on_demand_files_.clear();
    active_ext_core_id_.clear();
    active_ext_settings_.clear();
    active_ext_setting_vals_.clear();

    const bool     was_shadow         = active_gb_shadow_mode_;
    const uint32_t shadow_hdr_crc     = active_gb_shadow_hdr_crc_;
    const uint32_t shadow_init_crc    = active_gb_shadow_init_sram_crc_;
    const uint32_t shadow_sram_size   = active_gb_shadow_sram_size_;
    const uint32_t shadow_cart_crc    = active_phys_cart_.crc32;
    active_gb_shadow_mode_            = false;
    active_gb_shadow_hdr_crc_         = 0;
    active_gb_shadow_init_sram_crc_   = 0;
    active_gb_shadow_sram_size_       = 0;

    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    gpio_set_level(PIN_CART_POWER, 0);
    esp_err_t boot_err = load_boot_menu();

    if (was_shadow) {
        if (boot_err == ESP_OK && shadow_sram_size > 0) {
            std::vector<uint8_t> buf(1024u);
            uint32_t new_sram_crc = 0;
            bool     have_sav     = false;
            if (ScopedFile sf(std::fopen(kCartShadowSavPath, "rb")); sf) {
                uint32_t total = 0;
                while (total < shadow_sram_size) {
                    const size_t want = std::min<size_t>(buf.size(), shadow_sram_size - total);
                    const size_t got  = std::fread(buf.data(), 1, want, sf.get());
                    if (got == 0) break;
                    new_sram_crc = esp_rom_crc32_le(new_sram_crc, buf.data(), static_cast<uint32_t>(got));
                    total += static_cast<uint32_t>(got);
                }
                have_sav = (total == shadow_sram_size);
            }
            if (have_sav && new_sram_crc != shadow_init_crc) {
                // Save safety backup to SD before writing physical cart SRAM
                mkdir("/sdcard/saves", 0755);
                char bak_path[80];
                std::snprintf(bak_path, sizeof(bak_path), "/sdcard/saves/_cart_backup_%08lX.sav",
                              static_cast<unsigned long>(shadow_cart_crc));
                if (ScopedFile in_f(std::fopen(kCartShadowSavPath, "rb")),
                               out_f(std::fopen(bak_path, "wb")); in_f && out_f) {
                    size_t n = 0;
                    while ((n = std::fread(buf.data(), 1, buf.size(), in_f.get())) > 0) {
                        std::fwrite(buf.data(), 1, n, out_f.get());
                    }
                    std::fflush(out_f.get());
                }
                if (!write_physical_gb_cart_sram(kCartShadowSavPath, shadow_hdr_crc, shadow_sram_size)) {
                    ESP_LOGW(TAG, "Physical cart SRAM sync failed; safety backup preserved at %s", bak_path);
                }
            }
        }
        cleanup_ephemeral_cart_shadow();
    }
    return boot_err;
}

void CoreLauncher::poll_imu() {
    if (!running_ || !imu_ || !imu_->is_ready()) return;
    if (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) {
        if (active_has_accel_) {
            float ax = 0, ay = 0, az = 0;
            if (imu_->read_accel(ax, ay, az) == ESP_OK) {
                uint16_t rx = static_cast<uint16_t>(33232.0f + (112.0f * -ax));
                uint16_t ry = static_cast<uint16_t>(33232.0f + (112.0f * -ay));
                fpga_.write_u32(0x0000'0020, rx);
                fpga_.write_u32(0x0000'0024, ry);
            }
        }
    } else if (active_sys_ == SystemType::GBA) {
        if (active_has_gyro_) {
            float gx = 0, gy = 0, gz = 0;
            if (imu_->read_gyro(gx, gy, gz) == ESP_OK) {
                uint16_t rz = static_cast<uint16_t>(1792.0f - gz);
                fpga_.write_u32(0x0000'0100, rz);
            }
        }
        if (active_has_accel_) {
            float ax = 0, ay = 0, az = 0;
            if (imu_->read_accel(ax, ay, az) == ESP_OK) {
                uint16_t rx = static_cast<uint16_t>(928.0f + (464.0f * -ax));
                uint16_t ry = static_cast<uint16_t>(928.0f + (464.0f * -ay));
                fpga_.write_u32(0x0000'0104, rx);
                fpga_.write_u32(0x0000'0108, ry);
            }
        }
    }
}

void CoreLauncher::close_on_demand_file() {
    if (open_od_fd_ >= 0) {
        for (const auto& e : on_demand_files_) {
            if (e.id == open_od_id_) {
                if (!e.read_only) ::fsync(open_od_fd_);
                break;
            }
        }
        ::close(open_od_fd_);
        open_od_fd_ = -1;
    }
    open_od_id_ = 0xFFFFu;
}

int CoreLauncher::ensure_on_demand_open(uint16_t file_id, const OnDemandEntry*& out_entry, uint32_t& out_err_status) {
    out_entry = nullptr;
    for (const auto& e : on_demand_files_) {
        if (e.id == file_id) {
            out_entry = &e;
            break;
        }
    }
    if (!out_entry || out_entry->path.empty()) {
        out_err_status = cmd::FILE_STATUS_ERR_INVALID_FILE;
        return -1;
    }
    if (open_od_fd_ >= 0 && open_od_id_ == file_id) {
        out_err_status = cmd::FILE_STATUS_OK;
        return open_od_fd_;
    }

    close_on_demand_file();
    int flags = out_entry->read_only ? O_RDONLY : (O_RDWR | O_CREAT);
    int fd = ::open(out_entry->path.c_str(), flags, 0644);
    if (fd < 0) {
        ESP_LOGE(TAG, "Failed to open on-demand file id=%u (%s)", file_id, out_entry->path.c_str());
        out_err_status = cmd::FILE_STATUS_ERR_IO;
        return -1;
    }
    open_od_fd_ = fd;
    open_od_id_ = file_id;
    out_err_status = cmd::FILE_STATUS_OK;
    return open_od_fd_;
}

void CoreLauncher::handle_single_core_request() {
    uint32_t status = 0;
    if (fpga_.read_u32(reg::CTRL_CMD_CORE, status) != ESP_OK || (status & 0b1000u) == 0) {
        return;
    }

    uint32_t words[6]{};
    if (fpga_.read_block(10'000'000, hal::WordSize::Bits32, reg::CMD_CORE_BASE,
                         {reinterpret_cast<uint8_t*>(words), sizeof(words)}) != ESP_OK) {
        fpga_.write_u32(reg::CTRL_CMD_CORE, 0b1011u);
        return;
    }

    const uint32_t cmd_id = words[0];
    const uint32_t* p     = words + 1;
    uint32_t res[3]{0, 0, 0};
    bool ok = false;

    if (cmd_id < cmd::FILE_GET_SIZE || cmd_id > cmd::FILE_FLUSH) {
        ESP_LOGW(TAG, "Unknown core request 0x%04lX", static_cast<unsigned long>(cmd_id));
        fpga_.write_u32(reg::CTRL_CMD_CORE, 0b1011u);
        return;
    }

    // Mark command as BUSY (0b1100) while servicing file I/O
    fpga_.write_u32(reg::CTRL_CMD_CORE, 0b1100u);

    const uint16_t file_id = static_cast<uint16_t>(p[0] & 0xFFFFu);
    const OnDemandEntry* entry = nullptr;
    uint32_t err_st = cmd::FILE_STATUS_OK;
    int fd = ensure_on_demand_open(file_id, entry, err_st);

    if (fd < 0 || !entry) {
        res[0] = err_st;
        ok = false;
    } else if (cmd_id == cmd::FILE_GET_SIZE) {
        struct stat st{};
        if (::fstat(fd, &st) == 0 && st.st_size >= 0) {
            const uint64_t sz = static_cast<uint64_t>(st.st_size);
            res[0] = cmd::FILE_STATUS_OK;
            res[1] = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
            res[2] = static_cast<uint32_t>(sz >> 32);
            ok = true;
        } else {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        }
    } else if (cmd_id == cmd::FILE_SET_SIZE) {
        const uint64_t new_sz = (static_cast<uint64_t>(p[2]) << 32) | p[1];
        if (entry->read_only) {
            res[0] = cmd::FILE_STATUS_ERR_INVALID_FILE;
        } else if ((entry->max_size != 0 && new_sz > entry->max_size) ||
                   (entry->exact_size != 0 && new_sz != entry->exact_size)) {
            res[0] = cmd::FILE_STATUS_ERR_BOUNDS;
        } else if (::ftruncate(fd, static_cast<off_t>(new_sz)) == 0) {
            res[0] = cmd::FILE_STATUS_OK;
            ok = true;
        } else {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        }
    } else if (cmd_id == cmd::FILE_READ) {
        const uint32_t addr   = p[1];
        const uint64_t offset = (static_cast<uint64_t>(p[3]) << 32) | p[2];
        const uint32_t length = p[4];
        res[0] = cmd::FILE_STATUS_OK;
        res[1] = 0;

        if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        } else {
            constexpr size_t CHUNK = 16 * 1024;
            auto* buf = static_cast<uint8_t*>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (!buf) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else {
                const uint64_t hz64 = static_cast<uint64_t>(entry->max_transfer_khz) * 2000ULL;
                const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 20'000'000ULL));
                uint32_t transferred = 0;
                ok = true;
                while (transferred < length) {
                    const size_t want = std::min<size_t>(CHUNK, length - transferred);
                    const ssize_t got = ::read(fd, buf, want);
                    if (got < 0) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    if (got == 0) break; // Natural EOF
                    if (fpga_.write_block(max_hz, hal::WordSize::Bits32, addr + transferred,
                                          {buf, static_cast<size_t>(got)}) != ESP_OK) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    transferred += static_cast<uint32_t>(got);
                }
                res[1] = transferred;
                heap_caps_free(buf);
            }
        }
    } else if (cmd_id == cmd::FILE_WRITE) {
        const uint32_t addr   = p[1];
        const uint64_t offset = (static_cast<uint64_t>(p[3]) << 32) | p[2];
        const uint32_t length = p[4];
        const uint64_t end    = offset + length;
        res[0] = cmd::FILE_STATUS_OK;
        res[1] = 0;

        if (entry->read_only) {
            res[0] = cmd::FILE_STATUS_ERR_INVALID_FILE;
        } else if ((entry->max_size != 0 && end > entry->max_size) ||
                   (entry->exact_size != 0 && end > entry->exact_size)) {
            res[0] = cmd::FILE_STATUS_ERR_BOUNDS;
        } else if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        } else {
            constexpr size_t CHUNK = 16 * 1024;
            auto* buf = static_cast<uint8_t*>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (!buf) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else {
                const uint64_t hz64 = static_cast<uint64_t>(entry->max_transfer_khz) * 2000ULL;
                const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 10'000'000ULL));
                uint32_t transferred = 0;
                ok = true;
                while (transferred < length) {
                    const size_t want = std::min<size_t>(CHUNK, length - transferred);
                    if (fpga_.read_block(max_hz, hal::WordSize::Bits32, addr + transferred, {buf, want}) != ESP_OK) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    size_t written = 0;
                    while (written < want) {
                        ssize_t w = ::write(fd, buf + written, want - written);
                        if (w <= 0) {
                            res[0] = cmd::FILE_STATUS_ERR_IO;
                            ok = false;
                            break;
                        }
                        written += static_cast<size_t>(w);
                    }
                    if (!ok) break;
                    transferred += static_cast<uint32_t>(want);
                }
                res[1] = transferred;
                heap_caps_free(buf);
            }
        }
    } else if (cmd_id == cmd::FILE_FLUSH) {
        if (::fsync(fd) == 0) {
            res[0] = cmd::FILE_STATUS_OK;
            ok = true;
        } else {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        }
    }

    fpga_.write_block(10'000'000, hal::WordSize::Bits32, reg::CMD_CORE_BASE,
                      {reinterpret_cast<const uint8_t*>(res), sizeof(res)});
    fpga_.write_u32(reg::CTRL_CMD_CORE, ok ? 0b1010u : 0b1011u);
}

void CoreLauncher::set_vblank_irq_enabled(bool enabled) {
    if (vblank_irq_enabled_ == enabled && !running_) return;
    vblank_irq_enabled_ = enabled;
    if (!running_) return;
    const uint32_t mask = reg::irq::BUTTON | reg::irq::CORE_REQUEST
                        | (enabled ? reg::irq::CORE_VBLANK : 0u);
    fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::CORE_VBLANK);
    fpga_.write_u32(reg::CTRL_IRQ_ENABLE, mask);
}

int CoreLauncher::read_core_stall_pct_x10() {
    if (!running_) return -1;
    if (active_sys_ != SystemType::GB && active_sys_ != SystemType::GBC && active_sys_ != SystemType::GBA) {
        return -1;
    }
    uint32_t stalls = 0, cycles = 0;
    if (fpga_.read_u32(0x0000'1000, stalls) != ESP_OK ||
        fpga_.read_u32(0x0000'1004, cycles) != ESP_OK) {
        return -1;
    }
    if (!has_prev_stats_) {
        prev_stat_stalls_ = stalls;
        prev_stat_cycles_ = cycles;
        has_prev_stats_   = true;
        return 0;
    }
    const uint32_t d_stalls = stalls - prev_stat_stalls_;
    const uint32_t d_cycles = cycles - prev_stat_cycles_;
    prev_stat_stalls_ = stalls;
    prev_stat_cycles_ = cycles;
    const uint64_t total = static_cast<uint64_t>(d_stalls) + static_cast<uint64_t>(d_cycles);
    if (total == 0) return 0;
    return static_cast<int>((static_cast<uint64_t>(d_stalls) * 1000ULL) / total);
}

void CoreLauncher::set_pending_cheats(const std::string& rom_path, std::vector<uint16_t> indices) {
    pending_cheat_rom_     = rom_path;
    pending_cheat_indices_ = std::move(indices);
}

bool CoreLauncher::supports_cheats() const {
    if (!running_) return false;
    if (active_is_physical_cart_) {
        if (!active_phys_cart_.valid()) return false;
        return active_sys_ == SystemType::GBA ||
               active_sys_ == SystemType::GB ||
               active_sys_ == SystemType::GBC;
    }
    return CheatEngine::is_system_supported(active_sys_, active_rom_path_);
}

bool CoreLauncher::physical_cart_hook_ready() const {
    if (!active_is_physical_cart_) return true;
    if (active_sys_ == SystemType::GBA) return active_phys_cart_.valid();
    if (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) {
        return active_phys_cart_.valid() && active_gb_phys_hook_.available;
    }
    return false;
}

bool CoreLauncher::active_snes_wram_direct() const {
    return active_sys_ == SystemType::SNES || active_ext_core_id_ == "jeremy.SNES";
}

bool CoreLauncher::active_rom_writes_supported_live() const {
    if (active_is_physical_cart_ && !active_gb_shadow_mode_) return false;
    // danisla/gamebub-snes ("SNES") and danisla/gamebub-nes ("NES") gate SDRAM writes on regRomLoading
    if (active_ext_core_id_ == "SNES" || active_ext_core_id_ == "NES") {
        return false;
    }
    return true;
}

void CoreLauncher::prepare_stream_rom_cheats(SystemType eff_sys,
                                             const std::string& rom_path,
                                             uint32_t rom_sdram_base,
                                             uint32_t rom_size,
                                             uint32_t sav_size,
                                             bool snes_wram_direct,
                                             std::vector<std::pair<uint32_t, uint8_t>>& out_overrides) {
    out_overrides.clear();
    cheats_.load_for_rom(eff_sys, rom_path, rom_sdram_base, rom_size, sav_size,
                         false, nullptr, snes_wram_direct);
    if (pending_cheat_rom_ == rom_path && !pending_cheat_indices_.empty() && cheats_.has_cheats()) {
        const size_t applied = cheats_.apply_enabled_indices(nullptr, pending_cheat_indices_);
        cheats_.collect_enabled_file_patches(out_overrides);
        cheats_.mark_enabled_rom_patches_applied();
        if (applied > 0) {
            ESP_LOGI(TAG, "Prepared %u pre-enabled cheats (%u ROM stream byte overrides)",
                     static_cast<unsigned>(applied), static_cast<unsigned>(out_overrides.size()));
        }
    }
    pending_cheat_rom_.clear();
    pending_cheat_indices_.clear();
}

void CoreLauncher::apply_pending_cheats_before_start(const std::string& rom_path) {
    if (pending_cheat_rom_ == rom_path && !pending_cheat_indices_.empty() && cheats_.has_cheats()) {
        size_t applied = cheats_.apply_enabled_indices(&fpga_, pending_cheat_indices_);
        if (applied > 0) {
            ESP_LOGI(TAG, "Applied %u pre-enabled session cheats before boot", static_cast<unsigned>(applied));
        }
    }
    pending_cheat_rom_.clear();
    pending_cheat_indices_.clear();
}

bool CoreLauncher::reload_cheats_live() {
    if (!running_ || !supports_cheats()) return false;
    hal::FpgaBus* fpga_ptr = (active_rom_writes_supported_live() || active_is_physical_cart_) ? &fpga_ : nullptr;
    cheats_.disable_all(fpga_ptr);

    if (active_is_physical_cart_) {
        if (!active_phys_cart_.valid()) return false;
        const std::string cart_cht = CheatEngine::resolve_physical_cart_cheat_path(active_phys_cart_);
        if (cart_cht.empty()) return false;
        if (active_sys_ == SystemType::GBA) {
            const GbaBiosHookInfo gba_bios_info = CheatEngine::inspect_gba_bios(resolve_system_file("gba.bios.bin"));
            return cheats_.load_for_rom(SystemType::GBA, "", 0x3000'0000u, 0, 0, false,
                                        &gba_bios_info, false, cart_cht);
        }
        if ((active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) && active_gb_phys_hook_.available) {
            if (active_gb_shadow_mode_ && !active_rom_path_.empty()) {
                return cheats_.load_for_rom(active_sys_, active_rom_path_, active_rom_sdram_base_,
                                            active_rom_size_, active_sav_size_,
                                            active_sys_ == SystemType::GBC,
                                            nullptr, false, cart_cht, nullptr);
            }
            return cheats_.load_for_rom(active_sys_, "", 0x3000'0000u, 0, 0, active_gb_phys_hook_.is_cgb,
                                        nullptr, false, cart_cht, &active_gb_phys_hook_);
        }
        return false;
    }

    const SystemType eff = CheatEngine::infer_system(active_sys_, active_rom_path_);
    GbaBiosHookInfo gba_bios_info{};
    if (eff == SystemType::GBA) {
        gba_bios_info = CheatEngine::inspect_gba_bios(resolve_system_file("gba.bios.bin"));
    }
    const bool is_cgb = (active_sys_ == SystemType::GBC);
    return cheats_.load_for_rom(eff, active_rom_path_, active_rom_sdram_base_, active_rom_size_,
                                active_sav_size_, is_cgb,
                                (eff == SystemType::GBA) ? &gba_bios_info : nullptr,
                                active_snes_wram_direct());
}

bool CoreLauncher::toggle_cheat(size_t idx) {
    if (!running_) return false;
    hal::FpgaBus* fpga_ptr = (active_rom_writes_supported_live() || active_is_physical_cart_) ? &fpga_ : nullptr;
    return cheats_.toggle(fpga_ptr, idx);
}

void CoreLauncher::disable_all_cheats() {
    if (!running_) return;
    hal::FpgaBus* fpga_ptr = (active_rom_writes_supported_live() || active_is_physical_cart_) ? &fpga_ : nullptr;
    cheats_.disable_all(fpga_ptr);
}

void CoreLauncher::tick_live_cheats(int32_t merged_gba_keyinput) {
    if (!running_ || !cheats_.has_active_live_ram()) return;
    if (cheats_.system() == SystemType::SNES) {
        cheats_.tick_live_ram(fpga_, merged_gba_keyinput, [this](bool pause) {
            uint32_t req[2] = {cmd::NOTIFY_FOCUS, pause ? 0u : 1u};
            run_cmd(req, {}, 50);
        });
    } else {
        cheats_.tick_live_ram(fpga_, merged_gba_keyinput);
    }
}

void CoreLauncher::poll_core_requests(bool* out_button_activity, uint32_t* out_vblank_count) {
    if (out_button_activity) *out_button_activity = false;
    if (out_vblank_count)    *out_vblank_count    = 0;
    if (!running_) return;

    // Fast path: PIN_IRQ is active-low; skip SPI reads entirely when deasserted
    for (int iter = 0; iter < 16; ++iter) {
        if (gpio_get_level(PIN_IRQ) != 0) break;

        uint32_t pending = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, pending) != ESP_OK || pending == 0) break;

        const uint32_t ack = pending & (reg::irq::BUTTON | reg::irq::CORE_REQUEST | reg::irq::CORE_VBLANK);
        if (ack != 0) {
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, ack);
        }
        if ((pending & reg::irq::BUTTON) && out_button_activity) {
            *out_button_activity = true;
        }
        if ((pending & reg::irq::CORE_VBLANK) && out_vblank_count) {
            (*out_vblank_count)++;
        }
        if (pending & reg::irq::CORE_REQUEST) {
            handle_single_core_request();
        } else {
            break;
        }
    }
}

void CoreLauncher::send_external_setting(const CoreSettingSpec& spec, uint32_t val) {
    uint32_t base = 0;
    if (spec.mask != 0) {
        uint32_t cur = 0;
        if (fpga_.read_u32(spec.address, cur) == ESP_OK) {
            base = cur & spec.mask;
        }
    }
    fpga_.write_u32(spec.address, base | val);
}

std::string CoreLauncher::external_setting_label(size_t idx) const {
    if (idx >= active_ext_settings_.size()) return {};
    return active_ext_settings_[idx].label;
}

bool CoreLauncher::external_setting_is_action(size_t idx) const {
    if (idx >= active_ext_settings_.size()) return false;
    return active_ext_settings_[idx].kind == CoreSettingKind::Action;
}

std::string CoreLauncher::external_setting_value_label(size_t idx) const {
    if (idx >= active_ext_settings_.size() || idx >= active_ext_setting_vals_.size()) return {};
    const auto& spec = active_ext_settings_[idx];
    const uint32_t val = active_ext_setting_vals_[idx].second;
    if (spec.kind == CoreSettingKind::Action) return "[Run]";
    if (spec.kind == CoreSettingKind::Checkbox) return (val != 0) ? "< On >" : "< Off >";
    for (const auto& it : spec.items) {
        if (it.value == val) return std::string("< ") + it.label + " >";
    }
    return spec.items.empty() ? std::string{} : (std::string("< ") + spec.items[0].label + " >");
}

esp_err_t CoreLauncher::adjust_external_setting_live(size_t idx, int delta) {
    if (!running_ || idx >= active_ext_settings_.size() || idx >= active_ext_setting_vals_.size()) {
        return ESP_ERR_INVALID_ARG;
    }
    const auto& spec = active_ext_settings_[idx];
    uint32_t& val    = active_ext_setting_vals_[idx].second;

    if (spec.kind == CoreSettingKind::Action) {
        send_external_setting(spec, spec.checked_value);
        return ESP_OK;
    } else if (spec.kind == CoreSettingKind::Checkbox) {
        val = (val == 0) ? spec.checked_value : 0u;
    } else if (spec.kind == CoreSettingKind::List && !spec.items.empty()) {
        size_t pos = 0;
        for (size_t i = 0; i < spec.items.size(); ++i) {
            if (spec.items[i].value == val) { pos = i; break; }
        }
        const size_t n = spec.items.size();
        const size_t next = (delta < 0) ? ((pos + n - 1) % n) : ((pos + 1) % n);
        val = spec.items[next].value;
    }

    send_external_setting(spec, val);
    if (!active_ext_core_id_.empty()) {
        save_external_core_settings(active_ext_core_id_, active_ext_setting_vals_);
    }
    return ESP_OK;
}

esp_err_t CoreLauncher::pause_game(bool darken_video) {
    if (!running_) return ESP_OK;
    if (imu_) {
        if (active_has_accel_) imu_->enable_accel(false);
        if (active_has_gyro_)  imu_->enable_gyro(false);
    }
    // Pause via focus loss (freezes core.io.enable WITHOUT asserting core.reset,
    // unlike CORE_HALT which resets CPU/RAM and wipes unsaved progress!)
    fpga_.write_u32(reg::CTRL_FOCUS, 0);
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, darken_video ? 1u : 0u);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 0};
    return run_cmd(focus_req, {}, 500);
}

esp_err_t CoreLauncher::resume_game() {
    if (!running_) return ESP_OK;
    clear_overlay_fast();
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    esp_err_t err = run_cmd(focus_req, {}, 500);
    if (imu_) {
        if (active_has_accel_) imu_->enable_accel(true);
        if (active_has_gyro_)  imu_->enable_gyro(true);
    }
    return err;
}

esp_err_t CoreLauncher::restart_core() {
    if (!running_) return ESP_OK;
    ESP_LOGI(TAG, "Restarting active core in-place");
    clear_overlay_fast();
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);
    fpga_.write_u32(reg::CTRL_FOCUS, 0);
    uint32_t unfocus_req[2] = {cmd::NOTIFY_FOCUS, 0};
    run_cmd(unfocus_req, {}, 500);

    uint32_t halt_req[1] = {cmd::CORE_HALT};
    esp_err_t err = run_cmd(halt_req, {}, 500);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(5));

    // Re-apply cartridge config, RTC, and any active session cheats while core is held in reset
    apply_active_cart_cfg_and_rtc(/*init_rtc=*/active_sys_ == SystemType::GBA);

    bool already_running = false;
    if (active_is_physical_cart_ && !active_gb_shadow_mode_ &&
        (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) &&
        active_gb_phys_hook_.available && active_gb_phys_low_.size() == 0x900u) {
        if (boot_physical_gb_with_bios_hook(active_gb_phys_low_.data(), active_gb_phys_hook_.is_cgb)) {
            already_running = true;
        }
    }

    if (active_rom_writes_supported_live() || active_is_physical_cart_) {
        cheats_.reapply_hardware_cheats(fpga_);
    }
    has_prev_stats_ = false;

    if (!already_running) {
        uint32_t run_req[1] = {cmd::CORE_RUN};
        err = run_cmd(run_req, {}, 500);
        if (err != ESP_OK) return err;
    }

    fpga_.write_u32(reg::CTRL_VIBRATE, 1);
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    err = run_cmd(focus_req, {}, 500);
    if (imu_) {
        if (active_has_accel_) imu_->enable_accel(true);
        if (active_has_gyro_)  imu_->enable_gyro(true);
    }
    return err;
}

esp_err_t CoreLauncher::apply_color_profile_live(int profile_idx) {
    if (!running_ || !supports_color_correction()) return ESP_ERR_NOT_SUPPORTED;
    const int clamped = std::clamp(profile_idx, 0, 5);
    active_color_profile_ = clamped;
    return write_color_correction(0x5000'0000, clamped);
}

esp_err_t CoreLauncher::apply_dmg_palette_live(int palette_idx) {
    if (!running_ || !supports_dmg_palette()) return ESP_ERR_NOT_SUPPORTED;
    const int clamped = std::clamp(palette_idx, 0, 2);
    dmg_palette_ = clamped;
    return write_dmg_palette(clamped);
}

esp_err_t CoreLauncher::apply_gba_gbp_live(bool enabled) {
    if (!running_ || !supports_gba_gbp()) return ESP_ERR_NOT_SUPPORTED;
    gba_gbp_ = enabled;
    return fpga_.write_u32(0x0000'0008, gba_gbp_ ? 1u : 0u);
}

esp_err_t CoreLauncher::set_active_rtc_override(RtcOverride mode) {
    if (!running_ || !supports_rtc_override()) return ESP_ERR_NOT_SUPPORTED;
    const bool prev_has_rtc = active_has_rtc_;
    active_rtc_override_ = mode;
    overrides_.set_rtc(active_rom_path_, mode);
    active_has_rtc_ = (mode == RtcOverride::ForceOn)  ? true
                    : (mode == RtcOverride::ForceOff) ? false
                    : active_default_rtc_;
    apply_active_cart_cfg_and_rtc(/*init_rtc=*/active_has_rtc_ && !prev_has_rtc);
    ESP_LOGI(TAG, "RTC override for %s -> %s (effective=%d)",
             active_rom_path_.c_str(),
             RomOverrides::rtc_label(mode, active_default_rtc_),
             active_has_rtc_ ? 1 : 0);
    return ESP_OK;
}

} // namespace gamebub::core

