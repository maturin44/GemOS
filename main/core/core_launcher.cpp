#include "core/core_launcher.hpp"
#include "core/cart_crc_probes.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"
#include "hal/sdcard.hpp"
#include "ui/i18n.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>
#include <vector>
#include <dirent.h>
#include <fcntl.h>
#include <ff.h>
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

// Defined in main.cpp: records a phase + heap snapshot in RTC memory that survives panic resets.
void gemos_set_crash_crumb(const char* phase);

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

// Returns the disc image's file stem with any " (Disc <digit>...)" tag removed (case-insensitive),
// e.g. "Game (USA) (Disc 2)" -> "Game (USA)". Stems without a disc tag are returned unchanged.
static std::string strip_disc_tag(const std::string& stem) {
    static constexpr char kTag[] = " (disc ";
    constexpr size_t kTagLen = sizeof(kTag) - 1;
    for (size_t at = 0; at + kTagLen < stem.size(); ++at) {
        bool match = true;
        for (size_t k = 0; k < kTagLen; ++k) {
            const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(stem[at + k])));
            if (c != kTag[k]) { match = false; break; }
        }
        if (!match || !std::isdigit(static_cast<unsigned char>(stem[at + kTagLen]))) continue;
        const size_t close = stem.find(')', at + kTagLen);
        if (close == std::string::npos) break;
        return stem.substr(0, at) + stem.substr(close + 1);
    }
    return stem;
}

static void split_dir_stem(const std::string& path, std::string& out_dir, std::string& out_stem) {
    const size_t slash = path.find_last_of('/');
    out_dir = (slash == std::string::npos) ? std::string() : path.substr(0, slash + 1);
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    out_stem = (dot == std::string::npos) ? base : base.substr(0, dot);
}

// Game-level dependent file path for a disc image: "<dir>/<stem without disc tag><ext>"
static std::string make_disc_game_path(const std::string& disc_path, const char* new_ext) {
    std::string dir, stem;
    split_dir_stem(disc_path, dir, stem);
    return dir + strip_disc_tag(stem) + new_ext;
}

static std::string lower_ascii_copy(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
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

CoreLauncher::~CoreLauncher() {
    close_on_demand_file();
    free_od_dma_buf();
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

    ESP_LOGD(TAG, "Display mode: %s (docked=%d builtin=%d)",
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

    // [GHogan42] Keep HDMI neutral D65 and re-apply Rev 4 LCD white-point fix when switching displays
    const bool uses_matrix_wp = (gh_color_fix_ != 0) && (gh_fpga_support_ != 1 || gh_color_fix_ == 4);
    if (running_ && uses_matrix_wp &&
        (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC || active_sys_ == SystemType::GBA)) {
        write_color_correction(0x5000'0000, active_color_profile_);
    }
}

esp_err_t CoreLauncher::reprogram_with_lcd_guard_impl(const std::function<esp_err_t()>& prog_fn,
                                                      bool is_boot_core, uint32_t sysclk_hz,
                                                      bool defer_backlight) {
    if (crt_boot_active_ || pcm_boot_active_) {
        if (crt_boot_active_) fpga_.write_u32(reg::crt_audio::CTRL, 0u);
        if (pcm_boot_active_) fpga_.write_u32(reg::pcm_audio::CTRL, reg::pcm_audio::CTRL_CLEAR);
        vTaskDelay(pdMS_TO_TICKS(25));
        if (dac_) dac_->set_power_down(0, true);
    }
    crt_boot_active_ = false;
    pcm_boot_active_ = false;
    gh_fpga_support_ = -1;
    gh_matrix_wp_active_ = false;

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

    esp_err_t err = prog_fn();
    if (err != ESP_OK) {
        return err;
    }

    fpga_.set_system_clock_hz(sysclk_hz);
    apply_dock_fpga_reg();
    fpga_.write_u32(reg::CTRL_IRQ_ENABLE, reg::irq::BUTTON);
    if (is_boot_core) {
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

esp_err_t CoreLauncher::reprogram_with_lcd_guard(const std::string& bit_path, uint32_t sysclk_hz,
                                                 bool defer_backlight) {
    const bool is_boot = (bit_path.find("boot.bit") != std::string::npos);
    return reprogram_with_lcd_guard_impl(
        [&]() { return fpga_.program_from_file(bit_path.c_str()); },
        is_boot, sysclk_hz, defer_backlight);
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
    free_od_dma_buf();
    on_demand_files_.clear();
    active_ext_core_id_.clear();
    active_ext_files_.clear();
    active_ext_dir_.clear();
    active_disc_idx_ = -1;
    active_disc_path_.clear();
    active_ext_settings_.clear();
    active_ext_setting_vals_.clear();
    active_ext_file_paths_.clear();
    active_ext_writable_slots_.clear();
    gpio_set_level(PIN_CART_POWER, 0);

    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    active_has_rumble_ = false;
    active_default_rtc_ = false;
    active_rtc_override_ = RtcOverride::Auto;
    active_cart_cfg_base_ = 0;
    active_is_physical_cart_ = false;
    active_gb_cart_shadow_ = false;
    active_phys_cart_ = {};
    active_rom_path_.clear();
    active_rom_title_.clear();
    active_rom_size_ = 0;
    active_rom_sdram_base_ = 0x3000'0000;
    vblank_irq_enabled_ = false;
    has_prev_stats_ = false;
    clear_cheats_state();
    running_ = false;
    active_sys_ = SystemType::Unknown;
    gb_unpaused_run_us_      = 0;
    gb_run_segment_start_us_ = 0;

    auto probe_boot_audio = [&]() -> bool {
        uint32_t crt_magic = 0;
        uint32_t pcm_magic = 0;
        if (fpga_.read_u32(reg::crt_audio::MAGIC, crt_magic) == ESP_OK &&
            crt_magic == reg::crt_audio::MAGIC_EXPECTED) {
            crt_boot_active_ = true;
            ++crt_boot_gen_;
            fpga_.write_u32(reg::crt_audio::VOL, reg::crt_audio::DEFAULT_VOL);
            fpga_.write_u32(reg::crt_audio::CTRL, 0u);
        }
        if (fpga_.read_u32(reg::pcm_audio::MAGIC, pcm_magic) == ESP_OK &&
            pcm_magic == reg::pcm_audio::MAGIC_EXPECTED) {
            pcm_boot_active_ = true;
            fpga_.write_u32(reg::pcm_audio::CTRL,
                            reg::pcm_audio::CTRL_CLEAR | (0xFFu << reg::pcm_audio::VOL_SHIFT));
        }
        if (crt_boot_active_ || pcm_boot_active_) {
            ESP_LOGI(TAG, "Boot bitstream audio ready (CRT1=%d, PCM1=%d)",
                     crt_boot_active_ ? 1 : 0, pcm_boot_active_ ? 1 : 0);
            return true;
        }
        return false;
    };

    // Load main launcher bitstream (unified Vivado CRT1+PCM1 boot.bit.hs from /sdcard/system or /system)
    const std::string boot_path = resolve_system_file("boot.bit.hs");
    esp_err_t err = reprogram_with_lcd_guard(boot_path, 8 * 1024 * 1024, false);
    if (err == ESP_OK) {
        sync_hw_sysclk_and_runtime_info();
        if (probe_boot_audio()) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "%s lacks CRT1/PCM1 audio; falling back to internal /system/boot.bit.hs", boot_path.c_str());
    }

    // Fallback to internal flash /system/boot.bit.hs (e.g. if a stale stock boot.bit.hs is on /sdcard/system/)
    static constexpr const char* kInternalBoot = "/system/boot.bit.hs";
    if (boot_path != kInternalBoot) {
        esp_err_t fb_err = reprogram_with_lcd_guard(kInternalBoot, 8 * 1024 * 1024, false);
        if (fb_err == ESP_OK) {
            sync_hw_sysclk_and_runtime_info();
            probe_boot_audio();
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Internal %s fallback failed (%s)", kInternalBoot, esp_err_to_name(fb_err));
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

esp_err_t CoreLauncher::poll_status(uint32_t expected, uint32_t timeout_ms, bool service_core_requests) {
    const int64_t t_start = esp_timer_get_time();
    int64_t t0 = t_start;
    const int64_t max_wall_us = std::max<int64_t>(static_cast<int64_t>(timeout_ms) * 1000LL, 60'000'000LL);
    uint32_t last_st = 0xFFFFFFFFu;
    while ((esp_timer_get_time() - t0) <= static_cast<int64_t>(timeout_ms) * 1000LL &&
           (esp_timer_get_time() - t_start) <= max_wall_us) {
        // Service CORE_REQUESTs unconditionally while waiting for SETUP_COMPLETE -> CORE_HALT
        // so cores probing optional/unmounted on-demand slots get clean responses instead of stalling.
        if (service_core_requests) {
            bool serviced = false;
            if (gpio_get_level(PIN_IRQ) == 0) {
                uint32_t pending = 0;
                if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, pending) == ESP_OK &&
                    (pending & reg::irq::CORE_REQUEST)) {
                    fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::CORE_REQUEST);
                    serviced = handle_single_core_request();
                }
            }
            if (!serviced && !on_demand_files_.empty() && handle_single_core_request()) {
                fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::CORE_REQUEST);
                serviced = true;
            }
            if (serviced) {
                t0 = esp_timer_get_time(); // Active core I/O resets inactivity deadline
                continue;
            }
        }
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
    // Clear stale non-CORE_REQUEST IRQ latches and enable core IRQs before completing setup.
    // Never clear reg::irq::CORE_REQUEST here: HandheldTop latches coreRequest strictly on
    // the rising edge of coreCommandCore.request, so clearing it would drop any request that
    // was already asserted before SETUP_COMPLETE (matching stock CoreManager::finish_loading).
    const uint32_t irq_mask = reg::irq::BUTTON | reg::irq::CORE_REQUEST
                            | (vblank_irq_enabled_ ? reg::irq::CORE_VBLANK : 0u);
    fpga_.write_u32(reg::CTRL_IRQ_PENDING,
                    reg::irq::BUTTON | reg::irq::CORE_VBLANK | reg::irq::SPI_RESP_UNDERFLOW);
    fpga_.write_u32(reg::CTRL_IRQ_ENABLE, irq_mask);
    ra_read_hz_           = (fpga_.system_clock_hz() <= 10'000'000u) ? 4'000'000u : 10'000'000u;
    ra_underflow_cleared_ = true;
    has_prev_stats_ = false;

    esp_err_t err = ESP_OK;
    if (!already_running) {
        uint32_t setup_done[1] = {cmd::SETUP_COMPLETE};
        err = run_cmd(setup_done, {}, setup_timeout_ms);
        if (err != ESP_OK) return err;
        if ((err = poll_status(cmd::STATUS_CORE_HALT, setup_timeout_ms, /*service_core_requests=*/true)) != ESP_OK) return err;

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
    apply_gh_display(); // [GHogan42] display tuning (no-op on stock bitstreams)

    if (!already_running) {
        uint32_t run_req[1] = {cmd::CORE_RUN};
        if ((err = run_cmd(run_req, {}, 500)) != ESP_OK) return err;
    }
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    if ((err = run_cmd(focus_req, {}, 500)) != ESP_OK) return err;

    // Drain any immediate boot-time on-demand requests (e.g. CD-ROM TOC / .cue reads)
    // before launch_external_core() writes settings to SD or returns to the main loop.
    if (!on_demand_files_.empty()) {
        for (int i = 0; i < 8; ++i) {
            if (!handle_single_core_request()) break;
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::CORE_REQUEST);
        }
    }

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

// Per-core/per-file QSPI upload speed that actually worked, learned automatically when the
// default (files.json max_transfer_speed, or 10 MHz) outpaced the core's memory bus.
// Stored directly on SD (no permanent internal-SRAM cache); delete the file to reset.
static constexpr const char* kXferSpeedFile    = "/sdcard/.gemos/xfer_speed.txt";
static constexpr size_t      kXferSpeedMaxEnt  = 32;

static uint32_t learned_xfer_speed(const std::string& key) {
    ScopedFile f(std::fopen(kXferSpeedFile, "r"));
    if (!f) return 0;
    char k[96];
    unsigned hz = 0;
    while (std::fscanf(f.get(), "%95s %u", k, &hz) == 2) {
        if (key == k && hz >= 500'000u) return hal::FpgaBus::quantize_clock_hz(hz);
    }
    return 0;
}

static void remember_xfer_speed(const std::string& key, uint32_t hz) {
    const uint32_t qhz = hal::FpgaBus::quantize_clock_hz(hz);
    std::vector<std::pair<std::string, uint32_t>> entries;
    bool found = false;
    if (ScopedFile f(std::fopen(kXferSpeedFile, "r")); f) {
        char k[96];
        unsigned old_hz = 0;
        while (entries.size() < kXferSpeedMaxEnt && std::fscanf(f.get(), "%95s %u", k, &old_hz) == 2) {
            if (old_hz < 500'000u) continue;
            if (key == k) {
                if (hal::FpgaBus::quantize_clock_hz(old_hz) == qhz) return; // unchanged
                entries.emplace_back(key, qhz);
                found = true;
            } else {
                entries.emplace_back(k, hal::FpgaBus::quantize_clock_hz(old_hz));
            }
        }
    }
    if (!found) {
        if (entries.size() >= kXferSpeedMaxEnt) entries.erase(entries.begin());
        entries.emplace_back(key, qhz);
    }
    ::mkdir("/sdcard/.gemos", 0777);
    const std::string tmp = std::string(kXferSpeedFile) + ".tmp";
    bool ok = false;
    if (ScopedFile out(std::fopen(tmp.c_str(), "w")); out) {
        ok = true;
        for (const auto& e : entries) {
            if (std::fprintf(out.get(), "%s %u\n", e.first.c_str(), static_cast<unsigned>(e.second)) < 0) {
                ok = false;
                break;
            }
        }
        if (ok && std::fflush(out.get()) != 0) ok = false;
    }
    if (ok) {
        std::remove(kXferSpeedFile);
        if (std::rename(tmp.c_str(), kXferSpeedFile) != 0) std::remove(tmp.c_str());
    } else {
        std::remove(tmp.c_str());
    }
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

    // External cores only: start from the speed that worked last time for this core + file slot.
    const std::string speed_key = active_ext_core_id_.empty()
                                      ? std::string()
                                      : (active_ext_core_id_ + "/" + std::to_string(file_id));
    const uint32_t requested_hz = hal::FpgaBus::quantize_clock_hz(max_hz);
    uint32_t cur_hz = requested_hz;
    if (!speed_key.empty()) {
        const uint32_t learned = learned_xfer_speed(speed_key);
        if (learned != 0 && learned < cur_hz) {
            ESP_LOGI(TAG, "File %u: using learned upload speed %lu Hz for %s (default %lu Hz)",
                     file_id, static_cast<unsigned long>(learned), speed_key.c_str(),
                     static_cast<unsigned long>(requested_hz));
            cur_hz = learned;
        }
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (attempt > 0) {
            const uint32_t next_hz = hal::FpgaBus::next_slower_hz(cur_hz);
            if (next_hz == 0) break;
            if (::lseek(fd.fd, 0, SEEK_SET) < 0) return ESP_FAIL;
            cur_hz = next_hz;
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
        size_t used_chunk_sz = 0;

        // For large files (>= 128 KiB), overlap Core 0 SDMMC reads with Core 1 QSPI writes
        // via a double-buffered ping-pong DMA pipeline (matching stock background_io).
        // External cores follow stock Game Bub firmware (core/files.rs): only files >= 512 KiB use
        // the overlapped SD-read pipeline. Smaller files are read and then written strictly in
        // sequence, so SD DMA never competes with the QSPI transfer to a core's slow memory bus.
        const uint32_t async_min_bytes = active_ext_core_id_.empty() ? 128u * 1024u : 512u * 1024u;
        if (expected_total >= async_min_bytes) {
            const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
            size_t chunk_sz = (largest >= 96 * 1024) ? (32 * 1024) : (16 * 1024);

            AsyncReadState ast{};
            ast.fd        = fd.fd;
            ast.max_bytes = max_bytes;
            // Step the ping-pong chunk size down (32 -> 16 -> 8 KiB) until both buffers fit so a
            // fragmented internal heap degrades gracefully instead of dropping to the sync path.
            AllocProbeScope probe_quiet;
            for (; chunk_sz >= 8 * 1024; chunk_sz /= 2) {
                ast.chunk_sz = chunk_sz;
                ast.buf[0]   = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                ast.buf[1]   = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                if (ast.buf[0] && ast.buf[1]) break;
                heap_caps_free(ast.buf[0]);
                heap_caps_free(ast.buf[1]);
                ast.buf[0] = ast.buf[1] = nullptr;
            }
            if (ast.buf[0] && ast.buf[1]) {
                used_chunk_sz = ast.chunk_sz;
            } else {
                ESP_LOGW(TAG, "Async ROM buffers unavailable (largest DMA block=%u B); using sync path",
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)));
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
                        const size_t word_align = (ws == hal::WordSize::Bits64) ? 8u
                                                : (ws == hal::WordSize::Bits32) ? 4u
                                                : (ws == hal::WordSize::Bits16) ? 2u : 1u;
                        int slot = 0;
                        while (true) {
                            xSemaphoreTake(ast.full_sem[slot], portMAX_DELAY);
                            if (ast.io_err[slot]) { err = ESP_FAIL; break; }
                            size_t n = ast.filled_len[slot];
                            if (n == 0 || ast.eof[slot]) break;

                            apply_overrides(ast.buf[slot], total, n);
                            size_t tx_n = n;
                            if (word_align > 1u && (tx_n & (word_align - 1u)) != 0u) {
                                const size_t pad = word_align - (tx_n & (word_align - 1u));
                                std::memset(ast.buf[slot] + tx_n, 0, pad);
                                tx_n += pad;
                            }
                            err = fpga_.write_block(cur_hz, ws, addr + total, {ast.buf[slot], tx_n});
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
            uint8_t* buf = nullptr;
            AllocProbeScope probe_quiet;
            for (size_t try_sz : {chunk_sz, size_t{16 * 1024}, size_t{8 * 1024}, size_t{4 * 1024}}) {
                if (try_sz > chunk_sz) continue;
                buf = static_cast<uint8_t*>(heap_caps_malloc(try_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                if (buf) {
                    chunk_sz = try_sz;
                    break;
                }
            }
            if (!buf) {
                ESP_LOGE(TAG, "No DMA buffer for file %u (free=%u, largest=%u)", file_id,
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)));
                return ESP_ERR_NO_MEM;
            }
            used_chunk_sz = chunk_sz;

            const size_t word_align = (ws == hal::WordSize::Bits64) ? 8u
                                    : (ws == hal::WordSize::Bits32) ? 4u
                                    : (ws == hal::WordSize::Bits16) ? 2u : 1u;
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
                size_t tx_n = got;
                if (word_align > 1u && (tx_n & (word_align - 1u)) != 0u) {
                    const size_t pad = word_align - (tx_n & (word_align - 1u));
                    std::memset(buf + tx_n, 0, pad);
                    tx_n += pad;
                }
                err = fpga_.write_block(cur_hz, ws, addr + total, {buf, tx_n});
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

        // Check for dropped SPI requests BEFORE FILE_WRITE_END: cores that validate the stream
        // (e.g. CRC/size) reject END after an overflow, which would otherwise abort without a retry.
        uint32_t irq_pending = 0;
        const bool overflowed = fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
                                (irq_pending & reg::irq::SPI_REQ_OVERFLOW);
        if (overflowed) {
            ESP_LOGE(TAG, "FPGA SPI request FIFO overflow on file %u @ %lu Hz (IRQ=0x%08lX)",
                     file_id, static_cast<unsigned long>(cur_hz), static_cast<unsigned long>(irq_pending));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
            if (hal::FpgaBus::next_slower_hz(cur_hz) != 0) continue;
            return ESP_FAIL;
        }

        uint32_t end_req[4] = {cmd::FILE_WRITE_END, file_id, total, 0};
        err = run_cmd(end_req, {}, 1000);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "File %u END rejected after %lu B @ %lu Hz (attempt %d, IRQ=0x%08lX, %s, %u KiB chunks)",
                     file_id, static_cast<unsigned long>(total), static_cast<unsigned long>(cur_hz),
                     attempt, static_cast<unsigned long>(irq_pending), used_async ? "async" : "sync",
                     static_cast<unsigned>(used_chunk_sz / 1024));
            if (hal::FpgaBus::next_slower_hz(cur_hz) != 0) continue;
            return err;
        }

        if (!speed_key.empty() && cur_hz < requested_hz) {
            remember_xfer_speed(speed_key, cur_hz);
        }
        if (out_size) *out_size = total;
        const int64_t ms = std::max<int64_t>(1, (esp_timer_get_time() - t_start) / 1000);
        const float mbps = (static_cast<float>(total) / (1024.0f * 1024.0f)) / (static_cast<float>(ms) / 1000.0f);
        ESP_LOGI(TAG, "Loaded file %u (%lu bytes) from %s in %lld ms (%.1f MB/s%s, %u KiB chunks)",
                 file_id, static_cast<unsigned long>(total), path.c_str(),
                 static_cast<long long>(ms), mbps, used_async ? ", async" : "",
                 static_cast<unsigned>(used_chunk_sz / 1024));
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t CoreLauncher::clear_file_slot(uint16_t file_id, uint32_t addr, uint32_t len,
                                        uint32_t max_hz, hal::WordSize ws) {
    size_t chunk_sz = 8 * 1024;
    uint8_t* buf = nullptr;
    {
        AllocProbeScope probe_quiet;
        for (size_t try_sz : {size_t{8 * 1024}, size_t{4 * 1024}, size_t{2 * 1024}}) {
            buf = static_cast<uint8_t*>(heap_caps_malloc(try_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (buf) {
                chunk_sz = try_sz;
                break;
            }
        }
    }
    if (!buf) return ESP_ERR_NO_MEM;
    std::memset(buf, 0xFF, chunk_sz);
    const size_t CHUNK = chunk_sz;

    const size_t word_align = (ws == hal::WordSize::Bits64) ? 8u
                            : (ws == hal::WordSize::Bits32) ? 4u
                            : (ws == hal::WordSize::Bits16) ? 2u : 1u;
    uint32_t cur_hz = hal::FpgaBus::quantize_clock_hz(max_hz);
    esp_err_t final_err = ESP_FAIL;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (attempt > 0) {
            const uint32_t next_hz = hal::FpgaBus::next_slower_hz(cur_hz);
            if (next_hz == 0) break;
            cur_hz = next_hz;
        }
        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW | reg::irq::SPI_RESP_UNDERFLOW);

        uint32_t start_req[2] = {cmd::FILE_WRITE_START, file_id};
        esp_err_t err = run_cmd(start_req, {}, 1000);
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t pos = 0;
        uint32_t next_yield = 1024u * 1024u;
        while (pos < len) {
            size_t n = std::min<size_t>(CHUNK, len - pos);
            size_t tx_n = n;
            if (word_align > 1u && (tx_n & (word_align - 1u)) != 0u) {
                tx_n = (tx_n + word_align - 1u) & ~(word_align - 1u);
            }
            err = fpga_.write_block(cur_hz, ws, addr + pos, {buf, tx_n});
            if (err != ESP_OK) break;
            pos += static_cast<uint32_t>(n);
            if (pos >= next_yield) {
                next_yield += 1024u * 1024u;
                vTaskDelay(1);
            }
        }
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t irq_pending = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
            (irq_pending & reg::irq::SPI_REQ_OVERFLOW)) {
            ESP_LOGE(TAG, "FPGA SPI FIFO overflow clearing slot %u @ %lu Hz",
                     file_id, static_cast<unsigned long>(cur_hz));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
            final_err = ESP_FAIL;
            if (hal::FpgaBus::next_slower_hz(cur_hz) != 0) continue;
            break;
        }

        uint32_t end_req[4] = {cmd::FILE_WRITE_END, file_id, len, 0};
        err = run_cmd(end_req, {}, 1000);
        if (err != ESP_OK) {
            final_err = err;
            if (hal::FpgaBus::next_slower_hz(cur_hz) != 0) continue;
            break;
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
    ra_read_hz_           = (fpga_.system_clock_hz() <= 10'000'000u) ? 4'000'000u : 10'000'000u;
    ra_underflow_cleared_ = false;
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

static bool verify_cart_switch_stable(bool expect_gb) {
    // Rev 4.1 hardware interlock routes VGB = +5V when PIN_CART_SWITCH==1 (GB/GBC)
    // and VGB = +3.3V when PIN_CART_SWITCH==0 (GBA). Debounce 3x across 6 ms before
    // energizing PIN_CART_POWER so a half-seated or bouncing cartridge is never powered.
    const int want = expect_gb ? 1 : 0;
    for (int i = 0; i < 3; ++i) {
        if (gpio_get_level(PIN_CART_SWITCH) != want) {
            return false;
        }
        if (i < 2) vTaskDelay(pdMS_TO_TICKS(2));
    }
    return true;
}

static void cart_power_off_and_discharge(uint32_t settle_ms = 100) {
    gpio_set_level(PIN_CART_POWER, 0);
    if (settle_ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(settle_ms));
    }
}

static bool is_flashcart_menu_header(const std::string& title, const std::string& code) {
    std::string up = title + " " + code;
    for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (up.find("EVERDRIVE") != std::string::npos ||
        up.find("KRIKZZ") != std::string::npos ||
        up.find("EZ-FLASH") != std::string::npos ||
        up.find("EZFLASH") != std::string::npos ||
        up.find("EDGB") != std::string::npos ||
        up.find("EZJR") != std::string::npos ||
        up.find("SUPERFW") != std::string::npos ||
        up.find("GBALDR") != std::string::npos ||
        up.find("GBA FLASHCART") != std::string::npos) {
        return true;
    }
    return title.empty() && code.empty();
}

void CoreLauncher::cleanup_ephemeral_cart_shadow() {
    // Clean up any leftover temporary shadow files from earlier beta builds
    std::remove("/sdcard/.gemos/_cart_shadow.gb");
    std::remove("/sdcard/.gemos/_cart_shadow.sav");
    std::remove("/sdcard/.gemos/_cart_shadow.sav.tmp");
}

bool CoreLauncher::read_physical_gba_cart(uint8_t out_hdr[192], PhysicalCartInfo& out_cart, GbaCartScanMode mode,
                                          bool* out_cart_present) {
    out_cart = {};
    if (out_cart_present) *out_cart_present = false;
    if (!out_hdr) return false;
    std::memset(out_hdr, 0, 192);

    struct GbaMailbox {
        uint32_t magic;
        uint32_t rom_size;
        uint32_t bytes_done;
        uint32_t crc32_primary;
        uint32_t crc32_trimmed;
        uint32_t trimmed_size;
        uint32_t cmd; // 0 = header-only, 1 = CRC32 + MD5, 2 = fast MD5-only
        uint32_t md5_primary[4];
        uint32_t md5_trimmed[4];
    };

    const bool do_scan = (mode != GbaCartScanMode::HeaderOnly);

    constexpr size_t kProbeBytes = sizeof(cart_probes::kGbaCartCrcProbe);
    constexpr size_t kEwramClear = 192u + sizeof(GbaMailbox);
    constexpr size_t kDmaSz      = (kProbeBytes > kEwramClear) ? kProbeBytes : kEwramClear;
    auto* dma = static_cast<uint8_t*>(
        heap_caps_calloc(kDmaSz, 1, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma) return false;

    // 1. Clear EWRAM header + mailbox area and set requested probe mode
    GbaMailbox init_mb{};
    init_mb.cmd = static_cast<uint32_t>(mode);
    std::memcpy(dma + 192u, &init_mb, sizeof(init_mb));
    fpga_.write_block(10'000'000, hal::WordSize::Bits16, 0x4004'0000u, {dma, kEwramClear});

    // 2. Upload ARM7TDMI header / hash probe into GBA BIOS BRAM (FPGA 0x1000_0000)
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
    bool scan_ok  = false;
    bool bad_hdr  = false;
    int  last_pct = -1;
    int64_t last_prog_us = 0;
    uint32_t last_bytes_done = 0;
    int64_t  last_advance_us = esp_timer_get_time();

    if (run_cmd(setup_req, {}, 500) == ESP_OK &&
        run_cmd(run_req, {}, 500) == ESP_OK &&
        run_cmd(focus_on, {}, 500) == ESP_OK) {
        const int64_t start_us = esp_timer_get_time();
        const int64_t deadline = start_us + (do_scan ? 60'000'000LL : 1'500'000LL);
        last_advance_us = start_us;
        while (esp_timer_get_time() < deadline) {
            if (fpga_.read_block(4'000'000, hal::WordSize::Bits16, 0x4004'00C0u,
                                 {dma, sizeof(GbaMailbox)}) == ESP_OK) {
                std::memcpy(&mb, dma, sizeof(GbaMailbox));
                if (mb.magic == 0x5A5AA5A5u) {
                    scan_ok = true;
                    break;
                }
                if (mb.magic == 0xDEAD0001u) {
                    bad_hdr = true;
                    break;
                }
                const int64_t now = esp_timer_get_time();
                if (mb.bytes_done != last_bytes_done) {
                    last_bytes_done = mb.bytes_done;
                    last_advance_us = now;
                } else if (do_scan && (now - last_advance_us) > 6'000'000LL) {
                    ESP_LOGW(TAG, "Physical GBA cart scan stalled at %lu/%lu B",
                             static_cast<unsigned long>(mb.bytes_done),
                             static_cast<unsigned long>(mb.rom_size));
                    break;
                }
                if (progress_cb_ && mb.magic == 0x5A5AA501u && mb.rom_size > 0) {
                    const uint8_t pct = static_cast<uint8_t>(
                        std::min<uint32_t>(100u, (mb.bytes_done * 100u) / mb.rom_size));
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

    if (progress_cb_ && scan_ok && last_pct >= 0 && last_pct < 100) {
        progress_cb_(100, true);
    }

    // 4. Always halt & reset GBA core cleanly before reading EWRAM and loading real BIOS
    run_cmd(focus_off, {}, 500);
    run_cmd(halt_req, {}, 500);
    vTaskDelay(pdMS_TO_TICKS(2));

    bool valid = false;
    bool cart_present = false;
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
        // Detect whether a real cartridge or flashcart is driving the bus (vs empty/open-bus slot)
        bool all_zero = true, all_ff = true, open_bus = true;
        for (int i = 0; i < 64; ++i) {
            if (out_hdr[i] != 0x00u) all_zero = false;
            if (out_hdr[i] != 0xFFu) all_ff   = false;
        }
        for (int i = 0; i < 16; ++i) {
            const uint16_t hw = static_cast<uint16_t>(out_hdr[i * 2] | (out_hdr[i * 2 + 1] << 8));
            if (hw != static_cast<uint16_t>(i)) {
                open_bus = false;
                break;
            }
        }
        cart_present = (!all_zero && !all_ff && !open_bus);
        if (!bad_hdr && out_hdr[0xB2] == 0x96u) {
            uint8_t chk = 0;
            for (int i = 0xA0; i <= 0xBC; ++i) {
                chk = static_cast<uint8_t>(chk - out_hdr[i]);
            }
            chk = static_cast<uint8_t>(chk - 0x19u);
            if (chk == out_hdr[0xBD]) {
                valid = true;
                cart_present = true;
            }
        }
        break;
    }

    // 5. Restore EWRAM 0x0200_0000..0x0200_00FB to zero before real boot
    std::memset(dma, 0, kEwramClear);
    fpga_.write_block(10'000'000, hal::WordSize::Bits16, 0x4004'0000u, {dma, kEwramClear});
    heap_caps_free(dma);

    if (out_cart_present) *out_cart_present = cart_present;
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
    // Flashcart OS / homebrew ROMs can have a valid 0x96/checksum header with blank title & code.
    if (out_cart.title.empty() && out_cart.code.empty()) {
        out_cart.title = "GBA Flashcart";
    }

    auto format_md5_words = [](const uint32_t w[4]) -> std::string {
        uint8_t bytes[16]{};
        std::memcpy(bytes, w, 16);
        char hex[33]{};
        for (int i = 0; i < 16; ++i) {
            std::snprintf(hex + i * 2, 3, "%02x", static_cast<unsigned>(bytes[i]));
        }
        return std::string(hex);
    };

    if (scan_ok && do_scan && mb.rom_size > 0) {
        out_cart.rom_size = mb.rom_size;
        out_cart.ra_md5   = format_md5_words(mb.md5_primary);
        if (mb.trimmed_size > 0) {
            out_cart.ra_md5_fallback = format_md5_words(mb.md5_trimmed);
        }
        if (mode == GbaCartScanMode::FullCrcAndMd5) {
            out_cart.crc32     = mb.crc32_primary;
            out_cart.has_crc32 = true;
            if (mb.trimmed_size > 0) {
                out_cart.crc32_fallback     = mb.crc32_trimmed;
                out_cart.has_crc32_fallback = true;
            }
        }
    }

    ESP_LOGI(TAG, "Physical GBA cart identified: title='%s' code='%s' rev=%u size=%luKB crc32=%08lX md5=%s (ok=%d)",
             out_cart.title.c_str(), out_cart.code.c_str(),
             static_cast<unsigned>(out_cart.rev),
             static_cast<unsigned long>(out_cart.rom_size / 1024u),
             static_cast<unsigned long>(out_cart.crc32),
             out_cart.has_ra_md5() ? out_cart.ra_md5.c_str() : "-",
             scan_ok ? 1 : 0);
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
    if (active_is_physical_cart_ && !active_gb_cart_shadow_) return;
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
    // [GHogan42] Compose Rev 4 LCD white-point gain directly into the 3x3 color matrix rows when:
    //   - Running a stock bitstream without hardware WhitePointFix (modes 1..4), OR
    //   - Running the patched Vivado bitstream with mode 4 (D65, ~6844K), since the 2-bit FPGA
    //     WhitePointFix register only encodes modes 0..3 (None / D75 / Custom 1 / Custom 2).
    // Scaling row c by gain_c^(out_gamma) produces outputTable(gain_c^out_gamma * lin_c) = gain_c * orig_out_c,
    // which is mathematically identical to WhitePointFix and stacks cleanly with any Color Profile.
    // Automatically bypassed on HDMI (External display).
    float row_scale[3] = { 1.0f, 1.0f, 1.0f };
    const bool apply_matrix_wp = (gh_color_fix_ != 0) &&
                                 (gh_fpga_support_ != 1 || gh_color_fix_ == 4) &&
                                 (display_mode_ != DisplayMode::External);
    gh_matrix_wp_active_ = apply_matrix_wp;
    if (apply_matrix_wp) {
        static constexpr float kGhWpGains[5][3] = {
            { 1.0f, 1.0f,            1.0f            }, // 0: None
            { 1.0f, 196.0f / 256.0f, 180.0f / 256.0f }, // 1: D75 (~7878K on Rev 4 LCD)
            { 1.0f, 208.0f / 256.0f, 184.0f / 256.0f }, // 2: Custom 1
            { 1.0f, 203.0f / 256.0f, 191.0f / 256.0f }, // 3: Custom 2
            { 1.0f, 189.0f / 256.0f, 164.0f / 256.0f }, // 4: D65 (~6844K on Rev 4 LCD)
        };
        const int wp = std::clamp(gh_color_fix_, 0, 4);
        for (int r = 0; r < 3; ++r) {
            row_scale[r] = std::pow(kGhWpGains[wp][r], p.out_gamma);
        }
    }
    for (size_t i = 0; i < 9; ++i) {
        const float scaled = p.matrix[i] * row_scale[i / 3];
        dma_chunk[i] = static_cast<uint16_t>(static_cast<int16_t>(std::lround(scaled * 4096.0f)));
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

esp_err_t CoreLauncher::launch_gb(const std::string& rom_path,
                                  bool is_dmg,
                                  const std::string* explicit_cht_path,
                                  const std::string& cheat_key) {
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
    else if (has_ram) {
        switch (hdr[0x149]) {
            case 1: ram_size = 2 * 1024; break;
            case 2: ram_size = 8 * 1024; break;
            case 3: ram_size = 32 * 1024; break;
            case 4: ram_size = 128 * 1024; break;
            case 5: ram_size = 64 * 1024; break;
            default: ram_size = 0; break;
        }
    }

    if (explicit_cht_path == nullptr || !explicit_cht_path->empty()) {
        prewarm_cheat_catalog(is_dmg ? SystemType::GB : SystemType::GBC, rom_path, ram_size, !is_dmg, nullptr,
                              false, explicit_cht_path);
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
    active_sav_max_hz_    = 4'000'000;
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
    active_gb_cart_shadow_   = false;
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

    write_dmg_palette(dmg_palette_);
    // Use identity color correction in DMG mode by default so DMG palettes are not double-filtered;
    // users can still adjust color correction live via the in-game Home menu.
    active_color_profile_ = is_dmg ? 0 : color_profile_;
    write_color_correction(0x5000'0000, active_color_profile_);

    if (explicit_cht_path != nullptr) {
        clear_cheats_state();
        if (!explicit_cht_path->empty()) {
            cheats_.load_for_rom(active_sys_, rom_path, active_rom_sdram_base_, active_rom_size_,
                                 ram_size, !is_dmg, nullptr, false, *explicit_cht_path);
        }
        apply_pending_cheats_before_start(cheat_key.empty() ? rom_path : cheat_key);
    } else {
        clear_cheats_state();
        cheats_.load_for_rom(active_sys_, rom_path, active_rom_sdram_base_, active_rom_size_,
                             ram_size, !is_dmg, nullptr);
        apply_pending_cheats_before_start(rom_path);
    }

    if ((err = start_core_execution(500)) != ESP_OK) return err;

    active_has_accel_ = (ct == 0x22);
    active_has_gyro_  = false;
    if (active_has_accel_ && imu_) imu_->enable_accel(true);
    running_                 = true;
    gb_unpaused_run_us_      = 0;
    gb_run_segment_start_us_ = esp_timer_get_time();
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

    // Build the cheat catalog first (after RetroAchievements pre-load + UI RAM reclaim, before the bitstream and
    // 8+ MiB ROM are loaded) so it never has to run against the fragmented heap left behind by the ROM load.
    if (CheatEngine::catalog_cache_cold(SystemType::GBA, rom_path)) {
        uint32_t pre_save_size = has_json ? json_cfg.save_size : (db ? db->save_size : 0u);
        if (has_json ? json_cfg.save_autodetect : (db == nullptr)) {
            // Save type is normally discovered while the ROM streams to the FPGA; the catalog needs it up front,
            // so run the same scan over the file once (only when a cheat catalog actually has to be built).
            ::gemos_set_crash_crumb("gba_cheat_prescan");
            GbaSaveDetect pre_det{};
            std::unique_ptr<uint8_t[]> sbuf(new (std::nothrow) uint8_t[4096]);
            if (ScopedFile sf(std::fopen(rom_path.c_str(), "rb")); sf && sbuf) {
                size_t n = 0;
                uint32_t blocks = 0;
                while (pre_det.save_code == 0 && (n = std::fread(sbuf.get(), 1, 4096, sf.get())) > 0) {
                    gba_scan_chunk(&pre_det, sbuf.get(), n);
                    if ((++blocks & 255u) == 0) vTaskDelay(1);
                }
            }
            pre_save_size = pre_det.save_size;
        }
        const GbaBiosHookInfo pre_bios = CheatEngine::inspect_gba_bios(resolve_system_file("gba.bios.bin"));
        prewarm_cheat_catalog(SystemType::GBA, rom_path, pre_save_size, false, &pre_bios, false);
    }

    ::gemos_set_crash_crumb("gba_program");
    esp_err_t err = reprogram_with_lcd_guard(resolve_system_file("gba.bit.hs"), 16 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 500)) != ESP_OK) return err;
    sync_hw_sysclk_and_runtime_info();
    ::gemos_set_crash_crumb("gba_load_rom");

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

    ::gemos_set_crash_crumb("gba_color");
    active_color_profile_ = color_profile_;
    write_color_correction(0x5000'0000, active_color_profile_);
    if (imu_) {
        if (has_accel) imu_->enable_accel(true);
        if (has_gyro)  imu_->enable_gyro(true);
    }

    ::gemos_set_crash_crumb("gba_cheats_load");
    clear_cheats_state();
    ::gemos_set_crash_crumb("gba_cheats_bios");
    const GbaBiosHookInfo gba_bios_info = CheatEngine::inspect_gba_bios(gba_bios_path);
    ::gemos_set_crash_crumb("gba_cheats_rom");
    cheats_.load_for_rom(SystemType::GBA, rom_path, active_rom_sdram_base_, active_rom_size_, save_size, false, &gba_bios_info);
    ::gemos_set_crash_crumb("gba_cheats_apply");
    apply_pending_cheats_before_start(rom_path);

    ::gemos_set_crash_crumb("gba_start");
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
    prewarm_cheat_catalog(SystemType::NES, rom_path, 0, false, nullptr, false);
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
    prewarm_cheat_catalog(SystemType::SNES, rom_path, 0, false, nullptr, /*snes_wram_direct=*/true);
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


static bool is_megadrive_ext_core(const ExternalCoreInfo& core) {
    if (core.supports_extension(".md") || core.supports_extension(".gen")) return true;
    auto has_ci = [](const std::string& s, const char* needle) {
        std::string lo = s;
        for (char& ch : lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return lo.find(needle) != std::string::npos;
    };
    return has_ci(core.id, "megadrive") || has_ci(core.id, "genesis") ||
           has_ci(core.name, "mega drive") || has_ci(core.name, "megadrive") ||
           has_ci(core.name, "genesis");
}

esp_err_t CoreLauncher::launch_external_core(const ExternalCoreInfo& core, const std::string& rom_path) {
    std::vector<std::string> selected_files(core.files.size());

    // Seed any remembered paths from /sdcard/settings/<core_id>.json for secondary user_selected slots
    std::vector<std::pair<uint16_t, std::string>> saved_paths;
    load_external_core_file_paths(core, saved_paths);
    for (size_t i = 0; i < core.files.size(); ++i) {
        if (!core.files[i].user_selected) continue;
        for (const auto& kv : saved_paths) {
            if (kv.first == core.files[i].id && !kv.second.empty() && file_exists(kv.second)) {
                selected_files[i] = kv.second;
                break;
            }
        }
    }

    if (!rom_path.empty()) {
        int slot_idx = core.find_user_slot_for_extension(CoreRegistry::extract_ext_lower(rom_path));
        if (slot_idx < 0) slot_idx = core.find_file_0_index();
        if (slot_idx >= 0 && static_cast<size_t>(slot_idx) < selected_files.size()) {
            selected_files[static_cast<size_t>(slot_idx)] = rom_path;
        }
    }
    return launch_external_core(core, selected_files, rom_path.empty() ? core.name : make_rom_title(rom_path));
}

static void log_launch_heap(const char* what) {
    ESP_LOGI(TAG, "Heap before %s: internal free=%u largest=%u, DMA largest=%u",
             what,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)));
}

esp_err_t CoreLauncher::launch_external_core(const ExternalCoreInfo& core,
                                             const std::vector<std::string>& selected_files,
                                             const std::string& display_title) {
    last_launch_error_.clear();
    if (running_) exit_game();
    log_launch_heap("external core launch");

    auto fail_launch = [&](esp_err_t err, const std::string& msg) -> esp_err_t {
        last_launch_error_ = msg;
        ESP_LOGE(TAG, "External core '%s' launch failed (%s): %s",
                 core.id.c_str(), esp_err_to_name(err), msg.c_str());
        if (active_cart_powered_) {
            cart_power_off_and_discharge(60);
            active_cart_powered_ = false;
        } else {
            gpio_set_level(PIN_CART_POWER, 0);
        }
        close_on_demand_file();
        on_demand_files_.clear();
        active_ext_core_id_.clear();
        active_ext_core_ver_.clear();
        active_ext_files_.clear();
        active_ext_dir_.clear();
        active_disc_idx_ = -1;
        active_disc_path_.clear();
        active_ext_settings_.clear();
        active_ext_setting_vals_.clear();
        active_ext_file_paths_.clear();
        active_ext_writable_slots_.clear();
        load_boot_menu();
        return err;
    };

    if (core.firmware_too_new) {
        last_launch_error_ = TRF("Requires fw %s", core.min_firmware.c_str());
        ESP_LOGE(TAG, "External core '%s' requires firmware %s",
                 core.id.c_str(), core.min_firmware.c_str());
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (core.bitstream_path.empty() || !file_exists(core.bitstream_path)) {
        last_launch_error_ = TRW("Bitstream not found", 40);
        ESP_LOGE(TAG, "Bitstream missing for core %s", core.id.c_str());
        return ESP_ERR_NOT_FOUND;
    }

    // Locate file id=0 regardless of array index (e.g. MacLC lists id=0 at index 4)
    const int file_0_idx = core.find_file_0_index();
    std::string file_0_path;
    if (file_0_idx >= 0) {
        const auto& s0 = core.files[static_cast<size_t>(file_0_idx)];
        if (!s0.filename.empty()) {
            file_0_path = core.dir_path + "/" + s0.filename;
        } else if (static_cast<size_t>(file_0_idx) < selected_files.size()) {
            file_0_path = selected_files[static_cast<size_t>(file_0_idx)];
        }
    }

    // Track primary selected file for cheats & display title
    std::string primary_rom_path = file_0_path;
    if (primary_rom_path.empty()) {
        for (size_t i = 0; i < core.files.size() && i < selected_files.size(); ++i) {
            if (core.files[i].user_selected && !selected_files[i].empty()) {
                primary_rom_path = selected_files[i];
                break;
            }
        }
    }

    const std::string primary_ext = CoreRegistry::extract_ext_lower(primary_rom_path);
    const bool is_md_rom_ext = (primary_ext == ".md" || primary_ext == ".gen" ||
                                primary_ext == ".bin" || primary_ext == ".smd");
    const bool is_md_core    = is_megadrive_ext_core(core) && (primary_rom_path.empty() || is_md_rom_ext);
    const SystemType eff_sys = primary_rom_path.empty()
                                   ? SystemType::External
                                   : CheatEngine::infer_system(
                                         is_md_core ? SystemType::MegaDrive : SystemType::External,
                                         primary_rom_path);
    const bool       snes_wram   = (core.id == "jeremy.SNES");
    uint32_t         est_sav_sz  = 0;
    for (const auto& s : core.files) {
        if (!s.on_demand && s.dependent_on_0 && !s.read_only && !s.extensions.empty()) {
            est_sav_sz = std::max(s.max_size, s.exact_size);
            break;
        }
    }

    // Build the user ROM's cheat catalog before the bitstream/ROM load (heap is at its most contiguous now).
    if (file_0_idx >= 0 && core.files[static_cast<size_t>(file_0_idx)].user_selected &&
        !core.files[static_cast<size_t>(file_0_idx)].on_demand && !primary_rom_path.empty() &&
        CheatEngine::is_system_supported(eff_sys, primary_rom_path)) {
        prewarm_cheat_catalog(eff_sys, primary_rom_path, est_sav_sz, false, nullptr, snes_wram);
    }

    esp_err_t err = reprogram_with_lcd_guard(core.bitstream_path, 10 * 1024 * 1024, true);
    if (err != ESP_OK) {
        return fail_launch(err, err == ESP_ERR_NOT_SUPPORTED
                                    ? TRW("Incompatible bitstream (not Rev 4)", 40)
                                    : TRW("FPGA program failed", 40));
    }
    if ((err = poll_status(cmd::STATUS_SETUP, 2000)) != ESP_OK) {
        return fail_launch(err, TRW("Core setup timeout", 40));
    }
    sync_hw_sysclk_and_runtime_info();

    auto stat_size_u64 = [](const struct stat& st) -> uint64_t {
        if constexpr (sizeof(st.st_size) == 4) {
            return static_cast<uint64_t>(static_cast<uint32_t>(st.st_size));
        } else {
            return (st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
        }
    };

    // Cartridge slot power: Yes always energizes, IfSelected energizes when launched without a ROM
    const bool enable_cart = (core.cartridge_enable == CoreCartridgeMode::Yes) ||
                             (core.cartridge_enable == CoreCartridgeMode::IfSelected && primary_rom_path.empty());
    if (enable_cart) {
        gpio_set_level(PIN_CART_POWER, 1);
        active_cart_powered_ = true;
        vTaskDelay(pdMS_TO_TICKS(20));
    } else {
        gpio_set_level(PIN_CART_POWER, 0);
        active_cart_powered_ = false;
    }

    close_on_demand_file();
    free_od_dma_buf();
    on_demand_files_.clear();
    active_ext_writable_slots_.clear();
    active_ext_file_paths_.clear();
    active_sav_path_.clear();
    active_sav_size_       = 0;
    active_sav_file_id_    = 1;
    active_sav_addr_       = 0;
    active_sav_word_size_  = hal::WordSize::Bits32;
    active_sav_max_hz_     = 10'000'000;
    active_rom_sdram_base_ = 0x3000'0000u;
    active_rom_size_       = 0;
    active_ext_core_id_    = core.id;
    active_ext_core_ver_   = core.version;
    active_phys_cart_      = {};
    clear_cheats_state();

    // Feature bits for cores that ask (core.json "firmware_features"), written before any file loads.
    // Bit 0: a FILE_READ_START answer of 0 bytes leaves the existing file untouched (see
    // persist_external_writable_slots), so the core may answer 0 for unchanged saves.
    if (core.has_firmware_features) {
        constexpr uint32_t kFirmwareFeatures = 1u << 0;
        fpga_.write_u32(core.firmware_features_addr, kFirmwareFeatures);
        ESP_LOGI(TAG, "Wrote firmware feature bits 0x%08lX to core reg 0x%08lX",
                 static_cast<unsigned long>(kFirmwareFeatures),
                 static_cast<unsigned long>(core.firmware_features_addr));
    }
    const bool file_0_is_disc = (file_0_idx >= 0) && core.files[static_cast<size_t>(file_0_idx)].disc;
    active_ext_files_      = core.files;
    active_ext_dir_        = core.dir_path;
    active_disc_idx_       = core.find_disc_index();
    active_disc_path_.clear();

    // Load files in exact files.json order (matches stock Game Bub v1.1.0 core/files.rs)
    for (size_t i = 0; i < core.files.size(); ++i) {
        const auto& slot = core.files[i];
        // files.json max_transfer_speed is in KB/s; QSPI transfers 4 bits/clk -> clock = KB/s * 2000 Hz
        const uint64_t hz64   = static_cast<uint64_t>(slot.max_transfer_khz) * 2000ULL;
        const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 20'000'000ULL));

        std::string resolved_path;
        if (!slot.filename.empty()) {
            resolved_path = core.dir_path + "/" + slot.filename;
        } else if (slot.dependent_on_0) {
            if (!file_0_path.empty() && !slot.extensions.empty()) {
                // Disc images share game-level saves across discs unless the file is per_disc
                resolved_path = (file_0_is_disc && !slot.per_disc)
                                    ? make_disc_game_path(file_0_path, slot.extensions[0].c_str())
                                    : make_ext_path(file_0_path, slot.extensions[0].c_str());
            }
        } else if (slot.user_selected) {
            if (i < selected_files.size()) {
                resolved_path = selected_files[i];
            }
            if (!resolved_path.empty()) {
                active_ext_file_paths_.emplace_back(slot.id, resolved_path);
            }
        }
        if (static_cast<int>(i) == active_disc_idx_) {
            active_disc_path_ = resolved_path;
        }

        // v1.1.0 on-demand files are served dynamically via CORE_REQUEST commands, not preloaded
        if (slot.on_demand) {
            if (!slot.optional && resolved_path.empty()) {
                return fail_launch(ESP_ERR_NOT_FOUND, TRF("Missing required: %s", slot.label.c_str()));
            }
            if (slot.read_only && !resolved_path.empty() && !file_exists(resolved_path)) {
                if (!slot.optional) {
                    return fail_launch(ESP_ERR_NOT_FOUND, TRF("Cannot open %s", slot.label.c_str()));
                }
                // Optional missing read-only slot: skip registering so core gets FILE_STATUS_ERR_INVALID_FILE
                continue;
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
                ESP_LOGI(TAG, "Registered on-demand slot %u (%s) -> %s (ro=%d)",
                         static_cast<unsigned>(slot.id), slot.label.c_str(),
                         resolved_path.c_str(), slot.read_only ? 1 : 0);
            }
            continue;
        }

        const uint32_t clear_len = std::max(slot.max_size, slot.exact_size);

        // No file path selected/resolved
        if (resolved_path.empty()) {
            if (slot.optional) {
                if (slot.initialize && clear_len > 0) {
                    if (static_cast<uint64_t>(slot.address) + clear_len > 0xF000'0000ULL) {
                        return fail_launch(ESP_ERR_INVALID_SIZE, TRF("Slot address overflow: %s", slot.label.c_str()));
                    }
                    ESP_LOGI(TAG, "No file selected for '%s' (id=%u), clearing %lu B",
                             slot.label.c_str(), static_cast<unsigned>(slot.id),
                             static_cast<unsigned long>(clear_len));
                    if ((err = clear_file_slot(slot.id, slot.address, clear_len, max_hz, slot.word_size)) != ESP_OK) {
                        return fail_launch(err, TRF("Failed clearing %s", slot.label.c_str()));
                    }
                }
                continue;
            }
            return fail_launch(ESP_ERR_NOT_FOUND, TRF("Missing required: %s", slot.label.c_str()));
        }

        // Resolve source file: if missing (or 0 bytes when a blank template is declared), fall back
        // to the core's blank template asset while keeping resolved_path as the writable save target.
        // Use unsigned 32-bit stat_size_u64() + S_ISREG() so 2-4 GiB files never look negative/missing!
        std::string load_path = resolved_path;
        struct stat fst{};
        bool have_file = (stat(load_path.c_str(), &fst) == 0 && S_ISREG(fst.st_mode));
        uint64_t fsz64 = have_file ? stat_size_u64(fst) : 0ULL;
        if (have_file && !slot.blank_filename.empty() && fsz64 == 0ULL) {
            have_file = false;
        }
        if (!have_file && !slot.blank_filename.empty()) {
            const std::string blank_path = core.dir_path + "/" + slot.blank_filename;
            if (stat(blank_path.c_str(), &fst) == 0 && S_ISREG(fst.st_mode)) {
                ESP_LOGI(TAG, "Slot %u (%s) absent/empty -> loading blank template %s",
                         static_cast<unsigned>(slot.id), slot.label.c_str(),
                         slot.blank_filename.c_str());
                load_path = blank_path;
                fsz64     = stat_size_u64(fst);
                have_file = true;
            }
        }

        // File does not yet exist on SD (and no blank template available)
        if (!have_file) {
            if (slot.optional) {
                if (slot.initialize && clear_len > 0) {
                    if (static_cast<uint64_t>(slot.address) + clear_len > 0xF000'0000ULL) {
                        return fail_launch(ESP_ERR_INVALID_SIZE, TRF("Slot address overflow: %s", slot.label.c_str()));
                    }
                    ESP_LOGI(TAG, "Initializing slot %u (%s) with %lu B of 0xFF",
                             static_cast<unsigned>(slot.id), slot.label.c_str(),
                             static_cast<unsigned long>(clear_len));
                    if ((err = clear_file_slot(slot.id, slot.address, clear_len, max_hz, slot.word_size)) != ESP_OK) {
                        return fail_launch(err, TRF("Failed clearing %s", slot.label.c_str()));
                    }
                }
                if (!slot.read_only) {
                    active_ext_writable_slots_.push_back({
                        slot.id,
                        slot.label,
                        resolved_path,
                        slot.address,
                        clear_len,
                        slot.word_size,
                        std::min<uint32_t>(max_hz, 10'000'000u),
                        slot.save_on_pause,
                    });
                    active_ext_writable_slots_.back().per_disc = slot.per_disc;
                    active_ext_writable_slots_.back().slot_idx = i;
                }
                continue;
            }
            return fail_launch(ESP_ERR_NOT_FOUND, TRF("Cannot open %s", slot.label.c_str()));
        }

        // Validate exact_size, max_size, and FPGA SDRAM upper bound (< 0xF000_0000)
        if (slot.exact_size != 0 && fsz64 != static_cast<uint64_t>(slot.exact_size)) {
            return fail_launch(ESP_ERR_INVALID_SIZE,
                               TRF("%s: need %lu B, got %llu B",
                                   slot.label.c_str(),
                                   static_cast<unsigned long>(slot.exact_size),
                                   static_cast<unsigned long long>(fsz64)));
        }
        if (slot.max_size != 0 && fsz64 > static_cast<uint64_t>(slot.max_size)) {
            return fail_launch(ESP_ERR_INVALID_SIZE,
                               TRF("%s: max %lu B, got %llu B",
                                   slot.label.c_str(),
                                   static_cast<unsigned long>(slot.max_size),
                                   static_cast<unsigned long long>(fsz64)));
        }
        if (static_cast<uint64_t>(slot.address) + fsz64 > 0xF000'0000ULL) {
            return fail_launch(ESP_ERR_INVALID_SIZE, TRF("%s exceeds FPGA memory", slot.label.c_str()));
        }

        // Record writable preloaded slot ONLY after file validation succeeds so rejected oversized files are never overwritten
        if (!slot.read_only) {
            active_ext_writable_slots_.push_back({
                slot.id,
                slot.label,
                resolved_path,
                slot.address,
                clear_len,
                slot.word_size,
                std::min<uint32_t>(max_hz, 10'000'000u),
                slot.save_on_pause,
            });
            active_ext_writable_slots_.back().per_disc = slot.per_disc;
            active_ext_writable_slots_.back().slot_idx = i;
        }

        // Stream-patch pre-enabled ROM cheats in volatile RAM for single-ROM console cores (NES/SNES/MD)
        std::vector<std::pair<uint32_t, uint8_t>> rom_overrides;
        const bool is_cheat_rom_slot = (slot.id == 0 && slot.user_selected && !slot.on_demand &&
                                        CheatEngine::is_system_supported(eff_sys, resolved_path));
        if (is_cheat_rom_slot) {
            if (core.id == "jeremy.NES" ||
                (eff_sys == SystemType::NES && slot.address == 0x3040'0000u)) {
                // jeremy.NES stages raw iNES at 0x3040_0000 and unpacks PRG-ROM to 0x3000_0000
                active_rom_sdram_base_ = 0x3000'0000u;
            } else {
                active_rom_sdram_base_ = slot.address;
            }
            if (fsz64 > 0 && fsz64 <= UINT32_MAX) {
                prepare_stream_rom_cheats(eff_sys, resolved_path, active_rom_sdram_base_,
                                          static_cast<uint32_t>(fsz64), est_sav_sz, snes_wram, rom_overrides);
            }
        }

        uint32_t loaded_sz = 0;
        const bool show_prog = (fsz64 >= 64ULL * 1024ULL);
        if ((err = load_file_to_fpga(slot.id, load_path, slot.address, max_hz, slot.word_size,
                                     &loaded_sz, nullptr, nullptr, 0, show_prog,
                                     rom_overrides.empty() ? nullptr : &rom_overrides)) != ESP_OK) {
            if (core.id == "alanswx.MCR" && slot.id == 0) {
                // The MCR host rejects FILE_WRITE_END when the CRC32 it computed over the received
                // bytes is not a known game, the byte count is wrong, or a write errored. Log what
                // the SD file looks like and what the FPGA actually received so the cause is clear.
                uint32_t sd_crc = 0, sd_len = 0;
                if (ScopedFile df(std::fopen(load_path.c_str(), "rb")); df) {
                    uint8_t tmp[512];
                    size_t  n;
                    while ((n = std::fread(tmp, 1, sizeof(tmp), df.get())) > 0) {
                        sd_crc = esp_rom_crc32_le(sd_crc, tmp, n);
                        sd_len += static_cast<uint32_t>(n);
                    }
                }
                uint32_t r_magic = 0, r_dbg = 0, r_size = 0, r_crc = 0, r_flags = 0;
                fpga_.read_u32(0x800, r_magic);
                fpga_.read_u32(0x804, r_dbg);
                fpga_.read_u32(0x810, r_size);
                fpga_.read_u32(0x818, r_crc);
                fpga_.read_u32(0x81c, r_flags);
                ESP_LOGE(TAG, "MCR ROM rejected: SD file %lu B crc32=%08lX | FPGA magic=%08lX status=%08lX "
                              "file0_size=%lu rx_crc=%08lX flags=%lX (bit1=game_known; status bit7=load_error)",
                         static_cast<unsigned long>(sd_len), static_cast<unsigned long>(sd_crc),
                         static_cast<unsigned long>(r_magic), static_cast<unsigned long>(r_dbg),
                         static_cast<unsigned long>(r_size), static_cast<unsigned long>(r_crc),
                         static_cast<unsigned long>(r_flags));
            }
            return fail_launch(err, TRF("Failed loading %s", slot.label.c_str()));
        }
        if (is_cheat_rom_slot) {
            active_rom_size_ = loaded_sz;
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
        clear_cheats_state();
    }

    if ((err = start_core_execution(3000)) != ESP_OK) {
        return fail_launch(err, TRW("Core failed to start", 40));
    }

    // Persist chosen file_paths & settings immediately so paths are remembered even after sudden power loss
    save_external_core_state(active_ext_core_id_, active_ext_file_paths_, active_ext_setting_vals_);

    active_rom_path_         = primary_rom_path;
    active_rom_title_        = !display_title.empty()
                                   ? display_title
                                   : (!primary_rom_path.empty() ? make_rom_title(primary_rom_path) : core.name);
    active_is_physical_cart_ = false;
    active_cart_cfg_base_    = 0;
    active_has_rumble_       = false;
    active_default_rtc_      = false;
    active_rtc_override_     = RtcOverride::Auto;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    running_ = true;
    active_sys_ = (eff_sys == SystemType::MegaDrive) ? SystemType::MegaDrive : SystemType::External;
    return ESP_OK;
}

esp_err_t CoreLauncher::launch_rom(SystemType sys, const std::string& rom_path) {
    if (running_) exit_game();
    ESP_LOGI(TAG, "Launching ROM: %s", rom_path.c_str());
    log_launch_heap("ROM launch");
    active_phys_cart_     = {};
    active_ext_core_id_.clear();
    active_ext_files_.clear();
    active_ext_dir_.clear();
    active_disc_idx_ = -1;
    active_disc_path_.clear();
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
    if (!verify_cart_switch_stable(is_gb_cart)) {
        ESP_LOGW(TAG, "Physical %s cart check aborted: switch unstable or mismatched",
                 is_gb_cart ? "GB/GBC" : "GBA");
        return false;
    }

    if (is_gb_cart) {
        // Cartridge Info probe: uses official Lesserkuma fw_cart_backup.bin on boot.bit.hs
        // (zero FPGA reprogram, zero SD writes) to read header + full-ROM CRC32, then cuts 5V cleanly.
        // Note: Normal "Boot Cartridge" skips probe_physical_cart and runs pure instant stock hardware.
        hal::LkCartClient lk(fpga_);
        std::string err_msg;
        if (!lk.begin_dmg_session(resolve_system_file("fw_cart_backup.bin"), err_msg)) {
            out.shadow_error = err_msg.empty() ? TRW("Cartridge reader init failed", 40) : err_msg;
            return false;
        }

        hal::GbCartHeaderInfo hdr{};
        if (!lk.read_dmg_header(hdr, err_msg)) {
            lk.end_session();
            out.shadow_error = err_msg.empty() ? TRW("No valid GB/GBC cartridge detected", 39) : err_msg;
            return false;
        }

        uint32_t rom_crc32 = 0;
        std::string rom_md5;
        bool has_crc = false;
        if (hdr.mapper_supported) {
            has_crc = lk.compute_dmg_rom_crc32(hdr, rom_crc32, err_msg, progress_cb_, &rom_md5);
        }
        lk.end_session();

        const bool is_cgb    = (hdr.cgb_flag == 0x80u || hdr.cgb_flag == 0xC0u);
        out.valid            = true;
        out.shadow_ready     = false;
        out.shadow_supported = hdr.mapper_supported;
        out.gb_hdr           = hdr;
        out.shadow_error     = hdr.mapper_supported ? std::string{} : hdr.unsupported_reason;
        out.cart.sys         = is_cgb ? SystemType::GBC : SystemType::GB;
        out.cart.title       = hdr.title;
        out.cart.cgb_flag    = hdr.cgb_flag;
        out.cart.rev         = hdr.mask_rev;
        out.cart.rom_size    = hdr.rom_size;
        out.cart.has_crc32   = has_crc;
        out.cart.crc32       = has_crc ? rom_crc32 : 0u;
        out.cart.ra_md5      = has_crc ? rom_md5 : std::string{};
        return true;
    }

    // GBA Cart Options probe: identifies header + full CRC32 & MD5 for cheats & RetroAchievements (zero ROM dump)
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
    if (err == ESP_OK && verify_cart_switch_stable(/*expect_gb=*/false)) {
        sync_hw_sysclk_and_runtime_info();
        gpio_set_level(PIN_CART_POWER, 1);
        vTaskDelay(pdMS_TO_TICKS(220)); // Allow EverDrive / EZ-Flash / insideGadgets FPGA/MCU to boot
        fpga_.write_u32(0x0000'0000, 0u); // Physical cartridge mode

        uint8_t cart_hdr[192]{};
        if (read_physical_gba_cart(cart_hdr, out.cart, GbaCartScanMode::HeaderOnly)) {
            if (is_flashcart_menu_header(out.cart.title, out.cart.code)) {
                out.valid = true; // Never scan 32 MiB control-register space on flashcart menus
            } else if (read_physical_gba_cart(cart_hdr, out.cart, GbaCartScanMode::FullCrcAndMd5) && out.cart.valid()) {
                out.valid = true;
            }
        }
    }

    cart_power_off_and_discharge(100);
    load_boot_menu();
    return out.valid;
}

esp_err_t CoreLauncher::launch_physical_cart(
    bool is_gb_cart,
    const PhysicalCartProbeResult* preprobed,
    const std::function<std::vector<uint16_t>(const std::string&)>& session_lookup,
    bool compute_ra_hash) {
    if (running_) exit_game();
    ESP_LOGI(TAG, "Launching physical cartridge (%s, direct hardware mode, preprobed=%d, ra_hash=%d)",
             is_gb_cart ? "GB/GBC" : "GBA",
             (preprobed && preprobed->valid) ? 1 : 0,
             compute_ra_hash ? 1 : 0);

    // Ensure cartridge slot power stays off while validating mechanical voltage switch and loading bitstream
    gpio_set_level(PIN_CART_POWER, 0);
    if (!verify_cart_switch_stable(is_gb_cart)) {
        ESP_LOGW(TAG, "Physical %s cart launch aborted: mechanical switch unstable or mismatched",
                 is_gb_cart ? "GB/GBC" : "GBA");
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = ESP_OK;
    PhysicalCartInfo detected_cart{};
    const bool gb_is_cgb_boot = !gb_cart_dmg_mode_;
    std::string gba_bios_path;

    if (is_gb_cart) {
        if (preprobed && preprobed->valid && preprobed->is_gb_slot) {
            detected_cart = preprobed->cart;
        }
        // When RetroAchievements is enabled & signed in and we don't already have a cached MD5,
        // compute full-ROM MD5 in memory via boot.bit.hs PicoRV32 (zero SD writes) before loading gameboy.bit.hs.
        // Flashcart OS menus and custom mappers gracefully skip hashing and boot directly.
        if (compute_ra_hash && !detected_cart.has_ra_md5()) {
            hal::LkCartClient lk(fpga_);
            std::string err_msg;
            if (lk.begin_dmg_session(resolve_system_file("fw_cart_backup.bin"), err_msg)) {
                hal::GbCartHeaderInfo hdr{};
                if (lk.read_dmg_header(hdr, err_msg)) {
                    const bool is_cgb = (hdr.cgb_flag == 0x80u || hdr.cgb_flag == 0xC0u);
                    detected_cart.sys      = is_cgb ? SystemType::GBC : SystemType::GB;
                    detected_cart.title    = hdr.title;
                    detected_cart.cgb_flag = hdr.cgb_flag;
                    detected_cart.rev      = hdr.mask_rev;
                    detected_cart.rom_size = hdr.rom_size;
                    if (hdr.mapper_supported && hdr.rom_size > 0 &&
                        !is_flashcart_menu_header(hdr.title, "")) {
                        uint32_t rom_crc32 = 0;
                        std::string rom_md5;
                        if (lk.compute_dmg_rom_crc32(hdr, rom_crc32, err_msg, progress_cb_, &rom_md5)) {
                            detected_cart.has_crc32 = true;
                            detected_cart.crc32     = rom_crc32;
                            detected_cart.ra_md5    = std::move(rom_md5);
                        } else {
                            ESP_LOGW(TAG, "GB/GBC RA pre-boot MD5 scan skipped: %s", err_msg.c_str());
                        }
                    } else {
                        ESP_LOGI(TAG, "GB/GBC flashcart/special mapper ('%s'); skipping RA MD5 scan for direct boot",
                                 hdr.title.empty() ? hdr.mapper_label() : hdr.title.c_str());
                    }
                } else {
                    ESP_LOGW(TAG, "GB/GBC RA pre-boot header scan skipped: %s", err_msg.c_str());
                }
                lk.end_session(); // Cuts 5V + 100 ms capacitor discharge before programming gameboy.bit.hs
            } else {
                ESP_LOGW(TAG, "GB/GBC RA pre-boot session init skipped: %s", err_msg.c_str());
            }
        }

        // Pure stock GameBub direct-hardware boot: single 5V power-on after loading gameboy.bit.hs
        err = reprogram_with_lcd_guard(resolve_system_file("gameboy.bit.hs"), 8 * 1024 * 1024, true);
        if (err == ESP_OK) {
            err = poll_status(cmd::STATUS_SETUP, 2000);
            if (err != ESP_OK) {
                uint32_t req[1] = {cmd::GET_STATUS};
                uint32_t st[1]  = {0};
                if (run_cmd(req, st, 250) == ESP_OK) {
                    ESP_LOGD(TAG, "Post-program status=%lu", static_cast<unsigned long>(st[0]));
                    if (st[0] == cmd::STATUS_CORE_HALT || st[0] == cmd::STATUS_SETUP) err = ESP_OK;
                }
            }
        }
        if (err == ESP_OK) {
            sync_hw_sysclk_and_runtime_info();
            if (!verify_cart_switch_stable(/*expect_gb=*/true)) {
                ESP_LOGW(TAG, "GB/GBC direct physical boot aborted: mechanical switch lost");
                err = ESP_ERR_NOT_FOUND;
            } else {
                gpio_set_level(PIN_CART_POWER, 1);
                vTaskDelay(pdMS_TO_TICKS(220)); // Allow EverDrive GB / EZ-Flash Jr / insideGadgets carts to initialize

                err = load_file_to_fpga(2, resolve_system_file("gameboy.bios-cgb.bin"), 0x1000'0100, 10'000'000, hal::WordSize::Bits8);
                if (err == ESP_OK) {
                    err = load_file_to_fpga(3, resolve_system_file("gameboy.bios-dmg.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits8);
                }
                if (err == ESP_OK) {
                    fpga_.write_u32(0x0000'0000, gb_is_cgb_boot ? 1u : 0u); // REG_EMU_CONFIG (1=CGB/Auto, 0=DMG)
                    fpga_.write_u32(0x0000'0004, 0u);                       // Physical cartridge mode
                    fpga_.write_u32(0x0000'2000, 1u);                       // REG_RESET_ONCE (matches stock gameboy/mod.rs)
                    write_dmg_palette(dmg_palette_);
                    active_color_profile_ = gb_is_cgb_boot ? color_profile_ : 0;
                    write_color_correction(0x5000'0000, active_color_profile_);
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
                    ESP_LOGD(TAG, "Post-program status=%lu", static_cast<unsigned long>(st[0]));
                    if (st[0] == cmd::STATUS_CORE_HALT || st[0] == cmd::STATUS_SETUP) err = ESP_OK;
                }
            }
        }
        if (err == ESP_OK) {
            sync_hw_sysclk_and_runtime_info();
            if (!verify_cart_switch_stable(/*expect_gb=*/false)) {
                ESP_LOGW(TAG, "Physical GBA launch aborted: cartridge switch not in 3.3V GBA position");
                err = ESP_ERR_NOT_FOUND;
            } else {
                gpio_set_level(PIN_CART_POWER, 1);
                vTaskDelay(pdMS_TO_TICKS(220)); // Allow EverDrive GBA / EZ-Flash Omega / insideGadgets FPGA to initialize
                fpga_.write_u32(0x0000'0000, 0u); // Physical cartridge mode

                // Reuse cached Cart Info probe (if it already has MD5 when RA wants one), otherwise
                // probe header first (with retry for slow flashcarts), and only run FastMd5Only on non-menu ROMs.
                bool cart_present = false;
                if (preprobed && preprobed->valid && !preprobed->is_gb_slot &&
                    (!compute_ra_hash || preprobed->cart.has_ra_md5() ||
                     is_flashcart_menu_header(preprobed->cart.title, preprobed->cart.code))) {
                    detected_cart = preprobed->cart;
                    cart_present = true;
                } else {
                    uint8_t cart_hdr[192]{};
                    bool hdr_ok = read_physical_gba_cart(cart_hdr, detected_cart, GbaCartScanMode::HeaderOnly, &cart_present);
                    if (!hdr_ok) {
                        // Retry once after 150 ms in case a flashcart FPGA/MCU was still finishing boot
                        vTaskDelay(pdMS_TO_TICKS(150));
                        hdr_ok = read_physical_gba_cart(cart_hdr, detected_cart, GbaCartScanMode::HeaderOnly, &cart_present);
                    }
                    if (hdr_ok && compute_ra_hash &&
                        !is_flashcart_menu_header(detected_cart.title, detected_cart.code)) {
                        PhysicalCartInfo hashed{};
                        if (read_physical_gba_cart(cart_hdr, hashed, GbaCartScanMode::FastMd5Only) && hashed.valid()) {
                            detected_cart = std::move(hashed);
                        }
                    } else if (!hdr_ok && cart_present) {
                        ESP_LOGW(TAG, "Physical GBA cart bus active with custom header; booting flashcart directly");
                        detected_cart.sys   = SystemType::GBA;
                        detected_cart.title = "GBA Flashcart";
                    } else if (!hdr_ok) {
                        ESP_LOGW(TAG, "Physical GBA slot empty/open-bus; refusing to boot");
                    }
                    if (preprobed && preprobed->valid && !preprobed->is_gb_slot &&
                        preprobed->cart.has_crc32 && !detected_cart.has_crc32) {
                        detected_cart.crc32              = preprobed->cart.crc32;
                        detected_cart.has_crc32          = true;
                        detected_cart.crc32_fallback     = preprobed->cart.crc32_fallback;
                        detected_cart.has_crc32_fallback = preprobed->cart.has_crc32_fallback;
                    }
                }

                // Cartridge safety: never leave a genuinely empty / open-bus GBA slot energized
                if (!detected_cart.valid() && !cart_present) {
                    err = ESP_ERR_NOT_FOUND;
                } else {
                    gba_bios_path = resolve_system_file("gba.bios.bin");
                    err = load_file_to_fpga(2, gba_bios_path, 0x1000'0000, 10'000'000, hal::WordSize::Bits32);
                }
            }
        }
        if (err == ESP_OK) {
            fpga_.write_u32(0x0000'0000, 0u);
            fpga_.write_u32(0x0000'0008, gba_gbp_ ? 1u : 0u);
            active_color_profile_ = color_profile_;
            write_color_correction(0x5000'0000, active_color_profile_);
        }
    }

    clear_cheats_state();
    if (err == ESP_OK && !is_gb_cart && detected_cart.valid()) {
        // Physical GBA runs directly on cart pins while still supporting native EWRAM/BIOS cheats (no ROM dump)
        const std::string cart_key = CheatEngine::physical_cart_cheat_path(detected_cart);
        const std::string cart_cht = CheatEngine::resolve_physical_cart_cheat_path(detected_cart);
        if (!cart_cht.empty()) {
            const GbaBiosHookInfo gba_bios_info = CheatEngine::inspect_gba_bios(gba_bios_path);
            cheats_.load_for_rom(SystemType::GBA, "", 0x3000'0000u, 0, 0, false,
                                 &gba_bios_info, false, cart_cht);
            if (cheats_.has_cheats()) {
                if (pending_cheat_rom_ == cart_key && !pending_cheat_indices_.empty()) {
                    apply_pending_cheats_before_start(cart_key);
                } else if (session_lookup) {
                    auto indices = session_lookup(cart_key);
                    if (!indices.empty()) {
                        const size_t applied = cheats_.apply_enabled_indices(&fpga_, indices);
                        if (applied > 0) {
                            ESP_LOGI(TAG, "Applied %u pre-enabled physical GBA cart cheats before boot",
                                     static_cast<unsigned>(applied));
                        }
                    }
                    pending_cheat_rom_.clear();
                    pending_cheat_indices_.clear();
                } else {
                    pending_cheat_rom_.clear();
                    pending_cheat_indices_.clear();
                }
                compact_cheats();
            }
        } else {
            pending_cheat_rom_.clear();
            pending_cheat_indices_.clear();
        }
    } else {
        pending_cheat_rom_.clear();
        pending_cheat_indices_.clear();
    }

    if (err == ESP_OK) err = start_core_execution(1000, /*already_running=*/false);

    if (err == ESP_OK) {
        active_rom_path_.clear();
        active_phys_cart_ = detected_cart;

        if (!detected_cart.title.empty()) {
            active_rom_title_ = detected_cart.title;
        } else if (!detected_cart.code.empty()) {
            active_rom_title_ = "GBA: " + detected_cart.code;
        } else {
            active_rom_title_ = is_gb_cart ? TRW("GB / GBC Cartridge", 29) : TRW("GBA Cartridge", 29);
        }
        active_rom_sdram_base_   = 0x3000'0000u;
        active_rom_size_         = detected_cart.rom_size;
        active_is_physical_cart_ = true;
        active_cart_cfg_base_    = 0u;
        active_has_rumble_       = false;
        active_default_rtc_      = false;
        active_rtc_override_     = RtcOverride::Auto;
        active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
        active_sav_path_.clear();
        active_sav_size_ = 0;
        running_ = true;
        if (is_gb_cart) {
            active_sys_ = (detected_cart.sys == SystemType::GB || detected_cart.sys == SystemType::GBC)
                              ? detected_cart.sys
                              : (gb_is_cgb_boot ? SystemType::GBC : SystemType::GB);
        } else {
            active_sys_ = SystemType::GBA;
        }
        apply_gh_display(); // [GHogan42] active_sys_ is only known here for physical cartridges
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Physical cart launch failed (%s), returning to boot menu", esp_err_to_name(err));
    cart_power_off_and_discharge(60);
    load_boot_menu();
    return err;
}

static constexpr const char* kCartShadowDir     = "/sdcard/.gemos";
static constexpr const char* kCartSaveBackupDir = "/sdcard/.gemos/cart_saves";
static constexpr const char* kCartShadowRomPath = "/sdcard/.gemos/_cart_shadow.gb";
static constexpr const char* kCartShadowSavPath = "/sdcard/.gemos/_cart_shadow.sav";

static bool copy_file_atomic(const std::string& src, const std::string& dst, uint32_t max_bytes = 0) {
    ScopedFile in_f(std::fopen(src.c_str(), "rb"));
    if (!in_f) return false;
    const std::string tmp = dst + ".tmp";
    bool ok = false;
    {
        ScopedFile out_f(std::fopen(tmp.c_str(), "wb"));
        if (out_f) {
            constexpr size_t kBufSz = 4096u;
            auto* buf = static_cast<uint8_t*>(heap_caps_malloc(kBufSz, MALLOC_CAP_INTERNAL));
            if (buf) {
                uint32_t copied = 0;
                ok = true;
                while (max_bytes == 0 || copied < max_bytes) {
                    const size_t want = (max_bytes == 0)
                                            ? kBufSz
                                            : std::min<size_t>(kBufSz, max_bytes - copied);
                    const size_t n = std::fread(buf, 1, want, in_f.get());
                    if (n == 0) break;
                    if (std::fwrite(buf, 1, n, out_f.get()) != n) {
                        ok = false;
                        break;
                    }
                    copied += static_cast<uint32_t>(n);
                }
                if (ok && max_bytes > 0 && copied < max_bytes) ok = false;
                if (ok && std::fflush(out_f.get()) != 0) ok = false;
                heap_caps_free(buf);
            }
        }
    }
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    std::remove(dst.c_str());
    if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

static std::string make_cart_backup_stem(const std::string& title, uint32_t crc32) {
    mkdir(kCartShadowDir, 0755);
    mkdir(kCartSaveBackupDir, 0755);
    std::string clean;
    clean.reserve(title.size());
    for (char c : title) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            clean.push_back(c);
        } else if (c == ' ') {
            if (!clean.empty() && clean.back() != '_') clean.push_back('_');
        }
        if (clean.size() >= 24) break;
    }
    while (!clean.empty() && clean.back() == '_') clean.pop_back();
    if (clean.empty()) clean = "gb_cart";
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "_%08lX", static_cast<unsigned long>(crc32));
    return std::string(kCartSaveBackupDir) + "/" + clean + suffix;
}

bool CoreLauncher::prepare_gb_cart_cheat_mode(PhysicalCartProbeResult& out) {
    out = {};
    out.is_gb_slot = true;
    if (running_) {
        out.shadow_error = TRW("Stop active game first", 40);
        return false;
    }

    cleanup_ephemeral_cart_shadow();
    mkdir(kCartShadowDir, 0755);

    hal::LkCartClient lk(fpga_);
    std::string err_msg;
    if (!lk.begin_dmg_session(resolve_system_file("fw_cart_backup.bin"), err_msg)) {
        out.shadow_error = err_msg.empty() ? TRW("Cartridge reader init failed", 40) : err_msg;
        return false;
    }

    hal::GbCartHeaderInfo hdr{};
    if (!lk.read_dmg_header(hdr, err_msg)) {
        lk.end_session();
        out.shadow_error = err_msg.empty() ? TRW("No valid GB/GBC cartridge detected", 39) : err_msg;
        return false;
    }

    out.gb_hdr           = hdr;
    out.shadow_supported = hdr.mapper_supported;
    if (!hdr.mapper_supported) {
        lk.end_session();
        out.shadow_error = hdr.unsupported_reason.empty()
                               ? TRW("Special mapper - use Direct Hardware", 39)
                               : hdr.unsupported_reason;
        return false;
    }

    uint32_t rom_crc32 = 0;
    std::string rom_md5;
    const bool dumped = lk.dump_dmg_rom(hdr, kCartShadowRomPath, rom_crc32, err_msg, progress_cb_, &rom_md5);
    lk.end_session();
    if (!dumped) {
        cleanup_ephemeral_cart_shadow();
        out.shadow_error = err_msg.empty() ? TRW("Cartridge ROM dump failed", 40) : err_msg;
        return false;
    }

    const bool is_cgb = (hdr.cgb_flag == 0x80u || hdr.cgb_flag == 0xC0u);
    out.valid            = true;
    out.shadow_ready     = true;
    out.shadow_supported = true;
    out.shadow_rom_path  = kCartShadowRomPath;
    out.cart.sys         = is_cgb ? SystemType::GBC : SystemType::GB;
    out.cart.title       = hdr.title;
    out.cart.cgb_flag    = hdr.cgb_flag;
    out.cart.rev         = hdr.mask_rev;
    out.cart.rom_size    = hdr.rom_size;
    out.cart.has_crc32   = true;
    out.cart.crc32       = rom_crc32;
    out.cart.ra_md5      = std::move(rom_md5);
    return true;
}

esp_err_t CoreLauncher::launch_gb_cart_cheat_mode(
    const PhysicalCartProbeResult& prepared,
    const std::function<std::vector<uint16_t>(const std::string&)>& session_lookup) {
    if (running_) exit_game();
    last_cart_sync_status_ = CartSyncStatus::None;
    last_cart_sync_error_.clear();
    clear_pending_shadow_sync();

    if (!prepared.valid || !prepared.is_gb_slot || !prepared.shadow_ready || !prepared.gb_hdr.mapper_supported) {
        return ESP_ERR_INVALID_STATE;
    }

    struct stat st{};
    if (stat(kCartShadowRomPath, &st) != 0 || static_cast<uint32_t>(st.st_size) != prepared.gb_hdr.rom_size) {
        ESP_LOGE(TAG, "Ephemeral shadow ROM missing or size mismatch");
        cleanup_ephemeral_cart_shadow();
        return ESP_ERR_NOT_FOUND;
    }

    // 1. Read fresh cartridge SRAM right before launch & keep an untouched pre-session backup (.bak)
    uint32_t pre_sav_crc = 0;
    std::string backup_sav_path;
    const bool has_batt_sram = prepared.gb_hdr.has_battery && prepared.gb_hdr.sram_size > 0;
    if (has_batt_sram) {
        hal::LkCartClient lk(fpga_);
        std::string err_msg;
        if (!lk.begin_dmg_session(resolve_system_file("fw_cart_backup.bin"), err_msg)) {
            ESP_LOGE(TAG, "Pre-launch SRAM session failed: %s", err_msg.c_str());
            return ESP_ERR_NOT_FOUND;
        }
        hal::GbCartHeaderInfo cur_hdr{};
        if (!lk.read_dmg_header(cur_hdr, err_msg) || cur_hdr.hdr_crc32 != prepared.gb_hdr.hdr_crc32) {
            lk.end_session();
            ESP_LOGE(TAG, "Cartridge removed or swapped before Cheat Mode launch");
            return ESP_ERR_NOT_FOUND;
        }
        const bool sram_ok = lk.read_dmg_sram(prepared.gb_hdr, kCartShadowSavPath, pre_sav_crc, err_msg);
        lk.end_session();
        if (!sram_ok) {
            ESP_LOGE(TAG, "Pre-launch cart SRAM read failed: %s", err_msg.c_str());
            std::remove(kCartShadowSavPath);
            return ESP_FAIL;
        }

        const std::string stem = make_cart_backup_stem(prepared.cart.title, prepared.cart.crc32);
        backup_sav_path = stem + ".sav";
        copy_file_atomic(kCartShadowSavPath, stem + ".bak", prepared.gb_hdr.sram_size);
    } else {
        std::remove(kCartShadowSavPath);
    }

    // 2. Stage pre-selected session cheats keyed by physical cart ID
    const std::string cart_key = CheatEngine::physical_cart_cheat_path(prepared.cart);
    const std::string cart_cht = CheatEngine::resolve_physical_cart_cheat_path(prepared.cart);
    if (pending_cheat_rom_ != cart_key && session_lookup) {
        auto indices = session_lookup(cart_key);
        if (!indices.empty()) {
            pending_cheat_rom_     = cart_key;
            pending_cheat_indices_ = std::move(indices);
        }
    }

    // 3. Boot dumped ROM + SRAM in gameboy.bit.hs SDRAM mode (100% identical cheat engine to SD ROMs)
    const esp_err_t err = launch_gb(kCartShadowRomPath, gb_cart_dmg_mode_, &cart_cht, cart_key);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GB/GBC Cheat Mode launch failed (%s), returning to boot menu", esp_err_to_name(err));
        cleanup_ephemeral_cart_shadow();
        load_boot_menu();
        return err;
    }

    active_is_physical_cart_ = true;
    active_gb_cart_shadow_   = true;
    active_phys_cart_        = prepared.cart;
    active_rom_title_        = !prepared.cart.title.empty() ? prepared.cart.title : TRW("GB / GBC Cartridge", 29);
    shadow_gb_hdr_           = prepared.gb_hdr;
    shadow_pre_sav_crc32_    = pre_sav_crc;
    shadow_backup_sav_path_  = std::move(backup_sav_path);
    ESP_LOGI(TAG, "Launched GB/GBC Cheat Mode for '%s' (CRC=%08lX, batt_sram=%lu B, mode=%s)",
             active_rom_title_.c_str(),
             static_cast<unsigned long>(prepared.cart.crc32),
             static_cast<unsigned long>(has_batt_sram ? prepared.gb_hdr.sram_size : 0u),
             gb_cart_dmg_mode_ ? "DMG" : "GBC/Auto");
    return ESP_OK;
}

bool CoreLauncher::retry_shadow_save_sync(std::string& out_err) {
    out_err.clear();
    if (!pending_sync_valid_ || pending_sync_sav_path_.empty() || running_) {
        out_err = TRW("No pending cartridge save to sync", 39);
        return false;
    }

    hal::LkCartClient lk(fpga_);
    if (!lk.begin_dmg_session(resolve_system_file("fw_cart_backup.bin"), out_err)) {
        last_cart_sync_status_ = CartSyncStatus::Failed;
        last_cart_sync_error_  = out_err;
        return false;
    }

    const bool ok = lk.write_and_verify_dmg_sram(
        pending_sync_hdr_, pending_sync_sav_path_, pending_sync_crc32_, out_err);
    lk.end_session();

    if (ok) {
        last_cart_sync_status_ = CartSyncStatus::Synced;
        last_cart_sync_error_.clear();
        pending_sync_valid_ = false;
        return true;
    }
    last_cart_sync_status_ = CartSyncStatus::Failed;
    last_cart_sync_error_  = out_err.empty() ? TRW("SRAM write verification failed", 39) : out_err;
    return false;
}

void CoreLauncher::clear_pending_shadow_sync() {
    pending_sync_valid_ = false;
    pending_sync_hdr_   = {};
    pending_sync_sav_path_.clear();
    pending_sync_crc32_ = 0;
}

bool CoreLauncher::is_gb_in_bios_window() const {
    if (!running_) return false;
    if (active_sys_ != SystemType::GB && active_sys_ != SystemType::GBC) return false;
    int64_t total_us = gb_unpaused_run_us_;
    if (gb_run_segment_start_us_ > 0) {
        const int64_t now = esp_timer_get_time();
        if (now > gb_run_segment_start_us_) {
            total_us += (now - gb_run_segment_start_us_);
        }
    }
    // Built-in DMG/CGB boot ROM animation takes ~2.5-3.0 s; treat < 3.5 s unpaused as BIOS window
    return total_us < 3'500'000LL;
}

bool CoreLauncher::persist_external_writable_slots(
    bool only_save_on_pause,
    const std::function<void(const char* title, const char* subtitle)>& status_cb,
    std::vector<std::string>* out_saved_labels,
    bool only_per_disc) {
    if (active_ext_writable_slots_.empty()) return true;

    auto selected = [&](const WritableSlot& ws) {
        return !ws.path.empty() &&
               (!only_save_on_pause || ws.save_on_pause) &&
               (!only_per_disc || ws.per_disc);
    };
    bool any_to_check = false;
    for (const auto& ws : active_ext_writable_slots_) {
        if (selected(ws)) {
            any_to_check = true;
            break;
        }
    }
    if (!any_to_check) return true;

    size_t chunk_sz = 8 * 1024;
    uint8_t* buf = nullptr;
    for (size_t try_sz : {size_t{8 * 1024}, size_t{4 * 1024}, size_t{2 * 1024}}) {
        buf = static_cast<uint8_t*>(heap_caps_malloc(try_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (buf) {
            chunk_sz = try_sz;
            break;
        }
    }
    if (!buf) {
        ESP_LOGE(TAG, "Out of DMA memory persisting writable core slots");
        return false;
    }
    const size_t CHUNK = chunk_sz;

    bool all_ok = true;
    for (const auto& ws : active_ext_writable_slots_) {
        if (!selected(ws)) continue;

        // 5000 ms timeout matches neutralinsomniac FILE_READ_TIMEOUT (PSX holds
        // FILE_READ_START busy while finishing an in-progress save state).
        uint32_t rstart[2] = {cmd::FILE_READ_START, ws.id};
        uint32_t reported_sz[1] = {0};
        if (run_cmd(rstart, reported_sz, 5000) != ESP_OK) {
            ESP_LOGW(TAG, "FILE_READ_START failed for slot %u (%s)",
                     static_cast<unsigned>(ws.id), ws.label.c_str());
            all_ok = false;
            continue;
        }

        const uint32_t save_len = reported_sz[0];
        if (save_len > 0) {
            if ((ws.max_size > 0 && save_len > ws.max_size) ||
                static_cast<uint64_t>(ws.address) + save_len > 0xF000'0000ULL) {
                ESP_LOGE(TAG, "Slot %u (%s) reported out-of-bounds save size %lu (max=%lu, addr=0x%08lX)",
                         static_cast<unsigned>(ws.id), ws.label.c_str(),
                         static_cast<unsigned long>(save_len),
                         static_cast<unsigned long>(ws.max_size),
                         static_cast<unsigned long>(ws.address));
                all_ok = false;
                uint32_t rend[2] = {cmd::FILE_READ_END, ws.id};
                run_cmd(rend, {}, 1000);
                continue;
            }
            if (status_cb) {
                status_cb(TRW("SAVING CORE DATA...", 40), ws.label.c_str());
            }
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);

            const std::string tmp_sav = ws.path + ".tmp";
            bool save_ok = false;
            {
                ScopedFile f(std::fopen(tmp_sav.c_str(), "wb"));
                if (f) {
                    save_ok = true;
                    uint32_t pos = 0;
                    uint32_t next_yield = 256u * 1024u;
                    while (pos < save_len) {
                        size_t n = std::min<size_t>(CHUNK, save_len - pos);
                        if (fpga_.read_block(ws.max_hz, ws.word_size, ws.address + pos, {buf, n}) != ESP_OK ||
                            std::fwrite(buf, 1, n, f.get()) != n) {
                            save_ok = false;
                            break;
                        }
                        pos += static_cast<uint32_t>(n);
                        if (pos >= next_yield) {
                            next_yield += 256u * 1024u;
                            vTaskDelay(1); // Keep IDLE1 WDT fed on multi-MB saves/states
                        }
                    }
                    uint32_t irq_pending = 0;
                    if (save_ok &&
                        fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
                        (irq_pending & reg::irq::SPI_RESP_UNDERFLOW)) {
                        ESP_LOGE(TAG, "SPI response underflow saving slot %u (%s)",
                                 static_cast<unsigned>(ws.id), ws.path.c_str());
                        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                        save_ok = false;
                    }
                    if (save_ok && std::fflush(f.get()) != 0) save_ok = false;
                }
            }
            if (save_ok) {
                std::remove(ws.path.c_str());
                if (std::rename(tmp_sav.c_str(), ws.path.c_str()) == 0) {
                    ESP_LOGI(TAG, "Saved slot %u (%s): %lu bytes -> %s",
                             static_cast<unsigned>(ws.id), ws.label.c_str(),
                             static_cast<unsigned long>(save_len), ws.path.c_str());
                    if (out_saved_labels) out_saved_labels->push_back(ws.label);
                } else {
                    ESP_LOGE(TAG, "Failed finalizing slot %u save -> %s",
                             static_cast<unsigned>(ws.id), ws.path.c_str());
                    std::remove(tmp_sav.c_str());
                    all_ok = false;
                }
            } else {
                ESP_LOGE(TAG, "Failed saving slot %u (%s)",
                         static_cast<unsigned>(ws.id), ws.path.c_str());
                std::remove(tmp_sav.c_str());
                all_ok = false;
            }
        }

        uint32_t rend[2] = {cmd::FILE_READ_END, ws.id};
        run_cmd(rend, {}, 1000);
    }
    heap_caps_free(buf);
    return all_ok;
}

esp_err_t CoreLauncher::exit_game(bool sync_gb_cart,
                                  bool skip_save_read,
                                  const std::function<void(const char* title, const char* subtitle)>& status_cb,
                                  bool reload_boot_menu) {
    if (!running_) return ESP_OK;

    const bool was_gb_shadow              = active_gb_cart_shadow_;
    const hal::GbCartHeaderInfo exit_hdr  = shadow_gb_hdr_;
    const uint32_t exit_pre_crc           = shadow_pre_sav_crc32_;
    const std::string exit_backup_path    = shadow_backup_sav_path_;
    const bool had_batt_sram              = was_gb_shadow && exit_hdr.has_battery && exit_hdr.sram_size > 0;
    const bool want_cart_sync             = had_batt_sram && sync_gb_cart && !skip_save_read;
    bool save_finalized                   = false;

    last_cart_sync_status_ = CartSyncStatus::None;
    last_cart_sync_error_.clear();

    // Cleanly remove focus before asserting CORE_HALT (matches restart_core() and avoids mid-bus halts)
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);
    fpga_.write_u32(reg::CTRL_FOCUS, 0);
    uint32_t unfocus_req[2] = {cmd::NOTIFY_FOCUS, 0};
    run_cmd(unfocus_req, {}, 250);

    uint32_t halt_req[1] = {cmd::CORE_HALT};
    run_cmd(halt_req, {}, 500);
    vTaskDelay(pdMS_TO_TICKS(5));

    // Match stock persist_files(): sync & close any open on-demand file BEFORE opening other save files
    close_on_demand_file();

    if (!skip_save_read && active_sav_size_ > 0 && !active_sav_path_.empty()) {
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
                    size_t chunk_sz = 8 * 1024;
                    uint8_t* buf = nullptr;
                    for (size_t try_sz : {size_t{8 * 1024}, size_t{4 * 1024}, size_t{2 * 1024}}) {
                        buf = static_cast<uint8_t*>(heap_caps_malloc(try_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                        if (buf) {
                            chunk_sz = try_sz;
                            break;
                        }
                    }
                    if (buf) {
                        save_ok = true;
                        uint32_t pos = 0;
                        while (pos < save_len) {
                            size_t n = std::min<size_t>(chunk_sz, save_len - pos);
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
                    save_finalized = true;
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

    // Persist ALL writable preloaded slots for external cores (floppies, SRAM, Controller Pak, PRAM, states)
    if (!skip_save_read && !active_ext_writable_slots_.empty()) {
        persist_external_writable_slots(/*only_save_on_pause=*/false, status_cb, nullptr);
    }

    if (want_cart_sync && save_finalized && !exit_backup_path.empty()) {
        // Persist durable raw-SRAM backup on SD BEFORE unloading gameboy.bit.hs or touching cart
        if (!copy_file_atomic(active_sav_path_, exit_backup_path, exit_hdr.sram_size)) {
            ESP_LOGE(TAG, "Failed copying durable cart save backup to %s", exit_backup_path.c_str());
            save_finalized = false;
        }
    }

    if (imu_) {
        imu_->enable_accel(false);
        imu_->enable_gyro(false);
    }
    if (!active_ext_core_id_.empty()) {
        save_external_core_state(active_ext_core_id_, active_ext_file_paths_, active_ext_setting_vals_);
    }
    on_demand_files_.clear();
    active_ext_core_id_.clear();
    active_ext_core_ver_.clear();
    active_ext_files_.clear();
    active_ext_dir_.clear();
    active_disc_idx_ = -1;
    active_disc_path_.clear();
    active_ext_settings_.clear();
    active_ext_setting_vals_.clear();
    active_ext_file_paths_.clear();
    active_ext_writable_slots_.clear();

    const bool was_phys = active_is_physical_cart_;
    const bool was_ext_cart_pwr = active_cart_powered_;
    active_cart_powered_ = false;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    active_gb_cart_shadow_ = false;
    if ((was_phys && !was_gb_shadow) || was_ext_cart_pwr) {
        cart_power_off_and_discharge(60);
    } else {
        gpio_set_level(PIN_CART_POWER, 0);
    }

    // Skip boot.bit.hs reprogram during Reboot/Power Off unless physical cart SRAM sync needs LkCartClient
    const bool need_boot = reload_boot_menu || want_cart_sync;
    esp_err_t boot_err = ESP_OK;
    if (need_boot) {
        boot_err = load_boot_menu();
    } else {
        running_     = false;
        active_sys_  = SystemType::Unknown;
        clear_cheats_state();
    }

    if (was_gb_shadow) {
        // Ephemeral temp ROM + temp .sav are always cleaned up on exit (durable backup lives in cart_saves/)
        cleanup_ephemeral_cart_shadow();

        if (!had_batt_sram) {
            last_cart_sync_status_ = CartSyncStatus::None;
        } else if (!want_cart_sync) {
            last_cart_sync_status_ = CartSyncStatus::Skipped;
            ESP_LOGI(TAG, "GB/GBC cart SRAM sync skipped by user/BIOS exit; physical cart untouched");
        } else if (!save_finalized || boot_err != ESP_OK) {
            last_cart_sync_status_ = CartSyncStatus::Failed;
            last_cart_sync_error_  = !save_finalized ? TRW("Failed reading save from FPGA", 39)
                                                     : TRW("Failed loading boot bitstream", 39);
        } else {
            uint32_t post_crc = 0;
            const bool crc_ok = hal::LkCartClient::compute_sram_file_crc32(
                exit_backup_path, exit_hdr.sram_size, exit_hdr.mbc_family == 2, post_crc);
            if (!crc_ok) {
                last_cart_sync_status_ = CartSyncStatus::Failed;
                last_cart_sync_error_  = TRW("Failed reading SD save backup", 39);
            } else if (post_crc == exit_pre_crc) {
                last_cart_sync_status_ = CartSyncStatus::Unchanged;
                ESP_LOGI(TAG, "GB/GBC cart SRAM unchanged (CRC=%08lX); cart left untouched",
                         static_cast<unsigned long>(post_crc));
            } else {
                pending_sync_hdr_      = exit_hdr;
                pending_sync_sav_path_ = exit_backup_path;
                pending_sync_crc32_    = post_crc;
                pending_sync_valid_    = true;
                if (status_cb) {
                    status_cb(TRW("WRITING SAVE TO CART...", 40), TRW("Do not remove cartridge", 40));
                }
                std::string sync_err;
                retry_shadow_save_sync(sync_err);
            }
        }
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

struct CoreLauncher::OnDemandHandle {
    uint16_t    id{0xFFFFu};
    uint32_t    last_used{0};
    std::string path;
    bool        use_fatfs{false};
    bool        read_only{true};
    bool        dirty{false};
    FIL         fil{};
    DWORD*      cltbl{nullptr};
    int         fd{-1};

    void detach_cltbl() {
#if FF_USE_FASTSEEK
        fil.cltbl = nullptr;
        if (cltbl) {
            ff_memfree(cltbl);
            cltbl = nullptr;
        }
#endif
    }
};

void CoreLauncher::sync_on_demand_file() {
    for (auto*& h : od_handles_) {
        if (!h || h->read_only) continue;
        if (h->use_fatfs) {
            if (h->dirty) {
                if (f_sync(&h->fil) == FR_OK) {
                    h->dirty = false;
                } else if (f_error(&h->fil) != 0) {
                    close_on_demand_handle(h);
                }
            }
        } else if (h->fd >= 0 && h->dirty) {
            if (::fsync(h->fd) == 0) {
                h->dirty = false;
            }
        }
    }
}

void CoreLauncher::close_on_demand_handle(OnDemandHandle*& slot_ptr) {
    OnDemandHandle* h = slot_ptr;
    if (!h) return;
    slot_ptr = nullptr;
    if (h->use_fatfs) {
        if (!h->read_only && h->dirty && f_error(&h->fil) == 0) {
            f_sync(&h->fil);
        }
        h->detach_cltbl();
        f_close(&h->fil);
    } else if (h->fd >= 0) {
        if (!h->read_only && h->dirty) {
            ::fsync(h->fd);
        }
        ::close(h->fd);
        h->fd = -1;
    }
    delete h;
}

void CoreLauncher::close_on_demand_file() {
    for (auto*& h : od_handles_) {
        close_on_demand_handle(h);
    }
    od_lru_seq_ = 0;
}

bool CoreLauncher::ensure_od_dma_buf() {
    if (od_dma_buf_ && od_dma_buf_sz_ > 0) return true;
    static constexpr size_t kTrySizes[] = {16 * 1024, 8 * 1024, 4 * 1024, 1024};
    for (size_t sz : kTrySizes) {
        auto* p = static_cast<uint8_t*>(heap_caps_malloc(sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (p) {
            od_dma_buf_    = p;
            od_dma_buf_sz_ = sz;
            return true;
        }
    }
    ESP_LOGE(TAG, "Failed to allocate on-demand DMA buffer");
    return false;
}

void CoreLauncher::free_od_dma_buf() {
    if (od_dma_buf_) {
        heap_caps_free(od_dma_buf_);
        od_dma_buf_    = nullptr;
        od_dma_buf_sz_ = 0;
    }
}

CoreLauncher::OnDemandHandle* CoreLauncher::ensure_on_demand_open(uint16_t file_id,
                                                                  const OnDemandEntry*& out_entry,
                                                                  uint32_t& out_err_status) {
    out_entry = nullptr;
    for (const auto& e : on_demand_files_) {
        if (e.id == file_id) {
            out_entry = &e;
            break;
        }
    }
    if (!out_entry || out_entry->path.empty()) {
        out_err_status = cmd::FILE_STATUS_ERR_INVALID_FILE;
        return nullptr;
    }

    // Cache hit in 4-slot LRU handle table
    for (auto*& slot : od_handles_) {
        if (slot && slot->id == file_id) {
            if (slot->use_fatfs && f_error(&slot->fil) != 0) {
                // Evict poisoned FatFs handle so it cleanly re-opens below
                close_on_demand_handle(slot);
                break;
            }
            slot->last_used = ++od_lru_seq_;
            out_err_status  = cmd::FILE_STATUS_OK;
            return slot;
        }
    }

    // Evict any cached handle pointing at the same SD path (CONFIG_FATFS_FS_LOCK=0 forbids aliasing)
    for (auto*& slot : od_handles_) {
        if (slot && slot->path == out_entry->path) {
            close_on_demand_handle(slot);
        }
    }

    // Pick a free slot or evict the least-recently-used handle
    size_t target_idx = MAX_OPEN_OD;
    for (size_t i = 0; i < MAX_OPEN_OD; ++i) {
        if (!od_handles_[i]) { target_idx = i; break; }
    }
    if (target_idx == MAX_OPEN_OD) {
        target_idx = 0;
        for (size_t i = 1; i < MAX_OPEN_OD; ++i) {
            if (od_handles_[i]->last_used < od_handles_[target_idx]->last_used) {
                target_idx = i;
            }
        }
        close_on_demand_handle(od_handles_[target_idx]);
    }

    auto* h = new (std::nothrow) OnDemandHandle{};
    if (!h) {
        out_err_status = cmd::FILE_STATUS_ERR_IO;
        return nullptr;
    }
    h->id        = file_id;
    h->last_used = ++od_lru_seq_;
    h->path      = out_entry->path;
    h->read_only = out_entry->read_only;

    // Prefer native FatFs FIL on /sdcard so unsigned 32-bit FSIZE_t handles full 0..4 GiB-1
    // FAT32 images (e.g. 3.2 GB AmigaVision .hdf) without ESP32-S3 signed 32-bit off_t overflow.
    std::string fat_path;
    if (hal::SdCard::to_fatfs_path(out_entry->path, fat_path)) {
        const BYTE mode = out_entry->read_only
                              ? static_cast<BYTE>(FA_READ | FA_OPEN_EXISTING)
                              : static_cast<BYTE>(FA_READ | FA_WRITE | FA_OPEN_ALWAYS);
        std::memset(&h->fil, 0, sizeof(FIL));
        FRESULT fr = f_open(&h->fil, fat_path.c_str(), mode);
        if (fr != FR_OK) {
            ESP_LOGE(TAG, "f_open on-demand id=%u (%s) failed: fr=%d",
                     file_id, fat_path.c_str(), static_cast<int>(fr));
            delete h;
            out_err_status = (out_entry->read_only && (fr == FR_NO_FILE || fr == FR_NO_PATH))
                                 ? cmd::FILE_STATUS_ERR_INVALID_FILE
                                 : cmd::FILE_STATUS_ERR_IO;
            return nullptr;
        }
        h->use_fatfs = true;

#if FF_USE_FASTSEEK
        // Build a FastSeek Cluster Link Map Table for O(1) random seeks across multi-GB images.
        // Safe for read-write fixed-size images (.hdf) as long as cltbl is detached before growth/truncate.
        if (f_size(&h->fil) > 0) {
            static constexpr DWORD kInitClmt = 64u;   // 256 B (handles up to 30 fragments; grows on demand)
            static constexpr DWORD kMaxClmt  = 2048u; // Up to 8 KiB (~1,022 fragments)
            auto* tbl = static_cast<DWORD*>(ff_memalloc(sizeof(DWORD) * kInitClmt));
            if (tbl) {
                tbl[0]       = kInitClmt;
                h->fil.cltbl = tbl;
                FRESULT lr   = f_lseek(&h->fil, CREATE_LINKMAP);
                if (lr == FR_NOT_ENOUGH_CORE) {
                    const DWORD needed = tbl[0];
                    h->fil.cltbl = nullptr;
                    ff_memfree(tbl);
                    tbl = nullptr;
                    if (needed > kInitClmt && needed <= kMaxClmt) {
                        tbl = static_cast<DWORD*>(ff_memalloc(sizeof(DWORD) * needed));
                        if (tbl) {
                            tbl[0]       = needed;
                            h->fil.cltbl = tbl;
                            lr = f_lseek(&h->fil, CREATE_LINKMAP);
                        }
                    }
                }
                if (lr == FR_OK && tbl) {
                    h->cltbl = tbl;
                    ESP_LOGI(TAG, "On-demand id=%u (%lu B): FastSeek CLMT active (%lu entries)",
                             file_id, static_cast<unsigned long>(f_size(&h->fil)),
                             static_cast<unsigned long>(tbl[0]));
                } else {
                    h->fil.cltbl = nullptr;
                    if (tbl) ff_memfree(tbl);
                    // In FatFs R0.16, FR_DISK_ERR/FR_INT_ERR latches fil.err permanently; never cache an aborted FIL!
                    if (lr != FR_NOT_ENOUGH_CORE || f_error(&h->fil) != 0) {
                        ESP_LOGE(TAG, "On-demand id=%u: FastSeek CLMT I/O error (fr=%d, err=%d)",
                                 file_id, static_cast<int>(lr), static_cast<int>(f_error(&h->fil)));
                        f_close(&h->fil);
                        delete h;
                        out_err_status = cmd::FILE_STATUS_ERR_IO;
                        return nullptr;
                    }
                    ESP_LOGW(TAG, "On-demand id=%u: FastSeek CLMT skipped (fragmented), using normal seek",
                             file_id);
                }
            }
        }
#endif
    } else {
        const int flags = out_entry->read_only ? O_RDONLY : (O_RDWR | O_CREAT);
        const int fd    = ::open(out_entry->path.c_str(), flags, 0644);
        if (fd < 0) {
            ESP_LOGE(TAG, "Failed to open on-demand file id=%u (%s)", file_id, out_entry->path.c_str());
            delete h;
            out_err_status = cmd::FILE_STATUS_ERR_IO;
            return nullptr;
        }
        h->use_fatfs = false;
        h->fd        = fd;
    }

    od_handles_[target_idx] = h;
    out_err_status = cmd::FILE_STATUS_OK;
    return h;
}

bool CoreLauncher::handle_single_core_request() {
    uint32_t status = 0;
    if (fpga_.read_u32(reg::CTRL_CMD_CORE, status) != ESP_OK || (status & 0b1011u) != 0b1000u) {
        return false;
    }

    alignas(4) uint32_t words[6]{};
    if (fpga_.read_block(10'000'000, hal::WordSize::Bits32, reg::CMD_CORE_BASE,
                         {reinterpret_cast<uint8_t*>(words), sizeof(words)}) != ESP_OK) {
        fpga_.write_u32(reg::CTRL_CMD_CORE, 0b1011u);
        return true;
    }

    const uint32_t cmd_id = words[0];
    const uint32_t* p     = words + 1;
    alignas(4) uint32_t res[3]{0, 0, 0};
    bool ok = false;

    if (cmd_id < cmd::FILE_GET_SIZE || cmd_id > cmd::FILE_FLUSH) {
        ESP_LOGW(TAG, "Unknown core request 0x%04lX", static_cast<unsigned long>(cmd_id));
        fpga_.write_u32(reg::CTRL_CMD_CORE, 0b1011u);
        return true;
    }

    // Mark command as BUSY (0b1100) while servicing file I/O
    fpga_.write_u32(reg::CTRL_CMD_CORE, 0b1100u);

    const OnDemandEntry* entry = nullptr;
    uint32_t err_st = cmd::FILE_STATUS_OK;
    OnDemandHandle* h = nullptr;
    if (p[0] > 0xFFFFu) {
        err_st = cmd::FILE_STATUS_ERR_INVALID_FILE;
    } else {
        const uint16_t file_id = static_cast<uint16_t>(p[0]);
        h = ensure_on_demand_open(file_id, entry, err_st);
    }

    // Checked FPGA block write with SPI_REQ_OVERFLOW guard + real hardware clock step-down
    auto checked_fpga_write = [&](uint32_t base_hz, uint32_t dst_addr, const uint8_t* data, size_t len) -> bool {
        uint32_t cur_hz = hal::FpgaBus::quantize_clock_hz(base_hz);
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (attempt > 0) {
                const uint32_t next_hz = hal::FpgaBus::next_slower_hz(cur_hz);
                if (next_hz == 0) break;
                cur_hz = next_hz;
            }
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
            if (fpga_.write_block(cur_hz, hal::WordSize::Bits32, dst_addr, {data, len}) != ESP_OK) {
                continue;
            }
            uint32_t irq_p = 0;
            if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                (irq_p & reg::irq::SPI_REQ_OVERFLOW)) {
                fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
                ESP_LOGW(TAG, "On-demand FILE_READ SPI_REQ_OVERFLOW @ %lu Hz (retry %d)",
                         static_cast<unsigned long>(cur_hz), attempt + 1);
                continue;
            }
            return true;
        }
        return false;
    };

    // Checked FPGA block read with SPI_RESP_UNDERFLOW guard + real hardware clock step-down BEFORE writing to SD
    auto checked_fpga_read = [&](uint32_t base_hz, uint32_t src_addr, uint8_t* dst, size_t len) -> bool {
        uint32_t cur_hz = hal::FpgaBus::quantize_clock_hz(base_hz);
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (attempt > 0) {
                const uint32_t next_hz = hal::FpgaBus::next_slower_hz(cur_hz);
                if (next_hz == 0) break;
                cur_hz = next_hz;
            }
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            if (fpga_.read_block(cur_hz, hal::WordSize::Bits32, src_addr, {dst, len}) != ESP_OK) {
                continue;
            }
            uint32_t irq_p = 0;
            if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
                fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                ESP_LOGW(TAG, "On-demand FILE_WRITE SPI_RESP_UNDERFLOW @ %lu Hz (retry %d)",
                         static_cast<unsigned long>(cur_hz), attempt + 1);
                continue;
            }
            return true;
        }
        return false;
    };

    if (!h || !entry) {
        res[0] = err_st;
        ok = false;
    } else if (cmd_id == cmd::FILE_GET_SIZE) {
        if (h->use_fatfs) {
            const uint64_t sz = static_cast<uint64_t>(f_size(&h->fil));
            res[0] = cmd::FILE_STATUS_OK;
            res[1] = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
            res[2] = static_cast<uint32_t>(sz >> 32);
            ok = true;
        } else {
            struct stat st{};
            if (::fstat(h->fd, &st) == 0) {
                const uint64_t sz = (sizeof(st.st_size) == 4)
                                        ? static_cast<uint64_t>(static_cast<uint32_t>(st.st_size))
                                        : ((st.st_size >= 0) ? static_cast<uint64_t>(st.st_size) : 0ULL);
                res[0] = cmd::FILE_STATUS_OK;
                res[1] = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
                res[2] = static_cast<uint32_t>(sz >> 32);
                ok = true;
            } else {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            }
        }
    } else if (cmd_id == cmd::FILE_SET_SIZE) {
        const uint64_t max_off = h->use_fatfs
                                     ? static_cast<uint64_t>(UINT32_MAX)
                                     : ((sizeof(off_t) >= 8) ? (UINT64_MAX / 2ULL)
                                                             : static_cast<uint64_t>(INT32_MAX));
        const uint64_t new_sz = (static_cast<uint64_t>(p[2]) << 32) | p[1];
        if (entry->read_only) {
            res[0] = cmd::FILE_STATUS_ERR_INVALID_FILE;
        } else if (new_sz > max_off ||
                   (entry->max_size != 0 && new_sz > entry->max_size) ||
                   (entry->exact_size != 0 && new_sz != entry->exact_size)) {
            res[0] = cmd::FILE_STATUS_ERR_BOUNDS;
        } else if (h->use_fatfs) {
            const FSIZE_t cur_sz = f_size(&h->fil);
            const FSIZE_t target = static_cast<FSIZE_t>(new_sz);
            if (target == cur_sz) {
                res[0] = cmd::FILE_STATUS_OK;
                ok = true;
            } else if (target < cur_sz) {
                h->detach_cltbl();
                if (f_lseek(&h->fil, target) == FR_OK && f_truncate(&h->fil) == FR_OK) {
                    h->dirty = true;
                    res[0] = cmd::FILE_STATUS_OK;
                    ok = true;
                } else {
                    res[0] = cmd::FILE_STATUS_ERR_IO;
                }
            } else if (!ensure_od_dma_buf()) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else {
                h->detach_cltbl();
                if (f_lseek(&h->fil, cur_sz) != FR_OK) {
                    res[0] = cmd::FILE_STATUS_ERR_IO;
                } else {
                    std::memset(od_dma_buf_, 0, od_dma_buf_sz_);
                    uint32_t rem = static_cast<uint32_t>(target - cur_sz);
                    uint32_t since_yield = 0;
                    ok = true;
                    while (rem > 0) {
                        const UINT chunk = static_cast<UINT>(std::min<uint32_t>(
                            static_cast<uint32_t>(od_dma_buf_sz_), rem));
                        UINT bw = 0;
                        if (f_write(&h->fil, od_dma_buf_, chunk, &bw) != FR_OK || bw != chunk) {
                            if (bw > 0) h->dirty = true;
                            ok = false;
                            break;
                        }
                        h->dirty = true;
                        rem -= bw;
                        since_yield += bw;
                        if (since_yield >= 1024u * 1024u) {
                            since_yield = 0;
                            vTaskDelay(1);
                        }
                    }
                    res[0] = ok ? cmd::FILE_STATUS_OK : cmd::FILE_STATUS_ERR_IO;
                }
            }
        } else if (::ftruncate(h->fd, static_cast<off_t>(new_sz)) == 0) {
            h->dirty = true;
            res[0] = cmd::FILE_STATUS_OK;
            ok = true;
        } else {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        }
    } else if (cmd_id == cmd::FILE_READ) {
        const uint64_t max_off = h->use_fatfs
                                     ? static_cast<uint64_t>(UINT32_MAX)
                                     : ((sizeof(off_t) >= 8) ? (UINT64_MAX / 2ULL)
                                                             : static_cast<uint64_t>(INT32_MAX));
        const uint32_t addr   = p[1];
        const uint64_t offset = (static_cast<uint64_t>(p[3]) << 32) | p[2];
        const uint32_t length = p[4];
        res[0] = cmd::FILE_STATUS_OK;
        res[1] = 0;

        if (offset > max_off || static_cast<uint64_t>(addr) + length > 0xF000'0000ULL) {
            res[0] = cmd::FILE_STATUS_ERR_BOUNDS;
        } else if (length == 0) {
            ok = true;
        } else if (h->use_fatfs) {
            // Check EOF BEFORE f_lseek so reading at/past EOF on a writable file never expands it.
            const uint64_t cur_sz = static_cast<uint64_t>(f_size(&h->fil));
            if (offset >= cur_sz) {
                ok = true;
            } else if (!ensure_od_dma_buf()) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else if (f_lseek(&h->fil, static_cast<FSIZE_t>(offset)) != FR_OK) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else {
                const uint64_t hz64 = static_cast<uint64_t>(entry->max_transfer_khz) * 2000ULL;
                const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 20'000'000ULL));
                uint32_t transferred = 0;
                uint32_t since_yield = 0;
                ok = true;
                while (transferred < length) {
                    const UINT want = static_cast<UINT>(std::min<size_t>(od_dma_buf_sz_, length - transferred));
                    UINT br = 0;
                    if (f_read(&h->fil, od_dma_buf_, want, &br) != FR_OK) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    if (br == 0) break; // Natural EOF
                    // SpiReceiverFifo commits Bits32 words every 4 bytes; pad trailing 1-3 bytes with 0
                    // so final bytes of unaligned files (.cue, n64savedb.txt, etc.) are never dropped.
                    size_t tx_len = static_cast<size_t>(br);
                    if ((tx_len & 3u) != 0u) {
                        const size_t pad = 4u - (tx_len & 3u);
                        std::memset(od_dma_buf_ + tx_len, 0, pad);
                        tx_len += pad;
                    }
                    if (!checked_fpga_write(max_hz, addr + transferred, od_dma_buf_, tx_len)) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    transferred += static_cast<uint32_t>(br);
                    since_yield += static_cast<uint32_t>(br);
                    if (br < want) break; // Hit EOF after transmitting final padded chunk
                    if (since_yield >= 1024u * 1024u) {
                        since_yield = 0;
                        vTaskDelay(1);
                    }
                }
                res[1] = transferred;
            }
        } else {
            struct stat st{};
            const uint64_t cur_sz = (::fstat(h->fd, &st) == 0 && st.st_size >= 0)
                                        ? static_cast<uint64_t>(st.st_size)
                                        : 0ULL;
            if (offset >= cur_sz) {
                ok = true;
            } else if (!ensure_od_dma_buf()) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else if (::lseek(h->fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else {
                const uint64_t hz64 = static_cast<uint64_t>(entry->max_transfer_khz) * 2000ULL;
                const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 20'000'000ULL));
                uint32_t transferred = 0;
                uint32_t since_yield = 0;
                ok = true;
                while (transferred < length) {
                    const size_t want = std::min<size_t>(od_dma_buf_sz_, length - transferred);
                    size_t got = 0;
                    bool read_err = false;
                    while (got < want) {
                        const ssize_t r = ::read(h->fd, od_dma_buf_ + got, want - got);
                        if (r < 0) { read_err = true; break; }
                        if (r == 0) break; // Natural EOF
                        got += static_cast<size_t>(r);
                    }
                    if (read_err) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    if (got == 0) break;
                    size_t tx_len = got;
                    if ((tx_len & 3u) != 0u) {
                        const size_t pad = 4u - (tx_len & 3u);
                        std::memset(od_dma_buf_ + tx_len, 0, pad);
                        tx_len += pad;
                    }
                    if (!checked_fpga_write(max_hz, addr + transferred, od_dma_buf_, tx_len)) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    transferred += static_cast<uint32_t>(got);
                    since_yield += static_cast<uint32_t>(got);
                    if (got < want) break;
                    if (since_yield >= 1024u * 1024u) {
                        since_yield = 0;
                        vTaskDelay(1);
                    }
                }
                res[1] = transferred;
            }
        }
    } else if (cmd_id == cmd::FILE_WRITE) {
        const uint64_t max_off = h->use_fatfs
                                     ? static_cast<uint64_t>(UINT32_MAX)
                                     : ((sizeof(off_t) >= 8) ? (UINT64_MAX / 2ULL)
                                                             : static_cast<uint64_t>(INT32_MAX));
        const uint32_t addr   = p[1];
        const uint64_t offset = (static_cast<uint64_t>(p[3]) << 32) | p[2];
        const uint32_t length = p[4];
        const uint64_t end    = offset + static_cast<uint64_t>(length);
        const bool     ovf    = (end < offset);
        res[0] = cmd::FILE_STATUS_OK;
        res[1] = 0;

        if (entry->read_only) {
            res[0] = cmd::FILE_STATUS_ERR_INVALID_FILE;
        } else if (ovf || end > max_off ||
                   static_cast<uint64_t>(addr) + length > 0xF000'0000ULL ||
                   (entry->max_size != 0 && end > entry->max_size) ||
                   (entry->exact_size != 0 && end > entry->exact_size)) {
            res[0] = cmd::FILE_STATUS_ERR_BOUNDS;
        } else if (length == 0) {
            ok = true;
        } else if (h->use_fatfs) {
            // Allocate DMA buffer BEFORE f_lseek so an OOM failure can never expand the file on disk.
            if (!ensure_od_dma_buf()) {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            } else {
                const uint64_t prev_sz = static_cast<uint64_t>(f_size(&h->fil));
                // FastSeek CLMT covers only the existing cluster chain; detach if this write grows the file.
                if (h->cltbl && end > prev_sz) {
                    h->detach_cltbl();
                }
                const FSIZE_t target_ofs = static_cast<FSIZE_t>(offset);
                if (f_lseek(&h->fil, target_ofs) != FR_OK || f_tell(&h->fil) != target_ofs) {
                    if (static_cast<uint64_t>(f_size(&h->fil)) != prev_sz) h->dirty = true;
                    res[0] = cmd::FILE_STATUS_ERR_IO;
                } else {
                    if (static_cast<uint64_t>(f_size(&h->fil)) != prev_sz) h->dirty = true;
                    const uint64_t hz64 = static_cast<uint64_t>(entry->max_transfer_khz) * 2000ULL;
                    const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 10'000'000ULL));
                    uint32_t transferred = 0;
                    uint32_t since_yield = 0;
                    ok = true;
                    while (transferred < length) {
                        const UINT want = static_cast<UINT>(std::min<size_t>(od_dma_buf_sz_, length - transferred));
                        if (!checked_fpga_read(max_hz, addr + transferred, od_dma_buf_, static_cast<size_t>(want))) {
                            res[0] = cmd::FILE_STATUS_ERR_IO;
                            ok = false;
                            break;
                        }
                        UINT bw = 0;
                        if (f_write(&h->fil, od_dma_buf_, want, &bw) != FR_OK || bw != want) {
                            if (bw > 0) {
                                h->dirty = true;
                                transferred += static_cast<uint32_t>(bw);
                            }
                            res[0] = cmd::FILE_STATUS_ERR_IO;
                            ok = false;
                            break;
                        }
                        h->dirty = true;
                        transferred += static_cast<uint32_t>(want);
                        since_yield += static_cast<uint32_t>(want);
                        if (since_yield >= 1024u * 1024u) {
                            since_yield = 0;
                            vTaskDelay(1);
                        }
                    }
                    res[1] = transferred;
                }
            }
        } else if (!ensure_od_dma_buf()) {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        } else if (::lseek(h->fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        } else {
            const uint64_t hz64 = static_cast<uint64_t>(entry->max_transfer_khz) * 2000ULL;
            const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 10'000'000ULL));
            uint32_t transferred = 0;
            uint32_t since_yield = 0;
            ok = true;
            while (transferred < length) {
                const size_t want = std::min<size_t>(od_dma_buf_sz_, length - transferred);
                if (!checked_fpga_read(max_hz, addr + transferred, od_dma_buf_, want)) {
                    res[0] = cmd::FILE_STATUS_ERR_IO;
                    ok = false;
                    break;
                }
                size_t written = 0;
                while (written < want) {
                    ssize_t w = ::write(h->fd, od_dma_buf_ + written, want - written);
                    if (w <= 0) {
                        res[0] = cmd::FILE_STATUS_ERR_IO;
                        ok = false;
                        break;
                    }
                    h->dirty = true;
                    written += static_cast<size_t>(w);
                }
                transferred += static_cast<uint32_t>(written);
                if (!ok) break;
                since_yield += static_cast<uint32_t>(want);
                if (since_yield >= 1024u * 1024u) {
                    since_yield = 0;
                    vTaskDelay(1);
                }
            }
            res[1] = transferred;
        }
    } else if (cmd_id == cmd::FILE_FLUSH) {
        if (h->use_fatfs) {
            if (f_sync(&h->fil) == FR_OK) {
                h->dirty = false;
                res[0] = cmd::FILE_STATUS_OK;
                ok = true;
            } else {
                res[0] = cmd::FILE_STATUS_ERR_IO;
            }
        } else if (::fsync(h->fd) == 0) {
            h->dirty = false;
            res[0] = cmd::FILE_STATUS_OK;
            ok = true;
        } else {
            res[0] = cmd::FILE_STATUS_ERR_IO;
        }
    }

    // If a transient FatFs I/O error latched FIL.err != 0, evict the handle so the core's next retry re-opens cleanly
    if (h && h->use_fatfs && f_error(&h->fil) != 0) {
        for (auto*& slot : od_handles_) {
            if (slot == h) {
                close_on_demand_handle(slot);
                break;
            }
        }
    }

    if (!ok) {
        ESP_LOGW(TAG, "Core request 0x%04lX failed: file_id=%lu st=%lu p1=0x%08lX p2=0x%08lX p4=%lu",
                 static_cast<unsigned long>(cmd_id),
                 static_cast<unsigned long>(p[0]),
                 static_cast<unsigned long>(res[0]),
                 static_cast<unsigned long>(p[1]),
                 static_cast<unsigned long>(p[2]),
                 static_cast<unsigned long>(p[4]));
    }

    fpga_.write_block(10'000'000, hal::WordSize::Bits32, reg::CMD_CORE_BASE,
                      {reinterpret_cast<const uint8_t*>(res), sizeof(res)});
    fpga_.write_u32(reg::CTRL_CMD_CORE, ok ? 0b1010u : 0b1011u);
    return true;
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
        if (active_gb_cart_shadow_) return active_phys_cart_.valid();
        // Direct physical GB/GBC runs pure stock hardware; physical GBA supports native EWRAM/BIOS cheats
        return active_sys_ == SystemType::GBA && active_phys_cart_.valid();
    }
    return CheatEngine::is_system_supported(active_sys_, active_rom_path_);
}

bool CoreLauncher::active_snes_wram_direct() const {
    return active_sys_ == SystemType::SNES || active_ext_core_id_ == "jeremy.SNES";
}

bool CoreLauncher::active_rom_writes_supported_live() const {
    if (active_is_physical_cart_ && !active_gb_cart_shadow_) return false;
    // danisla/gamebub-snes ("SNES") and danisla/gamebub-nes ("NES") gate SDRAM writes on regRomLoading
    if (active_ext_core_id_ == "SNES" || active_ext_core_id_ == "NES") {
        return false;
    }
    return true;
}

void CoreLauncher::prewarm_cheat_catalog(SystemType sys, const std::string& rom_path, uint32_t sav_size,
                                         bool is_cgb, const GbaBiosHookInfo* gba_bios,
                                         bool snes_wram_direct, const std::string* explicit_cht) {
    const std::string explicit_path = explicit_cht ? *explicit_cht : std::string();
    if (rom_path.empty() || !CheatEngine::catalog_cache_cold(sys, rom_path, explicit_path)) return;
    struct stat rst{};
    if (stat(rom_path.c_str(), &rst) != 0 || rst.st_size <= 0) return;

    ::gemos_set_crash_crumb("cheat_prewarm");
    ESP_LOGI(TAG, "Building cheat catalog before core load (free=%u, largest=%u)",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    clear_cheats_state();
    cheats_.load_for_rom(sys, rom_path, 0x3000'0000u, static_cast<uint32_t>(rst.st_size), sav_size,
                         is_cgb, gba_bios, snes_wram_direct, explicit_path);
    // Only the on-SD cache matters here; release all in-RAM catalog state so it cannot fragment the heap.
    clear_cheats_state();
}

void CoreLauncher::prepare_stream_rom_cheats(SystemType eff_sys,
                                             const std::string& rom_path,
                                             uint32_t rom_sdram_base,
                                             uint32_t rom_size,
                                             uint32_t sav_size,
                                             bool snes_wram_direct,
                                             std::vector<std::pair<uint32_t, uint8_t>>& out_overrides) {
    out_overrides.clear();
    clear_cheats_state();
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
    if (!rom_path.empty()) {
        if (cheats_.has_cheats()) {
            ESP_LOGI(TAG, "Cheats ready: %u in catalog", static_cast<unsigned>(cheats_.supported_count()));
        } else if (!CheatEngine::has_cheat_file(active_sys_, rom_path)) {
            ESP_LOGI(TAG, "Cheats: no .cht file for this ROM (use ROM Options > Download cheats)");
        } else {
            ESP_LOGW(TAG, "Cheats: .cht file found but no usable cheats were loaded (free=%u, largest=%u)",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        }
    }
    compact_cheats();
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
    compact_cheats();
}

void CoreLauncher::compact_cheats() {
    cheats_.compact_for_gameplay();
}

bool CoreLauncher::ensure_cheats_loaded() {
    if (!running_ || !supports_cheats()) return false;
    if (!cheats_.is_compacted()) return cheats_.has_cheats();

    if (active_is_physical_cart_) {
        if (!active_phys_cart_.valid()) return false;
        const std::string cart_cht = CheatEngine::resolve_physical_cart_cheat_path(active_phys_cart_);
        if (cart_cht.empty()) return false;
        if (active_gb_cart_shadow_) {
            const bool is_cgb = (active_sys_ == SystemType::GBC);
            return cheats_.expand_from_disk(active_sys_, active_rom_path_, active_rom_sdram_base_, active_rom_size_,
                                            active_sav_size_, is_cgb, nullptr, false, cart_cht);
        }
        if (active_sys_ != SystemType::GBA) return false;
        const GbaBiosHookInfo gba_bios_info = CheatEngine::inspect_gba_bios(resolve_system_file("gba.bios.bin"));
        return cheats_.expand_from_disk(SystemType::GBA, "", 0x3000'0000u, 0, 0, false,
                                        &gba_bios_info, false, cart_cht);
    }

    const SystemType eff = CheatEngine::infer_system(active_sys_, active_rom_path_);
    GbaBiosHookInfo gba_bios_info{};
    if (eff == SystemType::GBA) {
        gba_bios_info = CheatEngine::inspect_gba_bios(resolve_system_file("gba.bios.bin"));
    }
    const bool is_cgb = (active_sys_ == SystemType::GBC);
    return cheats_.expand_from_disk(eff, active_rom_path_, active_rom_sdram_base_, active_rom_size_,
                                    active_sav_size_, is_cgb,
                                    (eff == SystemType::GBA) ? &gba_bios_info : nullptr,
                                    active_snes_wram_direct());
}

bool CoreLauncher::toggle_cheat(size_t idx) {
    if (!running_) return false;
    if (cheats_.is_compacted() && !ensure_cheats_loaded()) return false;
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

bool CoreLauncher::poll_core_requests(bool* out_button_activity, uint32_t* out_vblank_count) {
    if (out_button_activity) *out_button_activity = false;
    if (out_vblank_count)    *out_vblank_count    = 0;
    if (!running_) return false;

    bool handled_req = false;
    bool dac_cleared = false;
    bool hit_cap     = false;
    for (int iter = 0; iter < 64; ++iter) {
        const bool irq_low = (gpio_get_level(PIN_IRQ) == 0);
        if (irq_low) {
            uint32_t pending = 0;
            if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, pending) != ESP_OK) break;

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
                if (handle_single_core_request()) {
                    handled_req = true;
                }
                if (iter == 63) hit_cap = true;
                continue;
            }
            if (pending == 0) {
                // Shared active-low PIN_IRQ asserted by a non-FPGA device (e.g. DAC INT1):
                // read & clear TLV320DAC3101 sticky interrupt flags once (matches stock interrupt.rs).
                if (dac_ && !dac_cleared) {
                    (void)dac_->read_interrupt_status();
                    dac_cleared = true;
                }
            } else if (gpio_get_level(PIN_IRQ) == 0) {
                // Another FPGA IRQ (e.g. CORE_REQUEST arriving concurrently with BUTTON/VBLANK)
                // kept PIN_IRQ low without generating a new falling edge — keep draining.
                continue;
            }
        }

        // Direct CTRL_CMD_CORE fallback for on-demand cores:
        // HandheldTop latches CORE_REQUEST strictly on rising edges and ESP32-S3 watches
        // PIN_IRQ on falling edges, so probing CTRL_CMD_CORE guarantees a lost or coalesced
        // IRQ edge can never deadlock CD-ROM / HDD streaming.
        if (!on_demand_files_.empty() && handle_single_core_request()) {
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::CORE_REQUEST);
            handled_req = true;
            if (iter == 63) hit_cap = true;
            continue;
        }
        break;
    }
    return hit_cap || (handled_req && (gpio_get_level(PIN_IRQ) == 0));
}

void CoreLauncher::send_external_setting(const CoreSettingSpec& spec, uint32_t val) {
    uint32_t out_val = val;
    if (spec.mask != 0) {
        uint32_t cur = 0;
        if (fpga_.read_u32(spec.address, cur) == ESP_OK) {
            out_val = (cur & spec.mask) | (val & ~spec.mask);
        } else {
            out_val = (val & ~spec.mask);
        }
    }
    fpga_.write_u32(spec.address, out_val);
}

std::string CoreLauncher::external_setting_label(size_t idx) const {
    if (idx >= active_ext_settings_.size()) return {};
    return active_ext_settings_[idx].label;
}

bool CoreLauncher::external_setting_is_action(size_t idx) const {
    if (idx >= active_ext_settings_.size()) return false;
    return active_ext_settings_[idx].kind == CoreSettingKind::Action;
}

bool CoreLauncher::external_setting_save_after(size_t idx) const {
    if (idx >= active_ext_settings_.size()) return false;
    const auto& s = active_ext_settings_[idx];
    return s.kind == CoreSettingKind::Action && s.save_after;
}

bool CoreLauncher::external_setting_resume_after(size_t idx) const {
    if (idx >= active_ext_settings_.size()) return false;
    const auto& s = active_ext_settings_[idx];
    return s.kind == CoreSettingKind::Action && s.resume_after;
}

bool CoreLauncher::external_setting_has_result(size_t idx) const {
    if (idx >= active_ext_settings_.size()) return false;
    const auto& s = active_ext_settings_[idx];
    return s.kind == CoreSettingKind::Action && s.has_result;
}

std::string CoreLauncher::poll_external_action_result(size_t idx) {
    if (!running_ || idx >= active_ext_settings_.size()) return {};
    const auto& spec = active_ext_settings_[idx];
    if (spec.kind != CoreSettingKind::Action || !spec.has_result) return {};

    const uint32_t timeout_ms = std::clamp<uint32_t>(spec.result_timeout_ms, 50u, 15000u);
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
    uint32_t value = 0;
    while (true) {
        if (gpio_get_level(PIN_IRQ) == 0) {
            poll_core_requests();
        }
        if (fpga_.read_u32(spec.result_address, value) == ESP_OK && value != 0) {
            break;
        }
        if (esp_timer_get_time() >= deadline) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(TAG, "Action '%s' result=%lu", spec.label.c_str(), static_cast<unsigned long>(value));

    for (const auto& rm : spec.result_messages) {
        if (rm.value == value) {
            // Substitute "{N}" placeholders with the active item label (or numeric value) of setting id N
            std::string out;
            const std::string& tmpl = rm.text;
            size_t pos = 0;
            while (pos < tmpl.size()) {
                const size_t open = tmpl.find('{', pos);
                if (open == std::string::npos) {
                    out.append(tmpl, pos, std::string::npos);
                    break;
                }
                out.append(tmpl, pos, open - pos);
                const size_t close = tmpl.find('}', open + 1);
                bool replaced = false;
                if (close != std::string::npos && close > open + 1) {
                    uint32_t ref_id = 0;
                    bool all_digits = true;
                    for (size_t k = open + 1; k < close; ++k) {
                        const char ch = tmpl[k];
                        if (ch < '0' || ch > '9') { all_digits = false; break; }
                        ref_id = ref_id * 10u + static_cast<uint32_t>(ch - '0');
                        if (ref_id > 0xFFFFu) { all_digits = false; break; }
                    }
                    if (all_digits) {
                        uint32_t ref_val = 0;
                        for (const auto& kv : active_ext_setting_vals_) {
                            if (kv.first == static_cast<uint16_t>(ref_id)) {
                                ref_val = kv.second;
                                break;
                            }
                        }
                        std::string label_val;
                        for (const auto& s : active_ext_settings_) {
                            if (s.id == static_cast<uint16_t>(ref_id) && s.kind == CoreSettingKind::List) {
                                for (const auto& item : s.items) {
                                    if (item.value == ref_val) {
                                        label_val = item.label;
                                        break;
                                    }
                                }
                                break;
                            }
                        }
                        if (label_val.empty()) {
                            char nbuf[16];
                            std::snprintf(nbuf, sizeof(nbuf), "%lu", static_cast<unsigned long>(ref_val));
                            label_val = nbuf;
                        }
                        out += label_val;
                        pos = close + 1;
                        replaced = true;
                    }
                }
                if (!replaced) {
                    out.push_back('{');
                    pos = open + 1;
                }
            }
            return out;
        }
    }
    if (value == 0) {
        return TRF("%s: no answer", spec.label.c_str());
    }
    return TRF("%s: result %lu", spec.label.c_str(), static_cast<unsigned long>(value));
}

bool CoreLauncher::has_save_on_pause_slots() const {
    for (const auto& ws : active_ext_writable_slots_) {
        if (ws.save_on_pause && !ws.path.empty()) return true;
    }
    return false;
}

bool CoreLauncher::persist_pause_saves(std::string* out_summary) {
    if (!running_) return false;

    // Flush any dirty writable on-demand file (e.g. .hdf) while keeping its handle and
    // FatFs FastSeek CLMT open so resume stays instant.
    sync_on_demand_file();

    std::vector<std::string> saved;
    const bool ok = persist_external_writable_slots(/*only_save_on_pause=*/true, nullptr, &saved);
    if (out_summary) {
        if (!ok) {
            *out_summary = TRW("Save failed", 35);
        } else if (saved.empty()) {
            *out_summary = TRW("Nothing saved", 35);
        } else {
            std::string s;
            for (size_t i = 0; i < saved.size(); ++i) {
                if (i > 0) s += ", ";
                s += TRF("%s saved", saved[i].c_str());
            }
            *out_summary = std::move(s);
        }
    }
    return ok;
}

std::vector<std::string> CoreLauncher::list_disc_candidates() const {
    std::vector<std::string> same_game;
    std::vector<std::string> same_ext;
    if (active_disc_path_.empty()) return same_game;

    std::string dir, stem;
    split_dir_stem(active_disc_path_, dir, stem);
    const std::string ext = CoreRegistry::extract_ext_lower(active_disc_path_);
    const std::string key = lower_ascii_copy(strip_disc_tag(stem));
    std::string open_dir = dir;
    if (open_dir.size() > 1 && open_dir.back() == '/') open_dir.pop_back();
    if (open_dir.empty()) open_dir = ".";

    constexpr size_t kMaxSameExt = 64;
    ScopedDir d(opendir(open_dir.c_str()));
    if (d) {
        struct dirent* ent = nullptr;
        while ((ent = readdir(d.get())) != nullptr) {
            if (ent->d_name[0] == '.') continue;   // ".", "..", macOS "._" resource forks
            const std::string full = dir + ent->d_name;
            if (CoreRegistry::extract_ext_lower(full) != ext) continue;
            if (!file_exists(full)) continue;
            std::string e_dir, e_stem;
            split_dir_stem(full, e_dir, e_stem);
            if (lower_ascii_copy(strip_disc_tag(e_stem)) == key) {
                same_game.push_back(full);
            } else if (same_ext.size() < kMaxSameExt) {
                same_ext.push_back(full);
            }
        }
    }
    if (std::find(same_game.begin(), same_game.end(), active_disc_path_) == same_game.end()) {
        same_game.push_back(active_disc_path_);
    }
    // Discs named differently (no Redump/TOSEC "(Disc N)" tag): offer every same-type image in the folder.
    if (same_game.size() < 2) {
        same_game.insert(same_game.end(), same_ext.begin(), same_ext.end());
    }
    std::sort(same_game.begin(), same_game.end());
    return same_game;
}

esp_err_t CoreLauncher::change_disc(const std::string& new_path, std::string& out_msg) {
    out_msg.clear();
    if (!supports_disc_change() ||
        static_cast<size_t>(active_disc_idx_) >= active_ext_files_.size()) {
        out_msg = TRW("Disc change unsupported", 35);
        return ESP_ERR_NOT_SUPPORTED;
    }
    const CoreFileSlot disc = active_ext_files_[static_cast<size_t>(active_disc_idx_)];
    if (new_path == active_disc_path_) {
        out_msg = TRW("Disc already inserted", 35);
        return ESP_ERR_INVALID_STATE;
    }
    if (!file_exists(new_path)) {
        out_msg = TRF("Cannot open %s", disc.label.c_str());
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "Changing disc (slot %u): %s -> %s", static_cast<unsigned>(disc.id),
             active_disc_path_.c_str(), new_path.c_str());

    // Only file 0 has dependents: per_disc files follow it (states, its cue/bin), game-level
    // files (memory card) stay loaded as they are.
    const bool has_dependents = (disc.id == 0);
    if (has_dependents) {
        if (!persist_external_writable_slots(/*only_save_on_pause=*/false, nullptr, nullptr,
                                             /*only_per_disc=*/true)) {
            ESP_LOGW(TAG, "Saving per-disc files for the old disc failed; continuing with disc change");
        }
    }

    // The old disc (or a file named after it) may still be open for the core.
    close_on_demand_file();

    auto set_on_demand = [&](const CoreFileSlot& slot, const std::string& path) {
        on_demand_files_.erase(std::remove_if(on_demand_files_.begin(), on_demand_files_.end(),
                                              [&](const OnDemandEntry& e) { return e.id == slot.id; }),
                               on_demand_files_.end());
        if (path.empty()) return;
        if (slot.read_only && !file_exists(path)) return;   // missing optional -> core sees invalid file
        on_demand_files_.push_back({slot.id, path, slot.read_only, slot.exact_size, slot.max_size,
                                    slot.max_transfer_khz});
    };

    if (disc.on_demand) set_on_demand(disc, new_path);
    bool remembered = false;
    for (auto& fp : active_ext_file_paths_) {
        if (fp.first == disc.id) {
            fp.second  = new_path;
            remembered = true;
        }
    }
    if (!remembered) active_ext_file_paths_.emplace_back(disc.id, new_path);

    std::vector<std::string> failed;
    if (has_dependents) {
        for (size_t i = 0; i < active_ext_files_.size(); ++i) {
            const auto& slot = active_ext_files_[i];
            if (!slot.dependent_on_0 || !slot.per_disc || slot.extensions.empty() || !slot.filename.empty()) {
                continue;
            }
            const std::string path = make_ext_path(new_path, slot.extensions[0].c_str());
            if (slot.on_demand) {
                set_on_demand(slot, path);
                continue;
            }

            const uint64_t hz64   = static_cast<uint64_t>(slot.max_transfer_khz) * 2000ULL;
            const uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 20'000'000ULL));
            const uint32_t clear_len = std::max(slot.max_size, slot.exact_size);

            std::string load_path = path;
            struct stat fst{};
            bool have_file = (stat(load_path.c_str(), &fst) == 0 && S_ISREG(fst.st_mode));
            if (have_file && !slot.blank_filename.empty() && fst.st_size <= 0) have_file = false;
            if (!have_file && !slot.blank_filename.empty()) {
                const std::string blank_path = active_ext_dir_ + "/" + slot.blank_filename;
                if (file_exists(blank_path)) {
                    load_path = blank_path;
                    have_file = true;
                }
            }

            esp_err_t err = ESP_OK;
            if (have_file) {
                const uint64_t fsz = (stat(load_path.c_str(), &fst) == 0 && fst.st_size > 0)
                                         ? static_cast<uint64_t>(fst.st_size) : 0ULL;
                if ((slot.exact_size != 0 && fsz != slot.exact_size) ||
                    (slot.max_size != 0 && fsz > slot.max_size) ||
                    static_cast<uint64_t>(slot.address) + fsz > 0xF000'0000ULL) {
                    err = ESP_ERR_INVALID_SIZE;
                } else {
                    uint32_t loaded = 0;
                    err = load_file_to_fpga(slot.id, load_path, slot.address, max_hz, slot.word_size,
                                            &loaded, nullptr, nullptr, 0, false, nullptr);
                }
            } else if (slot.initialize && clear_len > 0 &&
                       static_cast<uint64_t>(slot.address) + clear_len <= 0xF000'0000ULL) {
                err = clear_file_slot(slot.id, slot.address, clear_len, max_hz, slot.word_size);
            } else {
                // Nothing saved for the new disc yet: an empty write tells the core to drop the old data
                // (e.g. so State 1 of disc 1 cannot be loaded while disc 2 is in the drive).
                uint32_t ws_req[2] = {cmd::FILE_WRITE_START, slot.id};
                uint32_t we_req[4] = {cmd::FILE_WRITE_END, slot.id, 0, 0};
                err = run_cmd(ws_req, {}, 1000);
                if (err == ESP_OK) err = run_cmd(we_req, {}, 1000);
            }
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Loading %s for the new disc failed (%s)", slot.label.c_str(), esp_err_to_name(err));
                failed.push_back(slot.label);
            }

            // Saves made from now on belong to the new disc
            for (auto& ws : active_ext_writable_slots_) {
                if (ws.slot_idx == i) ws.path = path;
            }
        }
    }

    // Tell the core: a size-1 write to the disc's file means "the disc changed, re-read it".
    uint32_t nstart[2] = {cmd::FILE_WRITE_START, disc.id};
    uint32_t nend[4]   = {cmd::FILE_WRITE_END, disc.id, 1, 0};
    esp_err_t err = run_cmd(nstart, {}, 3000);
    if (err == ESP_OK) err = run_cmd(nend, {}, 1000);

    active_disc_path_ = new_path;
    if (disc.id == 0) {
        active_rom_path_  = new_path;
        active_rom_title_ = make_rom_title(new_path);
    }
    save_external_core_state(active_ext_core_id_, active_ext_file_paths_, active_ext_setting_vals_);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Core did not accept disc change notification (%s)", esp_err_to_name(err));
        out_msg = TRW("Core did not accept the disc", 35);
        return err;
    }
    const std::string disc_title = make_rom_title(new_path);
    if (failed.empty()) {
        out_msg = TRF("Inserted %s", disc_title.c_str());
    } else {
        out_msg = TRF("Inserted %s (%u failed)", disc_title.c_str(),
                      static_cast<unsigned>(failed.size()));
    }
    return ESP_OK;
}

std::string CoreLauncher::external_setting_value_label(size_t idx) const {
    if (idx >= active_ext_settings_.size() || idx >= active_ext_setting_vals_.size()) return {};
    const auto& spec = active_ext_settings_[idx];
    const uint32_t val = active_ext_setting_vals_[idx].second;
    if (spec.kind == CoreSettingKind::Action) return TRW("[Run]", 18);
    if (spec.kind == CoreSettingKind::Checkbox) {
        return std::string("< ") + ((val != 0) ? TRW("On", 14) : TRW("Off", 14)) + " >";
    }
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
    if (gb_run_segment_start_us_ > 0) {
        const int64_t now = esp_timer_get_time();
        if (now > gb_run_segment_start_us_) {
            gb_unpaused_run_us_ += (now - gb_run_segment_start_us_);
        }
        gb_run_segment_start_us_ = 0;
    }
    if (imu_) {
        if (active_has_accel_) imu_->enable_accel(false);
        if (active_has_gyro_)  imu_->enable_gyro(false);
    }
    // Pause via focus loss (freezes core.io.enable WITHOUT asserting core.reset,
    // unlike CORE_HALT which resets CPU/RAM and wipes unsaved progress!)
    fpga_.write_u32(reg::CTRL_FOCUS, 0);
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, darken_video ? 1u : 0u);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 0};
    esp_err_t err = run_cmd(focus_req, {}, 500);
    // Flush any dirty writable on-demand file (e.g. .hdf) on every pause/Power Menu/sleep
    // without tearing down the FatFs FastSeek CLMT (instant O(1) no-op when clean).
    sync_on_demand_file();
    return err;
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
    gb_run_segment_start_us_ = esp_timer_get_time();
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
    sync_on_demand_file();
    vTaskDelay(pdMS_TO_TICKS(5));

    // Re-apply cartridge config, RTC, and any active session cheats while core is held in reset
    apply_active_cart_cfg_and_rtc(/*init_rtc=*/active_sys_ == SystemType::GBA);

    if (active_is_physical_cart_ &&
        (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC)) {
        fpga_.write_u32(0x0000'0000, gb_cart_dmg_mode_ ? 0u : 1u); // REG_EMU_CONFIG
        if (!active_gb_cart_shadow_) {
            fpga_.write_u32(0x0000'0004, 0u); // Direct physical cartridge mode
        }
        fpga_.write_u32(0x0000'2000, 1u); // REG_RESET_ONCE
    }

    if (active_rom_writes_supported_live() || active_is_physical_cart_) {
        cheats_.reapply_hardware_cheats(fpga_);
    }
    has_prev_stats_ = false;

    uint32_t run_req[1] = {cmd::CORE_RUN};
    err = run_cmd(run_req, {}, 500);
    if (err != ESP_OK) return err;

    fpga_.write_u32(reg::CTRL_VIBRATE, 1);
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    err = run_cmd(focus_req, {}, 500);
    if (imu_) {
        if (active_has_accel_) imu_->enable_accel(true);
        if (active_has_gyro_)  imu_->enable_gyro(true);
    }
    gb_run_segment_start_us_ = esp_timer_get_time();
    return err;
}

esp_err_t CoreLauncher::apply_color_profile_live(int profile_idx) {
    if (!running_ || !supports_color_correction()) return ESP_ERR_NOT_SUPPORTED;
    const int clamped = std::clamp(profile_idx, 0, 5);
    active_color_profile_ = clamped;
    return write_color_correction(0x5000'0000, clamped);
}

esp_err_t CoreLauncher::apply_gh_display() {
    // Probe once per bitstream load (reset to -1 on every FPGA reprogram):
    // patched bitstreams expose rw CTRL_GH_COLOR_FIX (0x1020); stock bitstreams drop writes and read 0.
    const int prev_support = gh_fpga_support_;
    if (gh_fpga_support_ < 0) {
        uint32_t rb = 0;
        fpga_.write_u32(reg::CTRL_GH_COLOR_FIX, 2u);
        gh_fpga_support_ = (fpga_.read_u32(reg::CTRL_GH_COLOR_FIX, rb) == ESP_OK && (rb & 3u) == 2u) ? 1 : 0;
    }

    const bool is_gb_gba = (active_sys_ == SystemType::GB ||
                            active_sys_ == SystemType::GBC ||
                            active_sys_ == SystemType::GBA);

    if (gh_fpga_support_ != 1) {
        // Stock / Vivado RA-taps GB/GBC/GBA bitstream: apply White-Point Fix via hardware ColorCorrection 3x3 matrix.
        if (is_gb_gba) {
            return write_color_correction(0x5000'0000, active_color_profile_);
        }
        return ESP_ERR_NOT_SUPPORTED;
    }

    // Patched Vivado bitstream: WhitePointFix (modes 1..3) runs natively in FPGA hardware, while mode 4
    // (D65, ~6844K) bypasses hardware WhitePointFix (0) and uses exact 3x3 matrix row scaling instead.
    const bool want_matrix_wp = (gh_color_fix_ == 4) && (display_mode_ != DisplayMode::External);
    const uint32_t hw_fix = (gh_color_fix_ == 4) ? 0u : static_cast<uint32_t>(std::clamp(gh_color_fix_, 0, 3));
    esp_err_t err = fpga_.write_u32(reg::CTRL_GH_COLOR_FIX, hw_fix);

    if (is_gb_gba && (want_matrix_wp != gh_matrix_wp_active_ || (prev_support != 1 && gh_color_fix_ != 0))) {
        write_color_correction(0x5000'0000, active_color_profile_);
    }

    // Pixel effects are tuned for the 3x integer scale of GB (160x144) / GBA (240x160) on the rev4 panel.
    // Setting-list index -> shared hardware mode (GBA-only Scanlines = 4/5, DMG Shadow = 6-8, CGB Shadow = 9-11).
    static constexpr uint8_t kHwDmg[7] = {0, 1, 2, 3, 6, 7, 8};
    static constexpr uint8_t kHwCgb[7] = {0, 1, 2, 3, 9, 10, 11};
    uint32_t hw_mode = 0;
    uint32_t shadow_bg = 0x00FF'FFFFu; // CGB: unused by hardware; keep it white/consistent
    if (active_sys_ == SystemType::GB) {
        hw_mode = kHwDmg[std::clamp(gh_fx_gb_, 0, 6)];
        static constexpr uint16_t kDmgBg[3] = {0x7FFF, 0x4689, 0x52D4}; // bg[3] of each DMG palette (RGB555)
        const uint16_t c = kDmgBg[std::clamp(dmg_palette_, 0, 2)];
        auto expand = [](uint32_t v5) -> uint32_t { return ((v5 << 3) | (v5 >> 2)) & 0xFFu; };
        shadow_bg = (expand((c >> 10) & 0x1Fu) << 16) | (expand((c >> 5) & 0x1Fu) << 8) | expand(c & 0x1Fu);
    } else if (active_sys_ == SystemType::GBC) {
        hw_mode = kHwCgb[std::clamp(gh_fx_gb_, 0, 6)];
    } else if (active_sys_ == SystemType::GBA) {
        hw_mode = static_cast<uint32_t>(std::clamp(gh_fx_gba_, 0, 5));
    }
    if (err == ESP_OK) err = fpga_.write_u32(reg::CTRL_GH_DMG_SHADOW_BG, shadow_bg);
    if (err == ESP_OK) err = fpga_.write_u32(reg::CTRL_GH_PIXEL_EFFECT, hw_mode);
    return err;
}

esp_err_t CoreLauncher::apply_dmg_palette_live(int palette_idx) {
    if (!running_ || !supports_dmg_palette()) return ESP_ERR_NOT_SUPPORTED;
    const int clamped = std::clamp(palette_idx, 0, 2);
    dmg_palette_ = clamped;
    const esp_err_t err = write_dmg_palette(clamped);
    if (gh_fpga_support_ == 1) apply_gh_display(); // [GHogan42] Shadow effects blend against the palette background
    return err;
}

esp_err_t CoreLauncher::apply_gb_cart_dmg_mode_live(bool dmg) {
    if (!supports_gb_cart_dmg_mode()) return ESP_ERR_NOT_SUPPORTED;
    gb_cart_dmg_mode_     = dmg;
    active_sys_           = dmg ? SystemType::GB : SystemType::GBC;
    active_color_profile_ = dmg ? 0 : color_profile_;
    fpga_.write_u32(0x0000'0000, dmg ? 0u : 1u); // REG_EMU_CONFIG (0=DMG, 1=CGB/Auto)
    if (!active_gb_cart_shadow_) {
        fpga_.write_u32(0x0000'0004, 0u); // Direct physical cartridge mode
    } else {
        apply_active_cart_cfg_and_rtc(/*init_rtc=*/false);
    }
    fpga_.write_u32(0x0000'2000, 1u); // REG_RESET_ONCE (resets core into new mode on resume)
    write_dmg_palette(dmg_palette_);
    if (gh_fpga_support_ == 1) apply_gh_display(); // [GHogan42] DMG <-> CGB changes which hardware effect mode applies
    return write_color_correction(0x5000'0000, active_color_profile_);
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

std::string CoreLauncher::active_ra_rom_path() const {
    if (!running_) return {};
    if (active_gb_cart_shadow_) return kCartShadowRomPath;
    if (active_is_physical_cart_) return {};
    if (active_disc_idx_ >= 0 && !active_disc_path_.empty()) return active_disc_path_;
    return active_rom_path_;
}

std::string CoreLauncher::active_ra_rom_hash() const {
    if (!running_) return {};
    if (active_is_physical_cart_ && active_phys_cart_.has_ra_md5()) {
        return active_phys_cart_.ra_md5;
    }
    return {};
}

std::string CoreLauncher::active_ra_rom_hash_fallback() const {
    if (!running_) return {};
    if (active_is_physical_cart_ && active_phys_cart_.ra_md5_fallback.size() == 32u) {
        return active_phys_cart_.ra_md5_fallback;
    }
    return {};
}

bool CoreLauncher::ra_read_bus(uint32_t addr, uint8_t* out, size_t len) {
    if (!running_ || !out || len == 0) return false;

    // Built-in GB/GBC/GBA cores expose external SRAM (0x4000_0000..0x4007_FFFF: GB Cart RAM,
    // GBA Save RAM, and GBA 256 KiB EWRAM) over a 16-bit sramHost interface (Bits16 @ <= 4 MHz).
    const bool use_sram16 =
        (active_sys_ == SystemType::GB ||
         active_sys_ == SystemType::GBC ||
         active_sys_ == SystemType::GBA) &&
        (addr >= 0x4000'0000u && addr < 0x4008'0000u);
    const hal::WordSize ws = use_sram16 ? hal::WordSize::Bits16 : hal::WordSize::Bits32;

    // Hardware-verified QSPI read with live SPI_RESP_UNDERFLOW checking and automatic clock
    // step-down (10 MHz -> 4 MHz -> 2 MHz). Slow cores like GB (8.39 MHz sysclk, 6-cycle RA
    // BRAM tap = 715 ns/word) start at 4 MHz so the 16-clock dummy window has >2.3x margin;
    // checking the sticky underflow latch guarantees 0xFFFFFFFF / word-shifted data can never
    // reach rcheevos on any core.
    auto do_checked_read = [&](uint32_t raddr, uint8_t* rdst, size_t rlen) -> bool {
        if (!ra_underflow_cleared_) {
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            ra_underflow_cleared_ = true;
        }
        const uint32_t cap_hz = use_sram16 ? 4'000'000u : 10'000'000u;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint32_t hz = std::min(ra_read_hz_, cap_hz);
            if (fpga_.read_block(hz, ws, raddr, {rdst, rlen}) != ESP_OK) {
                continue;
            }
            alignas(4) uint8_t irq_buf[4]{};
            if (fpga_.read_block(hz, hal::WordSize::Bits32, reg::CTRL_IRQ_PENDING, {irq_buf, 4}) != ESP_OK) {
                continue;
            }
            uint32_t irq_p = 0;
            std::memcpy(&irq_p, irq_buf, 4);
            if (irq_p & reg::irq::SPI_RESP_UNDERFLOW) {
                fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                const uint32_t next_hz = (hz > 4'000'000u) ? 4'000'000u : 2'000'000u;
                if (next_hz < ra_read_hz_) {
                    ESP_LOGW(TAG,
                             "RA bus read SPI_RESP_UNDERFLOW @ %lu Hz (addr=0x%08lX len=%u); stepping down to %lu Hz",
                             static_cast<unsigned long>(hz),
                             static_cast<unsigned long>(raddr),
                             static_cast<unsigned>(rlen),
                             static_cast<unsigned long>(next_hz));
                    ra_read_hz_ = next_hz;
                } else {
                    ESP_LOGW(TAG,
                             "RA bus read SPI_RESP_UNDERFLOW @ %lu Hz (addr=0x%08lX len=%u, retry %d)",
                             static_cast<unsigned long>(hz),
                             static_cast<unsigned long>(raddr),
                             static_cast<unsigned>(rlen),
                             attempt + 1);
                }
                continue;
            }
            return true;
        }
        return false;
    };

    const uint32_t align_mask = use_sram16 ? 1u : 3u;
    if ((addr & align_mask) == 0 && (len & align_mask) == 0) {
        return do_checked_read(addr, out, len);
    }
    // Fallback for unaligned small reads
    const uint32_t aligned_addr = addr & ~align_mask;
    const uint32_t lead         = addr - aligned_addr;
    const size_t   aligned_len  = (lead + len + align_mask) & ~static_cast<size_t>(align_mask);
    if (aligned_len <= 64) {
        alignas(4) uint8_t tmp[64]{};
        if (!do_checked_read(aligned_addr, tmp, aligned_len)) {
            return false;
        }
        std::memcpy(out, tmp + lead, len);
        return true;
    }
    return false;
}

void CoreLauncher::ra_pulse_haptic(uint32_t haptic_reg_addr) {
    if (!running_ || haptic_reg_addr == 0 || docked_) return;
    fpga_.write_u32(haptic_reg_addr, 1u);
}

} // namespace gamebub::core

