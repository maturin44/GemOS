#include "hal/backlight.hpp"
#include "hal/board_rev4.hpp"
#include "hal/dac.hpp"
#include "hal/deep_sleep.hpp"
#include "hal/flashgbx.hpp"
#include "hal/fpga_bus.hpp"
#include "hal/input.hpp"
#include "hal/lcd_ili9806e.hpp"
#include "hal/fuel_gauge.hpp"
#include "hal/imu.hpp"
#include "hal/perf_osd.hpp"
#include "hal/rtc.hpp"
#include "hal/sdcard.hpp"
#include "hal/usb_dock.hpp"
#include "core/cheats.hpp"
#include "core/core_launcher.hpp"
#include "core/raii.hpp"
#include "core/core_registry.hpp"
#include "core/rom_index.hpp"
#include "core/rom_overrides.hpp"
#include "net/wifi_mgr.hpp"
#include "net/ra_client.hpp"
#include "net/scraper.hpp"
#include "ui/font_unicode.hpp"
#include "ui/i18n.hpp"
#include "ui/menu_renderer.hpp"
#include "ui/boot_screen.hpp"
#include "version.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_private/system_internal.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <ff.h>
#include <nvs.h>
#include <nvs_flash.h>
#include "panic_capture.hpp"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static constexpr const char* TAG = "gem_os";
static constexpr const char* NVS_SYS = "gb_sys";

// Survives software panic/WDT/brownout resets so the next USB CDC boot log pinpoints exact crash state.
struct CrashBreadcrumb {
    uint32_t magic;
    uint32_t free_sram;
    uint32_t largest_sram;
    uint32_t stack_hwm;
    uint32_t last_fail_size; // size of the most recent failed heap allocation since the phase was set
    uint32_t fail_count;     // number of failed heap allocations since the phase was set
    char     phase[32];
};
static constexpr uint32_t kCrashCrumbMagic = 0x47454D32u; // "GEM2"
static RTC_NOINIT_ATTR CrashBreadcrumb g_crash_crumb;

static void set_crash_crumb(const char* phase) {
    g_crash_crumb.magic        = kCrashCrumbMagic;
    g_crash_crumb.free_sram    = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    g_crash_crumb.largest_sram = static_cast<uint32_t>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    g_crash_crumb.stack_hwm    = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr)) * sizeof(StackType_t);
    g_crash_crumb.last_fail_size = 0;
    g_crash_crumb.fail_count     = 0;
    std::snprintf(g_crash_crumb.phase, sizeof(g_crash_crumb.phase), "%s", phase ? phase : "");
}

// Non-static hook so other translation units (CoreLauncher) can drop breadcrumbs that survive a panic reset.
void gemos_set_crash_crumb(const char* phase) { set_crash_crumb(phase); }

static const char* reset_reason_name(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT_PIN";
        case ESP_RST_SW:        return "SW_RESET";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "OTHER_WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        case ESP_RST_USB:       return "USB";
        case ESP_RST_JTAG:      return "JTAG";
        default:                return "UNKNOWN";
    }
}

static gamebub::hal::SdCard            g_sd;
static gamebub::hal::LcdIli9806e       g_lcd;
static gamebub::hal::Backlight         g_backlight;
static gamebub::hal::DacTlv320         g_dac;
static gamebub::hal::FpgaBus           g_fpga;
static gamebub::hal::Input             g_input;
static gamebub::hal::Pcf8563Rtc        g_rtc;
static gamebub::hal::FuelGaugeBq27427  g_fuel_gauge;
static gamebub::hal::ImuLsm6ds3trc     g_imu;
static gamebub::hal::UsbDock           g_usb;
static gamebub::hal::FlashGbxBridge    g_flashgbx;
static TaskHandle_t                    g_ui_task_hdl = nullptr;
static int      g_batt_pct      = -1;
static float    g_batt_volts    = 0.0f;
static int      g_batt_ma       = 0;
static bool     g_batt_charging = false;
static float    g_batt_temp_c   = -999.0f;
static uint16_t g_batt_flags    = 0;
static gamebub::core::RomIndex         g_index;
static gamebub::core::CoreRegistry     g_cores;
static gamebub::core::RomOverrides     g_overrides;
static gamebub::net::WifiManager       g_wifi;
static gamebub::net::BoxArtScraper     g_scraper;
static gamebub::net::RetroAchievementsClient g_ra;
static gamebub::ui::MenuRenderer       g_ui;
static gamebub::core::CoreLauncher*    g_launcher = nullptr;
static std::atomic<bool>               g_art_dirty{false};
static std::atomic<uint32_t>           g_art_done_hash{0};
static std::atomic<uint32_t>           g_art_done_seq{0};
static std::atomic<bool>               g_batch_scraping{false};
static bool                            g_hp_plugged  = false;
static bool                            g_sleeping          = false;
static bool                            g_ingame_menu            = false;
static bool                            g_ingame_cheats_page_open = false;
static bool                            g_power_dialog_open      = false;

static bool                            g_tz_auto          = true;
static int                             g_tz_offset_min    = 0;
static std::atomic<int>                g_tz_detected_min{0};
static std::atomic<bool>               g_tz_dirty{false};
static std::atomic<bool>               g_tz_fetching{false};
static std::atomic<int64_t>            g_sntp_pending_ts{0};
static std::atomic<bool>               g_sntp_rtc_dirty{false};

static int64_t                         g_osd_until_us     = 0;
static bool                            g_osd_visible      = false;
static bool                            g_osd_is_bri       = false;
static int64_t                         g_toast_until_us   = 0;
static bool                            g_toast_visible    = false;

// User-configurable system settings (persisted in NVS_SYS)
static int   g_dmg_palette     = 0;     // 0:Grayscale, 1:DMG Green, 2:GB Pocket
static bool  g_gb_cart_dmg     = false; // Physical GB/GBC cart mode: false:GBC/Auto (stock), true:DMG
static int   g_color_profile   = 1;     // 0:Off, 1:GBC/GBA, 2:AGS-101, 3:NDS, 4:DS Lite, 5:NSO GBA
// [GHogan42] Display tuning (ghogan42/gamebub). Kept separate from the stock color profiles above.
static int   g_gh_color_temp   = 0;     // 0:Normal, 1:Warm, 2:Cool (ILI9806E panel gamma, Rev 4)
static int   g_gh_color_fix    = 0;     // 0:None, 1:D75, 2:Custom 1, 3:Custom 2, 4:D65 (Rev 4 White Balance)
static int   g_gh_fx_gb        = 0;     // 0:None 1:Grid 2:Stripe 3:RGB Grid 4-6:Shadow 1-3 (Vivado bitstream)
static int   g_gh_fx_gba       = 0;     // 0:None 1:Grid 2:Stripe 3:RGB Grid 4:Scanline Light 5:Scanline Dark
static std::string g_boot_screen_id = "default"; // "default", "gemos_advance", "none", or "sd:<entry>"
static bool  g_gba_gbp         = true;  // GBA Game Boy Player support (v1.1.0 default ON)
static bool  g_auto_boot_cart  = false; // Bypass boot/home and launch inserted physical cart on power-on
static bool  g_dock_use_builtin = false;// false: TV (HDMI), true: Built-in screen while docked
static bool  g_dock_swap_abxy  = false; // Swap A/B & X/Y on docked controllers
static bool  g_power_on_hold   = false; // 1-second power-on hold (deep sleep wake stub)
static bool  g_ui_classic      = false; // false: Modern Home, true: Classic direct ROM Browser
static bool  g_ui_minimal      = false; // true: Modern Home, but ROM Browser is a full-width text list (no box art)
static gamebub::ui::UiTheme g_ui_theme = gamebub::ui::UiTheme::Synthwave;
static gamebub::i18n::Lang  g_ui_lang  = gamebub::i18n::Lang::English;
static gamebub::ui::PipBoyColor  g_pipboy_color      = gamebub::ui::PipBoyColor::Green;
static gamebub::ui::PipBoyBanner g_pipboy_banner     = gamebub::ui::PipBoyBanner::VaultTecStat;
static char                      g_pipboy_vault_num[4] = "33";
static bool                      g_pipboy_art_filter = true; // Monochrome phosphor box-art filter (Pip-Boy CRT only)
static int   g_crt_sound_mode  = 0;     // 0:On, 2:Off (Pip-Boy CRT only)
static uint32_t g_crt_audio_synced_gen = 0;
static uint32_t g_crt_audio_last_ctrl  = 0xFFFF'FFFFu;
static bool  g_crt_dac_menu_powered    = false;
static int   g_auto_dim_mode   = 1;     // 0:1 min, 1:3 min, 2:5 min, 3:Never
static float g_user_brightness = 0.75f;
static bool  g_screen_dimmed   = false;
static gamebub::ui::PerfOsdConfig g_perf_osd{};

static void IRAM_ATTR fpga_irq_isr(void*) {
    if (g_ui_task_hdl) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(g_ui_task_hdl, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

static void apply_timezone() {
    // POSIX TZ sign is inverted relative to UTC offset (UTC-6 -> "UTC+6:00")
    int inv = -g_tz_offset_min;
    char sign = (inv >= 0) ? '+' : '-';
    int abs_m = std::abs(inv);
    char tz_buf[24];
    std::snprintf(tz_buf, sizeof(tz_buf), "UTC%c%d:%02d", sign, abs_m / 60, abs_m % 60);
    setenv("TZ", tz_buf, 1);
    tzset();
}

static void save_tz_settings() {
    gamebub::core::ScopedNvs nvs(NVS_SYS, NVS_READWRITE);
    if (!nvs) return;
    nvs_set_u8(nvs.handle, "tz_auto", g_tz_auto ? 1 : 0);
    nvs_set_i32(nvs.handle, "tz_off", g_tz_offset_min);
    nvs_commit(nvs.handle);
}

static void load_tz_settings() {
    g_tz_auto = true;
    g_tz_offset_min = 0;
    gamebub::core::ScopedNvs nvs(NVS_SYS, NVS_READONLY);
    if (!nvs) return;
    uint8_t a = 1;
    int32_t off = 0;
    if (nvs_get_u8(nvs.handle, "tz_auto", &a) == ESP_OK) g_tz_auto = (a != 0);
    if (nvs_get_i32(nvs.handle, "tz_off", &off) == ESP_OK) g_tz_offset_min = static_cast<int>(off);
}

static std::string format_tz_label() {
    int abs_m = std::abs(g_tz_offset_min);
    char sign = (g_tz_offset_min >= 0) ? '+' : '-';
    char tz[16];
    if (abs_m % 60 == 0) {
        std::snprintf(tz, sizeof(tz), "UTC%c%d", sign, abs_m / 60);
    } else {
        std::snprintf(tz, sizeof(tz), "UTC%c%d:%02d", sign, abs_m / 60, abs_m % 60);
    }
    if (g_tz_auto) {
        return TRF("Auto (%s)", tz);
    }
    return std::string(tz);
}

static std::string format_clock_hhmm(int& out_min) {
    time_t now = std::time(nullptr);
    struct tm lt{};
    localtime_r(&now, &lt);
    out_min = lt.tm_min;
    if (lt.tm_year + 1900 < 2020) return "--:--";
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return std::string(buf);
}

static std::atomic<bool> g_tz_synced_once{false};

static void tz_fetch_task(void*) {
    int detected = 0;
    if (g_wifi.fetch_auto_tz_offset_min(detected)) {
        g_tz_detected_min.store(detected);
        g_tz_dirty.store(true);
        g_tz_synced_once.store(true);
    }
    g_tz_fetching.store(false);
    vTaskDelete(nullptr);
}

static void trigger_auto_tz_fetch(bool force = false) {
    if (!g_tz_auto || !g_wifi.is_connected()) return;
    if (!force && g_tz_synced_once.load()) return;
    if (!g_tz_fetching.exchange(true)) {
        if (xTaskCreatePinnedToCore(&tz_fetch_task, "tz_fetch", 6144, nullptr, 3, nullptr, 0) != pdPASS) {
            g_tz_fetching.store(false);
        }
    }
}

enum class UiScreen {
    Home,
    PowerMenu,
    Browser,
    RomOptions,
    RomCheats,
    CheatSourceSelect,
    FileManager,
    FileAction,
    FileConfirm,
    Settings,
    SettingsCategory,
    HudConfig,
    GhDisplay,
    BootScreenPicker,
    RaSettings,
    ThemePicker,
    LanguagePicker,
    PipBoyConfirm,
    PipBoyOptions,
    WifiScan,
    TextOsk,
    UsbMsc,
    FlashGbx,
    BatchScrape,
    FactoryResetChoice,
    FactoryResetPin,
    About,
    DiagnosticsWarning,
    Diagnostics,
    CoreSelect,
    LaunchCore,
    CoreSlotSetup,
    CoreFilePicker
};

enum class OskMode {
    WifiPassword,
    FileRename,
    NewFolder,
    CheatSearch,
    PipBoyVaultNum,
    RaUsername,
    RaPassword
};

static std::string clean_title_for_cheat_search(const std::string& raw) {
    std::string cleaned;
    cleaned.reserve(raw.size());
    int dp = 0, db = 0;
    bool prev_space = true;
    for (size_t i = 0; i < raw.size(); ++i) {
        unsigned char uc = static_cast<unsigned char>(raw[i]);
        if (uc == '(') { ++dp; continue; }
        if (uc == ')') { if (dp > 0) --dp; continue; }
        if (uc == '[') { ++db; continue; }
        if (uc == ']') { if (db > 0) --db; continue; }
        if (dp > 0 || db > 0) continue;
        if (uc == '_' || std::isspace(uc)) {
            if (!prev_space) {
                cleaned.push_back(' ');
                prev_space = true;
            }
        } else if (uc == 0xC3 && i + 1 < raw.size()) {
            // Fold accented Latin-1 characters (e.g. "Pokémon" -> "Pokemon") for ASCII OSK input
            unsigned char b1 = static_cast<unsigned char>(raw[++i]);
            char f = 0;
            if ((b1 >= 0x80 && b1 <= 0x85) || (b1 >= 0xA0 && b1 <= 0xA5)) f = 'a';
            else if (b1 == 0x87 || b1 == 0xA7) f = 'c';
            else if ((b1 >= 0x88 && b1 <= 0x8B) || (b1 >= 0xA8 && b1 <= 0xAB)) f = 'e';
            else if ((b1 >= 0x8C && b1 <= 0x8F) || (b1 >= 0xAC && b1 <= 0xAF)) f = 'i';
            else if (b1 == 0x91 || b1 == 0xB1) f = 'n';
            else if ((b1 >= 0x92 && b1 <= 0x96) || b1 == 0x98 ||
                     (b1 >= 0xB2 && b1 <= 0xB6) || b1 == 0xB8) f = 'o';
            else if ((b1 >= 0x99 && b1 <= 0x9C) || (b1 >= 0xB9 && b1 <= 0xBC)) f = 'u';
            else if (b1 == 0x9D || b1 == 0xBD || b1 == 0xBF) f = 'y';
            if (f) {
                cleaned.push_back(f);
                prev_space = false;
            }
        } else if (uc >= 0x20u && uc < 0x7Fu) {
            cleaned.push_back(static_cast<char>(uc));
            prev_space = false;
        }
    }

    auto is_ver_tok = [](const std::string& w) -> bool {
        if (w.empty()) return false;
        std::string lw = w;
        for (char& ch : lw) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (lw == "modretro" || lw == "romhack" || lw == "homebrew") return true;
        // Dotted version (2.1.1, v4.0.2, 1.0b)
        size_t i = (!lw.empty() && lw[0] == 'v') ? 1 : 0;
        size_t d0 = i;
        while (i < lw.size() && std::isdigit(static_cast<unsigned char>(lw[i]))) ++i;
        if (i > d0 && i < lw.size() && lw[i] == '.') {
            int dots = 0;
            while (i < lw.size() && lw[i] == '.') {
                ++i;
                size_t dn = i;
                while (i < lw.size() && std::isdigit(static_cast<unsigned char>(lw[i]))) ++i;
                if (i == dn) { dots = 0; break; }
                ++dots;
            }
            size_t tail = 0;
            while (i < lw.size() && std::isalpha(static_cast<unsigned char>(lw[i]))) { ++i; ++tail; }
            if (dots > 0 && i == lw.size() && tail <= 2) return true;
        }
        // Prefixed version (v2, rev1, rc2)
        size_t p = 0;
        if (lw.size() >= 2 && lw[0] == 'v' && std::isdigit(static_cast<unsigned char>(lw[1]))) p = 1;
        else if (lw.size() >= 4 && lw.compare(0, 3, "rev") == 0 && std::isdigit(static_cast<unsigned char>(lw[3]))) p = 3;
        else if (lw.size() >= 3 && lw.compare(0, 2, "rc") == 0 && std::isdigit(static_cast<unsigned char>(lw[2]))) p = 2;
        if (p > 0) {
            while (p < lw.size() && std::isdigit(static_cast<unsigned char>(lw[p]))) ++p;
            size_t tail = 0;
            while (p < lw.size() && std::isalpha(static_cast<unsigned char>(lw[p]))) { ++p; ++tail; }
            if (p == lw.size() && tail <= 1) return true;
        }
        return false;
    };

    auto is_ver_kw = [](const std::string& w) -> bool {
        std::string lw = w;
        for (char& ch : lw) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return lw == "ver" || lw == "rev" || lw == "version" || lw == "revision" || lw == "build";
    };

    std::vector<std::string> words;
    size_t pos = 0;
    while (pos < cleaned.size()) {
        while (pos < cleaned.size() && cleaned[pos] == ' ') ++pos;
        size_t end = pos;
        while (end < cleaned.size() && cleaned[end] != ' ') ++end;
        if (end > pos) {
            std::string w = cleaned.substr(pos, end - pos);
            if (!words.empty() && is_ver_tok(w)) {
                if (!words.empty() && is_ver_kw(words.back())) words.pop_back();
            } else if (!words.empty() && !w.empty() &&
                       std::isdigit(static_cast<unsigned char>(w[0])) && is_ver_kw(words.back())) {
                words.pop_back();
            } else {
                words.push_back(std::move(w));
            }
        }
        pos = end;
    }

    std::string out;
    for (const auto& w : words) {
        if (!out.empty()) out.push_back(' ');
        out += w;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '-')) out.pop_back();
    if (out.size() > 36) out.resize(36);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

static uint32_t fnv1a_32(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static std::string fold_ascii_display(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        unsigned char uc = static_cast<unsigned char>(raw[i]);
        if (uc == 0xC3 && i + 1 < raw.size()) {
            unsigned char b1 = static_cast<unsigned char>(raw[++i]);
            char f = 0;
            if (b1 >= 0x80 && b1 <= 0x85) f = 'A';
            else if (b1 >= 0xA0 && b1 <= 0xA5) f = 'a';
            else if (b1 == 0x87) f = 'C';
            else if (b1 == 0xA7) f = 'c';
            else if (b1 >= 0x88 && b1 <= 0x8B) f = 'E';
            else if (b1 >= 0xA8 && b1 <= 0xAB) f = 'e';
            else if (b1 >= 0x8C && b1 <= 0x8F) f = 'I';
            else if (b1 >= 0xAC && b1 <= 0xAF) f = 'i';
            else if (b1 == 0x91) f = 'N';
            else if (b1 == 0xB1) f = 'n';
            else if ((b1 >= 0x92 && b1 <= 0x96) || b1 == 0x98) f = 'O';
            else if ((b1 >= 0xB2 && b1 <= 0xB6) || b1 == 0xB8) f = 'o';
            else if (b1 >= 0x99 && b1 <= 0x9C) f = 'U';
            else if (b1 >= 0xB9 && b1 <= 0xBC) f = 'u';
            else if (b1 == 0x9D) f = 'Y';
            else if (b1 == 0xBD || b1 == 0xBF) f = 'y';
            if (f) out.push_back(f);
        } else if (uc == 0xE2 && i + 2 < raw.size() &&
                   static_cast<unsigned char>(raw[i + 1]) == 0x80) {
            unsigned char b2 = static_cast<unsigned char>(raw[i + 2]);
            i += 2;
            if (b2 == 0x93 || b2 == 0x94) out.push_back('-');
            else if (b2 == 0x98 || b2 == 0x99) out.push_back('\'');
            else if (b2 == 0x9C || b2 == 0x9D) out.push_back('"');
        } else if (uc >= 0x20u && uc < 0x7Fu) {
            out.push_back(static_cast<char>(uc));
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

static std::string sanitize_art_stem(const std::string& name) {
    std::string s = fold_ascii_display(name);
    for (char& c : s) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
        }
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '.')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
    if (s.size() > 150) s.resize(150);
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
    return s;
}

static void split_nointro_title(const std::string& full, std::string& out_title, std::string& out_sub) {
    const std::string s = fold_ascii_display(full);
    const size_t p1 = s.find('(');
    const size_t p2 = s.find('[');
    const size_t cut = std::min(p1, p2);
    if (cut == std::string::npos) {
        out_title = s;
        out_sub.clear();
    } else {
        out_title = s.substr(0, cut);
        while (!out_title.empty() && out_title.back() == ' ') out_title.pop_back();
        out_sub = s.substr(cut);
        while (!out_sub.empty() && out_sub.front() == ' ') out_sub.erase(out_sub.begin());
        if (out_sub.size() > 24) out_sub.resize(24);
    }
}

static std::string format_cart_hw_spec(const gamebub::core::PhysicalCartProbeResult& p) {
    char buf[128]{};
    if (p.is_gb_slot && p.gb_hdr.valid) {
        const char* mapper = p.gb_hdr.mapper_label();
        char rom_s[16]{};
        if (p.gb_hdr.rom_size >= 1024u * 1024u) {
            std::snprintf(rom_s, sizeof(rom_s), "%uMB",
                          static_cast<unsigned>(p.gb_hdr.rom_size / (1024u * 1024u)));
        } else {
            std::snprintf(rom_s, sizeof(rom_s), "%uKB",
                          static_cast<unsigned>(p.gb_hdr.rom_size / 1024u));
        }
        std::string sav_s;
        if (p.gb_hdr.sram_size >= 1024u) {
            char tmp[64]{};
            std::snprintf(tmp, sizeof(tmp), "%uKB %s",
                          static_cast<unsigned>(p.gb_hdr.sram_size / 1024u),
                          p.gb_hdr.has_battery ? TRW("Sav", 5) : "RAM");
            sav_s = tmp;
        } else if (p.gb_hdr.sram_size > 0) {
            char tmp[64]{};
            std::snprintf(tmp, sizeof(tmp), "%uB %s",
                          static_cast<unsigned>(p.gb_hdr.sram_size),
                          p.gb_hdr.has_battery ? TRW("Sav", 5) : "RAM");
            sav_s = tmp;
        } else {
            sav_s = TRW("No Save", 9);
        }
        std::string out = std::string(mapper) + " | " + rom_s + " | " + sav_s;
        if (gamebub::ui::measure_text_px(out) > 24 * 8) {
            out = std::string(mapper) + " " + rom_s + " " + sav_s;
        }
        return out;
    }
    if (!p.is_gb_slot && p.cart.valid()) {
        char rom_s[16]{};
        if (p.cart.rom_size >= 1024u * 1024u) {
            std::snprintf(rom_s, sizeof(rom_s), "%uMB",
                          static_cast<unsigned>(p.cart.rom_size / (1024u * 1024u)));
        } else if (p.cart.rom_size >= 1024u) {
            std::snprintf(rom_s, sizeof(rom_s), "%uKB",
                          static_cast<unsigned>(p.cart.rom_size / 1024u));
        }
        if (rom_s[0] && !p.cart.code.empty()) {
            std::snprintf(buf, sizeof(buf), "GBA | %s | %s v%u",
                          rom_s, p.cart.code.c_str(), static_cast<unsigned>(p.cart.rev));
        } else if (!p.cart.code.empty()) {
            std::snprintf(buf, sizeof(buf), "GBA | %s v%u",
                          p.cart.code.c_str(), static_cast<unsigned>(p.cart.rev));
        } else if (rom_s[0]) {
            std::snprintf(buf, sizeof(buf), "GBA | %s", rom_s);
        } else {
            return TRW("GBA Cartridge", 24);
        }
        return buf;
    }
    return {};
}

static gamebub::ui::MenuRenderer::InGameMenuRow format_cheat_candidate_row(
    const std::string& full_name, bool is_best) {
    auto eq_ci = [](const std::string& a, const char* b) {
        const size_t n = std::strlen(b);
        if (a.size() != n) return false;
        for (size_t i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) return false;
        }
        return true;
    };
    auto starts_ci = [](const std::string& a, const char* b) {
        const size_t n = std::strlen(b);
        if (a.size() < n) return false;
        for (size_t i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) return false;
        }
        return true;
    };

    const size_t lp = full_name.find('(');
    std::string label = (lp != std::string::npos) ? full_name.substr(0, lp) : full_name;
    while (!label.empty() && label.back() == ' ') label.pop_back();
    if (label.empty()) label = full_name;

    std::string reg_tag, rev_tag, dev_tag, extra_tag;
    if (lp != std::string::npos) {
        size_t pos = lp;
        while (pos < full_name.size()) {
            const size_t op = full_name.find('(', pos);
            if (op == std::string::npos) break;
            const size_t cl = full_name.find(')', op + 1);
            if (cl == std::string::npos) break;
            pos = cl + 1;

            std::string tok = full_name.substr(op + 1, cl - op - 1);
            while (!tok.empty() && tok.front() == ' ') tok.erase(tok.begin());
            while (!tok.empty() && tok.back() == ' ')  tok.pop_back();
            if (tok.empty()) continue;

            if (eq_ci(tok, "Game Genie"))             dev_tag = "[GG]";
            else if (eq_ci(tok, "Code Breaker"))      dev_tag = "[CB]";
            else if (eq_ci(tok, "GameShark"))         dev_tag = "[GS]";
            else if (eq_ci(tok, "Action Replay"))     dev_tag = "[AR]";
            else if (eq_ci(tok, "Pro Action Replay")) dev_tag = "[PAR]";
            else if (starts_ci(tok, "Rev ") && tok.size() >= 5) {
                rev_tag = "Rev" + tok.substr(4);
            } else if (starts_ci(tok, "v1.") && tok.size() >= 4) {
                rev_tag = tok;
            } else if (eq_ci(tok, "USA"))             reg_tag = "USA";
            else if (eq_ci(tok, "USA, Europe"))       reg_tag = "US/EU";
            else if (eq_ci(tok, "Europe"))            reg_tag = "EUR";
            else if (eq_ci(tok, "Japan"))             reg_tag = "JPN";
            else if (eq_ci(tok, "Japan, USA"))        reg_tag = "JP/US";
            else if (eq_ci(tok, "World"))             reg_tag = "WLD";
            else if (eq_ci(tok, "France"))            reg_tag = "FRA";
            else if (eq_ci(tok, "Germany"))           reg_tag = "GER";
            else if (eq_ci(tok, "Spain"))             reg_tag = "SPA";
            else if (eq_ci(tok, "Italy"))             reg_tag = "ITA";
            else if (eq_ci(tok, "Korea"))             reg_tag = "KOR";
            else if (eq_ci(tok, "Australia"))         reg_tag = "AUS";
            else if (eq_ci(tok, "Asia"))              reg_tag = "ASI";
            else if (eq_ci(tok, "Brazil"))            reg_tag = "BRA";
            else if (eq_ci(tok, "Virtual Console"))   extra_tag = "VC";
            else if (eq_ci(tok, "Switch Online"))     extra_tag = "NSO";
            else if (starts_ci(tok, "Beta"))          extra_tag = "Beta";
            else if (starts_ci(tok, "Proto"))         extra_tag = "Proto";
            else if (starts_ci(tok, "Demo"))          extra_tag = "Demo";
            else if (eq_ci(tok, "Unl"))               extra_tag = "Unl";
        }
    }

    std::string val;
    auto append_tag = [&](const std::string& t) {
        if (t.empty()) return;
        const size_t need = val.empty() ? t.size() : (val.size() + 1 + t.size());
        if (need <= 16) {
            if (!val.empty()) val.push_back(' ');
            val += t;
        }
    };
    append_tag(reg_tag);
    append_tag(rev_tag);
    append_tag(dev_tag);
    append_tag(extra_tag);

    return {std::move(label), std::move(val), false, is_best};
}

struct DirHistoryEntry {
    std::string path;
    uint32_t    cursor{0};
    uint32_t    window_start{0};
};

static bool dir_exists(const char* path) {
    struct stat st{};
    return (stat(path, &st) == 0) && S_ISDIR(st.st_mode);
}

static bool file_exists(const char* path) {
    struct stat st{};
    return (stat(path, &st) == 0) && S_ISREG(st.st_mode);
}

static std::string make_screenshot_path() {
    mkdir("/sdcard/screenshots", 0755);
    time_t now = std::time(nullptr);
    struct tm lt{};
    localtime_r(&now, &lt);
    char base[64];
    if (lt.tm_year + 1900 >= 2020) {
        std::snprintf(base, sizeof(base), "/sdcard/screenshots/gemos_%04d%02d%02d_%02d%02d%02d",
                      lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                      lt.tm_hour, lt.tm_min, lt.tm_sec);
        std::string candidate = std::string(base) + ".png";
        if (!file_exists(candidate.c_str())) return candidate;
        for (int n = 1; n < 100; ++n) {
            char suff[16];
            std::snprintf(suff, sizeof(suff), "_%02d.png", n);
            candidate = std::string(base) + suff;
            if (!file_exists(candidate.c_str())) return candidate;
        }
    }
    for (int n = 1; n < 10000; ++n) {
        std::snprintf(base, sizeof(base), "/sdcard/screenshots/gemos_%04d.png", n);
        if (!file_exists(base)) return std::string(base);
    }
    return "/sdcard/screenshots/gemos_latest.png";
}

// Iterative directory wipe (at most 1 open DIR* at a time + periodic yields to keep WDT happy)
static void wipe_directory_contents(const std::string& root_path) {
    std::vector<std::string> pending_scan{root_path};
    std::vector<std::string> dirs_to_rmdir;
    uint32_t ops = 0;

    while (!pending_scan.empty()) {
        std::string cur = std::move(pending_scan.back());
        pending_scan.pop_back();

        gamebub::core::ScopedDir dir(opendir(cur.c_str()));
        if (!dir) continue;
        struct dirent* ent = nullptr;
        while ((ent = readdir(dir.get())) != nullptr) {
            if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
            std::string full = cur + "/" + ent->d_name;
            bool is_dir = (ent->d_type == DT_DIR);
            if (!is_dir && ent->d_type == DT_UNKNOWN) {
                struct stat st{};
                is_dir = (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
            }
            if (is_dir) {
                pending_scan.push_back(full);
                dirs_to_rmdir.push_back(std::move(full));
            } else {
                unlink(full.c_str());
                if ((++ops & 31u) == 0u) vTaskDelay(1);
            }
        }
    }

    for (auto it = dirs_to_rmdir.rbegin(); it != dirs_to_rmdir.rend(); ++it) {
        rmdir(it->c_str());
        if ((++ops & 31u) == 0u) vTaskDelay(1);
    }
}

template <typename Vec>
static void shrink_clear_vec(Vec& v) {
    if (v.capacity() > 0) {
        v.clear();
        v.shrink_to_fit();
    }
}

static bool copy_file_chunked(const std::string& src_path, const std::string& dst_path) {
    if (src_path == dst_path) return false;
    gamebub::core::ScopedFile in(std::fopen(src_path.c_str(), "rb"));
    if (!in) return false;
    const std::string tmp = dst_path + ".copytmp";
    gamebub::core::ScopedFile out(std::fopen(tmp.c_str(), "wb"));
    if (!out) return false;

    size_t chunk_sz = 16 * 1024;
    uint8_t* buf = nullptr;
    for (size_t try_sz : {size_t{16 * 1024}, size_t{8 * 1024}, size_t{4 * 1024}}) {
        buf = static_cast<uint8_t*>(std::malloc(try_sz));
        if (buf) {
            chunk_sz = try_sz;
            break;
        }
    }
    if (!buf) {
        std::remove(tmp.c_str());
        return false;
    }
    bool ok = true;
    uint32_t blocks = 0;
    while (ok) {
        size_t n = std::fread(buf, 1, chunk_sz, in.get());
        if (n == 0) break;
        if (std::fwrite(buf, 1, n, out.get()) != n) ok = false;
        if ((++blocks & 7u) == 0u) vTaskDelay(1);
    }
    if (ok && std::fflush(out.get()) != 0) ok = false;
    std::free(buf);
    out = gamebub::core::ScopedFile();
    in  = gamebub::core::ScopedFile();
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    std::remove(dst_path.c_str());
    if (std::rename(tmp.c_str(), dst_path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

static bool is_valid_filename(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}

static gamebub::core::SystemType detect_rom_sys_for_file(const std::string& filename) {
    size_t dot = filename.find_last_of('.');
    if (dot == std::string::npos) return gamebub::core::SystemType::Unknown;
    std::string ext = filename.substr(dot);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".gb")  return gamebub::core::SystemType::GB;
    if (ext == ".gbc") return gamebub::core::SystemType::GBC;
    if (ext == ".gba") return gamebub::core::SystemType::GBA;
    if (ext == ".nes" || ext == ".fds" || ext == ".nsf") return gamebub::core::SystemType::NES;
    if (ext == ".sfc" || ext == ".smc") return gamebub::core::SystemType::SNES;
    if (ext == ".n64" || ext == ".z64" || ext == ".v64") return gamebub::core::SystemType::N64;
    if (ext == ".md"  || ext == ".gen") return gamebub::core::SystemType::MegaDrive;
    return gamebub::core::SystemType::Unknown;
}

static void sync_core_extensions_to_rom_index() {
    gamebub::core::RomIndex::set_extra_extensions(g_cores.known_extensions());

    auto is_megadrive_core = [](const gamebub::core::ExternalCoreInfo& c) {
        if (c.supports_extension(".md") || c.supports_extension(".gen")) return true;
        auto has_ci = [](const std::string& s, const char* needle) {
            std::string lo = s;
            for (char& ch : lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return lo.find(needle) != std::string::npos;
        };
        return has_ci(c.id, "megadrive") || has_ci(c.id, "genesis") ||
               has_ci(c.name, "mega drive") || has_ci(c.name, "megadrive") ||
               has_ci(c.name, "genesis");
    };

    int md_bin_cores    = 0;
    int other_bin_cores = 0;
    for (const auto& c : g_cores.cores()) {
        if (!c.supports_extension(".bin")) continue;
        if (is_megadrive_core(c)) ++md_bin_cores;
        else ++other_bin_cores;
    }

    auto bin_mode = gamebub::core::BinMegaDriveMode::Disabled;
    if (md_bin_cores > 0) {
        bin_mode = (other_bin_cores == 0)
                       ? gamebub::core::BinMegaDriveMode::Always
                       : gamebub::core::BinMegaDriveMode::HeaderDetect;
    }
    gamebub::core::RomIndex::set_bin_megadrive_mode(bin_mode);
    g_index.invalidate_all_dirs();
}

static bool is_launchable_rom_file(const std::string& full_path, const std::string& filename) {
    auto sys = detect_rom_sys_for_file(filename);
    if (sys == gamebub::core::SystemType::GB ||
        sys == gamebub::core::SystemType::GBC ||
        sys == gamebub::core::SystemType::GBA) {
        return true;
    }
    return !g_cores.find_matching_cores(full_path).empty();
}

static inline uint64_t stat_file_size_u64(const struct stat& st) {
    // ESP-IDF's vfs_fat stores FatFs's unsigned 32-bit FSIZE_t directly into signed 32-bit off_t,
    // so 2-4 GiB FAT32 files appear negative if checked with st_size > 0.
    if constexpr (sizeof(st.st_size) == 4) {
        return static_cast<uint64_t>(static_cast<uint32_t>(st.st_size));
    } else {
        return (st.st_size > 0) ? static_cast<uint64_t>(st.st_size) : 0ULL;
    }
}

static void load_file_manager_dir(const std::string& dir_path, std::vector<gamebub::ui::FileManagerEntry>& out) {
    out.clear();

    auto push_item = [&](const char* name, bool is_dir, uint64_t sz) {
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) return;
        gamebub::ui::FileManagerEntry e{};
        e.name       = name;
        e.is_dir     = is_dir;
        e.size_bytes = sz;
        if (!is_dir) {
            std::string full = dir_path + "/" + name;
            e.is_rom = is_launchable_rom_file(full, e.name);
        }
        out.push_back(std::move(e));
    };

    std::string fat_path;
    if (gamebub::hal::SdCard::to_fatfs_path(dir_path, fat_path)) {
        FF_DIR fdir{};
        if (f_opendir(&fdir, fat_path.c_str()) == FR_OK) {
            std::unique_ptr<FILINFO> fno(new (std::nothrow) FILINFO{});
            if (fno) {
                while (f_readdir(&fdir, fno.get()) == FR_OK && fno->fname[0] != '\0') {
                    const bool is_dir = (fno->fattrib & AM_DIR) != 0;
                    push_item(fno->fname, is_dir, is_dir ? 0ULL : static_cast<uint64_t>(fno->fsize));
                    if (out.size() >= 512) break;
                }
            }
            f_closedir(&fdir);
        }
    } else {
        gamebub::core::ScopedDir d(opendir(dir_path.c_str()));
        if (d) {
            struct dirent* ent = nullptr;
            while ((ent = readdir(d.get())) != nullptr) {
                if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
                std::string full = dir_path + "/" + ent->d_name;
                struct stat st{};
                bool is_dir = (ent->d_type == DT_DIR);
                uint64_t sz = 0;
                if (stat(full.c_str(), &st) == 0) {
                    is_dir = S_ISDIR(st.st_mode);
                    if (!is_dir) sz = stat_file_size_u64(st);
                }
                push_item(ent->d_name, is_dir, sz);
                if (out.size() >= 512) break;
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
        const size_t n = std::min(a.name.size(), b.name.size());
        for (size_t i = 0; i < n; ++i) {
            unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a.name[i])));
            unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b.name[i])));
            if (ca != cb) return ca < cb;
        }
        return a.name.size() < b.name.size();
    });
}

static void load_core_file_picker_dir(const std::string& dir,
                                      const std::vector<std::string>& exts_lower,
                                      bool allow_none,
                                      std::vector<gamebub::ui::CoreFilePickerEntry>& out) {
    out.clear();
    if (allow_none) {
        gamebub::ui::CoreFilePickerEntry none_e{};
        none_e.name    = TRW("Leave slot empty / Skip", 34);
        none_e.is_none = true;
        out.push_back(std::move(none_e));
    }
    if (dir != "/sdcard" && dir != "/sdcard/") {
        gamebub::ui::CoreFilePickerEntry up_e{};
        up_e.name   = "..";
        up_e.is_dir = true;
        out.push_back(std::move(up_e));
    }

    std::vector<gamebub::ui::CoreFilePickerEntry> scanned;
    auto maybe_push = [&](const char* name, bool is_dir, uint64_t sz) {
        if (name[0] == '.') return;
        if (!is_dir && !exts_lower.empty()) {
            std::string ext = gamebub::core::CoreRegistry::extract_ext_lower(name);
            bool match = false;
            for (const auto& allowed : exts_lower) {
                if (ext == allowed) { match = true; break; }
            }
            if (!match) return;
        }
        gamebub::ui::CoreFilePickerEntry item{};
        item.name       = name;
        item.is_dir     = is_dir;
        item.size_bytes = is_dir ? 0ULL : sz;
        scanned.push_back(std::move(item));
    };

    std::string fat_path;
    if (gamebub::hal::SdCard::to_fatfs_path(dir, fat_path)) {
        FF_DIR fdir{};
        if (f_opendir(&fdir, fat_path.c_str()) == FR_OK) {
            std::unique_ptr<FILINFO> fno(new (std::nothrow) FILINFO{});
            if (fno) {
                while (f_readdir(&fdir, fno.get()) == FR_OK && fno->fname[0] != '\0') {
                    const bool is_dir = (fno->fattrib & AM_DIR) != 0;
                    maybe_push(fno->fname, is_dir, is_dir ? 0ULL : static_cast<uint64_t>(fno->fsize));
                    if (scanned.size() >= 512) break;
                }
            }
            f_closedir(&fdir);
        }
    } else {
        gamebub::core::ScopedDir d(opendir(dir.c_str()));
        if (d) {
            struct dirent* ent = nullptr;
            while ((ent = readdir(d.get())) != nullptr) {
                if (ent->d_name[0] == '.') continue;
                std::string full = dir + "/" + ent->d_name;
                struct stat st{};
                if (stat(full.c_str(), &st) != 0) continue;
                const bool is_dir = S_ISDIR(st.st_mode);
                maybe_push(ent->d_name, is_dir, is_dir ? 0ULL : stat_file_size_u64(st));
                if (scanned.size() >= 512) break;
            }
        }
    }

    std::sort(scanned.begin(), scanned.end(), [](const auto& a, const auto& b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
        const size_t n = std::min(a.name.size(), b.name.size());
        for (size_t i = 0; i < n; ++i) {
            unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a.name[i])));
            unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b.name[i])));
            if (ca != cb) return ca < cb;
        }
        return a.name.size() < b.name.size();
    });
    for (auto& s : scanned) out.push_back(std::move(s));
}

static std::vector<gamebub::ui::SettingsItem> settings_items_for_category(gamebub::ui::SettingsCategory cat) {
    using SI = gamebub::ui::SettingsItem;
    switch (cat) {
        case gamebub::ui::SettingsCategory::DisplayAudio:
            if (g_ui_theme == gamebub::ui::UiTheme::PipBoy) {
                return { SI::Volume, SI::Brightness, SI::AutoDim, SI::PerfHudConfig, SI::HomeStyle, SI::UiTheme, SI::PipBoyOptions, SI::BootScreen };
            }
            return { SI::Volume, SI::Brightness, SI::AutoDim, SI::PerfHudConfig, SI::HomeStyle, SI::UiTheme, SI::BootScreen };
        case gamebub::ui::SettingsCategory::Emulation:
            if (g_ui_classic) {
                return { SI::LaunchCore, SI::DmgPalette, SI::ColorProfile, SI::GhDisplay, SI::GbaGbp, SI::AutoBootCart, SI::BootCart, SI::CartOptions, SI::FlashGbx, SI::BatchScrape };
            }
            return { SI::DmgPalette, SI::ColorProfile, SI::GhDisplay, SI::GbaGbp, SI::AutoBootCart, SI::BatchScrape };
        case gamebub::ui::SettingsCategory::DockInput:
            return { SI::DockScreen, SI::DockSwapAbxy };
        case gamebub::ui::SettingsCategory::NetworkStorage:
            if (g_ui_classic) {
                return { SI::WifiRadio, SI::WifiScan, SI::RetroAchievements, SI::FileManager, SI::UsbMsc, SI::TimeZone };
            }
            return { SI::WifiRadio, SI::WifiScan, SI::RetroAchievements, SI::UsbMsc, SI::TimeZone };
        case gamebub::ui::SettingsCategory::System:
            if (g_ui_classic) {
                return { SI::Language, SI::PowerOnHold, SI::Diagnostics, SI::About, SI::Reboot, SI::PowerOff, SI::FactoryReset };
            }
            return { SI::Language, SI::PowerOnHold, SI::Diagnostics, SI::About, SI::FactoryReset };
        default:
            return {};
    }
}

static std::string format_perf_osd_summary(const gamebub::ui::PerfOsdConfig& cfg) {
    if (!cfg.enabled) return TRW("[ OFF ]", 12);
    return TRF("[ON] %s", TR(gamebub::ui::PerfOsdConfig::position_label(cfg.position)));
}

static const char* dmg_palette_label(int idx) {
    static constexpr const char* kNames[3] = {
        TRNW("Grayscale", 12),
        TRNW("DMG Green", 12),
        TRNW("GB Pocket", 12)
    };
    return TR(kNames[std::clamp(idx, 0, 2)]);
}

static const char* color_profile_label(int idx) {
    static constexpr const char* kNames[6] = {
        TRNW("Off (Identity)", 14), "GBC / GBA", "GBA AGS-101", "Nintendo DS", "DS Lite", "NSO GBA"
    };
    return TR(kNames[std::clamp(idx, 0, 5)]);
}

// [GHogan42] Display tuning labels (proper nouns / technical terms: intentionally not translated).
static const char* gh_color_temp_label(int idx) {
    static constexpr const char* kNames[3] = {"Normal", "Warm", "Cool"};
    return kNames[std::clamp(idx, 0, 2)];
}
static const char* gh_color_fix_label(int idx) {
    static constexpr const char* kNames[5] = {"None", "D75", "Custom 1", "Custom 2", "D65"};
    return kNames[std::clamp(idx, 0, 4)];
}
static const char* gh_fx_gb_label(int idx) {
    static constexpr const char* kNames[7] = {"None", "Grid", "Stripe", "RGB Grid", "Shadow 1", "Shadow 2", "Shadow 3"};
    return kNames[std::clamp(idx, 0, 6)];
}
static const char* gh_fx_gba_label(int idx) {
    static constexpr const char* kNames[6] = {"None", "Grid", "Stripe", "RGB Grid", "Scanline Light", "Scanline Dark"};
    return kNames[std::clamp(idx, 0, 5)];
}

static std::string format_pipboy_opts_summary() {
    char buf[96];
    if (g_pipboy_banner == gamebub::ui::PipBoyBanner::VaultDoor) {
        std::snprintf(buf, sizeof(buf), "%s|V%s|%s",
                      TR(gamebub::ui::pipboy_color_short_label(g_pipboy_color)),
                      g_pipboy_vault_num,
                      (g_crt_sound_mode == 2) ? TRW("Mute", 6) : TRW("SFX", 6));
    } else {
        std::snprintf(buf, sizeof(buf), "%s|%s|%s",
                      TR(gamebub::ui::pipboy_color_short_label(g_pipboy_color)),
                      TR(gamebub::ui::pipboy_banner_short_label(g_pipboy_banner)),
                      (g_crt_sound_mode == 2) ? TRW("Mute", 6) : TRW("SFX", 6));
    }
    return std::string(buf);
}

static const char* auto_dim_label(int mode) {
    static constexpr const char* kNames[4] = {
        TRNW("1 min", 14),
        TRNW("3 min", 14),
        TRNW("5 min", 14),
        TRNW("Never", 14)
    };
    return TR(kNames[std::clamp(mode, 0, 3)]);
}

static int64_t auto_dim_timeout_us(int mode) {
    static constexpr int64_t kTimeouts[4] = {
        60'000'000LL, 180'000'000LL, 300'000'000LL, 0LL
    };
    return kTimeouts[std::clamp(mode, 0, 3)];
}

static int snap_pct_5(int pct, int min_pct, int max_pct) {
    int clamped = std::clamp(pct, min_pct, max_pct);
    int snapped = ((clamped + 2) / 5) * 5;
    return std::clamp(snapped, min_pct, max_pct);
}

static int volume_to_pct(uint8_t volume) {
    return snap_pct_5((static_cast<int>(volume) * 100 + 127) / 255, 0, 100);
}

static uint8_t pct_to_volume(int pct) {
    const int p = snap_pct_5(pct, 0, 100);
    return static_cast<uint8_t>((p * 255 + 50) / 100);
}

static int brightness_to_pct(float brightness) {
    return snap_pct_5(static_cast<int>(std::clamp(brightness, 0.10f, 1.0f) * 100.0f + 0.5f), 10, 100);
}

static float pct_to_brightness(int pct) {
    return static_cast<float>(snap_pct_5(pct, 10, 100)) / 100.0f;
}

static void save_sys_settings(uint8_t volume, float brightness) {
    const uint8_t snapped_vol = pct_to_volume(volume_to_pct(volume));
    const int     bri_pct     = brightness_to_pct(brightness);
    g_user_brightness         = static_cast<float>(bri_pct) / 100.0f;
    gamebub::core::ScopedNvs nvs(NVS_SYS, NVS_READWRITE);
    if (!nvs) return;
    nvs_set_u8(nvs.handle, "volume",   snapped_vol);
    nvs_set_u8(nvs.handle, "bright",   static_cast<uint8_t>(bri_pct));
    nvs_set_u8(nvs.handle, "dmg_pal",  static_cast<uint8_t>(std::clamp(g_dmg_palette, 0, 2)));
    nvs_set_u8(nvs.handle, "gb_cdmg",  g_gb_cart_dmg ? 1 : 0);
    nvs_set_u8(nvs.handle, "col_prf",  static_cast<uint8_t>(std::clamp(g_color_profile, 0, 5)));
    nvs_set_u8(nvs.handle, "gh_temp",  static_cast<uint8_t>(std::clamp(g_gh_color_temp, 0, 2)));
    nvs_set_u8(nvs.handle, "gh_cfix",  static_cast<uint8_t>(std::clamp(g_gh_color_fix, 0, 4)));
    nvs_set_u8(nvs.handle, "gh_fxgb",  static_cast<uint8_t>(std::clamp(g_gh_fx_gb, 0, 6)));
    nvs_set_u8(nvs.handle, "gh_fxgba", static_cast<uint8_t>(std::clamp(g_gh_fx_gba, 0, 5)));
    nvs_set_u8(nvs.handle, "gba_gbp",  g_gba_gbp ? 1 : 0);
    nvs_set_u8(nvs.handle, "boot_cart", g_auto_boot_cart ? 1 : 0);
    nvs_set_u8(nvs.handle, "dk_lcd",   g_dock_use_builtin ? 1 : 0);
    nvs_set_u8(nvs.handle, "dk_swap",  g_dock_swap_abxy ? 1 : 0);
    nvs_set_u8(nvs.handle, "auto_dim", static_cast<uint8_t>(std::clamp(g_auto_dim_mode, 0, 3)));
    nvs_set_u8(nvs.handle, "pwr_hold", g_power_on_hold ? 1 : 0);
    nvs_set_u8(nvs.handle, "ui_cls",   g_ui_classic ? 1 : 0);
    nvs_set_u8(nvs.handle, "ui_min",   g_ui_minimal ? 1 : 0);
    nvs_set_u8(nvs.handle, "ui_thm",   static_cast<uint8_t>(g_ui_theme));
    nvs_set_u8(nvs.handle, "pb_col",   static_cast<uint8_t>(g_pipboy_color));
    nvs_set_u8(nvs.handle, "pb_ban",   static_cast<uint8_t>(g_pipboy_banner));
    nvs_set_str(nvs.handle, "pb_vnum", g_pipboy_vault_num);
    nvs_set_u8(nvs.handle, "pb_art",   g_pipboy_art_filter ? 1 : 0);
    nvs_set_u8(nvs.handle, "crt_snd",  static_cast<uint8_t>((g_crt_sound_mode == 2) ? 2 : 0));
    nvs_set_u8(nvs.handle, "hud_en",   g_perf_osd.enabled ? 1 : 0);
    nvs_set_u8(nvs.handle, "hud_pos",  static_cast<uint8_t>(g_perf_osd.position));
    nvs_set_u8(nvs.handle, "hud_sty",  static_cast<uint8_t>(g_perf_osd.style));
    nvs_set_u8(nvs.handle, "hud_met",  g_perf_osd.metrics);
    nvs_set_u8(nvs.handle, "hud_ref",  g_perf_osd.refresh_mode);
    nvs_set_u8(nvs.handle, "ui_lang",  static_cast<uint8_t>(g_ui_lang));
    nvs_set_str(nvs.handle, "boot_scr", g_boot_screen_id.c_str());
    nvs_commit(nvs.handle);
}

static std::string boot_screen_short_name(const std::string& id) {
    if (id.empty() || id == "default") return "Default (Theme)";
    if (id == "gemos_advance") return "GemOS Advance";
    if (id == "gemos_sega") return "Mega Drive";
    if (id == "gemos_dmg") return "Game Boy Classic";
    if (id == "gemos_psx") return "PlayStation Prism";
    if (id == "none") return "None (Fast)";
    if (id.rfind("sd:", 0) == 0) {
        std::string s = id.substr(3);
        const size_t dot = s.rfind('.');
        if (dot != std::string::npos && dot > 0) s.resize(dot);
        if (s.size() > 18) s.resize(18);
        return s;
    }
    return id.substr(0, 18);
}

static void load_sys_settings(uint8_t& volume, float& brightness) {
    volume              = pct_to_volume(70);
    brightness          = 0.75f;
    g_dmg_palette       = 0;
    g_gb_cart_dmg       = false;
    g_color_profile     = 1;
    g_gh_color_temp     = 0;
    g_gh_color_fix      = 0;
    g_gh_fx_gb          = 0;
    g_gh_fx_gba         = 0;
    g_boot_screen_id    = "default";
    g_gba_gbp           = true;
    g_auto_boot_cart    = false;
    g_dock_use_builtin  = false;
    g_dock_swap_abxy    = false;
    g_auto_dim_mode     = 1;
    g_power_on_hold     = false;
    g_ui_classic        = false;
    g_ui_minimal        = false;
    g_ui_theme          = gamebub::ui::UiTheme::Synthwave;
    g_ui_lang           = gamebub::i18n::Lang::English;
    g_pipboy_color      = gamebub::ui::PipBoyColor::Green;
    g_pipboy_banner     = gamebub::ui::PipBoyBanner::VaultTecStat;
    std::snprintf(g_pipboy_vault_num, sizeof(g_pipboy_vault_num), "33");
    g_pipboy_art_filter = true;
    g_crt_sound_mode    = 0;
    g_perf_osd          = {};

    gamebub::core::ScopedNvs nvs(NVS_SYS, NVS_READONLY);
    if (nvs) {
        uint8_t v = pct_to_volume(70), b = 75, dp = 0, gd = 0, cp = 1, gbp = 1, bc = 0, dl = 0, ds = 0, ad = 1, ph = 0, uc = 0, ut = 0, cs = 0;
        uint8_t pbc = 0, pbb = 0, pba = 1;
        uint8_t he = 0, hp = 0, hs = 0, hm = gamebub::ui::perf_metric::DEFAULT, hr = 1;
        if (nvs_get_u8(nvs.handle, "volume",   &v)   == ESP_OK) volume = pct_to_volume(volume_to_pct(v));
        if (nvs_get_u8(nvs.handle, "bright",   &b)   == ESP_OK) brightness = pct_to_brightness(b);
        if (nvs_get_u8(nvs.handle, "dmg_pal",  &dp)  == ESP_OK) g_dmg_palette = std::clamp<int>(dp, 0, 2);
        if (nvs_get_u8(nvs.handle, "gb_cdmg",  &gd)  == ESP_OK) g_gb_cart_dmg = (gd != 0);
        if (nvs_get_u8(nvs.handle, "col_prf",  &cp)  == ESP_OK) g_color_profile = std::clamp<int>(cp, 0, 5);
        {
            uint8_t gt = 0, gf = 0, gg = 0, ga = 0;
            if (nvs_get_u8(nvs.handle, "gh_temp",  &gt) == ESP_OK) g_gh_color_temp = std::clamp<int>(gt, 0, 2);
            if (nvs_get_u8(nvs.handle, "gh_cfix",  &gf) == ESP_OK) g_gh_color_fix  = std::clamp<int>(gf, 0, 4);
            if (nvs_get_u8(nvs.handle, "gh_fxgb",  &gg) == ESP_OK) g_gh_fx_gb      = std::clamp<int>(gg, 0, 6);
            if (nvs_get_u8(nvs.handle, "gh_fxgba", &ga) == ESP_OK) g_gh_fx_gba     = std::clamp<int>(ga, 0, 5);
        }
        {
            char bs[260]{};
            size_t bs_len = sizeof(bs);
            if (nvs_get_str(nvs.handle, "boot_scr", bs, &bs_len) == ESP_OK && bs[0] != '\0') {
                g_boot_screen_id = bs;
            }
        }
        if (nvs_get_u8(nvs.handle, "gba_gbp",  &gbp) == ESP_OK) g_gba_gbp = (gbp != 0);
        if (nvs_get_u8(nvs.handle, "boot_cart", &bc) == ESP_OK) g_auto_boot_cart = (bc != 0);
        if (nvs_get_u8(nvs.handle, "dk_lcd",   &dl)  == ESP_OK) g_dock_use_builtin = (dl != 0);
        if (nvs_get_u8(nvs.handle, "dk_swap",  &ds)  == ESP_OK) g_dock_swap_abxy = (ds != 0);
        if (nvs_get_u8(nvs.handle, "auto_dim", &ad)  == ESP_OK) g_auto_dim_mode = std::clamp<int>(ad, 0, 3);
        if (nvs_get_u8(nvs.handle, "pwr_hold", &ph)  == ESP_OK) g_power_on_hold = (ph != 0);
        if (nvs_get_u8(nvs.handle, "ui_cls",   &uc)  == ESP_OK) g_ui_classic = (uc != 0);
        {
            uint8_t um = 0;
            if (nvs_get_u8(nvs.handle, "ui_min", &um) == ESP_OK) g_ui_minimal = (um != 0) && !g_ui_classic;
        }
        if (nvs_get_u8(nvs.handle, "ui_thm",   &ut)  == ESP_OK &&
            ut < static_cast<uint8_t>(gamebub::ui::UiTheme::Count)) {
            g_ui_theme = static_cast<gamebub::ui::UiTheme>(ut);
        }
        if (nvs_get_u8(nvs.handle, "pb_col",   &pbc) == ESP_OK &&
            pbc < static_cast<uint8_t>(gamebub::ui::PipBoyColor::Count)) {
            g_pipboy_color = static_cast<gamebub::ui::PipBoyColor>(pbc);
        }
        if (nvs_get_u8(nvs.handle, "pb_ban",   &pbb) == ESP_OK &&
            pbb < static_cast<uint8_t>(gamebub::ui::PipBoyBanner::Count)) {
            g_pipboy_banner = static_cast<gamebub::ui::PipBoyBanner>(pbb);
        }
        char vbuf[8]{};
        size_t vlen = sizeof(vbuf);
        if (nvs_get_str(nvs.handle, "pb_vnum", vbuf, &vlen) == ESP_OK) {
            char clean[4]{};
            size_t cn = 0;
            for (size_t i = 0; vbuf[i] && cn < 3; ++i) {
                if (vbuf[i] >= '0' && vbuf[i] <= '9') clean[cn++] = vbuf[i];
            }
            if (cn > 0) {
                clean[cn] = '\0';
                std::memcpy(g_pipboy_vault_num, clean, sizeof(g_pipboy_vault_num));
            }
        }
        if (nvs_get_u8(nvs.handle, "pb_art",   &pba) == ESP_OK) g_pipboy_art_filter = (pba != 0);
        if (nvs_get_u8(nvs.handle, "crt_snd",  &cs)  == ESP_OK) g_crt_sound_mode = (cs == 2) ? 2 : 0;
        if (nvs_get_u8(nvs.handle, "hud_en",   &he)  == ESP_OK) g_perf_osd.enabled = (he != 0);
        if (nvs_get_u8(nvs.handle, "hud_pos",  &hp)  == ESP_OK && hp < static_cast<uint8_t>(gamebub::ui::PerfOsdPosition::Count))
            g_perf_osd.position = static_cast<gamebub::ui::PerfOsdPosition>(hp);
        if (nvs_get_u8(nvs.handle, "hud_sty",  &hs)  == ESP_OK && hs < static_cast<uint8_t>(gamebub::ui::PerfOsdStyle::Count))
            g_perf_osd.style = static_cast<gamebub::ui::PerfOsdStyle>(hs);
        if (nvs_get_u8(nvs.handle, "hud_met",  &hm)  == ESP_OK) g_perf_osd.metrics = hm;
        if (nvs_get_u8(nvs.handle, "hud_ref",  &hr)  == ESP_OK && hr <= 2) g_perf_osd.refresh_mode = hr;
        uint8_t ul = 0;
        if (nvs_get_u8(nvs.handle, "ui_lang",  &ul)  == ESP_OK &&
            ul < static_cast<uint8_t>(gamebub::i18n::Lang::Count)) {
            g_ui_lang = static_cast<gamebub::i18n::Lang>(ul);
        }
    }
    gamebub::i18n::set_language(g_ui_lang);
    g_user_brightness = brightness;
}

static bool adjust_perf_hud_row(int row, int dir) {
    using namespace gamebub::ui;
    switch (row) {
        case 0: g_perf_osd.enabled = !g_perf_osd.enabled; return true;
        case 1: {
            int n = static_cast<int>(PerfOsdPosition::Count);
            int p = (static_cast<int>(g_perf_osd.position) + (dir < 0 ? n - 1 : 1)) % n;
            g_perf_osd.position = static_cast<PerfOsdPosition>(p);
            return true;
        }
        case 2: {
            int n = static_cast<int>(PerfOsdStyle::Count);
            int s = (static_cast<int>(g_perf_osd.style) + (dir < 0 ? n - 1 : 1)) % n;
            g_perf_osd.style = static_cast<PerfOsdStyle>(s);
            return true;
        }
        case 3:
            g_perf_osd.refresh_mode = static_cast<uint8_t>((g_perf_osd.refresh_mode + (dir < 0 ? 2 : 1)) % 3);
            return true;
        case 4: g_perf_osd.toggle_metric(perf_metric::FPS);     return true;
        case 5: g_perf_osd.toggle_metric(perf_metric::CPU);     return true;
        case 6: g_perf_osd.toggle_metric(perf_metric::RAM);     return true;
        case 7: g_perf_osd.toggle_metric(perf_metric::BATTERY); return true;
        case 8: g_perf_osd.toggle_metric(perf_metric::POWER);   return true;
        case 9: g_perf_osd.toggle_metric(perf_metric::CLOCK);   return true;
        case 10: g_perf_osd.toggle_metric(perf_metric::STALL);  return true;
        default: return false;
    }
}

static bool crt_audio_hw_ready() {
    return g_launcher &&
           !g_launcher->is_running() &&
           g_launcher->is_crt_boot_active() &&
           g_ui_theme == gamebub::ui::UiTheme::PipBoy &&
           g_crt_sound_mode != 2;
}

static void sync_crt_menu_audio(bool force_mute = false) {
    if (!g_launcher || g_launcher->is_running()) return;

    const bool crt_hw  = g_launcher->is_crt_boot_active();
    const uint32_t gen = g_launcher->crt_boot_generation();
    if (gen != g_crt_audio_synced_gen) {
        g_crt_audio_synced_gen = gen;
        g_crt_audio_last_ctrl  = 0xFFFF'FFFFu;
        g_crt_dac_menu_powered = false;
    }

    const bool active = !force_mute &&
                        crt_audio_hw_ready() &&
                        !g_sleeping &&
                        !g_screen_dimmed &&
                        !g_flashgbx.is_active();

    if (crt_hw) {
        const uint32_t ctrl = active
                                  ? (gamebub::rev4::reg::crt_audio::CTRL_MASTER |
                                     gamebub::rev4::reg::crt_audio::CTRL_SFX)
                                  : 0u;
        if (ctrl != g_crt_audio_last_ctrl) {
            g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, ctrl);
            g_crt_audio_last_ctrl = ctrl;
        }
    } else {
        g_crt_audio_last_ctrl = 0xFFFF'FFFFu;
    }

    if (active != g_crt_dac_menu_powered) {
        g_dac.set_power_down(0, !active);
        g_crt_dac_menu_powered = active;
    }
}

static void trigger_crt_sfx(uint32_t sfx_id) {
    if (!crt_audio_hw_ready() || g_flashgbx.is_active()) return;
    if (g_sleeping && sfx_id != gamebub::rev4::reg::crt_audio::SFX_POWER_OFF) return;

    const uint32_t gen = g_launcher->crt_boot_generation();
    if (gen != g_crt_audio_synced_gen) {
        g_crt_audio_synced_gen = gen;
        g_crt_audio_last_ctrl  = 0xFFFF'FFFFu;
        g_crt_dac_menu_powered = false;
    }

    const uint32_t ctrl = gamebub::rev4::reg::crt_audio::CTRL_MASTER |
                          gamebub::rev4::reg::crt_audio::CTRL_SFX;
    if (ctrl != g_crt_audio_last_ctrl) {
        g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, ctrl);
        g_crt_audio_last_ctrl = ctrl;
    }
    if (!g_crt_dac_menu_powered) {
        g_dac.set_power_down(0, false);
        g_crt_dac_menu_powered = true;
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    g_fpga.write_u32(gamebub::rev4::reg::crt_audio::TRIG, sfx_id);
}

static void play_crt_wake_with_audio() {
    if (crt_audio_hw_ready() && !g_sleeping && !g_flashgbx.is_active()) {
        const uint32_t gen = g_launcher->crt_boot_generation();
        if (gen != g_crt_audio_synced_gen) {
            g_crt_audio_synced_gen = gen;
            g_crt_audio_last_ctrl  = 0xFFFF'FFFFu;
            g_crt_dac_menu_powered = false;
        }
        // Silently ramp DAC + synth master_env to 100% first so the initial relay click isn't softened
        const uint32_t pre_ctrl = gamebub::rev4::reg::crt_audio::CTRL_MASTER |
                                  gamebub::rev4::reg::crt_audio::CTRL_SFX;
        const bool need_ramp = (!g_crt_dac_menu_powered || g_crt_audio_last_ctrl == 0u ||
                                g_crt_audio_last_ctrl == 0xFFFF'FFFFu);
        if (g_crt_audio_last_ctrl != pre_ctrl) {
            g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, pre_ctrl);
            g_crt_audio_last_ctrl = pre_ctrl;
        }
        if (!g_crt_dac_menu_powered) {
            g_dac.set_power_down(0, false);
            g_crt_dac_menu_powered = true;
        }
        if (need_ramp) {
            vTaskDelay(pdMS_TO_TICKS(35));
        }
        g_fpga.write_u32(gamebub::rev4::reg::crt_audio::TRIG, gamebub::rev4::reg::crt_audio::SFX_POWER_ON);
    }
    g_ui.play_crt_wake_anim(g_fpga);
}

static void play_crt_sleep_with_audio(bool show_standby_hint) {
    const bool play_snd = crt_audio_hw_ready() && !g_flashgbx.is_active();
    if (play_snd) {
        trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_POWER_OFF);
    }
    g_ui.play_crt_sleep_anim(g_fpga, show_standby_hint);
    if (play_snd) {
        // Let the 360 ms cathode center-dot pop decay cleanly before smooth 25 ms fade-out
        vTaskDelay(pdMS_TO_TICKS(45));
    }
    if (g_launcher && !g_launcher->is_running() && g_launcher->is_crt_boot_active()) {
        g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, 0u);
        g_crt_audio_last_ctrl = 0u;
        if (g_crt_dac_menu_powered) {
            vTaskDelay(pdMS_TO_TICKS(25));
            g_dac.set_power_down(0, true);
            g_crt_dac_menu_powered = false;
        }
    }
}

static bool want_crt_boot_bitstream() {
    return g_ui_theme == gamebub::ui::UiTheme::PipBoy && g_crt_sound_mode != 2;
}

static void sync_theme_boot_bitstream(bool play_wake_anim) {
    if (!g_launcher || g_launcher->is_running()) return;
    const bool want_crt = want_crt_boot_bitstream();
    g_launcher->set_use_crt_boot(want_crt);
    // Unified boot.bit.hs supports CRT1 + PCM1 across all themes; only reprogram if CRT audio
    // is requested while a legacy stock boot.bit.hs without CRT1 is loaded.
    if (!want_crt || g_launcher->is_crt_boot_active()) {
        sync_crt_menu_audio();
        if (play_wake_anim && g_ui_theme == gamebub::ui::UiTheme::PipBoy) {
            play_crt_wake_with_audio();
        }
        return;
    }
    // Pause background Wi-Fi/TLS scraping before allocating the 64 KB FPGA DMA buffer
    g_scraper.disconnect_and_wait(1200);
    g_launcher->load_boot_menu();
    if (g_ui_theme == gamebub::ui::UiTheme::PipBoy && play_wake_anim) {
        play_crt_wake_with_audio();
    } else {
        sync_crt_menu_audio();
    }
}

static void restore_if_dimmed() {
    if (g_screen_dimmed) {
        g_screen_dimmed = false;
        g_backlight.set_brightness(g_user_brightness);
        sync_crt_menu_audio();
    }
}

static void update_audio_routing(bool force = false) {
    bool hp = g_dac.get_headphones_detected();
    if (force || hp != g_hp_plugged) {
        g_hp_plugged = hp;
        g_dac.set_headphones_enabled(hp);
        g_dac.set_speakers_enabled(!hp);
        ESP_LOGI(TAG, "Audio output: %s", hp ? "Headphones" : "Speakers");
    }
}

static void adjust_volume(int delta_pct, bool& needs_redraw) {
    restore_if_dimmed();
    const int pct = snap_pct_5(volume_to_pct(g_dac.get_volume()) + delta_pct, 0, 100);
    const uint8_t v = pct_to_volume(pct);
    g_dac.set_volume(v);
    save_sys_settings(v, g_user_brightness);

    g_osd_visible  = true;
    g_osd_is_bri   = false;
    g_osd_until_us = esp_timer_get_time() + 1'600'000;
    g_ui.set_volume_osd(true, v, g_hp_plugged);

    if (g_launcher && g_launcher->is_running() && !g_ingame_menu && !g_power_dialog_open) {
        g_ui.render_volume_osd_ingame(g_fpga, v, g_hp_plugged, false);
        g_ui.release_strip();
    } else {
        needs_redraw = true; // Composited cleanly into the menu / Home / Power overlay with zero flicker
    }
}

static void adjust_brightness(int delta_pct, bool& needs_redraw, bool show_osd = true) {
    const bool was_dimmed = g_screen_dimmed;
    g_screen_dimmed = false;
    const int pct = snap_pct_5(brightness_to_pct(g_user_brightness) + delta_pct, 10, 100);
    g_user_brightness = pct_to_brightness(pct);
    g_backlight.set_brightness(g_user_brightness);
    if (was_dimmed) sync_crt_menu_audio();
    save_sys_settings(g_dac.get_volume(), g_user_brightness);

    if (!show_osd) {
        needs_redraw = true;
        return;
    }

    g_osd_visible  = true;
    g_osd_is_bri   = true;
    g_osd_until_us = esp_timer_get_time() + 1'600'000;
    g_ui.set_brightness_osd(true, g_user_brightness);

    if (g_launcher && g_launcher->is_running() && !g_ingame_menu && !g_power_dialog_open) {
        g_ui.render_brightness_osd_ingame(g_fpga, g_user_brightness, false);
        g_ui.release_strip();
    } else {
        needs_redraw = true;
    }
}

static void show_toast(const std::string& msg, bool& needs_redraw, int64_t duration_us = 1'800'000) {
    g_toast_visible  = true;
    g_toast_until_us = esp_timer_get_time() + duration_us;
    g_ui.set_toast(true, msg);
    if (g_launcher && g_launcher->is_running() && !g_ingame_menu && !g_power_dialog_open) {
        g_ui.render_toast_ingame(g_fpga, false);
        g_ui.release_strip();
    } else {
        needs_redraw = true;
    }
}

static void read_cpu_usage(int& out_cpu0, int& out_cpu1) {
#ifdef CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    static uint32_t prev_total = 0;
    static uint32_t prev_idle0 = 0;
    static uint32_t prev_idle1 = 0;
    static bool     has_prev   = false;

    UBaseType_t n_tasks = uxTaskGetNumberOfTasks();
    std::vector<TaskStatus_t> stats(n_tasks + 4);
    uint32_t total_rt = 0;
    UBaseType_t got = uxTaskGetSystemState(stats.data(), stats.size(), &total_rt);

    uint32_t idle0 = 0, idle1 = 0;
    for (UBaseType_t i = 0; i < got; ++i) {
        if (std::strcmp(stats[i].pcTaskName, "IDLE0") == 0)      idle0 = stats[i].ulRunTimeCounter;
        else if (std::strcmp(stats[i].pcTaskName, "IDLE1") == 0) idle1 = stats[i].ulRunTimeCounter;
    }

    if (has_prev && total_rt > prev_total) {
        uint32_t dt = total_rt - prev_total;
        uint32_t d0 = (idle0 >= prev_idle0) ? (idle0 - prev_idle0) : 0;
        uint32_t d1 = (idle1 >= prev_idle1) ? (idle1 - prev_idle1) : 0;
        out_cpu0 = std::clamp(100 - static_cast<int>((static_cast<uint64_t>(d0) * 100u) / dt), 0, 100);
        out_cpu1 = std::clamp(100 - static_cast<int>((static_cast<uint64_t>(d1) * 100u) / dt), 0, 100);
    } else {
        out_cpu0 = -1;
        out_cpu1 = -1;
    }
    prev_total = total_rt;
    prev_idle0 = idle0;
    prev_idle1 = idle1;
    has_prev   = true;
#else
    out_cpu0 = -1;
    out_cpu1 = -1;
#endif
}

static void exit_running_game_for_shutdown(bool allow_cart_sync, bool reload_boot_menu) {
    if (!g_launcher || !g_launcher->is_running()) return;
    g_ra.end_game_session();
    const bool in_bios = g_launcher->is_gb_cart_shadow() && g_launcher->is_gb_in_bios_window();
    g_launcher->exit_game(/*sync_gb_cart=*/allow_cart_sync && !in_bios,
                          /*skip_save_read=*/in_bios,
                          {},
                          reload_boot_menu);
}

static void sync_ra_before_power_event(bool unload_game_first, uint32_t timeout_ms) {
    if (!g_ra.has_unsynced_unlocks()) {
        if (unload_game_first) g_ra.end_game_session();
        return;
    }
    const bool in_game = (g_launcher && g_launcher->is_running());
    bool prev_b = true;
    auto status_cb = [&](const char* title, const char* sub) {
        if (g_sleeping) return;
        if (in_game) {
            std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> srows;
            srows.push_back({sub ? TR(sub) : TRW("Please wait... (B:Skip)", 34), "", false, true});
            g_ui.render_ingame_menu(g_fpga, title ? TR(title) : TRW("SYNCING ACHIEVEMENTS...", 29),
                                    srows, 0, "", TRW("B:Skip", 35));
        } else {
            g_ui.render_message(g_fpga,
                                title ? TR(title) : TRW("SYNCING ACHIEVEMENTS...", 40),
                                sub ? TR(sub) : TRW("Please wait... (B:Skip)", 40));
        }
        // Release the 11.5 KiB UI strip immediately while the static banner stays in FPGA VRAM
        // so Wi-Fi wake + mbedTLS have maximum contiguous SRAM (especially during Sleep sync!).
        g_ui.release_strip();
    };
    auto cancel_cb = [&]() -> bool {
        gamebub::hal::DockSnapshot snap{};
        g_usb.get_snapshot(snap);
        auto st = g_input.poll(g_fpga, &snap);
        const bool skip = (st.b && !prev_b);
        prev_b = st.b;
        return skip;
    };
    g_ra.sync_pending_unlocks(timeout_ms, unload_game_first, status_cb, cancel_cb);
}

static void prepare_peripherals_for_reboot() {
    if (g_flashgbx.is_active()) {
        g_flashgbx.end(g_fpga, g_usb);
    }
    sync_ra_before_power_event(/*unload_game_first=*/true, /*timeout_ms=*/8000);
    exit_running_game_for_shutdown(/*allow_cart_sync=*/false, /*reload_boot_menu=*/false);
    g_scraper.disconnect_and_wait();
    g_wifi.park_now();
    g_imu.enable_accel(false);
    g_imu.enable_gyro(false);
    g_usb.set_mode(gamebub::hal::UsbMode::Off);
    if (g_launcher && !g_launcher->is_running() && g_launcher->is_crt_boot_active()) {
        g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, 0u);
        g_crt_audio_last_ctrl = 0u;
        if (g_crt_dac_menu_powered) {
            vTaskDelay(pdMS_TO_TICKS(25));
            g_dac.set_power_down(0, true);
            g_crt_dac_menu_powered = false;
        }
    }
    g_backlight.set_enabled(false);
    g_lcd.enter_sleep();
    gpio_set_level(gamebub::rev4::PIN_LED, 0);
    // Hold DAC in reset so it doesn't interfere with I2C on reboot (matches stock mod.rs)
    g_dac.reset_hold();
    gpio_set_level(gamebub::rev4::PIN_CART_POWER, 0);
    gpio_set_level(gamebub::rev4::PIN_FPGA_POWER, 0);
    g_index.close_index_file();
    g_sd.unmount();
    vTaskDelay(pdMS_TO_TICKS(50));
}

static void clean_reboot(bool to_dfu = false) {
    ESP_LOGI(TAG, "Rebooting cleanly%s", to_dfu ? " (DFU)" : "");
    prepare_peripherals_for_reboot();
    if (to_dfu) {
        esp_reset_reason_set_hint(static_cast<esp_reset_reason_t>(0x1B01));
    }
    esp_restart();
}

static void clean_power_off(bool emergency = false) {
    ESP_LOGI(TAG, "Powering off cleanly (hold_mode=%d, emergency=%d)",
             g_power_on_hold ? 1 : 0, emergency ? 1 : 0);
    const bool was_running = (g_launcher && g_launcher->is_running());
    if (g_flashgbx.is_active()) {
        g_flashgbx.end(g_fpga, g_usb);
    }
    if (!emergency) {
        sync_ra_before_power_event(/*unload_game_first=*/true, /*timeout_ms=*/8000);
    }
    exit_running_game_for_shutdown(/*allow_cart_sync=*/false, /*reload_boot_menu=*/false);
    g_scraper.disconnect_and_wait();
    g_wifi.park_now();
    g_imu.enable_accel(false);
    g_imu.enable_gyro(false);
    g_usb.set_mode(gamebub::hal::UsbMode::Off);
    if (!was_running && !g_sleeping && g_ui.theme() == gamebub::ui::UiTheme::PipBoy) {
        play_crt_sleep_with_audio(/*show_standby_hint=*/false);
    } else if (!was_running && g_launcher && g_launcher->is_crt_boot_active()) {
        g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, 0u);
        g_crt_audio_last_ctrl = 0u;
        if (g_crt_dac_menu_powered) {
            vTaskDelay(pdMS_TO_TICKS(25));
            g_dac.set_power_down(0, true);
            g_crt_dac_menu_powered = false;
        }
    }
    g_dac.deinit();
    g_backlight.set_enabled(false);
    g_lcd.enter_sleep();
    gpio_set_level(gamebub::rev4::PIN_LED, 0);
    gpio_set_level(gamebub::rev4::PIN_CART_POWER, 0);
    g_index.close_index_file();
    g_sd.unmount();

    // Disable power-button edge IRQ before driving PIN_BTN_POWER LOW or entering deep sleep
    gpio_intr_disable(gamebub::rev4::PIN_BTN_POWER);

    if (g_power_on_hold) {
        // Official v1.1.0 deep-sleep 1s power-on hold mode
        gpio_set_level(gamebub::rev4::PIN_FPGA_POWER, 0);
        gamebub::hal::DeepSleep::enter();
    }

    // Standard power-off: leave FPGA powered in program-reset mode to drain capacitors
    gpio_set_level(gamebub::rev4::PIN_FPGA_PROGRAM_B, 0);

    // Hold power button LOW at 40mA drive strength until power rail shuts off
    gpio_set_drive_capability(gamebub::rev4::PIN_FPGA_POWER, GPIO_DRIVE_CAP_3);
    gpio_set_drive_capability(gamebub::rev4::PIN_BTN_POWER, GPIO_DRIVE_CAP_3);
    gpio_set_level(gamebub::rev4::PIN_BTN_POWER, 0);

    gpio_hold_en(gamebub::rev4::PIN_FPGA_POWER);
    gpio_hold_en(gamebub::rev4::PIN_FPGA_PROGRAM_B);
    gpio_hold_en(gamebub::rev4::PIN_BTN_POWER);
    gpio_deep_sleep_hold_en();

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_deep_sleep_start();
}

static void __attribute__((noinline)) emergency_safety_shutdown(const char* title, const char* subtitle) {
    g_ingame_menu       = false;
    g_power_dialog_open = false;
    // Never write physical cartridge SRAM during a critical low-battery/thermal emergency;
    // shadow saves remain safely backed up on SD. Reload boot.bit.hs only if screen is awake.
    exit_running_game_for_shutdown(/*allow_cart_sync=*/false, /*reload_boot_menu=*/!g_sleeping);
    if (!g_sleeping) {
        restore_if_dimmed();
        g_ui.render_message(g_fpga, title, subtitle);
    }
    // Blink status LED 3x (matching stock LedBehavior::BATTERY_CRITICAL) while user reads notice
    for (int i = 0; i < 3; ++i) {
        gpio_set_level(gamebub::rev4::PIN_LED, 1);
        vTaskDelay(pdMS_TO_TICKS(400));
        gpio_set_level(gamebub::rev4::PIN_LED, 0);
        vTaskDelay(pdMS_TO_TICKS(400));
    }
    clean_power_off(/*emergency=*/true);
}

static void enter_sleep(const gamebub::hal::DockSnapshot& snap, bool already_paused = false) {
    ESP_LOGI(TAG, "Entering sleep mode");
    const bool external   = (g_launcher && g_launcher->is_external_display());
    const bool in_game    = (g_launcher && g_launcher->is_running());
    const bool pipboy_crt = (!in_game && g_ui.theme() == gamebub::ui::UiTheme::PipBoy);
    if (in_game && !g_ingame_menu && !already_paused) {
        // Pause FPGA core BEFORE any network sync so gameplay stays frozen safely
        g_launcher->set_vblank_irq_enabled(false);
        g_launcher->pause_game(/*darken_video=*/external);
        g_input.sync_dock_hid(g_fpga, g_usb, snap, g_launcher->active_external_core_id(), /*has_focus=*/false);
        if (g_launcher->has_save_on_pause_slots()) {
            g_launcher->persist_pause_saves();
        }
        g_dac.set_power_down(0, true);
    }
    // Flush any pending/in-flight RetroAchievements unlocks BEFORE parking Wi-Fi (keeps game loaded!)
    sync_ra_before_power_event(/*unload_game_first=*/false, /*timeout_ms=*/7000);
    g_sleeping = true;
    g_screen_dimmed = false;
    g_ui.clear_marquee();
    g_scraper.disconnect_now();
    g_wifi.park_now();
    g_imu.enable_accel(false);
    g_imu.enable_gyro(false);
    gpio_set_level(gamebub::rev4::PIN_LED, 0);
    if (in_game && !g_ingame_menu) {
        // Core already paused above
    } else if (pipboy_crt) {
        play_crt_sleep_with_audio(/*show_standby_hint=*/external);
    } else {
        if (!in_game && g_launcher && g_launcher->is_crt_boot_active()) {
            g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, 0u);
            g_crt_audio_last_ctrl = 0u;
            if (g_crt_dac_menu_powered) {
                vTaskDelay(pdMS_TO_TICKS(25));
                g_dac.set_power_down(0, true);
                g_crt_dac_menu_powered = false;
            }
        }
        if (external && !in_game) {
            g_ui.render_message(g_fpga, TRW("SLEEP MODE", 40), TRW("Press POWER to wake", 40));
        }
    }
    if (!external) {
        g_backlight.set_enabled(false);
        g_lcd.enter_sleep();
    }
}

static void exit_sleep(bool& needs_redraw) {
    ESP_LOGI(TAG, "Waking from sleep mode");
    const bool external   = (g_launcher && g_launcher->is_external_display());
    const bool in_game    = (g_launcher && g_launcher->is_running());
    const bool pipboy_crt = (!in_game && g_ui.theme() == gamebub::ui::UiTheme::PipBoy);
    if (!external) {
        g_lcd.exit_sleep();
        if (pipboy_crt) {
            // Paint dark unlit CRT glass before backlight turns on so wake pops cleanly from black
            g_ui.render_crt_standby_blank(g_fpga, /*show_standby_hint=*/false);
        }
    }
    if (in_game && !g_ingame_menu) {
        // Clear any Power/Sleep OSD overlay and resume core BEFORE enabling built-in LCD backlight
        g_launcher->resume_game();
        g_dac.set_power_down(0, false);
    } else {
        needs_redraw = true;
    }
    if (!external) {
        vTaskDelay(pdMS_TO_TICKS(150));
        g_backlight.set_brightness(g_user_brightness);
        g_backlight.set_enabled(true);
    }
    g_sleeping = false;
    if (pipboy_crt) {
        play_crt_wake_with_audio();
    } else if (!in_game) {
        sync_crt_menu_audio();
    }
}

static void poll_battery_if_due(int64_t& last_batt_us, UiScreen screen, bool& needs_redraw) {
    int64_t now_us = esp_timer_get_time();
    if (now_us - last_batt_us < 30'000'000) return;
    last_batt_us = now_us;

    static constexpr int kAlertLevels[3] = {20, 10, 5};
    static constexpr int kAlertHyst      = 3;
    static bool s_low_alerts[3]          = {true, true, true};
    static int  s_crit_v_strikes         = 0;
    static int  s_hot_strikes            = 0;
    static bool s_hot_alert_armed        = true;
    static bool s_cold_alert_armed       = true;

    const bool vbus_good = gamebub::hal::UsbDock::is_vbus_present();
    const bool pin_chg   = gamebub::hal::UsbDock::is_battery_charging();
    int np = g_batt_pct;
    float nv = 4.0f;
    int nma = 0;
    bool fg_chg = g_batt_charging;
    if (g_fuel_gauge.read_status(np, nv, fg_chg, &nma) == ESP_OK) {
        const bool nc = pin_chg || (vbus_good && fg_chg);
        g_batt_volts = nv;
        g_batt_ma    = nma;
        if (np != g_batt_pct || nc != g_batt_charging) {
            g_batt_pct = np;
            g_batt_charging = nc;
            if (g_power_dialog_open ||
                ((screen == UiScreen::Browser || screen == UiScreen::Home) &&
                 !(g_launcher && g_launcher->is_running()))) {
                needs_redraw = true;
            }
        }

        // Low-battery alerts at 20%, 10%, 5% with 3% hysteresis (matches stock power.rs)
        bool fire_low = false;
        for (int i = 0; i < 3; ++i) {
            if (s_low_alerts[i] && np <= kAlertLevels[i] && !vbus_good && !nc) {
                s_low_alerts[i] = false;
                fire_low = true;
            }
            if (np >= kAlertLevels[i] + kAlertHyst) {
                s_low_alerts[i] = true;
            }
        }
        if (fire_low && !g_sleeping) {
            show_toast(TRF("Low battery (%d%%)", std::clamp(np, 0, 100)), needs_redraw, 3'200'000);
        }

        // Debounced critical-voltage cutoff (<= 3.30V non-VBUS; immediate if <= 3.15V)
        if (nv > 1.0f && nv <= 3.30f && !vbus_good && !nc) {
            ++s_crit_v_strikes;
            if (nv <= 3.15f || s_crit_v_strikes >= 2) {
                ESP_LOGW(TAG, "Battery critically low (%.2fV, %d%%), saving and powering off", nv, np);
                emergency_safety_shutdown(TRW("CRITICALLY LOW BATTERY", 40), TRW("Saving & shutting down...", 40));
            } else {
                // Re-verify in 2 seconds without blocking gameplay
                last_batt_us = now_us - 28'000'000;
            }
        } else {
            s_crit_v_strikes = 0;
        }
    }

    // Battery thermal protection (BQ27427 TEMPERATURE + OT/UT flags)
    float nt = -999.0f;
    uint16_t nflags = 0;
    if (g_fuel_gauge.read_temp_and_flags(nt, nflags) == ESP_OK) {
        g_batt_temp_c = nt;
        g_batt_flags  = nflags;
        const bool temp_valid = (nt >= -30.0f && nt <= 110.0f);
        const bool flag_ot    = (nflags & gamebub::hal::FuelGaugeBq27427::FLAG_OT) != 0;
        const bool flag_ut    = (nflags & gamebub::hal::FuelGaugeBq27427::FLAG_UT) != 0;

        if (flag_ot || (temp_valid && nt >= 55.0f)) {
            if (s_hot_alert_armed && !g_sleeping) {
                s_hot_alert_armed = false;
                ESP_LOGW(TAG, "Battery high temperature warning (%.1fC, flags=0x%04X)", nt, nflags);
                show_toast(TRW("BATTERY HOT! Unplug & cool", 38), needs_redraw, 4'000'000);
            }
        } else if (!flag_ot && (!temp_valid || nt <= 52.0f)) {
            s_hot_alert_armed = true;
        }

        if (temp_valid && nt >= 60.0f && nt <= 105.0f) {
            ++s_hot_strikes;
            if (s_hot_strikes >= 2) {
                ESP_LOGE(TAG, "Battery overheating (%.1fC), saving and powering off!", nt);
                emergency_safety_shutdown(TRW("BATTERY OVERHEATING!", 40), TRW("Saving & shutting down...", 40));
            } else {
                last_batt_us = now_us - 28'000'000;
            }
        } else {
            s_hot_strikes = 0;
        }

        if (vbus_good && (flag_ut || (temp_valid && nt <= 0.0f))) {
            if (s_cold_alert_armed && !g_sleeping) {
                s_cold_alert_armed = false;
                ESP_LOGW(TAG, "Battery too cold to charge (%.1fC, flags=0x%04X)", nt, nflags);
                show_toast(TRW("BATTERY TOO COLD TO CHARGE", 38), needs_redraw, 3'500'000);
            }
        } else if (!flag_ut && (!temp_valid || nt >= 3.0f)) {
            s_cold_alert_armed = true;
        }
    }
}

static bool __attribute__((noinline)) run_custom_boot_entry(const gamebub::ui::BootScreenEntry& entry) {
    std::unique_ptr<gamebub::hal::DockSnapshot> snap_ptr(new (std::nothrow) gamebub::hal::DockSnapshot());
    if (!snap_ptr) return false;
    auto& snap = *snap_ptr;
    g_usb.get_snapshot(snap);
    auto prev_b = g_input.poll(g_fpga, &snap);

    // Silence CRT menu audio while playing custom/PCM boot screen
    const bool had_crt = g_crt_dac_menu_powered;
    if (g_launcher && g_launcher->is_crt_boot_active()) {
        g_fpga.write_u32(gamebub::rev4::reg::crt_audio::CTRL, 0u);
        g_crt_audio_last_ctrl = 0u;
    }

    gamebub::ui::BootPlayCallbacks cbs{};
    cbs.poll_skip = [&]() -> bool {
        g_usb.get_snapshot(snap);
        auto cur_b = g_input.poll(g_fpga, &snap);
        const bool hit = (cur_b.a && !prev_b.a) || (cur_b.start && !prev_b.start);
        prev_b = cur_b;
        return hit;
    };
    cbs.poll_dock = [&]() -> bool {
        g_usb.poll_vbus_undock();
        auto act = g_usb.consume_pending_actions();
        if (act.request_reboot || act.request_reboot_dfu) {
            clean_reboot(act.request_reboot_dfu);
        }
        if (act.dock_changed && g_launcher) {
            g_launcher->set_dock_state(act.now_docked, g_dock_use_builtin);
            return true;
        }
        return false;
    };

    // Release UI strip briefly while decoding custom PNGs so internal SRAM stays maximally contiguous
    g_ui.release_strip();
    const bool pcm_ok = g_launcher && g_launcher->is_pcm_boot_active();
    const bool muted  = (g_dac.get_volume() == 0);
    const bool ok = gamebub::ui::play_boot_screen(entry, g_fpga, g_dac, pcm_ok, muted, cbs);
    // PcmSession powers the DAC down when playback completes; clear cached state so sync_crt_menu_audio() re-enables it
    g_crt_dac_menu_powered = false;
    g_ui.init();

    // Wait briefly for skip button release so menu doesn't immediately trigger A
    const int64_t rel_end = esp_timer_get_time() + 220'000LL;
    while (esp_timer_get_time() < rel_end) {
        g_usb.get_snapshot(snap);
        auto tmp = g_input.poll(g_fpga, &snap);
        if (!tmp.a && !tmp.start && !tmp.x) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (had_crt) sync_crt_menu_audio();
    return ok;
}

static void __attribute__((noinline)) run_boot_splash(bool force_theme_default = false) {
    // If the dock already completed its handshake during early boot, switch to HDMI before splash
    {
        g_usb.poll_vbus_undock();
        auto boot_act = g_usb.consume_pending_actions();
        if (boot_act.request_reboot || boot_act.request_reboot_dfu) {
            clean_reboot(boot_act.request_reboot_dfu);
        }
        if (boot_act.dock_changed && g_launcher) {
            g_launcher->set_dock_state(boot_act.now_docked, g_dock_use_builtin);
        }
    }

    if (!force_theme_default) {
        if (g_boot_screen_id == "none") {
            return;
        }
        if (!g_boot_screen_id.empty() && g_boot_screen_id != "default") {
            auto entries = gamebub::ui::scan_boot_screens(/*create_dir_if_missing=*/false);
            auto sel = gamebub::ui::resolve_boot_screen(g_boot_screen_id, entries);
            if (sel.kind != gamebub::ui::BootScreenKind::BuiltinDefault &&
                sel.kind != gamebub::ui::BootScreenKind::BuiltinNone) {
                if (run_custom_boot_entry(sel)) {
                    return;
                }
            }
        }
    }

    if (g_ui_theme == gamebub::ui::UiTheme::PipBoy) {
        // Full-boot Pip-Boy sequence (cold boot only; sleep/wake uses the quick CRT bloom)
        g_ui.render_crt_standby_blank(g_fpga, /*show_standby_hint=*/false);
        play_crt_wake_with_audio();
        // Park rolling scanline during rapid partial-band teletype so each key-clack renders in ~2.5 ms
        g_ui.set_crt_scanline_y(-1);

        std::unique_ptr<gamebub::hal::DockSnapshot> boot_snap_ptr(new (std::nothrow) gamebub::hal::DockSnapshot());
        if (!boot_snap_ptr) return;
        auto& boot_snap    = *boot_snap_ptr;
        g_usb.get_snapshot(boot_snap);
        auto boot_prev = g_input.poll(g_fpga, &boot_snap);
        bool boot_skip = false;

        auto poll_boot_skip = [&]() {
            g_usb.get_snapshot(boot_snap);
            auto cur_b = g_input.poll(g_fpga, &boot_snap);
            if ((cur_b.a && !boot_prev.a) || (cur_b.start && !boot_prev.start)) {
                boot_skip = true;
            }
            boot_prev = cur_b;
        };

        auto boot_wait = [&](int wait_ms, bool allow_sweep, auto&& redraw_fn) {
            const int64_t end_us = esp_timer_get_time() + static_cast<int64_t>(wait_ms) * 1000LL;
            while (!boot_skip) {
                const int64_t now0_us = esp_timer_get_time();
                const int64_t rem_us = end_us - now0_us;
                if (rem_us <= 0) break;
                const uint32_t rem_ms = static_cast<uint32_t>((rem_us + 999) / 1000);
                uint32_t step = std::min<uint32_t>(allow_sweep ? 16u : 10u, rem_ms);
                if (allow_sweep && g_ui.is_crt_sweep_active()) {
                    step = std::min(step, g_ui.next_anim_wait_ms(now0_us, /*allow_crt_sweep=*/true));
                }
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(step));
                g_usb.poll_vbus_undock();
                auto sp_act = g_usb.consume_pending_actions();
                if (sp_act.request_reboot || sp_act.request_reboot_dfu) {
                    clean_reboot(sp_act.request_reboot_dfu);
                }
                bool full_draw = false;
                if (sp_act.dock_changed && g_launcher) {
                    g_launcher->set_dock_state(sp_act.now_docked, g_dock_use_builtin);
                    full_draw = true;
                }
                bool sweep_draw = false;
                if (allow_sweep) {
                    const int64_t now_us = esp_timer_get_time();
                    if (g_ui.advance_crt_scanline(now_us)) {
                        sweep_draw = true;
                    }
                }
                if (full_draw) {
                    g_ui.clear_crt_dirty_band();
                    redraw_fn();
                } else if (sweep_draw) {
                    g_ui.arm_crt_sweep_dirty_band();
                    redraw_fn();
                }
                poll_boot_skip();
            }
        };

        // Let the 420 ms CRT tube power-on flyback whine finish cleanly before teletype begins
        boot_wait(185, /*allow_sweep=*/false, [&]() {});

        // Stage 1: Fast Fallout-style RobCo / PIP-OS teletype terminal (~42 key-clacks/sec via partial CRT bands)
        const int ver_line_len = 23 + static_cast<int>(std::strlen(GEM_OS_VERSION));
        struct TerminalLineSpec { int y; int len; int chunk; int step_ms; int hold_ms; };
        const TerminalLineSpec kTermSpecs[9] = {
            {  28, 34,           6, 22, 75 }, // ******* PIP-OS(R) V7.1.0.8 *******
            {  60, 23,           4, 23, 28 }, // COPYRIGHT 2075 ROBCO(R)
            {  76, ver_line_len, 5, 22, 28 }, // LOADER V1.1 // GEM OS v...
            {  92, 18,           4, 23, 28 }, // EXEC VERSION 41.10
            { 108, 34,           5, 22, 28 }, // 64K RAM SYSTEM // XC7A100T FPGA OK
            { 124, 16,           4, 23, 28 }, // 38911 BYTES FREE
            { 140, 17,           4, 23, 28 }, // NO HOLOTAPE FOUND
            { 156, 24,           4, 23, 35 }, // LOAD ROM(1): DEITRIX 303
            { 188, 29,           4, 24, 85 }, // > INITIALIZING GEMBOY BIOS... (then [OK])
        };

        for (int line = 1; line <= 9 && !boot_skip; ++line) {
            const auto& sp = kTermSpecs[line - 1];
            int shown = 0;
            int step_idx = 0;
            while (shown < sp.len && !boot_skip) {
                shown = std::min(sp.len, shown + sp.chunk);
                const int64_t step_t0 = esp_timer_get_time();
                if (line == 1 && shown >= sp.len) {
                    trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
                } else {
                    trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_NAV_TICK);
                }
                if (line == 1 && step_idx == 0) {
                    g_ui.clear_crt_dirty_band(); // Paint full CRT bezel & corner brackets on first frame
                } else if (step_idx == 0) {
                    // Cover previous line too so its trailing cursor block clears cleanly
                    g_ui.set_crt_dirty_src_band(kTermSpecs[line - 2].y - 2, sp.y + 10);
                } else {
                    g_ui.set_crt_dirty_src_band(sp.y - 2, sp.y + 10);
                }
                g_ui.render_pipboy_boot_terminal(g_fpga, line, /*show_cursor=*/true, shown);
                poll_boot_skip();
                // Tight +/-3 ms mechanical teletype rhythm variation per rapid keypress burst
                const int jitter = (((line * 3 + step_idx * 5) % 3) - 1) * 3;
                const int target_ms = sp.step_ms + jitter;
                const int elapsed_ms = static_cast<int>((esp_timer_get_time() - step_t0) / 1000LL);
                if (elapsed_ms < target_ms && !boot_skip) {
                    boot_wait(target_ms - elapsed_ms, /*allow_sweep=*/false, [&]() {
                        g_ui.render_pipboy_boot_terminal(g_fpga, line, /*show_cursor=*/true, shown);
                    });
                }
                ++step_idx;
            }
            if (!boot_skip && sp.hold_ms > 0) {
                boot_wait(sp.hold_ms, /*allow_sweep=*/false, [&]() {
                    g_ui.render_pipboy_boot_terminal(g_fpga, line, /*show_cursor=*/true, sp.len);
                });
            }
            if (line == 9 && !boot_skip) {
                // Append "[OK]" with crisp Pip-Boy confirmation chirp
                trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
                g_ui.set_crt_dirty_src_band(sp.y - 2, sp.y + 10);
                g_ui.render_pipboy_boot_terminal(g_fpga, 9, /*show_cursor=*/true, -1);
                boot_wait(110, /*allow_sweep=*/false, [&]() {
                    g_ui.render_pipboy_boot_terminal(g_fpga, 9, /*show_cursor=*/true, -1);
                });
                if (!boot_skip) {
                    g_ui.set_crt_dirty_src_band(sp.y - 2, sp.y + 10);
                    g_ui.render_pipboy_boot_terminal(g_fpga, 9, /*show_cursor=*/false, -1);
                    boot_wait(110, /*allow_sweep=*/false, [&]() {
                        g_ui.render_pipboy_boot_terminal(g_fpga, 9, /*show_cursor=*/false, -1);
                    });
                }
            }
        }

        // Stage 2: Brief CRT transition flash -> Pip-Boy phosphor Bub mascot ("GemBoy, by Vault-Tec")
        if (!boot_skip) {
            trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_NAV_TICK);
            g_ui.clear_crt_dirty_band();
            g_ui.render_crt_standby_blank(g_fpga, /*show_standby_hint=*/false);
            boot_wait(40, /*allow_sweep=*/false, [&]() {});
        }
        if (!boot_skip) {
            trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
            g_ui.clear_crt_dirty_band();
            g_ui.render_pipboy_boot_mascot(g_fpga, /*title_chars=*/0, /*show_sub=*/false);
            boot_wait(110, /*allow_sweep=*/false, [&]() {
                g_ui.render_pipboy_boot_mascot(g_fpga, /*title_chars=*/0, /*show_sub=*/false);
            });
        }
        static constexpr int kMascotTitleSteps[7] = { 3, 6, 9, 12, 15, 18, 20 };
        for (int ti = 0; ti < 7 && !boot_skip; ++ti) {
            const int chars = kMascotTitleSteps[ti];
            const int64_t step_t0 = esp_timer_get_time();
            trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_NAV_TICK);
            g_ui.set_crt_dirty_src_band(167, 179);
            g_ui.render_pipboy_boot_mascot(g_fpga, chars, /*show_sub=*/false);
            poll_boot_skip();
            const int elapsed_ms = static_cast<int>((esp_timer_get_time() - step_t0) / 1000LL);
            if (elapsed_ms < 24 && !boot_skip) {
                boot_wait(24 - elapsed_ms, /*allow_sweep=*/false, [&]() {
                    g_ui.render_pipboy_boot_mascot(g_fpga, chars, /*show_sub=*/false);
                });
            }
        }
        if (!boot_skip) {
            boot_wait(65, /*allow_sweep=*/false, [&]() {
                g_ui.render_pipboy_boot_mascot(g_fpga, /*title_chars=*/-1, /*show_sub=*/false);
            });
        }
        if (!boot_skip) {
            trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
            g_ui.set_crt_dirty_src_band(167, 199);
            g_ui.render_pipboy_boot_mascot(g_fpga, /*title_chars=*/-1, /*show_sub=*/true);
            // Launch a silky 60 FPS phosphor sweep across the mascot splash during the hold
            g_ui.trigger_crt_sweep_now(esp_timer_get_time());
            boot_wait(1050, /*allow_sweep=*/true, [&]() {
                g_ui.render_pipboy_boot_mascot(g_fpga, /*title_chars=*/-1, /*show_sub=*/true);
            });
        }
        g_ui.clear_crt_dirty_band();
        if (boot_skip) {
            const int64_t rel_end = esp_timer_get_time() + 250'000LL;
            while (esp_timer_get_time() < rel_end) {
                g_usb.get_snapshot(boot_snap);
                auto tmp = g_input.poll(g_fpga, &boot_snap);
                if (!tmp.a && !tmp.start) break;
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    } else {
        // Display embedded GEM OS 8-bit splash logo (~1.2s, zero-heap streaming),
        // responding immediately if the dock finishes enumerating mid-splash.
        g_ui.render_splash(g_fpga);
        const int64_t splash_end_us = esp_timer_get_time() + 1'200'000;
        while (esp_timer_get_time() < splash_end_us) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
            g_usb.poll_vbus_undock();
            auto sp_act = g_usb.consume_pending_actions();
            if (sp_act.request_reboot || sp_act.request_reboot_dfu) {
                clean_reboot(sp_act.request_reboot_dfu);
            }
            if (sp_act.dock_changed && g_launcher) {
                g_launcher->set_dock_state(sp_act.now_docked, g_dock_use_builtin);
                g_ui.render_splash(g_fpga);
            }
        }
    }
}

static void ui_task(void*) {
    constexpr uint32_t PAGE_SIZE = 13;

    auto dock_home_now = [](const gamebub::hal::DockSnapshot& snap) -> bool {
        if (snap.gamepad_count == 0) return false;
        for (const auto& gp : snap.gamepads) {
            if (gp.connected && gp.kind == gamebub::hal::DockDeviceKind::Gamepad && gp.state.system) return true;
        }
        return false;
    };

    bool try_auto_boot_cart = false;
    if (g_auto_boot_cart && g_launcher) {
        const auto boot_in = g_input.poll(g_fpga, nullptr);
        const bool hold_home = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
        if (!boot_in.b && !boot_in.select && !hold_home) {
            try_auto_boot_cart = true;
        } else {
            ESP_LOGI(TAG, "Auto-Boot Cart bypassed by held button; entering GemOS");
        }
    }
    if (!try_auto_boot_cart) {
        set_crash_crumb("boot_splash");
        run_boot_splash();
    }
    set_crash_crumb("menu_init");

    std::string cur_dir = dir_exists("/sdcard/roms") ? "/sdcard/roms" : "/sdcard";
    std::vector<DirHistoryEntry> dir_stack;
    bool     browser_window_valid = false;
    uint32_t browser_window_start = 0;
    auto open_rom_dir = [&](const std::string& dir, bool force_rebuild = false, bool show_ui_status = true) {
        browser_window_valid = false;
        g_ui.release_art_cache();
        return g_index.open_directory(dir, force_rebuild, [show_ui_status]() {
            if (show_ui_status) {
                g_ui.render_message(g_fpga, TRW("INDEXING FOLDER...", 40), TRW("Sorting ROM list...", 40));
            }
            // Only runs when .gbidx is missing/stale: free Core 0 TLS/decode + UI strip SRAM first
            g_scraper.disconnect_and_wait(1200);
            g_ui.release_strip();
        });
    };
    bool rom_index_dirty = false;
    if (!try_auto_boot_cart) {
        open_rom_dir(cur_dir);
    } else {
        rom_index_dirty = true;
    }

    UiScreen screen               = g_ui_classic ? UiScreen::Browser : UiScreen::Home;
    UiScreen settings_return_scr  = screen;
    UiScreen fm_return_scr        = UiScreen::Home;
    UiScreen game_return_scr      = UiScreen::Browser;
    UiScreen cs_return_scr        = UiScreen::Browser;

    int home_tile                 = 0;
    int power_sel                 = 0;
    uint32_t cursor               = 0;
    uint32_t window_start         = 0;

    int settings_cat              = 0;
    int settings_sub_row          = 0;
    int hud_cfg_row               = 0;
    int gh_cfg_row                = 0;
    std::vector<gamebub::ui::BootScreenEntry> boot_picker_entries;
    int boot_picker_row           = 0;
    int theme_picker_row          = 0;
    int lang_picker_row           = 0;
    bool pipboy_confirm_sel       = true;
    int pipboy_opts_row           = 0;
    UiScreen pipboy_opts_return_scr = UiScreen::SettingsCategory;

    int reset_choice              = 0;
    int about_scroll              = 0;
    int about_max_scroll          = 0;
    int64_t last_diag_us          = 0;
    UiScreen flashgbx_return_scr  = UiScreen::SettingsCategory;
    int64_t flashgbx_last_btn_us  = 0;
    int64_t flashgbx_last_draw_us = 0;
    bool    flashgbx_ui_gb        = false;
    bool    flashgbx_ui_pwr       = false;
    bool    flashgbx_ui_ready     = false;
    bool    flashgbx_ui_usb       = false;
    uint64_t flashgbx_ui_tx       = 0;
    uint64_t flashgbx_ui_rx       = 0;
    int      usb_msc_ui_state     = -1;

    std::string cs_rom_path;
    std::string cs_rom_name;
    std::vector<const gamebub::core::ExternalCoreInfo*> cs_matches;
    int cs_sel                    = 0;

    // Launch Core + Multi-Slot Core Setup + Stock-style Core File Picker state
    struct LaunchCoreItem {
        bool        is_builtin{false};
        bool        builtin_is_gba{false};
        std::string id;
        std::string name;
        std::string author;
        std::string badge;
        const gamebub::core::ExternalCoreInfo* ext{nullptr};
    };
    std::vector<LaunchCoreItem> lc_items;
    int      lc_sel               = 0;
    UiScreen lc_return_scr        = UiScreen::Home;

    const gamebub::core::ExternalCoreInfo* cslot_core = nullptr;
    std::vector<std::string> cslot_files;         // indexed by core->files index
    std::vector<size_t>      cslot_user_indices;  // indices in core->files where user_selected == true
    int      cslot_sel            = 0;
    UiScreen cslot_return_scr     = UiScreen::LaunchCore;
    std::string cslot_title;

    bool     cfp_is_builtin       = false;
    bool     cfp_builtin_is_gba   = false;
    bool     cfp_launch_on_pick   = false;
    const gamebub::core::ExternalCoreInfo* cfp_ext_core = nullptr;
    size_t   cfp_slot_idx         = 0;
    std::string cfp_label;
    bool     cfp_optional         = false;
    std::vector<std::string> cfp_exts;
    std::string cfp_exts_hint;
    std::string cfp_dir           = "/sdcard";
    std::vector<gamebub::ui::CoreFilePickerEntry> cfp_entries;
    int      cfp_cursor           = 0;
    int      cfp_scroll           = 0;
    UiScreen cfp_return_scr       = UiScreen::CoreSlotSetup;
    UiScreen cfp_launch_ret_scr   = UiScreen::LaunchCore;

    // ROM / Physical Cartridge Options screen state
    bool        rom_opt_is_cart   = false;
    UiScreen    rom_opt_return_scr = UiScreen::Browser;
    auto cached_cart_probe_ptr = std::make_unique<gamebub::core::PhysicalCartProbeResult>();
    auto& cached_cart_probe    = *cached_cart_probe_ptr;
    auto cart_info_view_ptr    = std::make_unique<gamebub::ui::CartInfoView>();
    auto& cart_info_view       = *cart_info_view_ptr;
    std::string cart_nointro_name;
    int64_t     cart_art_req_us    = 0;
    uint32_t    cart_art_path_hash = 0;
    uint32_t    cart_art_seen_seq  = 0;
    std::string rom_opt_path;      // SD ROM path OR physical cart cheat session key
    std::string rom_opt_title;
    std::string rom_opt_sys_tag;
    gamebub::core::SystemType rom_opt_sys{gamebub::core::SystemType::Unknown};
    bool rom_opt_hidden           = false;
    int  rom_opt_sel              = 0;
    std::vector<const gamebub::core::ExternalCoreInfo*> rom_opt_ext_matches;
    enum class RomOptAction { Launch, EnterGbCheatMode, LaunchDirectCart, GbCartMode, DmgPalette, ManageCheats, DownloadCheats, SearchCheatsManual, DeleteCheats, RefreshBoxArt, RescanCart, RtcOverride, ChooseCore, ToggleHide };
    std::vector<RomOptAction> rom_opt_actions;
    std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> rom_opt_rows;
    std::string rom_opt_cheat_status;
    bool rom_opt_cheat_ready      = false;
    // Unified per-session cheat selections keyed by ROM path or physical cart cheat path (identical before launch & in-game)
    auto session_cheats_ptr    = std::make_unique<std::unordered_map<std::string, std::vector<uint16_t>>>();
    auto& session_cheats       = *session_cheats_ptr;
    auto rom_cheats_engine_ptr = std::make_unique<gamebub::core::CheatEngine>();
    auto& rom_cheats_engine    = *rom_cheats_engine_ptr;
    std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> rom_cheat_rows;
    int rom_cheat_sel             = 0;
    int rom_cheat_scroll          = 0;
    std::vector<gamebub::core::CheatCandidate> cheat_src_candidates;
    std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> cheat_src_rows;
    std::string cheat_src_subtitle;
    std::string cheat_last_query;
    gamebub::core::SystemType cheat_src_catalog_sys{gamebub::core::SystemType::Unknown};
    int cheat_src_sel             = 0;

    // File Manager screen state
    std::string fm_dir            = "/sdcard";
    std::vector<gamebub::ui::FileManagerEntry> fm_entries;
    int fm_cursor                 = 0;
    int fm_scroll                 = 0;
    std::string fm_clip_path;
    std::string fm_clip_name;
    bool fm_clip_is_move          = true;
    bool fm_clip_is_dir           = false;
    enum class FmAction { OpenFolder, PlayRom, Rename, MoveCut, Copy, Delete, NewFolder, PasteHere, ClearClipboard };
    std::vector<FmAction> fm_actions;
    std::vector<std::string> fm_action_labels;
    int fm_action_sel             = 0;
    std::string fm_del_path;
    std::string fm_del_name;
    bool fm_del_is_dir            = false;
    bool fm_del_confirm_sel       = false;

    bool reset_wipe_sd            = false;
    int reset_target_pin[4]       = {0, 0, 0, 0};
    int reset_entered_pin[4]      = {0, 0, 0, 0};
    int reset_pin_cursor          = 0;
    bool reset_pin_mismatch       = false;

    std::vector<gamebub::net::WifiNetwork> wifi_nets;
    int wifi_sel                  = 0;
    std::string wifi_status;

    uint32_t batch_idx            = 0;
    uint32_t batch_total          = 0;
    uint32_t batch_found          = 0;
    uint32_t batch_rom_total      = 0;
    uint32_t batch_rom_done       = 0;
    bool     batch_wifi_lease     = false;

    // Unified On-Screen Keyboard state
    OskMode     osk_mode          = OskMode::WifiPassword;
    std::string osk_title;
    std::string osk_submit_lbl;
    std::string osk_target_id;    // Wi-Fi SSID or old filename for rename
    std::string osk_text;
    int osk_row                   = 0;
    int osk_col                   = 0;
    bool osk_shift                = false;

    // In-game Home Menu & Perf HUD runtime state
    enum class InGamePage { Main, HudConfig, GhDisplay, Achievements, Cheats, ExitCartPrompt, GbModePrompt, DiscSelect };
    InGamePage ingame_page        = InGamePage::Main;
    int  ingame_sel               = 0;
    int  ingame_hud_sel           = 0;
    int  ingame_gh_sel            = 0;
    int  ingame_ra_sel            = 0;
    int  ingame_ra_scroll         = 0;
    int  ingame_cheat_sel         = 0;
    int  ingame_cheat_scroll      = 0;
    int  ingame_exit_sel          = 0;
    int  ingame_gbmode_sel        = 1;
    int  ingame_disc_sel          = 0;
    std::vector<std::string> ingame_disc_list;   // Change Disc candidates (multi-disc cores)
    std::vector<gamebub::net::RaAchievementEntry> ingame_ra_items;
    uint32_t ingame_ra_items_gen  = 0;
    int  ingame_ra_total          = 0;
    int  ingame_ra_window_start   = -1;
    gamebub::net::RaGameSummary ingame_ra_summary{};
    bool pending_gb_cart_dmg      = false;
    std::string ingame_notice;
    bool ingame_boot_rtc          = false;
    bool ingame_needs_redraw      = false;

    // RetroAchievements settings & in-game live overlay state
    int         ra_settings_row   = 0;
    std::string ra_osk_username;
    std::string ra_status_override;
    gamebub::net::RaAuthState ra_last_auth_state = g_ra.auth_state();
    bool        ra_toast_active   = false;
    bool        ra_toast_pending  = false;
    int64_t     ra_toast_until_us = 0;
    gamebub::net::RaToast ra_active_toast{};
    bool        ra_ind_visible    = false;
    uint32_t    ra_ind_ach_id     = 0;
    std::string ra_ind_prog_str;
    bool        ra_ind_is_chal    = false;
    int64_t     last_ra_frame_us  = 0;
    int64_t     last_ra_idle_us   = 0;

    uint32_t hud_vblank_frames    = 0;
    int64_t  hud_window_start_us  = 0;
    int64_t  hud_last_batt_us     = 0;
    int      hud_last_fps_x10     = -1;
    int      hud_last_cpu0        = -1;
    int      hud_last_cpu1        = -1;
    int      hud_last_stall_x10   = -1;
    bool     hud_force_redraw     = false;
    int64_t  last_cheat_tick_us   = 0;

    bool needs_redraw               = true;
    gamebub::net::WifiState last_wifi_state = g_wifi.state();
    bool     last_wifi_connecting   = g_wifi.is_connecting();
    int64_t  last_wifi_park_poll_us = esp_timer_get_time();
    UiScreen prev_rendered_screen   = UiScreen::Home;
    bool     prev_rendered_valid    = false;
    uint32_t browser_sel_art_hash   = 0;
    bool     browser_sel_art_cached      = false;
    bool     browser_sel_art_enqueued    = false;
    int64_t  browser_sel_art_retry_at_us = 0;   // 0 = no auto-retry armed
    uint8_t  browser_sel_art_retries     = 0;
    bool     browser_art_showing_loading = false;
    bool     browser_art_showing_waking  = false;
    uint32_t browser_art_seen_seq        = g_art_done_seq.load();
    int  last_clock_min             = -1;
    uint32_t clk_tick               = 0;
    bool prev_pwr                   = (gpio_get_level(gamebub::rev4::PIN_BTN_POWER) == 0);
    int64_t pwr_released_since_us   = prev_pwr ? 0 : esp_timer_get_time();
    int64_t pwr_cooldown_until_us   = 0;
    g_power_dialog_open             = false;
    int  power_dialog_sel           = 0;
    bool power_dialog_paused_game   = false;
    bool power_dialog_needs_redraw  = false;
    bool prev_phys_home             = false;
    bool prev_dock_home             = false;
    bool home_combo_used            = false;
    int64_t last_hp_poll_us         = esp_timer_get_time();
    uint32_t last_dock_seq          = 0;
    uint32_t last_gamepad_count     = 0;
    int64_t last_batt_us            = esp_timer_get_time();
    int64_t last_input_us           = esp_timer_get_time();
    int64_t last_imu_us             = esp_timer_get_time();
    auto dock_snap_ptr              = std::make_unique<gamebub::hal::DockSnapshot>();
    auto& dock_snap                 = *dock_snap_ptr;
    gamebub::hal::InputState prev{};
    std::vector<gamebub::core::RomEntry> window;

    enum class InGameAction {
        Resume,
        Restart,
        ChangeDisc,
        Achievements,
        CheatsMenu,
        HudMenu,
        GbCartMode,
        DmgPalette,
        ColorProfile,
        GhDisplayMenu,
        GbaGbp,
        RtcOverride,
        ExtSetting,
        Exit
    };
    struct InGameEntry {
        InGameAction action;
        size_t       ext_idx{0};
    };
    std::vector<InGameEntry> ig_actions;
    std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> ig_rows;
    bool ig_rows_dirty = true;

    static const char* OSK_LOWER[4] = {
        "1234567890-=",
        "qwertyuiop[]",
        "asdfghjkl;'\\",
        "zxcvbnm,./_ "
    };
    static const char* OSK_UPPER[4] = {
        "!@#$%^&*()_+",
        "QWERTYUIOP{}",
        "ASDFGHJKL:\"|",
        "ZXCVBNM<>?~ "
    };

    auto ra_wants_network = [&]() -> bool {
        return g_ra.config().enabled && g_ra.config().has_credentials();
    };

    auto build_ra_settings_view = [&]() -> gamebub::ui::RaSettingsView {
        gamebub::ui::RaSettingsView v{};
        const auto& cfg    = g_ra.config();
        v.enabled          = cfg.enabled;
        v.signed_in        = cfg.has_credentials();
        v.signing_in       = (g_ra.auth_state() == gamebub::net::RaAuthState::SigningIn);
        v.username         = g_ra.user_display_name();
        v.softcore_points  = g_ra.user_softcore_score();
        v.status_line      = !ra_status_override.empty() ? ra_status_override : g_ra.auth_message();
        v.pending_sync_count = g_ra.pending_offline_unlocks();
        v.toast_pos        = cfg.toast_pos;
        v.progress_hud     = cfg.progress_hud;
        v.unlock_haptic    = cfg.unlock_haptic;
        return v;
    };

    auto build_settings_view = [&](gamebub::net::WifiState wifi_st) __attribute__((noinline)) {
        gamebub::ui::SettingsViewState st{};
        st.volume           = g_dac.get_volume();
        st.brightness       = g_user_brightness;
        st.auto_dim_label   = auto_dim_label(g_auto_dim_mode);
        st.tz_label         = format_tz_label();
        st.dmg_pal_label    = dmg_palette_label(g_dmg_palette);
        st.color_prof_label = color_profile_label(g_color_profile);
        st.gba_gbp          = g_gba_gbp;
        st.auto_boot_cart   = g_auto_boot_cart;
        st.dock_use_builtin = g_dock_use_builtin;
        st.dock_swap_abxy   = g_dock_swap_abxy;
        st.power_on_hold    = g_power_on_hold;
        st.usb_jtag_mode    = (g_usb.mode() == gamebub::hal::UsbMode::SerialJtag);
        st.ui_classic          = g_ui_classic;
        st.ui_minimal          = g_ui_minimal;
        st.ui_theme            = g_ui_theme;
        st.pipboy_opts_summary = format_pipboy_opts_summary();
        st.boot_screen_name    = boot_screen_short_name(g_boot_screen_id);
        st.perf_osd_enabled    = g_perf_osd.enabled;
        st.perf_osd_summary = format_perf_osd_summary(g_perf_osd);
        st.docked           = dock_snap.dock.docked;
        st.dock_fw          = dock_snap.dock.firmware_version;
        st.dock_serial      = dock_snap.dock.serial;
        st.dock_gamepads    = dock_snap.gamepad_count;
        st.wifi_state       = wifi_st;
        st.wifi_parked      = g_wifi.is_parked();
        st.ssid             = g_wifi.current_ssid();
        st.ip               = g_wifi.ip_address();
        st.ra_enabled       = g_ra.config().enabled;
        if (g_ra.config().has_credentials()) {
            st.ra_summary   = g_ra.user_display_name();
        } else if (g_ra.config().enabled) {
            st.ra_summary   = TRW("Not signed in", 17);
        }
        return st;
    };

    auto sync_perf_hud_state = [&]() {
        if (!g_launcher || !g_launcher->is_running()) return;
        const bool want_vb = (g_perf_osd.enabled && g_perf_osd.has_metric(gamebub::ui::perf_metric::FPS)) ||
                             g_ra.is_session_active();
        g_launcher->set_vblank_irq_enabled(want_vb);
        hud_vblank_frames   = 0;
        hud_window_start_us = esp_timer_get_time();
        hud_last_fps_x10    = -1;
        hud_force_redraw    = g_perf_osd.enabled;
    };

    gamebub::core::GbaBiosHookInfo cached_gba_bios{};
    bool cached_gba_bios_checked = false;
    auto get_gba_bios_info = [&]() -> const gamebub::core::GbaBiosHookInfo* {
        if (!cached_gba_bios_checked) {
            cached_gba_bios_checked = true;
            cached_gba_bios = gamebub::core::CheatEngine::inspect_gba_bios(
                gamebub::core::CoreLauncher::resolve_system_file("gba.bios.bin"));
        }
        return cached_gba_bios.available ? &cached_gba_bios : nullptr;
    };

    auto rebuild_rom_cheat_rows = [&]() {
        rom_cheat_rows.clear();
        const int total = static_cast<int>(rom_cheats_engine.count());
        if (total <= 0) {
            rom_cheat_sel = rom_cheat_scroll = 0;
            return;
        }
        if (rom_cheat_sel < 0) rom_cheat_sel = 0;
        if (rom_cheat_sel >= total) rom_cheat_sel = total - 1;
        constexpr int kRomCheatVis = 10;
        if (rom_cheat_sel < rom_cheat_scroll) rom_cheat_scroll = rom_cheat_sel;
        if (rom_cheat_sel >= rom_cheat_scroll + kRomCheatVis) rom_cheat_scroll = rom_cheat_sel - kRomCheatVis + 1;
        const int max_top = std::max(0, total - kRomCheatVis);
        if (rom_cheat_scroll > max_top) rom_cheat_scroll = max_top;
        if (rom_cheat_scroll < 0) rom_cheat_scroll = 0;

        std::vector<gamebub::core::CheatMenuEntry> window;
        rom_cheats_engine.read_catalog_window(static_cast<size_t>(rom_cheat_scroll), kRomCheatVis, window);
        rom_cheat_rows.reserve(window.size());
        for (const auto& c : window) {
            std::string val = c.enabled ? TRW("[ ON ]", 10) : (c.is_master ? TRW("[AUTO]", 10) : TRW("[OFF ]", 10));
            rom_cheat_rows.push_back({c.desc, std::move(val), false, c.enabled});
        }
    };

    auto sync_rom_opt_cheats_to_session = [&]() {
        if (rom_opt_path.empty()) return;
        auto sel = rom_cheats_engine.enabled_indices();
        if (sel.empty()) session_cheats.erase(rom_opt_path);
        else             session_cheats[rom_opt_path] = std::move(sel);
    };

    auto snes_wram_direct_for_rom_opt = [&]() -> bool {
        const auto eff = gamebub::core::CheatEngine::infer_system(rom_opt_sys, rom_opt_path);
        if (eff != gamebub::core::SystemType::SNES) return false;
        if (rom_opt_sys == gamebub::core::SystemType::SNES) return true;
        if (rom_opt_ext_matches.empty()) return true;
        std::string pref_id = g_cores.get_folder_core(cur_dir);
        if (!pref_id.empty()) {
            for (const auto* c : rom_opt_ext_matches) {
                if (c->id == pref_id) return c->id == "jeremy.SNES";
            }
        }
        for (const auto* c : rom_opt_ext_matches) {
            if (c->id == "jeremy.SNES") return true;
        }
        return false;
    };

    auto update_cart_info_view = [&]() __attribute__((noinline)) {
        const auto& pc = cached_cart_probe.cart;
        const bool is_gb = cached_cart_probe.is_gb_slot;
        const bool gb_shadow = is_gb && cached_cart_probe.shadow_ready && pc.valid();

        if (!cart_nointro_name.empty()) {
            split_nointro_title(cart_nointro_name, cart_info_view.display_title, cart_info_view.subtitle);
        } else {
            cart_info_view.display_title = !pc.title.empty()
                                               ? fold_ascii_display(pc.title)
                                               : (!pc.code.empty() ? ("GBA: " + pc.code)
                                                                   : (is_gb ? TRW("GB / GBC Cartridge", 24)
                                                                            : TRW("GBA Cartridge", 24)));
            cart_info_view.subtitle.clear();
        }
        if (cart_info_view.display_title.empty()) {
            cart_info_view.display_title = is_gb ? TRW("GB / GBC Cartridge", 24) : TRW("GBA Cartridge", 24);
        }

        cart_info_view.header_title = !pc.title.empty()
                                          ? fold_ascii_display(pc.title)
                                          : (!pc.code.empty() ? pc.code
                                                              : (is_gb ? TRW("GB CART", 16) : TRW("GBA CART", 16)));
        cart_info_view.hw_spec      = format_cart_hw_spec(cached_cart_probe);

        if (pc.has_crc32) {
            char crc_buf[24]{};
            std::snprintf(crc_buf, sizeof(crc_buf), "CRC: %08lX", static_cast<unsigned long>(pc.crc32));
            cart_info_view.crc_text = crc_buf;
        } else if (!pc.code.empty()) {
            char crc_buf[24]{};
            std::snprintf(crc_buf, sizeof(crc_buf), "ID:%s v%u", pc.code.c_str(), static_cast<unsigned>(pc.rev));
            cart_info_view.crc_text = crc_buf;
        } else {
            cart_info_view.crc_text = TRW("CRC: N/A", 16);
        }
        cart_info_view.sys_badge    = is_gb ? (pc.sys == gamebub::core::SystemType::GBC ? "GBC" : "GB") : "GBA";
        cart_info_view.cheat_status = rom_opt_cheat_status;
        cart_info_view.cheat_ready  = rom_opt_cheat_ready;
        cart_info_view.cheat_mode   = gb_shadow;
        cart_info_view.wifi_off     = (g_wifi.state() == gamebub::net::WifiState::Off);
        if (!cart_info_view.art_path.empty() && file_exists(cart_info_view.art_path.c_str())) {
            cart_info_view.art_loading = false;
        }
    };

    auto refresh_rom_options = [&]() __attribute__((noinline)) {
        rom_opt_actions.clear();
        rom_opt_rows.clear();
        rom_cheats_engine.clear();

        if (rom_opt_is_cart) {
            const auto& pc           = cached_cart_probe.cart;
            const bool  is_gb        = cached_cart_probe.is_gb_slot;
            const bool  gb_shadow    = is_gb && cached_cart_probe.shadow_ready && pc.valid();
            const bool  gba_ok       = !is_gb && pc.valid() && (pc.sys == gamebub::core::SystemType::GBA);
            const bool  cheats_avail = gb_shadow || gba_ok;
            const std::string cht_file = pc.valid()
                                             ? gamebub::core::CheatEngine::resolve_physical_cart_cheat_path(pc)
                                             : std::string{};
            rom_opt_cheat_ready = !cht_file.empty();
            rom_opt_sys_tag     = is_gb ? (pc.sys == gamebub::core::SystemType::GBC ? "GBC" : "GB") : "GBA";

            if (is_gb && !gb_shadow) {
                if (!cached_cart_probe.shadow_supported) {
                    rom_opt_cheat_status = TRW("Direct (Mapper no-cht)", 24);
                } else if (rom_opt_cheat_ready) {
                    rom_opt_cheat_status = TRW("Direct | Cheats saved", 24);
                } else {
                    rom_opt_cheat_status = TRW("Direct Mode (Stock)", 24);
                }
            } else if (!cheats_avail) {
                rom_opt_cheat_status = TRW("No valid cart in slot", 24);
            } else if (rom_opt_cheat_ready) {
                if (gb_shadow) {
                    rom_cheats_engine.load_for_rom(
                        pc.sys, cached_cart_probe.shadow_rom_path, 0x3000'0000u,
                        pc.rom_size, cached_cart_probe.gb_hdr.sram_size, !g_gb_cart_dmg,
                        nullptr, false, cht_file);
                } else {
                    rom_cheats_engine.load_for_rom(
                        pc.sys, "", 0x3000'0000u, 0, 0, false,
                        get_gba_bios_info(),
                        false, cht_file);
                }
                if (auto it = session_cheats.find(rom_opt_path); it != session_cheats.end()) {
                    rom_cheats_engine.apply_enabled_indices(nullptr, it->second);
                }
                rebuild_rom_cheat_rows();

                const size_t en = rom_cheats_engine.enabled_count();
                const size_t rd = rom_cheats_engine.count();
                if (rd == 0) {
                    rom_opt_cheat_status = gb_shadow ? TRW("Cheat Mode | 0 usable", 24)
                                                     : TRW("Cheats: 0 usable", 24);
                } else if (en > 0) {
                    rom_opt_cheat_status = gb_shadow
                        ? TRF("Cheat Mode | %u/%u ON", static_cast<unsigned>(en), static_cast<unsigned>(rd))
                        : TRF("Cheats: %u/%u ON", static_cast<unsigned>(en), static_cast<unsigned>(rd));
                } else {
                    rom_opt_cheat_status = gb_shadow
                        ? TRF("Cheat Mode | %u ready", static_cast<unsigned>(rd))
                        : TRF("Cheats: %u ready", static_cast<unsigned>(rd));
                }
            } else {
                rom_opt_cheat_status = gb_shadow ? TRW("Cheat Mode | No cheats", 24) : TRW("Cheats: None saved", 24);
            }

            rom_opt_actions.push_back(RomOptAction::Launch);
            rom_opt_rows.push_back({gb_shadow ? TRW("Launch with Cheats", 24)
                                              : (is_gb ? TRW("Launch Direct Hardware", 24) : TRW("Launch Cartridge", 24)),
                                    "", false, true});

            if (is_gb && !gb_shadow) {
                if (cached_cart_probe.shadow_supported) {
                    rom_opt_actions.push_back(RomOptAction::EnterGbCheatMode);
                    rom_opt_rows.push_back({TRW("Enable Cheat Mode...", 24), "", false, rom_opt_cheat_ready});
                }
                rom_opt_actions.push_back(RomOptAction::GbCartMode);
                rom_opt_rows.push_back({TRW("GB Mode", 11),
                                        g_gb_cart_dmg ? "< DMG >" : (std::string("< ") + TRW("GBC/Auto", 9) + " >"),
                                        false, false});
                if (g_gb_cart_dmg) {
                    rom_opt_actions.push_back(RomOptAction::DmgPalette);
                    rom_opt_rows.push_back({TRW("DMG Pal", 11), std::string("< ") + dmg_palette_label(g_dmg_palette) + " >", false, false});
                }
            } else if (cheats_avail) {
                if (rom_opt_cheat_ready && rom_cheats_engine.has_cheats()) {
                    rom_opt_actions.push_back(RomOptAction::ManageCheats);
                    rom_opt_rows.push_back({TRW("Manage Cheats", 14),
                                            TRF("%u/%u On",
                                                static_cast<unsigned>(rom_cheats_engine.enabled_count()),
                                                static_cast<unsigned>(rom_cheats_engine.count())),
                                            false, true});
                }
                rom_opt_actions.push_back(RomOptAction::DownloadCheats);
                rom_opt_rows.push_back({rom_opt_cheat_ready ? TRW("Change Cheat Source", 24) : TRW("Download Cheats (Wi-Fi)", 24),
                                        "", false, !rom_opt_cheat_ready});
                rom_opt_actions.push_back(RomOptAction::SearchCheatsManual);
                rom_opt_rows.push_back({TRW("Manual Cheat Search", 24), "", false, false});
                if (rom_opt_cheat_ready) {
                    rom_opt_actions.push_back(RomOptAction::DeleteCheats);
                    rom_opt_rows.push_back({TRW("Delete Cheat File", 24), "", true, false});
                }
                if (gb_shadow) {
                    rom_opt_actions.push_back(RomOptAction::GbCartMode);
                    rom_opt_rows.push_back({TRW("GB Mode", 11),
                                            g_gb_cart_dmg ? "< DMG >" : (std::string("< ") + TRW("GBC/Auto", 9) + " >"),
                                            false, false});
                    if (g_gb_cart_dmg) {
                        rom_opt_actions.push_back(RomOptAction::DmgPalette);
                        rom_opt_rows.push_back({TRW("DMG Pal", 11), std::string("< ") + dmg_palette_label(g_dmg_palette) + " >", false, false});
                    }
                    rom_opt_actions.push_back(RomOptAction::LaunchDirectCart);
                    rom_opt_rows.push_back({TRW("Launch Direct (No Cht)", 24), "", false, false});
                }
            }

            rom_opt_actions.push_back(RomOptAction::RescanCart);
            rom_opt_rows.push_back({TRW("Re-scan Cartridge", 24), "", false, false});

            if (rom_opt_sel >= static_cast<int>(rom_opt_actions.size())) {
                rom_opt_sel = std::max(0, static_cast<int>(rom_opt_actions.size()) - 1);
            }
            update_cart_info_view();
            return;
        }

        const bool cht_sup = gamebub::core::CheatEngine::is_system_supported(rom_opt_sys, rom_opt_path);
        const std::string cht_file = cht_sup ? gamebub::core::CheatEngine::resolve_cheat_file(rom_opt_sys, rom_opt_path) : "";
        rom_opt_cheat_ready = !cht_file.empty();

        if (!cht_sup) {
            rom_opt_cheat_status = TRW("Cheats: Unsupported on this core", 38);
        } else if (rom_opt_cheat_ready) {
            struct stat rst{};
            const uint32_t rom_sz = (stat(rom_opt_path.c_str(), &rst) == 0 && rst.st_size > 0)
                                        ? static_cast<uint32_t>(rst.st_size)
                                        : 0;
            const auto eff = gamebub::core::CheatEngine::infer_system(rom_opt_sys, rom_opt_path);
            const bool is_cgb = (eff == gamebub::core::SystemType::GBC);
            rom_cheats_engine.load_for_rom(eff, rom_opt_path, 0x3000'0000u, rom_sz, 32 * 1024, is_cgb,
                                           (eff == gamebub::core::SystemType::GBA) ? get_gba_bios_info() : nullptr,
                                           snes_wram_direct_for_rom_opt());
            if (auto it = session_cheats.find(rom_opt_path); it != session_cheats.end()) {
                rom_cheats_engine.apply_enabled_indices(nullptr, it->second);
            }
            rebuild_rom_cheat_rows();

            const size_t en = rom_cheats_engine.enabled_count();
            const size_t rd = rom_cheats_engine.count();
            if (rd == 0) {
                rom_opt_cheat_status = TRW("Cheats: 0 compatible (change source)", 38);
            } else if (en > 0) {
                rom_opt_cheat_status = TRF("Cheats: %u / %u ON",
                                           static_cast<unsigned>(en), static_cast<unsigned>(rd));
            } else {
                rom_opt_cheat_status = TRF("Cheats: %u ready", static_cast<unsigned>(rd));
            }
        } else {
            rom_opt_cheat_status = TRW("Cheats: None saved (download below)", 38);
        }

        rom_opt_actions.push_back(RomOptAction::Launch);
        rom_opt_rows.push_back({TRW("Launch Game", 38), "", false, true});

        if (cht_sup) {
            if (rom_opt_cheat_ready && rom_cheats_engine.has_cheats()) {
                rom_opt_actions.push_back(RomOptAction::ManageCheats);
                rom_opt_rows.push_back({TRW("Manage Cheats...", 22),
                                        TRF("%u/%u On",
                                            static_cast<unsigned>(rom_cheats_engine.enabled_count()),
                                            static_cast<unsigned>(rom_cheats_engine.count())),
                                        false, true});
            }
            rom_opt_actions.push_back(RomOptAction::DownloadCheats);
            rom_opt_rows.push_back({rom_opt_cheat_ready ? TRW("Change Cheat Source (Wi-Fi)", 38) : TRW("Download Cheats (Wi-Fi)", 38),
                                    "", false, !rom_opt_cheat_ready});
            rom_opt_actions.push_back(RomOptAction::SearchCheatsManual);
            rom_opt_rows.push_back({TRW("Manual Cheat Search (Wi-Fi)", 38), "", false, false});
            if (rom_opt_cheat_ready) {
                rom_opt_actions.push_back(RomOptAction::DeleteCheats);
                rom_opt_rows.push_back({TRW("Delete Saved Cheat File", 38), "", true, false});
            }
        }

        if (gamebub::net::BoxArtScraper::is_supported(rom_opt_sys)) {
            const size_t sl = rom_opt_path.find_last_of('/');
            const std::string fname = (sl == std::string::npos) ? rom_opt_path : rom_opt_path.substr(sl + 1);
            const std::string stem  = gamebub::net::BoxArtScraper::strip_extension(fname.c_str());
            const bool has_art      = !stem.empty() && g_scraper.is_cached(rom_opt_sys, stem.c_str());
            rom_opt_actions.push_back(RomOptAction::RefreshBoxArt);
            rom_opt_rows.push_back({has_art ? TRW("Refresh Box Art (Wi-Fi)", 38) : TRW("Download Box Art (Wi-Fi)", 38),
                                    "", false, false});
        }

        if (rom_opt_sys == gamebub::core::SystemType::GB ||
            rom_opt_sys == gamebub::core::SystemType::GBC ||
            rom_opt_sys == gamebub::core::SystemType::GBA) {
            auto ov = g_overrides.get_rtc(rom_opt_path);
            const char* lbl = (ov == gamebub::core::RtcOverride::ForceOn)  ? TRW("Force On", 12)
                            : (ov == gamebub::core::RtcOverride::ForceOff) ? TRW("Force Off", 12)
                            : TRW("Auto", 12);
            rom_opt_actions.push_back(RomOptAction::RtcOverride);
            rom_opt_rows.push_back({TRW("RTC Override", 22), std::string("< ") + lbl + " >", false, false});
        }

        if (rom_opt_ext_matches.size() > 1) {
            rom_opt_actions.push_back(RomOptAction::ChooseCore);
            rom_opt_rows.push_back({TRW("Choose Core...", 38), "", false, false});
        }

        rom_opt_actions.push_back(RomOptAction::ToggleHide);
        rom_opt_rows.push_back({rom_opt_hidden ? TRW("Unhide ROM in Browser", 38) : TRW("Hide ROM in Browser", 38), "", false, false});

        if (rom_opt_sel >= static_cast<int>(rom_opt_actions.size())) {
            rom_opt_sel = std::max(0, static_cast<int>(rom_opt_actions.size()) - 1);
        }
    };

    auto open_cart_options = [&](UiScreen ret_scr, gamebub::hal::InputState& cur_in) __attribute__((noinline)) {
        if (!g_launcher) return;
        gamebub::core::CoreLauncher::cleanup_ephemeral_cart_shadow();
        const bool is_gb = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
        const std::string slot_lbl = is_gb ? TRW("Scanning GB/GBC header & CRC32", 40) : TRW("Detected: GBA Slot", 40);

        g_scraper.disconnect_and_wait(1500);
        g_ui.render_message(g_fpga, TRW("IDENTIFYING CARTRIDGE...", 40), slot_lbl);
        g_launcher->set_progress_callback([slot_lbl](uint8_t pct, bool bar_only) {
            g_ui.render_loading_progress(g_fpga, TRW("IDENTIFYING CARTRIDGE...", 40), slot_lbl, pct, bar_only);
        });
        const bool ok = g_launcher->probe_physical_cart(is_gb, cached_cart_probe);
        g_launcher->set_progress_callback(nullptr);
        sync_crt_menu_audio();

        if (!ok || !cached_cart_probe.valid) {
            const std::string err = cached_cart_probe.shadow_error.empty()
                                        ? std::string(TRW("Check cartridge seating & slot switch", 40))
                                        : TR(cached_cart_probe.shadow_error);
            g_ui.render_message(g_fpga, TRW("NO CARTRIDGE DETECTED", 40), err);
            vTaskDelay(pdMS_TO_TICKS(1600));
            needs_redraw = true;
            g_usb.get_snapshot(dock_snap);
            cur_in = g_input.poll(g_fpga, &dock_snap);
            return;
        }

        const auto& pc     = cached_cart_probe.cart;
        rom_opt_is_cart    = true;
        rom_opt_return_scr = ret_scr;
        rom_opt_path       = gamebub::core::CheatEngine::physical_cart_cheat_path(pc);
        rom_opt_sys        = pc.sys;
        rom_opt_hidden     = false;
        rom_opt_ext_matches.clear();

        cart_nointro_name.clear();
        cart_info_view     = {};
        cart_art_req_us    = 0;
        cart_art_path_hash = 0;

        // 1. Offline-first CRC32/serial No-Intro lookup & cached box art check
        gamebub::core::SystemType art_sys = pc.sys;
        gamebub::core::CheatEngine::identify_physical_cart_nointro(
            pc, /*allow_online=*/false, cart_nointro_name, art_sys);

        auto compute_art_target = [&]() -> std::pair<std::string, std::string> {
            std::string stem;
            if (!cart_nointro_name.empty()) {
                stem = sanitize_art_stem(cart_nointro_name);
            } else if (!pc.title.empty()) {
                stem = sanitize_art_stem(pc.title);
            }
            if (stem.empty() || !gamebub::net::BoxArtScraper::is_supported(art_sys)) {
                return {{}, {}};
            }
            return {stem, gamebub::net::BoxArtScraper::art_path_for(art_sys, stem.c_str())};
        };

        auto [art_stem, art_path] = compute_art_target();
        const bool need_dat = cart_nointro_name.empty() &&
                              !gamebub::core::CheatEngine::has_cached_dat_for(pc.sys) &&
                              (pc.has_crc32 || !pc.code.empty());
        const bool need_art = !art_stem.empty() && !file_exists(art_path.c_str());

        // 2. If Wi-Fi is active OR enabled+idle (parked), temporarily wake Wi-Fi to resolve CRC32 & fetch box art
        if ((need_dat || need_art) && g_wifi.is_enabled() && g_wifi.has_credentials()) {
            if (!g_wifi.is_connected()) {
                g_ui.render_message(g_fpga, TRW("WAKING WI-FI...", 40), TRW("Press B to skip online lookup", 40));
                auto poll_btn = [&]() -> gamebub::hal::InputState {
                    g_usb.get_snapshot(dock_snap);
                    return g_input.poll(g_fpga, &dock_snap);
                };
                auto mp = poll_btn();
                g_wifi.wake_and_wait(6000, [&]() {
                    auto mc = poll_btn();
                    const bool cancel = (mc.b && !mp.b);
                    mp = mc;
                    return cancel;
                });
            }
            if (g_wifi.is_connected()) {
                gamebub::net::ScopedWifiLease wifi_lease(g_wifi);
                if (need_dat) {
                    g_wifi.set_power_save(false);
                    gamebub::core::CheatEngine::identify_physical_cart_nointro(
                        pc, /*allow_online=*/true, cart_nointro_name, art_sys,
                        [&](const char* st) {
                            g_ui.render_message(g_fpga, TRW("IDENTIFYING GAME...", 40),
                                                st ? TR(st) : TRW("Checking No-Intro CRC32...", 40));
                        });
                    g_wifi.set_power_save(true);
                    std::tie(art_stem, art_path) = compute_art_target();
                }
                if (!art_stem.empty() && !file_exists(art_path.c_str())) {
                    cart_art_seen_seq = g_art_done_seq.load();
                    if (g_scraper.enqueue(art_sys, art_stem.c_str(), /*high_priority=*/true)) {
                        cart_info_view.art_loading = true;
                        cart_art_req_us            = esp_timer_get_time();
                        cart_art_path_hash         = fnv1a_32(art_path);
                    }
                }
            }
        }

        cart_info_view.art_path = art_path;

        if (!cart_nointro_name.empty()) {
            std::string clean_t, sub_t;
            split_nointro_title(cart_nointro_name, clean_t, sub_t);
            rom_opt_title = !clean_t.empty() ? clean_t : fold_ascii_display(cart_nointro_name);
        } else if (!pc.title.empty()) {
            rom_opt_title = fold_ascii_display(pc.title);
        } else if (!pc.code.empty()) {
            rom_opt_title = "GBA: " + pc.code;
        } else {
            rom_opt_title = is_gb ? TRW("GB / GBC Cartridge", 24) : TRW("GBA Cartridge", 24);
        }
        rom_opt_sys_tag = is_gb ? (pc.sys == gamebub::core::SystemType::GBC ? "GBC" : "GB") : "GBA";
        rom_opt_sel = 0;
        refresh_rom_options();
        screen       = UiScreen::RomOptions;
        needs_redraw = true;
        g_usb.get_snapshot(dock_snap);
        cur_in = g_input.poll(g_fpga, &dock_snap);
    };

    auto enter_gb_cart_cheat_mode = [&](gamebub::hal::InputState& cur_in) __attribute__((noinline)) {
        if (!g_launcher) return;

        // Clear, readable opt-in notice explaining temporary SD copy and optional save sync on exit
        auto poll_btn = [&]() -> gamebub::hal::InputState {
            g_usb.get_snapshot(dock_snap);
            return g_input.poll(g_fpga, &dock_snap);
        };
        const int64_t rel_dl = esp_timer_get_time() + 240'000;
        while (esp_timer_get_time() < rel_dl) {
            auto s = poll_btn();
            if (!s.a && !s.b) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        bool confirm_sel = true;
        bool proceed     = false;
        auto prev_d      = poll_btn();
        bool dlg_dirty   = true;
        while (true) {
            if (dlg_dirty) {
                g_ui.render_confirm_dialog(
                    g_fpga,
                    TRW("ENABLE GB/GBC CHEAT MODE?", 39),
                    TRW("Copies cart ROM & save to a temp SD", 39),
                    TRW("file to run cheats (deleted on exit).", 39),
                    TRW("Continue", 17),
                    confirm_sel,
                    /*is_danger=*/false,
                    TRW("Home -> Exit lets you sync cart saves.", 39),
                    TRW("Cancel", 17));
                dlg_dirty = false;
            }
            vTaskDelay(pdMS_TO_TICKS(16));
            auto s = poll_btn();
            if ((s.left && !prev_d.left) || (s.right && !prev_d.right)) {
                confirm_sel = !confirm_sel;
                dlg_dirty   = true;
            } else if (s.b && !prev_d.b) {
                proceed = false;
                break;
            } else if (s.a && !prev_d.a) {
                proceed = confirm_sel;
                break;
            }
            prev_d = s;
        }

        if (!proceed) {
            needs_redraw = true;
            cur_in       = poll_btn();
            return;
        }

        std::unique_ptr<gamebub::core::PhysicalCartProbeResult> prev_probe(
            new (std::nothrow) gamebub::core::PhysicalCartProbeResult(cached_cart_probe));
        const uint32_t prev_crc = (prev_probe && prev_probe->cart.has_crc32) ? prev_probe->cart.crc32 : 0u;

        g_scraper.disconnect_and_wait(1500);
        g_ui.render_message(g_fpga, TRW("READING CARTRIDGE...", 40), TRW("Using FlashGBX cartridge driver", 40));
        g_launcher->set_progress_callback([](uint8_t pct, bool bar_only) {
            g_ui.render_loading_progress(g_fpga, TRW("DUMPING CARTRIDGE...", 40), TRW("Do not remove cartridge", 40), pct, bar_only);
        });
        const bool ok = g_launcher->prepare_gb_cart_cheat_mode(cached_cart_probe);
        g_launcher->set_progress_callback(nullptr);

        if (!ok || !cached_cart_probe.shadow_ready) {
            const std::string err = cached_cart_probe.shadow_error.empty()
                                        ? std::string(TRW("Check seating, switch & clean pins", 40))
                                        : TR(cached_cart_probe.shadow_error);
            g_ui.render_message(g_fpga, TRW("CHEAT MODE UNAVAILABLE", 40), err);
            vTaskDelay(pdMS_TO_TICKS(2000));
            if (prev_probe) {
                cached_cart_probe = std::move(*prev_probe);
            }
            cached_cart_probe.shadow_ready = false;
            refresh_rom_options();
            needs_redraw = true;
            cur_in       = poll_btn();
            return;
        }

        const auto& pc = cached_cart_probe.cart;
        if (prev_crc != 0 && pc.has_crc32 && pc.crc32 != prev_crc) {
            cart_nointro_name.clear();
            cart_info_view.art_path.clear();
            cart_info_view.art_loading = false;
        }
        rom_opt_path = gamebub::core::CheatEngine::physical_cart_cheat_path(pc);
        rom_opt_sys  = pc.sys;
        if (!cart_nointro_name.empty()) {
            std::string clean_t, sub_t;
            split_nointro_title(cart_nointro_name, clean_t, sub_t);
            rom_opt_title = !clean_t.empty() ? clean_t : fold_ascii_display(cart_nointro_name);
        } else {
            rom_opt_title = !pc.title.empty() ? fold_ascii_display(pc.title) : TRW("GB / GBC Cartridge", 24);
        }
        rom_opt_sel  = 0;
        refresh_rom_options();
        needs_redraw = true;
        cur_in       = poll_btn();
    };

    // On-demand Wi-Fi readiness helper usable from ANY OS screen or the In-Game Home menu.
    // - Active (green NET)   : returns true immediately.
    // - Idle   (yellow IDLE) : auto-wakes parked radio seamlessly with saved credentials.
    // - Off / unconfigured   : prompts user in-place to turn Wi-Fi on, pick a network, enter password,
    //                          and connect without leaving the current screen or game.
    auto ensure_wifi_ready_for_action = [&](const char* action_desc,
                                            bool in_game,
                                            gamebub::hal::InputState& cur_in) __attribute__((noinline)) -> bool {
        if (g_wifi.is_connected()) {
            g_wifi.touch_activity();
            return true;
        }

        auto poll_btn = [&]() -> gamebub::hal::InputState {
            g_usb.get_snapshot(dock_snap);
            return g_input.poll(g_fpga, &dock_snap);
        };
        auto wait_release = [&]() {
            const int64_t dl = esp_timer_get_time() + 240'000;
            while (esp_timer_get_time() < dl) {
                auto s = poll_btn();
                if (!s.a && !s.b && !s.start && !s.y) break;
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        };
        auto show_status = [&](const std::string& title, const std::string& sub,
                               const char* footer = nullptr) {
            const char* ftxt = footer ? footer : TRW("Please wait...", 35);
            if (in_game) {
                std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> mrows;
                mrows.push_back({sub, "", false, true});
                g_ui.render_ingame_menu(g_fpga, title, mrows, 0, "", ftxt);
            } else {
                g_ui.render_message(g_fpga, title, sub);
            }
        };
        auto do_wake = [&](uint32_t timeout_ms, bool& out_cancelled) -> bool {
            out_cancelled = false;
            const std::string ssid = g_wifi.current_ssid();
            std::string sub = ssid.empty() ? std::string(TRW("Connecting...", 34))
                                           : TRF("Joining %s...", ssid.c_str());
            show_status(TRW("WAKING WI-FI...", 29), sub, TRW("Press B to cancel", 35));
            wait_release();
            auto mp = poll_btn();
            bool ok = g_wifi.wake_and_wait(timeout_ms, [&]() {
                auto mc = poll_btn();
                bool cancel = (mc.b && !mp.b);
                mp = mc;
                if (cancel) out_cancelled = true;
                return cancel;
            });
            return ok;
        };
        auto run_inline_setup = [&]() -> bool {
            std::vector<gamebub::net::WifiNetwork> nets;
            std::string status = TRW("Scanning...", 34);
            auto do_scan = [&]() {
                show_status(TRW("SCANNING WI-FI...", 29), TRW("Searching nearby networks...", 34));
                if (g_wifi.scan_networks(nets) != ESP_OK || nets.empty()) {
                    status = TRW("No networks found. START: Rescan", 34);
                } else {
                    status.clear();
                }
            };
            do_scan();
            int sel = 0;
            wait_release();
            auto mp = poll_btn();
            bool redraw = true;

            while (true) {
                if (redraw) {
                    redraw = false;
                    if (in_game) {
                        std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> rows;
                        if (nets.empty()) {
                            rows.push_back({status.empty() ? TRW("No networks found", 34) : status, "", false, false});
                        } else {
                            rows.reserve(nets.size());
                            for (const auto& n : nets) {
                                char rbuf[16];
                                std::snprintf(rbuf, sizeof(rbuf), "%s%ddBm", n.secured ? "*" : "", n.rssi);
                                rows.push_back({n.ssid, rbuf, false, false});
                            }
                        }
                        if (sel >= static_cast<int>(rows.size())) sel = 0;
                        g_ui.render_ingame_menu(g_fpga, TRW("SELECT WI-FI NETWORK", 29), rows, sel,
                                                "", TRW("A:Pick  START:Rescan  B:Cancel", 35));
                    } else {
                        g_ui.render_wifi_scan(g_fpga, nets, sel, status);
                    }
                }

                auto mc = poll_btn();
                auto ed = [](bool now, bool was) { return now && !was; };
                if (ed(mc.b, mp.b)) {
                    if (!g_wifi.is_connected()) g_wifi.park_now();
                    wait_release();
                    return false;
                }
                if (ed(mc.start, mp.start)) {
                    sel = 0;
                    do_scan();
                    wait_release();
                    mp = poll_btn();
                    redraw = true;
                    continue;
                }
                if (!nets.empty()) {
                    if (ed(mc.down, mp.down)) {
                        sel = (sel + 1) % static_cast<int>(nets.size());
                        redraw = true;
                    } else if (ed(mc.up, mp.up)) {
                        sel = (sel + static_cast<int>(nets.size()) - 1) % static_cast<int>(nets.size());
                        redraw = true;
                    } else if (ed(mc.a, mp.a)) {
                        const std::string chosen_ssid = nets[static_cast<size_t>(sel)].ssid;
                        const bool secured = nets[static_cast<size_t>(sel)].secured;
                        std::string pass;
                        bool submit = !secured;

                        if (secured) {
                            int r = 0, c = 0;
                            bool sh = false;
                            bool osk_draw = true;
                            wait_release();
                            auto op = poll_btn();
                            while (true) {
                                if (osk_draw) {
                                    osk_draw = false;
                                    g_ui.render_osk(g_fpga, TRF("PASS: %s", chosen_ssid.c_str()), pass, r, c, sh, TRW("Connect", 8),
                                                    /*mono_2bit=*/in_game);
                                }
                                auto oc = poll_btn();
                                if (ed(oc.down, op.down)) {
                                    r = (r + 1) % 5;
                                    if (r == 4 && c > 3) c = 3;
                                    osk_draw = true;
                                } else if (ed(oc.up, op.up)) {
                                    r = (r + 4) % 5;
                                    if (r == 4 && c > 3) c = 3;
                                    osk_draw = true;
                                } else if (ed(oc.right, op.right)) {
                                    int max_c = (r == 4) ? 4 : 12;
                                    c = (c + 1) % max_c;
                                    osk_draw = true;
                                } else if (ed(oc.left, op.left)) {
                                    int max_c = (r == 4) ? 4 : 12;
                                    c = (c + max_c - 1) % max_c;
                                    osk_draw = true;
                                } else if (ed(oc.y, op.y)) {
                                    submit = false;
                                    break;
                                } else if (ed(oc.b, op.b)) {
                                    if (!pass.empty()) {
                                        pass.pop_back();
                                        osk_draw = true;
                                    } else {
                                        submit = false;
                                        break;
                                    }
                                } else if (ed(oc.start, op.start)) {
                                    submit = true;
                                    break;
                                } else if (ed(oc.a, op.a)) {
                                    if (r < 4) {
                                        const char** keys = sh ? OSK_UPPER : OSK_LOWER;
                                        if (pass.size() < 63) pass.push_back(keys[r][c]);
                                        osk_draw = true;
                                    } else if (c == 0) {
                                        sh = !sh;
                                        osk_draw = true;
                                    } else if (c == 1) {
                                        if (!pass.empty()) pass.pop_back();
                                        osk_draw = true;
                                    } else if (c == 2) {
                                        if (pass.size() < 63) pass.push_back(' ');
                                        osk_draw = true;
                                    } else {
                                        submit = true;
                                        break;
                                    }
                                }
                                op = oc;
                                vTaskDelay(pdMS_TO_TICKS(25));
                            }
                        }

                        if (!submit) {
                            wait_release();
                            mp = poll_btn();
                            redraw = true;
                            continue;
                        }

                        show_status(TRW("CONNECTING WI-FI...", 29), TRF("Joining %s...", chosen_ssid.c_str()), TRW("Press B to cancel", 35));
                        g_wifi.connect_and_save(chosen_ssid, pass);
                        wait_release();
                        auto wp = poll_btn();
                        const int64_t dl = esp_timer_get_time() + 12'000'000LL;
                        bool conn_ok = false;
                        while (esp_timer_get_time() < dl) {
                            if (g_wifi.is_connected()) {
                                conn_ok = true;
                                break;
                            }
                            auto wc = poll_btn();
                            if (wc.b && !wp.b) break;
                            wp = wc;
                            vTaskDelay(pdMS_TO_TICKS(40));
                        }
                        if (conn_ok) {
                            g_wifi.touch_activity();
                            show_status(TRW("WI-FI CONNECTED!", 29), chosen_ssid + " (" + g_wifi.ip_address() + ")", TRW("Continuing...", 35));
                            vTaskDelay(pdMS_TO_TICKS(550));
                            return true;
                        }
                        show_status(TRW("CONNECTION FAILED", 29), TRW("Check password or pick another", 34), TRW("Returning to list...", 35));
                        vTaskDelay(pdMS_TO_TICKS(1200));
                        wait_release();
                        mp = poll_btn();
                        redraw = true;
                        continue;
                    }
                }
                mp = mc;
                vTaskDelay(pdMS_TO_TICKS(25));
            }
        };

        // 1. If Wi-Fi is ON and credentials are saved (parked NET-IDLE), auto-wake seamlessly!
        bool wake_failed = false;
        if (g_wifi.is_enabled() && g_wifi.has_credentials()) {
            bool cancelled = false;
            if (do_wake(10000, cancelled)) {
                last_input_us = esp_timer_get_time();
                cur_in = poll_btn();
                return true;
            }
            if (cancelled) {
                last_input_us = esp_timer_get_time();
                cur_in = poll_btn();
                return false;
            }
            wake_failed = true;
        }

        // 2. Wi-Fi is OFF, unconfigured, or saved AP unreachable -> prompt user right here!
        const bool was_enabled = g_wifi.is_enabled();
        const bool has_creds   = g_wifi.has_credentials();
        const std::string saved_ssid = g_wifi.current_ssid();

        std::string title, line1, line2, confirm_lbl;
        if (!was_enabled && has_creds) {
            title       = TRW("WI-FI IS TURNED OFF", 29);
            line1       = action_desc ? TR(action_desc) : TRW("This feature requires Wi-Fi.", 39);
            line2       = TRF("Turn on & join %s?", saved_ssid.c_str());
            confirm_lbl = TRW("Enable Wi-Fi", 17);
        } else if (!has_creds) {
            title       = TRW("WI-FI SETUP REQUIRED", 29);
            line1       = action_desc ? TR(action_desc) : TRW("This feature requires Wi-Fi.", 39);
            line2       = TRW("Turn on Wi-Fi & pick a network?", 35);
            confirm_lbl = TRW("Setup Wi-Fi", 17);
        } else {
            title       = TRW("WI-FI NOT CONNECTED", 29);
            line1       = TRF("Could not reach %s", saved_ssid.c_str());
            line2       = TRW("Scan and choose another network?", 35);
            confirm_lbl = TRW("Scan Wi-Fi", 17);
        }

        bool confirm_sel = true;
        wait_release();
        auto cp = poll_btn();
        bool redraw = true;
        bool user_confirmed = false;

        while (true) {
            if (redraw) {
                redraw = false;
                if (in_game) {
                    std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> crows = {
                        {confirm_lbl,        "", false, true},
                        {TRW("Cancel", 17),  "", false, false},
                    };
                    g_ui.render_ingame_menu(g_fpga, title, crows, confirm_sel ? 0 : 1,
                                            line2, TRW("A:Confirm   B:Cancel", 35));
                } else {
                    g_ui.render_confirm_dialog(g_fpga, title, line1, line2, confirm_lbl, confirm_sel,
                                               /*is_danger=*/false, "", TRW("Cancel", 17));
                }
            }
            auto cc = poll_btn();
            auto ed = [](bool now, bool was) { return now && !was; };
            if (ed(cc.left, cp.left) || ed(cc.right, cp.right) ||
                ed(cc.up, cp.up) || ed(cc.down, cp.down)) {
                confirm_sel = !confirm_sel;
                redraw = true;
            } else if (ed(cc.b, cp.b)) {
                user_confirmed = false;
                break;
            } else if (ed(cc.a, cp.a)) {
                user_confirmed = confirm_sel;
                break;
            }
            cp = cc;
            vTaskDelay(pdMS_TO_TICKS(25));
        }

        if (!user_confirmed) {
            if (g_wifi.is_enabled() && !g_wifi.is_connected()) g_wifi.park_now();
            wait_release();
            last_input_us = esp_timer_get_time();
            cur_in = poll_btn();
            return false;
        }

        if (!was_enabled) {
            g_wifi.set_enabled(true);
        }

        // If we just enabled Wi-Fi and saved credentials exist, try joining directly first
        if (!was_enabled && has_creds && !wake_failed) {
            bool cancelled = false;
            if (do_wake(10000, cancelled)) {
                last_input_us = esp_timer_get_time();
                cur_in = poll_btn();
                return true;
            }
            if (cancelled) {
                last_input_us = esp_timer_get_time();
                cur_in = poll_btn();
                return false;
            }
        }

        const bool ok = run_inline_setup();
        last_input_us = esp_timer_get_time();
        cur_in = poll_btn();
        return ok;
    };

    auto enter_flashgbx_mode = [&](UiScreen ret_scr, gamebub::hal::InputState& cur_in) __attribute__((noinline)) -> bool {
        if (dock_snap.dock.docked) {
            g_ui.render_message(g_fpga, TRW("UNDOCK FOR FLASHGBX", 40), TRW("Remove from Dock and connect to PC", 40));
            vTaskDelay(pdMS_TO_TICKS(1800));
            needs_redraw = true;
            return false;
        }
        g_ui.render_message(g_fpga, TRW("STARTING FLASHGBX...", 40), TRW("Loading cartridge utility firmware", 40));
        g_scraper.disconnect_and_wait();
        g_wifi.park_now();
        // Reload fresh boot.bit.hs so FPGA FIFO queues & cartridge bus start completely clean
        if (g_launcher) {
            g_launcher->load_boot_menu();
            g_ui.render_message(g_fpga, TRW("STARTING FLASHGBX...", 40), TRW("Loading cartridge utility firmware", 40));
        }
        const std::string fw_path =
            gamebub::core::CoreLauncher::resolve_system_file("fw_cart_backup.bin");
        if (g_flashgbx.begin(g_fpga, g_usb, fw_path) == ESP_OK) {
            sync_crt_menu_audio(/*force_mute=*/true);
            flashgbx_return_scr   = ret_scr;
            flashgbx_last_btn_us  = esp_timer_get_time();
            flashgbx_last_draw_us = 0;
            flashgbx_ui_gb        = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
            flashgbx_ui_pwr       = g_flashgbx.is_cart_powered();
            flashgbx_ui_ready     = g_usb.is_flashgbx_usb_ready();
            flashgbx_ui_usb       = g_usb.is_flashgbx_connected();
            flashgbx_ui_tx        = 0;
            flashgbx_ui_rx        = 0;
            screen                = UiScreen::FlashGbx;
            needs_redraw          = true;
            prev                  = cur_in;
            return true;
        }
        sync_crt_menu_audio();
        g_ui.render_message(g_fpga, TRW("FLASHGBX FAILED", 40), TRW("Missing fw_cart_backup.bin or USB err", 40));
        vTaskDelay(pdMS_TO_TICKS(1800));
        needs_redraw = true;
        return false;
    };

    auto download_rom_opt_candidate = [&](const std::string& cand_name,
                                          gamebub::hal::InputState& cur_in) __attribute__((noinline)) {
        if (!ensure_wifi_ready_for_action(TRW("Download cheats for this game?", 39), false, cur_in)) {
            shrink_clear_vec(cheat_src_candidates);
            shrink_clear_vec(cheat_src_rows);
            if (rom_opt_cheat_ready && !rom_cheats_engine.has_cheats()) {
                refresh_rom_options();
            }
            screen = UiScreen::RomOptions;
            needs_redraw = true;
            return;
        }
        g_scraper.disconnect_and_wait(1500);
        g_ra.release_idle_worker();
        rom_cheats_engine.clear();
        shrink_clear_vec(rom_cheat_rows);
        shrink_clear_vec(window);
        g_ui.release_strip();
        set_crash_crumb("menu_cheat_dl");
        gamebub::net::ScopedWifiLease wifi_lease(g_wifi);
        g_wifi.set_power_save(false);
        gamebub::core::CheatDownloadResult res{};
        if (rom_opt_is_cart) {
            const auto& pc = cached_cart_probe.cart;
            res = gamebub::core::CheatEngine::download_candidate_for_physical_cart(
                pc, cand_name,
                [&](const char* status) {
                    g_ui.render_message(g_fpga, TRW("DOWNLOADING CHEATS...", 40), status ? TR(status) : "");
                    g_ui.release_strip();
                },
                (pc.sys == gamebub::core::SystemType::GBA) ? get_gba_bios_info() : nullptr,
                cheat_src_catalog_sys,
                cached_cart_probe.shadow_ready ? cached_cart_probe.shadow_rom_path : std::string{});
        } else {
            const auto eff = gamebub::core::CheatEngine::infer_system(rom_opt_sys, rom_opt_path);
            res = gamebub::core::CheatEngine::download_candidate_for_rom(
                rom_opt_sys, rom_opt_path, cand_name,
                [&](const char* status) {
                    g_ui.render_message(g_fpga, TRW("DOWNLOADING CHEATS...", 40), status ? TR(status) : "");
                    g_ui.release_strip();
                },
                (eff == gamebub::core::SystemType::GBA) ? get_gba_bios_info() : nullptr,
                snes_wram_direct_for_rom_opt(),
                cheat_src_catalog_sys);
        }
        g_wifi.set_power_save(true);
        if (res.ok) {
            session_cheats.erase(rom_opt_path);
            std::string sub = (res.supported_cheats == 0)
                                  ? std::string(TRW("0 compatible cheats (try other source)", 40))
                                  : TRF("%u working cheats ready", static_cast<unsigned>(res.supported_cheats));
            g_ui.render_message(g_fpga, TRW("CHEATS DOWNLOADED!", 40), sub);
        } else {
            g_ui.render_message(g_fpga,
                                res.not_found ? TRW("NO CHEATS FOUND", 40) : TRW("CHEAT DOWNLOAD FAILED", 40),
                                TR(res.error_msg));
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
        shrink_clear_vec(cheat_src_candidates);
        shrink_clear_vec(cheat_src_rows);
        cheat_last_query.clear();
        refresh_rom_options();
        if (res.ok && rom_opt_actions.size() > 1 && rom_opt_actions[1] == RomOptAction::ManageCheats) {
            rom_opt_sel = 1; // Highlight Manage Cheats right after download
        }
        screen = UiScreen::RomOptions;
        needs_redraw = true;
        g_usb.get_snapshot(dock_snap);
        cur_in = g_input.poll(g_fpga, &dock_snap);
    };

    auto open_file_manager = [&](UiScreen ret_scr) {
        fm_return_scr = ret_scr;
        if (!dir_exists(fm_dir.c_str())) fm_dir = "/sdcard";
        load_file_manager_dir(fm_dir, fm_entries);
        if (fm_cursor >= static_cast<int>(fm_entries.size())) fm_cursor = std::max(0, static_cast<int>(fm_entries.size()) - 1);
        fm_scroll = 0;
        screen = UiScreen::FileManager;
        needs_redraw = true;
    };

    auto release_strip_if_ingame_idle = [&]() {
        if (g_launcher && g_launcher->is_running() &&
            !g_ingame_menu && !g_power_dialog_open &&
            !g_osd_visible && !g_toast_visible && !ra_toast_active && !ra_ind_visible) {
            g_ui.release_strip();
        }
    };

    auto reclaim_menu_ram_for_gameplay = [&](UiScreen ret_scr, bool keep_cslot = false) __attribute__((noinline)) {
        // Free transient menu lists that otherwise stay allocated while `screen` is unchanged during gameplay.
        shrink_clear_vec(window);
        shrink_clear_vec(fm_entries);
        shrink_clear_vec(fm_actions);
        shrink_clear_vec(fm_action_labels);
        shrink_clear_vec(rom_opt_rows);
        shrink_clear_vec(rom_opt_actions);
        shrink_clear_vec(rom_opt_ext_matches);
        shrink_clear_vec(rom_cheat_rows);
        shrink_clear_vec(cheat_src_candidates);
        shrink_clear_vec(cheat_src_rows);
        rom_cheats_engine.clear();
        shrink_clear_vec(lc_items);
        if (!keep_cslot && ret_scr != UiScreen::CoreSlotSetup) {
            shrink_clear_vec(cslot_files);
            shrink_clear_vec(cslot_user_indices);
        }
        shrink_clear_vec(cfp_entries);
        shrink_clear_vec(cfp_exts);
        shrink_clear_vec(cs_matches);
        shrink_clear_vec(wifi_nets);
        shrink_clear_vec(boot_picker_entries);
        shrink_clear_vec(ingame_disc_list);
        shrink_clear_vec(ingame_ra_items);
        ingame_ra_items_gen = 0;
        shrink_clear_vec(ig_rows);
        shrink_clear_vec(ig_actions);
        g_index.close_index_file();
        g_ui.clear_marquee();
        g_ui.release_strip();
    };

    // Frees transient menu vectors, the 11.5 KiB DMA strip, marquee text, and the open index
    // handle right BEFORE a core is programmed/loaded so large ROM DMA buffers see the maximum
    // contiguous internal SRAM even when RetroAchievements pre-launch is disabled.
    auto reclaim_ui_ram_for_launch = [&](UiScreen ret_scr, bool keep_cslot = false) __attribute__((noinline)) {
        const size_t free_before    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t largest_before = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        reclaim_menu_ram_for_gameplay(ret_scr, keep_cslot);
        ESP_LOGI(TAG, "Pre-launch UI RAM reclaim: free %u -> %u B, largest %u -> %u B",
                 static_cast<unsigned>(free_before),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(largest_before),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    };

    bool ra_prelaunch_skipped = false;

    auto ra_preload_before_launch = [&](gamebub::core::SystemType sys,
                                        const std::string& ext_core_id,
                                        const std::string& ext_core_dir,
                                        const std::string& ext_core_ver,
                                        const std::string& rom_path,
                                        bool is_physical_cart,
                                        const std::string& precomputed_hash,
                                        const std::string& fallback_hash,
                                        UiScreen ret_scr,
                                        bool keep_cslot = false) __attribute__((noinline)) {
        ra_prelaunch_skipped = false;
        if (!g_ra.config().enabled || !g_ra.config().has_credentials()) return;
        if (!g_wifi.is_enabled() || !g_wifi.has_credentials()) return;
        if (precomputed_hash.size() != 32u && rom_path.empty()) return;

        // Verify this core supports RA BEFORE reclaiming menu RAM or waking Wi-Fi
        gamebub::net::RaCoreMemoryProfile probe_prof{};
        if (!gamebub::net::resolve_ra_memory_profile(
                sys, ext_core_id, ext_core_dir, ext_core_ver, is_physical_cart, probe_prof)) {
            return;
        }

        // Reclaim ALL menu/art/browser RAM FIRST so RA loading runs with ~215-235 KiB free SRAM!
        reclaim_menu_ram_for_gameplay(ret_scr, keep_cslot);
        g_ui.render_message(g_fpga, TRW("RETROACHIEVEMENTS", 40), TRW("Loading set... (B:Skip)", 40));
        // Release the 11.5 KiB UI strip immediately while the static message stays in FPGA VRAM!
        g_ui.release_strip();

        g_wifi.clear_auto_wake_cooldown();
        g_wifi.wake_async();

        if (!g_ra.begin_game_session(sys, ext_core_id, ext_core_dir, ext_core_ver,
                                     rom_path, is_physical_cart,
                                     /*bus_read=*/nullptr, /*yield_fn=*/{},
                                     precomputed_hash, fallback_hash)) {
            g_wifi.park_now();
            return;
        }
        // A large achievement set is parsed into ~100+ KiB of resident internal SRAM. Park the
        // downloaded set on SD and parse it once the core has booted, so the bitstream/ROM load
        // below runs with the full heap instead of whatever the parsed set leaves behind.
        g_ra.set_hold_game_set(true);

        // Wait up to 18 seconds for cold Wi-Fi wake + login + gameid + achievementsets + startsession
        // BEFORE booting the FPGA core. Pressing B skips immediately into the game.
        const int64_t deadline_us = esp_timer_get_time() + 18'000'000LL;
        bool prev_b = true;
        while (g_ra.is_loading() || g_ra.in_flight_http() > 0) {
            g_ra.poll_responses();
            if (g_ra.has_held_game_set()) break;
            if (!g_ra.is_loading() && g_ra.in_flight_http() == 0) break;
            if (esp_timer_get_time() >= deadline_us) {
                ESP_LOGW(TAG, "RA pre-launch load timed out; continuing launch");
                break;
            }
            g_usb.get_snapshot(dock_snap);
            auto st = g_input.poll(g_fpga, &dock_snap);
            if (st.b && !prev_b) {
                ESP_LOGI(TAG, "User skipped RA pre-launch load with B");
                ra_prelaunch_skipped = true;
                g_ra.end_game_session();
                break;
            }
            prev_b = st.b;
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        // Reclaim 10 KiB ra_http stack + ~45 KiB Wi-Fi buffers BEFORE booting the FPGA core!
        g_ra.release_idle_worker();
        if (!g_ra.is_loading() && g_ra.in_flight_http() == 0) {
            g_wifi.park_now();
        }
    };

    auto on_game_launched = [&](const gamebub::hal::InputState& cur_in, UiScreen ret_scr) {
        game_return_scr = ret_scr;
        set_crash_crumb("game_launched");
        reclaim_menu_ram_for_gameplay(ret_scr);
        set_crash_crumb("game_reclaimed");
        g_usb.clear_mouse_deltas();
        g_usb.get_snapshot(dock_snap);
        g_input.reset_dock_hid();
        g_input.set_core_runtime_info(g_fpga, g_launcher->framework_version(),
                                      g_launcher->input_caps(), &dock_snap);
        g_ingame_menu      = false;
        ingame_page        = InGamePage::Main;
        ingame_notice.clear();
        ingame_boot_rtc    = g_launcher->active_has_rtc();
        g_osd_visible      = false;
        g_osd_is_bri       = false;
        g_toast_visible    = false;
        g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
        g_ui.set_toast(false);
        g_ui.reset_ingame_overlays();
        g_dac.set_power_down(0, false);
        ra_toast_active    = false;
        ra_toast_pending   = false;
        ra_toast_until_us  = 0;
        ra_ind_visible     = false;
        ra_ind_ach_id      = 0;
        ra_ind_prog_str.clear();
        ra_ind_is_chal     = false;
        last_ra_frame_us   = 0;
        last_ra_idle_us    = 0;
        auto ra_bus_cb = [](uint32_t addr, uint8_t* out, size_t len) -> bool {
            return g_launcher && g_launcher->ra_read_bus(addr, out, len);
        };
        auto ra_yield_cb = []() {
            if (g_launcher && g_launcher->has_on_demand_files()) {
                g_launcher->poll_core_requests();
            }
        };
        if (g_ra.is_session_active()) {
            // Pre-launch RA load already completed! Attach live FPGA bus reader & reset triggers for frame 0.
            g_ra.attach_bus_reader(ra_bus_cb, ra_yield_cb);
            // Core has booted: if a large achievement set was parked on SD during pre-launch,
            // parse it now (the main loop's poll_responses() does the work).
            g_ra.set_hold_game_set(false);
        } else if (g_ra.config().enabled && !ra_prelaunch_skipped) {
            // Fallback for unprobed physical cartridges (MD5 scanned during launch_physical_cart)
            g_ra.begin_game_session(
                g_launcher->active_system(),
                g_launcher->active_external_core_id(),
                g_launcher->active_external_core_dir(),
                g_launcher->active_external_core_version(),
                g_launcher->active_ra_rom_path(),
                g_launcher->is_physical_cart() && !g_launcher->is_gb_cart_shadow(),
                ra_bus_cb,
                ra_yield_cb,
                g_launcher->active_ra_rom_hash(),
                g_launcher->active_ra_rom_hash_fallback());
        }
        g_ra.set_hold_game_set(false);
        ra_prelaunch_skipped = false;
        if ((!ra_wants_network() || !g_ra.needs_live_network()) && g_wifi.is_radio_awake()) {
            g_ra.release_idle_worker();
            g_wifi.park_now();
        }
        prev_rendered_valid = false;
        prev               = cur_in;
        prev_phys_home     = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
        prev_dock_home     = dock_home_now(dock_snap);
        home_combo_used    = false;
        last_dock_seq      = dock_snap.input_seq;
        last_imu_us        = esp_timer_get_time();
        last_input_us      = last_imu_us;
        last_cheat_tick_us = 0;
        sync_perf_hud_state();
        if (g_launcher && g_launcher->has_on_demand_files()) {
            g_launcher->poll_core_requests();
        }
    };

    auto stage_pending_cheats = [&](const std::string& full_path) {
        if (!g_launcher) return;
        if (auto it = session_cheats.find(full_path); it != session_cheats.end() && !it->second.empty()) {
            g_launcher->set_pending_cheats(full_path, it->second);
        } else {
            g_launcher->set_pending_cheats({}, {});
        }
    };

    auto launch_cart_unified = [&](bool is_gb,
                                   const gamebub::core::PhysicalCartProbeResult* preprobed,
                                   const gamebub::hal::InputState& cur_in,
                                   UiScreen ret_scr,
                                   bool silent_if_empty = false) __attribute__((noinline)) -> bool {
        if (!g_launcher) return false;
        set_crash_crumb("launch_cart");
        rom_cheats_engine.clear();
        const bool gb_cheat_mode = is_gb && preprobed && preprobed->valid && preprobed->shadow_ready;
        const bool want_ra_cart_hash = !gb_cheat_mode &&
                                       g_ra.config().enabled &&
                                       g_ra.config().has_credentials();
        const bool has_preprobed_md5 = want_ra_cart_hash && preprobed && preprobed->valid && preprobed->cart.has_ra_md5();
        const bool need_live_ra_scan = want_ra_cart_hash && !has_preprobed_md5;
        const std::string slot_lbl = (preprobed && preprobed->valid && !preprobed->cart.title.empty())
                                         ? preprobed->cart.title
                                         : (is_gb ? TRW("Detected: GB / GBC Slot", 40) : TRW("Detected: GBA Slot", 40));
        g_scraper.disconnect_and_wait(1500);
        if (has_preprobed_md5) {
            const auto cart_sys = (preprobed->cart.sys != gamebub::core::SystemType::Unknown)
                ? preprobed->cart.sys
                : (is_gb ? ((preprobed->cart.cgb_flag & 0x80u) ? gamebub::core::SystemType::GBC
                                                               : gamebub::core::SystemType::GB)
                         : gamebub::core::SystemType::GBA);
            ra_preload_before_launch(cart_sys, "", "", "", "", /*is_physical_cart=*/true,
                                     preprobed->cart.ra_md5, preprobed->cart.ra_md5_fallback, ret_scr);
        } else if (!ra_wants_network() || !need_live_ra_scan) {
            g_wifi.park_now();
        } else if (g_wifi.is_enabled() && g_wifi.has_credentials() && !g_wifi.is_connected()) {
            g_wifi.clear_auto_wake_cooldown();
            g_wifi.wake_async();
        }
        if (!silent_if_empty || need_live_ra_scan) {
            g_ui.render_message(g_fpga,
                                gb_cheat_mode
                                    ? TRW("LOADING CHEAT MODE...", 40)
                                    : (need_live_ra_scan ? TRW("IDENTIFYING CARTRIDGE...", 40) : TRW("BOOTING CARTRIDGE...", 40)),
                                slot_lbl);
        }
        auto lookup_cb = [&](const std::string& cart_key) -> std::vector<uint16_t> {
            if (auto it = session_cheats.find(cart_key); it != session_cheats.end()) {
                return it->second;
            }
            return {};
        };
        if (preprobed && preprobed->valid && (!is_gb || gb_cheat_mode)) {
            stage_pending_cheats(gamebub::core::CheatEngine::physical_cart_cheat_path(preprobed->cart));
        } else {
            g_launcher->set_pending_cheats({}, {});
        }
        esp_err_t cerr = ESP_OK;
        if (gb_cheat_mode) {
            g_launcher->set_progress_callback([slot_lbl](uint8_t pct, bool bar_only) {
                g_ui.render_loading_progress(g_fpga, TRW("LOADING CHEAT MODE...", 40), slot_lbl, pct, bar_only);
            });
            cerr = g_launcher->launch_gb_cart_cheat_mode(*preprobed, lookup_cb);
        } else {
            if (need_live_ra_scan) {
                g_launcher->set_progress_callback([slot_lbl](uint8_t pct, bool bar_only) {
                    g_ui.render_loading_progress(g_fpga, TRW("IDENTIFYING CARTRIDGE...", 40), slot_lbl, pct, bar_only);
                });
            }
            cerr = g_launcher->launch_physical_cart(is_gb, preprobed, lookup_cb, want_ra_cart_hash);
        }
        g_launcher->set_progress_callback(nullptr);
        if (cerr == ESP_OK) {
            on_game_launched(cur_in, ret_scr);
            return true;
        }
        g_ra.end_game_session();
        if (silent_if_empty && cerr == ESP_ERR_NOT_FOUND) {
            return false;
        }
        if (cerr == ESP_ERR_NOT_FOUND) {
            g_ui.render_message(g_fpga, TRW("CARTRIDGE NOT DETECTED", 40), TRW("Check seating, switch & clean pins", 40));
        } else {
            g_ui.render_message(g_fpga, TRW("CARTRIDGE LAUNCH FAILED", 40), esp_err_to_name(cerr));
        }
        vTaskDelay(pdMS_TO_TICKS(1800));
        needs_redraw = true;
        return false;
    };

    auto save_cslot_file_paths = [&]() {
        if (!cslot_core) return;
        std::vector<std::pair<uint16_t, std::string>> pairs;
        for (size_t idx : cslot_user_indices) {
            if (idx < cslot_files.size() && !cslot_files[idx].empty()) {
                pairs.emplace_back(cslot_core->files[idx].id, cslot_files[idx]);
            }
        }
        gamebub::core::save_external_core_file_paths(cslot_core->id, pairs);
    };

    auto open_core_file_picker_dir = [&](const std::string& target_dir, const std::string& highlight_name) {
        cfp_dir = dir_exists(target_dir.c_str())
                      ? target_dir
                      : (dir_exists("/sdcard/roms") ? "/sdcard/roms" : "/sdcard");
        load_core_file_picker_dir(cfp_dir, cfp_exts, cfp_optional, cfp_entries);
        cfp_cursor = 0;
        cfp_scroll = 0;
        if (!highlight_name.empty()) {
            for (int i = 0; i < static_cast<int>(cfp_entries.size()); ++i) {
                if (!cfp_entries[i].is_none && !cfp_entries[i].is_dir &&
                    cfp_entries[i].name == highlight_name) {
                    cfp_cursor = i;
                    break;
                }
            }
        }
        constexpr int kVis = 9;
        if (cfp_cursor >= kVis) cfp_scroll = cfp_cursor - kVis + 1;
    };

    auto open_core_file_picker = [&](bool is_builtin,
                                     bool builtin_gba,
                                     const gamebub::core::ExternalCoreInfo* ext_core,
                                     size_t slot_idx,
                                     const std::string& label,
                                     bool optional,
                                     const std::vector<std::string>& exts,
                                     const std::string& initial_path,
                                     bool launch_on_pick,
                                     UiScreen ret_scr,
                                     UiScreen launch_ret_scr) {
        cfp_is_builtin     = is_builtin;
        cfp_builtin_is_gba = builtin_gba;
        cfp_ext_core       = ext_core;
        cfp_slot_idx       = slot_idx;
        cfp_label          = label;
        cfp_optional       = optional;
        cfp_exts           = exts;
        cfp_launch_on_pick = launch_on_pick;
        cfp_return_scr     = ret_scr;
        cfp_launch_ret_scr = launch_ret_scr;

        cfp_exts_hint.clear();
        for (size_t i = 0; i < exts.size() && i < 3; ++i) {
            if (i > 0) cfp_exts_hint += " ";
            cfp_exts_hint += exts[i];
        }
        if (exts.size() > 3) cfp_exts_hint += "..";

        std::string start_dir = dir_exists("/sdcard/roms") ? "/sdcard/roms" : "/sdcard";
        std::string highlight;
        if (!initial_path.empty()) {
            struct stat st{};
            if (stat(initial_path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                size_t sl = initial_path.find_last_of('/');
                if (sl != std::string::npos && sl > 0) {
                    start_dir = initial_path.substr(0, sl);
                    highlight = initial_path.substr(sl + 1);
                }
            } else {
                size_t sl = initial_path.find_last_of('/');
                if (sl != std::string::npos && sl > 0) {
                    std::string pdir = initial_path.substr(0, sl);
                    if (dir_exists(pdir.c_str())) start_dir = pdir;
                }
            }
        }
        open_core_file_picker_dir(start_dir, highlight);
        screen = UiScreen::CoreFilePicker;
        needs_redraw = true;
    };

    auto open_launch_core = [&](UiScreen ret_scr) {
        lc_return_scr = ret_scr;
        lc_items.clear();

        // Built-in cores (matching stock Game Bub v1.1.0 info::list_cores())
        lc_items.push_back({true, false, "Game-Bub.GB",  "Game Boy / GBC",   "Game Bub", TRW("BUILT-IN", 10), nullptr});
        lc_items.push_back({true, true,  "Game-Bub.GBA", "Game Boy Advance", "Game Bub", TRW("BUILT-IN", 10), nullptr});

        for (const auto& c : g_cores.cores()) {
            const size_t us = c.user_selected_count();
            std::string badge;
            if (us == 0)      badge = TRW("NO FILES", 10);
            else if (us == 1) badge = TRW("1 SLOT", 10);
            else              badge = TRF("%u SLOTS", static_cast<unsigned>(us));
            lc_items.push_back({false, false, c.id, c.name, c.author, std::move(badge), &c});
        }
        // Zero-recursion insertion sort (avoids GCC's 24 KiB __introsort_loop stack frame on LaunchCoreItem)
        for (size_t i = 1; i < lc_items.size(); ++i) {
            for (size_t j = i; j > 0 && lc_items[j].name < lc_items[j - 1].name; --j) {
                std::swap(lc_items[j], lc_items[j - 1]);
            }
        }
        if (lc_sel < 0 || lc_sel >= static_cast<int>(lc_items.size())) lc_sel = 0;
        screen = UiScreen::LaunchCore;
        needs_redraw = true;
    };

    auto restore_return_screen_after_game = [&]() __attribute__((noinline)) {
        screen = game_return_scr;
        if (screen == UiScreen::FileManager) {
            if (!dir_exists(fm_dir.c_str())) fm_dir = "/sdcard";
            load_file_manager_dir(fm_dir, fm_entries);
            if (fm_cursor >= static_cast<int>(fm_entries.size())) {
                fm_cursor = std::max(0, static_cast<int>(fm_entries.size()) - 1);
            }
        } else if (screen == UiScreen::RomOptions) {
            if (!rom_opt_is_cart && !rom_opt_path.empty()) {
                rom_opt_ext_matches = g_cores.find_matching_cores(rom_opt_path);
            }
            refresh_rom_options();
        } else if (screen == UiScreen::LaunchCore) {
            open_launch_core(lc_return_scr);
        }
        needs_redraw = true;
    };

    auto open_core_slot_setup = [&](const gamebub::core::ExternalCoreInfo* core,
                                    UiScreen ret_scr,
                                    const std::string& prefill_path,
                                    const std::string& prefill_title) {
        if (!core) return;
        cslot_core       = core;
        cslot_return_scr = ret_scr;
        cslot_title      = prefill_title.empty() ? core->name : prefill_title;
        cslot_files.assign(core->files.size(), std::string{});
        cslot_user_indices.clear();

        std::vector<std::pair<uint16_t, std::string>> saved_paths;
        gamebub::core::load_external_core_file_paths(*core, saved_paths);

        for (size_t i = 0; i < core->files.size(); ++i) {
            if (!core->files[i].user_selected) continue;
            cslot_user_indices.push_back(i);
            for (const auto& kv : saved_paths) {
                if (kv.first == core->files[i].id && !kv.second.empty()) {
                    struct stat st{};
                    if (stat(kv.second.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                        cslot_files[i] = kv.second;
                    }
                    break;
                }
            }
        }

        if (!prefill_path.empty()) {
            const std::string ext = gamebub::core::CoreRegistry::extract_ext_lower(prefill_path);
            int slot_idx = core->find_user_slot_for_extension(ext);
            if (slot_idx < 0) slot_idx = core->find_file_0_index();
            if (slot_idx >= 0 && static_cast<size_t>(slot_idx) < cslot_files.size()) {
                cslot_files[static_cast<size_t>(slot_idx)] = prefill_path;
            }
        }

        // Land cursor on the first missing required slot (e.g., Kickstart) or Row 0 (Launch Core) if ready
        cslot_sel = 0;
        for (size_t ui = 0; ui < cslot_user_indices.size(); ++ui) {
            const size_t fi = cslot_user_indices[ui];
            if (!core->files[fi].optional && cslot_files[fi].empty()) {
                cslot_sel = static_cast<int>(ui + 1);
                break;
            }
        }

        screen = UiScreen::CoreSlotSetup;
        needs_redraw = true;
    };

    auto launch_external_with_slots = [&](const gamebub::core::ExternalCoreInfo* core,
                                          const std::vector<std::string>& files,
                                          const std::string& title,
                                          const gamebub::hal::InputState& cur_in,
                                          UiScreen ret_scr) __attribute__((noinline)) -> bool {
        if (!g_launcher || !core) return false;
        set_crash_crumb("launch_ext_core");
        rom_cheats_engine.clear();
        const std::string show_title = title.empty() ? core->name : title;
        const bool keep_cslot = (&files == &cslot_files);
        g_scraper.disconnect_and_wait(1500);

        // Stage pre-enabled cheats for primary ROM slot (slot id 0) if present
        std::string cheat_key;
        const int f0 = core->find_file_0_index();
        if (f0 >= 0 && static_cast<size_t>(f0) < files.size() && !files[static_cast<size_t>(f0)].empty()) {
            cheat_key = files[static_cast<size_t>(f0)];
        }
        std::string ra_rom_path = cheat_key;
        const int d_idx = core->find_disc_index();
        if (d_idx >= 0 && static_cast<size_t>(d_idx) < files.size() && !files[static_cast<size_t>(d_idx)].empty()) {
            ra_rom_path = files[static_cast<size_t>(d_idx)];
        }
        ra_preload_before_launch(gamebub::core::SystemType::Unknown,
                                 core->id, core->dir_path, core->version,
                                 ra_rom_path, /*is_physical_cart=*/false, "", "", ret_scr, keep_cslot);
        if (!g_ra.needs_live_network()) {
            g_wifi.park_now();
        }
        g_ui.render_message(g_fpga, TRW("LOADING CORE...", 40), show_title);
        reclaim_ui_ram_for_launch(ret_scr, keep_cslot);
        stage_pending_cheats(cheat_key);

        g_launcher->set_progress_callback([show_title](uint8_t pct, bool bar_only) {
            g_ui.render_loading_progress(g_fpga, TRW("LOADING CORE...", 40), show_title, pct, bar_only);
        });
        esp_err_t lerr = g_launcher->launch_external_core(*core, files, show_title);
        g_launcher->set_progress_callback(nullptr);
        if (lerr == ESP_OK) {
            on_game_launched(cur_in, ret_scr);
            return true;
        }
        g_ra.end_game_session();
        const std::string& emsg = g_launcher->last_launch_error();
        g_ui.render_message(g_fpga, TRW("CORE LAUNCH FAILED", 40), emsg.empty() ? esp_err_to_name(lerr) : TR(emsg));
        vTaskDelay(pdMS_TO_TICKS(2200));
        needs_redraw = true;
        return false;
    };

    auto launch_rom_unified = [&](gamebub::core::SystemType sys, const std::string& full_path_in,
                                  const std::string& rom_title_in, const std::string& folder_for_core_pref,
                                  const gamebub::hal::InputState& cur_in, UiScreen ret_scr) __attribute__((noinline)) -> bool {
        if (!g_launcher) return false;
        set_crash_crumb("launch_rom");
        rom_cheats_engine.clear();
        const std::string full_path = full_path_in;
        const std::string rom_title = rom_title_in;
        if (sys == gamebub::core::SystemType::GB ||
            sys == gamebub::core::SystemType::GBC ||
            sys == gamebub::core::SystemType::GBA) {
            g_scraper.disconnect_and_wait(1500);
            ra_preload_before_launch(sys, "", "", "", full_path, /*is_physical_cart=*/false, "", "", ret_scr);
            if (!g_ra.needs_live_network()) {
                g_wifi.park_now();
            }
            g_ui.render_message(g_fpga, TRW("LOADING GAME...", 40), rom_title);
            reclaim_ui_ram_for_launch(ret_scr);
            stage_pending_cheats(full_path);
            g_launcher->set_progress_callback([rom_title](uint8_t pct, bool bar_only) {
                g_ui.render_loading_progress(g_fpga, TRW("LOADING GAME...", 40), rom_title, pct, bar_only);
            });
            esp_err_t lerr = g_launcher->launch_rom(sys, full_path);
            g_launcher->set_progress_callback(nullptr);
            if (lerr == ESP_OK) {
                on_game_launched(cur_in, ret_scr);
                return true;
            }
            g_ra.end_game_session();
            g_ui.render_message(g_fpga, TRW("GAME LAUNCH FAILED", 40), esp_err_to_name(lerr));
            vTaskDelay(pdMS_TO_TICKS(1800));
            needs_redraw = true;
            return false;
        }

        auto matches = g_cores.find_matching_cores(full_path);
        if (matches.empty()) {
            g_ui.render_message(g_fpga, TRW("NO SUPPORTED CORE FOUND", 40), TRW("Drop a core into /sdcard/cores/", 40));
            vTaskDelay(pdMS_TO_TICKS(1600));
            needs_redraw = true;
            return false;
        }
        const gamebub::core::ExternalCoreInfo* chosen = nullptr;
        if (matches.size() == 1) {
            chosen = matches[0];
        } else {
            std::string pref_id = g_cores.get_folder_core(folder_for_core_pref);
            for (const auto* c : matches) {
                if (!pref_id.empty() && c->id == pref_id) { chosen = c; break; }
            }
        }
        if (chosen) {
            if (chosen->has_multiple_user_slots()) {
                // Multi-file cores (e.g. Minimig Amiga, Apple IIgs, Mac LC, Neo Geo MVS)
                // open the slot setup screen with this file pre-loaded & saved BIOS/Kickstart ready.
                open_core_slot_setup(chosen, ret_scr, full_path, rom_title);
                return false;
            }
            std::vector<std::string> files(chosen->files.size());
            int sidx = chosen->find_user_slot_for_extension(gamebub::core::CoreRegistry::extract_ext_lower(full_path));
            if (sidx < 0) sidx = chosen->find_file_0_index();
            if (sidx >= 0 && static_cast<size_t>(sidx) < files.size()) {
                files[static_cast<size_t>(sidx)] = full_path;
            }
            return launch_external_with_slots(chosen, files, rom_title, cur_in, ret_scr);
        }
        cs_rom_path   = full_path;
        cs_rom_name   = rom_title;
        cs_matches    = std::move(matches);
        cs_sel        = 0;
        cs_return_scr = ret_scr;
        screen        = UiScreen::CoreSelect;
        needs_redraw  = true;
        return false;
    };

    auto render_current_screen = [&](gamebub::net::WifiState wifi_st, bool allow_scrape_enqueue) {
        if (g_power_dialog_open && !(g_launcher && g_launcher->is_running())) {
            g_ui.release_art_cache();
            g_ui.render_power_dialog(g_fpga, power_dialog_sel, /*in_game=*/false, g_batt_pct, g_batt_charging);
            return;
        }
        const bool art_screen = (screen == UiScreen::Browser || (screen == UiScreen::RomOptions && rom_opt_is_cart));
        g_ui.set_allow_art_cache(art_screen && !g_scraper.is_busy());
        const bool wifi_active = (wifi_st == gamebub::net::WifiState::Active);
        if (allow_scrape_enqueue) {
            if (screen == UiScreen::Browser &&
                (!prev_rendered_valid || prev_rendered_screen != UiScreen::Browser)) {
                browser_sel_art_hash        = 0;
                browser_sel_art_cached      = false;
                browser_sel_art_enqueued    = false;
                browser_sel_art_retry_at_us = 0;
                browser_sel_art_retries     = 0;
                g_wifi.clear_auto_wake_cooldown();
            }
            prev_rendered_screen = screen;
            prev_rendered_valid  = true;
        }
        if (screen == UiScreen::Home) {
            gamebub::ui::HomeViewState hst{};
            hst.clock_str        = format_clock_hhmm(last_clock_min);
            hst.batt_pct         = g_batt_pct;
            hst.batt_charging    = g_batt_charging;
            hst.wifi_state       = wifi_st;
            hst.docked           = dock_snap.dock.docked;
            hst.dock_gamepads    = dock_snap.gamepad_count;
            hst.dock_use_builtin = g_dock_use_builtin;
            hst.is_gb_cart       = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
            hst.ext_core_count   = g_cores.count();
            hst.sd_mounted       = g_sd.is_mounted();
            g_ui.render_home(g_fpga, home_tile, hst);
        } else if (screen == UiScreen::PowerMenu) {
            bool is_gb = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
            g_ui.render_power_menu(g_fpga, power_sel, is_gb);
        } else if (screen == UiScreen::Browser) {
            if (rom_index_dirty) {
                rom_index_dirty = false;
                if (!dir_exists(cur_dir.c_str())) {
                    dir_stack.clear();
                    cur_dir = dir_exists("/sdcard/roms") ? "/sdcard/roms" : "/sdcard";
                }
                open_rom_dir(cur_dir, /*force_rebuild=*/false);
                uint32_t nt = g_index.count();
                if (nt == 0) cursor = window_start = 0;
                else if (cursor >= nt) cursor = nt - 1;
                if (cursor < window_start) window_start = cursor;
                browser_sel_art_hash     = 0;
                browser_sel_art_cached   = false;
                browser_sel_art_enqueued = false;
            }
            std::string art;
            bool show_art_panel = false;
            const char* art_placeholder = nullptr;
            bool showing_loading = false;
            bool showing_waking  = false;
            if (g_index.count() > 0) {
                if (allow_scrape_enqueue || !browser_window_valid ||
                    browser_window_start != window_start || window.empty()) {
                    g_index.read_window(window_start, PAGE_SIZE, window);
                    browser_window_valid = true;
                    browser_window_start = window_start;
                }
                uint32_t rel = (cursor >= window_start) ? (cursor - window_start) : 0;
                if (rel < window.size() && !(window[rel].flags & 0x01)) {
                    auto sys = static_cast<gamebub::core::SystemType>(window[rel].system);
                    // Minimal style: plain full-width ROM list, no box art panel and no art downloads.
                    if (!g_ui_minimal && gamebub::net::BoxArtScraper::is_supported(sys)) {
                        show_art_panel = true;
                        std::string stem = gamebub::net::BoxArtScraper::strip_extension(window[rel].filename);
                        art = gamebub::net::BoxArtScraper::art_path_for(sys, stem.c_str());
                        const uint32_t art_hash = fnv1a_32(art);
                        const bool art_changed  = (art_hash != browser_sel_art_hash);
                        if (allow_scrape_enqueue && art_changed) {
                            browser_sel_art_hash        = art_hash;
                            browser_sel_art_cached      = false;
                            browser_sel_art_enqueued    = false;
                            browser_sel_art_retry_at_us = 0;
                            browser_sel_art_retries     = 0;
                        }
                        if (allow_scrape_enqueue || art_changed) {
                            browser_sel_art_cached = g_scraper.is_cached(sys, stem.c_str());
                            browser_sel_art_hash   = art_hash;
                        }
                        const bool art_cached = browser_sel_art_cached;
                        if (!art_cached) {
                            if (allow_scrape_enqueue) {
                                if (wifi_active) {
                                    if (browser_sel_art_enqueued &&
                                        !g_scraper.is_pending_or_active(sys, stem.c_str()) &&
                                        g_scraper.needs_scrape(sys, stem.c_str())) {
                                        // Job ended without art and without a permanent NotFound verdict
                                        const int64_t t_now = esp_timer_get_time();
                                        if (browser_sel_art_retry_at_us == 0 && browser_sel_art_retries < 2) {
                                            browser_sel_art_retry_at_us = t_now + 4'000'000LL;
                                        } else if (browser_sel_art_retry_at_us != 0 &&
                                                   t_now >= browser_sel_art_retry_at_us) {
                                            browser_sel_art_retry_at_us = 0;
                                            ++browser_sel_art_retries;
                                            browser_sel_art_enqueued = false;
                                            ESP_LOGI(TAG, "Retrying box art for %s (attempt %u)",
                                                     stem.c_str(), static_cast<unsigned>(browser_sel_art_retries + 1));
                                        }
                                    }
                                    if (!browser_sel_art_enqueued && g_scraper.needs_scrape(sys, stem.c_str())) {
                                        g_ui.set_allow_art_cache(false);
                                        g_scraper.enqueue(sys, stem.c_str(), true);
                                        browser_sel_art_enqueued = true;
                                    }
                                } else if (wifi_st == gamebub::net::WifiState::Idle &&
                                           g_wifi.is_enabled() && g_wifi.has_credentials() &&
                                           !browser_sel_art_enqueued &&
                                           g_scraper.needs_scrape(sys, stem.c_str())) {
                                    // Automatically wake parked Wi-Fi radio to fetch missing box art
                                    g_ui.set_allow_art_cache(false);
                                    g_wifi.wake_async();
                                }
                            }
                            if (g_scraper.is_pending_or_active(sys, stem.c_str())) {
                                art_placeholder = TRW("LOADING...", 14);
                                showing_loading = true;
                            } else if (wifi_active && browser_sel_art_retry_at_us != 0) {
                                art_placeholder = TRW("RETRYING...", 14);
                                showing_loading = true;
                            } else if (wifi_active && browser_sel_art_enqueued &&
                                       g_scraper.last_was_low_memory()) {
                                art_placeholder = TRW("LOW MEMORY", 14);
                            } else if (wifi_st == gamebub::net::WifiState::Idle &&
                                       g_wifi.is_connecting() &&
                                       !browser_sel_art_enqueued &&
                                       g_scraper.needs_scrape(sys, stem.c_str())) {
                                art_placeholder = TRW("WAKING...", 14);
                                showing_waking  = true;
                            }
                        }
                    } else if (allow_scrape_enqueue) {
                        browser_sel_art_hash     = 0;
                        browser_sel_art_cached   = false;
                        browser_sel_art_enqueued = false;
                    }
                } else if (allow_scrape_enqueue) {
                    browser_sel_art_hash     = 0;
                    browser_sel_art_cached   = false;
                    browser_sel_art_enqueued = false;
                }
                // Prefetch next 2 visible supported ROMs only while Wi-Fi is already active (never wakes parked radio)
                if (!g_ui_minimal && allow_scrape_enqueue && wifi_active) {
                    for (uint32_t pf = 1; pf <= 2 && (rel + pf) < window.size(); ++pf) {
                        const auto& entry = window[rel + pf];
                        if (!(entry.flags & 0x01)) {
                            auto psys = static_cast<gamebub::core::SystemType>(entry.system);
                            if (gamebub::net::BoxArtScraper::is_supported(psys)) {
                                std::string pstem = gamebub::net::BoxArtScraper::strip_extension(entry.filename);
                                if (g_scraper.needs_scrape(psys, pstem.c_str())) {
                                    g_ui.set_allow_art_cache(false);
                                    g_scraper.enqueue(psys, pstem.c_str(), false);
                                }
                            }
                        }
                    }
                }
            } else {
                window.clear();
                browser_window_valid = false;
                if (allow_scrape_enqueue) {
                    browser_sel_art_hash     = 0;
                    browser_sel_art_cached   = false;
                    browser_sel_art_enqueued = false;
                }
            }
            if (allow_scrape_enqueue) {
                browser_art_showing_loading = showing_loading;
                browser_art_showing_waking  = showing_waking;
            }

            const bool at_home_root = (!g_ui_classic && dir_stack.empty());
            const bool show_hid     = g_index.show_hidden();
            const uint32_t total_vis = g_index.count();
            const uint32_t sel_rel   = (cursor >= window_start) ? (cursor - window_start) : 0;
            const bool sel_valid     = (total_vis > 0 && sel_rel < window.size());
            const bool sel_is_dir    = sel_valid && ((window[sel_rel].flags & 0x01) != 0);
            const bool sel_is_hid    = sel_valid && ((window[sel_rel].flags & 0x02) != 0);

            const char* footer = nullptr;
            if (total_vis == 0) {
                if (show_hid) {
                    footer = at_home_root ? TRW("Y:Hide Hidden B:Home START:Set", 36)
                                          : TRW("Y:Hide Hidden B:Back START:Set", 36);
                } else {
                    footer = at_home_root ? TRW("Y:Show Hidden B:Home START:Set", 36)
                                          : TRW("Y:Show Hidden B:Back START:Set", 36);
                }
            } else if (sel_is_dir && sel_is_hid) {
                footer = at_home_root ? TRW("X:Unhide Y:HideHid B:Home", 30)
                                      : TRW("X:Unhide Y:HideHid B:Back", 30);
            } else if (sel_is_dir) {
                if (show_hid) {
                    footer = at_home_root ? TRW("A:Open X:Hide Y:HideHid B:Home", 30)
                                          : TRW("A:Open X:Hide Y:HideHid B:Back", 30);
                } else {
                    footer = at_home_root ? TRW("A:Open X:Hide Y:ShowHid B:Home", 30)
                                          : TRW("A:Open X:Hide Y:ShowHid B:Back", 30);
                }
            } else {
                if (show_hid) {
                    footer = at_home_root ? TRW("A:Play X:Opts Y:HideHid B:Home", 30)
                                          : TRW("A:Play X:Opts Y:HideHid B:Back", 30);
                } else {
                    footer = at_home_root ? TRW("A:Play X:Opts Y:ShowHid B:Home", 30)
                                          : TRW("A:Play X:Opts Y:ShowHid B:Back", 30);
                }
            }
            std::string clk_str = format_clock_hhmm(last_clock_min);
            std::string hdr;
            if (cur_dir == "/sdcard/roms" || cur_dir == "/sdcard") {
                hdr = dock_snap.dock.docked ? std::string("GEM OS") : std::string("GEM OS " GEM_OS_VERSION);
            } else if (cur_dir.rfind("/sdcard/roms/", 0) == 0) {
                hdr = cur_dir.substr(13);
            } else if (cur_dir.rfind("/sdcard/", 0) == 0) {
                hdr = cur_dir.substr(8);
            } else {
                hdr = cur_dir;
            }
            g_ui.render_menu(g_fpga, hdr, footer,
                             wifi_st, window, sel_rel,
                             show_art_panel, art, clk_str,
                             cursor, total_vis, g_batt_pct, g_batt_charging,
                             dock_snap.dock.docked, dock_snap.gamepad_count,
                             art_placeholder, show_hid);
        } else if (screen == UiScreen::RomOptions) {
            if (rom_opt_is_cart) {
                cart_info_view.wifi_off = (wifi_st == gamebub::net::WifiState::Off);
                g_ui.render_cart_options(g_fpga, cart_info_view, rom_opt_rows, rom_opt_sel);
            } else {
                g_ui.render_rom_options(g_fpga, rom_opt_title, rom_opt_sys_tag,
                                        rom_opt_cheat_status, rom_opt_cheat_ready,
                                        rom_opt_rows, rom_opt_sel, TRW("ROM OPTIONS", 24));
            }
        } else if (screen == UiScreen::RomCheats) {
            g_ui.render_rom_cheats(g_fpga, rom_opt_title,
                                   rom_cheats_engine.enabled_count(),
                                   rom_cheats_engine.supported_count(),
                                   rom_cheat_rows, rom_cheat_sel,
                                   rom_cheat_scroll,
                                   static_cast<int>(rom_cheats_engine.count()));
        } else if (screen == UiScreen::CheatSourceSelect) {
            const std::string full_sel =
                (!cheat_src_candidates.empty() && cheat_src_sel >= 0 &&
                 cheat_src_sel < static_cast<int>(cheat_src_candidates.size()))
                    ? cheat_src_candidates[static_cast<size_t>(cheat_src_sel)].name
                    : std::string{};
            g_ui.render_cheat_sources(g_fpga, cheat_src_subtitle, cheat_src_rows, cheat_src_sel, full_sel);
        } else if (screen == UiScreen::FileManager) {
            std::string clip;
            if (!fm_clip_path.empty()) {
                clip = fm_clip_is_move ? TRF("MOVE: %s", fm_clip_name.c_str())
                                       : TRF("COPY: %s", fm_clip_name.c_str());
            }
            const char* hint = !fm_clip_path.empty()
                                   ? TRW("A:Open X:Act Y:Paste B:Up", 35)
                                   : TRW("A:Open X:Act Y:NewDir B:Up", 35);
            g_ui.render_file_manager(g_fpga, fm_dir, fm_entries, fm_cursor, fm_scroll, clip, hint);
        } else if (screen == UiScreen::FileAction) {
            const bool has_item = (!fm_entries.empty() && fm_cursor >= 0 && fm_cursor < static_cast<int>(fm_entries.size()));
            g_ui.render_file_action(g_fpga,
                                    has_item ? fm_entries[fm_cursor].name : fm_dir,
                                    has_item ? fm_entries[fm_cursor].is_dir : true,
                                    fm_action_labels, fm_action_sel);
        } else if (screen == UiScreen::FileConfirm) {
            g_ui.render_confirm_dialog(g_fpga,
                                       fm_del_is_dir ? TRW("DELETE FOLDER?", 39) : TRW("DELETE FILE?", 39),
                                       fm_del_name,
                                       fm_del_is_dir ? TRW("All contents will be erased!", 39) : TRW("This cannot be undone.", 39),
                                       TRW("Delete", 17), fm_del_confirm_sel,
                                       /*is_danger=*/true, "", TRW("Cancel", 17));
        } else if (screen == UiScreen::Settings) {
            g_ui.render_settings_hub(g_fpga, settings_cat, build_settings_view(wifi_st));
        } else if (screen == UiScreen::SettingsCategory) {
            auto cat = static_cast<gamebub::ui::SettingsCategory>(settings_cat);
            g_ui.render_settings_category(g_fpga, cat, settings_items_for_category(cat),
                                          settings_sub_row, build_settings_view(wifi_st));
        } else if (screen == UiScreen::HudConfig) {
            g_ui.render_hud_config(g_fpga, g_perf_osd, hud_cfg_row);
        } else if (screen == UiScreen::GhDisplay) {
            gamebub::ui::GhDisplayView gv{};
            gv.temp_label   = gh_color_temp_label(g_gh_color_temp);
            gv.fix_label    = gh_color_fix_label(g_gh_color_fix);
            gv.fx_gb_label  = gh_fx_gb_label(g_gh_fx_gb);
            gv.fx_gba_label = gh_fx_gba_label(g_gh_fx_gba);
            gv.fpga_support = g_launcher ? g_launcher->gh_display_support() : -1;
            g_ui.render_gh_display(g_fpga, gv, gh_cfg_row);
        } else if (screen == UiScreen::BootScreenPicker) {
            const bool pcm_ok = g_launcher && g_launcher->is_pcm_boot_active();
            g_ui.render_boot_screen_picker(g_fpga, boot_picker_entries, boot_picker_row, g_boot_screen_id, pcm_ok);
        } else if (screen == UiScreen::RaSettings) {
            g_ui.render_ra_settings(g_fpga, build_ra_settings_view(), ra_settings_row);
        } else if (screen == UiScreen::ThemePicker) {
            g_ui.render_theme_picker(g_fpga, theme_picker_row, g_ui_theme);
        } else if (screen == UiScreen::LanguagePicker) {
            g_ui.render_language_picker(g_fpga, lang_picker_row, g_ui_lang);
        } else if (screen == UiScreen::PipBoyConfirm) {
            g_ui.render_confirm_dialog(g_fpga,
                                       TRW("PIP-BOY CRT (IN TESTING)", 39),
                                       TRW("Pip-Boy CRT is currently in testing;", 39),
                                       TRW("some features may not work properly.", 39),
                                       TRW("Enable", 17),
                                       pipboy_confirm_sel,
                                       /*is_danger=*/false,
                                       TRW("Switch themes if you hit any issues.", 39),
                                       TRW("Cancel", 17));
        } else if (screen == UiScreen::PipBoyOptions) {
            g_ui.render_pipboy_options(g_fpga, pipboy_opts_row, g_pipboy_color,
                                       g_pipboy_banner, g_pipboy_vault_num,
                                       g_crt_sound_mode != 2, g_pipboy_art_filter);
        } else if (screen == UiScreen::WifiScan) {
            g_ui.render_wifi_scan(g_fpga, wifi_nets, wifi_sel, TR(wifi_status));
        } else if (screen == UiScreen::TextOsk) {
            g_ui.render_osk(g_fpga, osk_title, osk_text, osk_row, osk_col, osk_shift, osk_submit_lbl,
                            /*mono_2bit=*/false, /*mask_input=*/(osk_mode == OskMode::RaPassword));
        } else if (screen == UiScreen::UsbMsc) {
            if (g_usb.is_usb_mounted()) {
                g_ui.render_message(g_fpga, TRW("USB SD CARD MOUNTED", 40), TRW("Eject drive on PC, then press B", 40));
            } else if (g_usb.is_usb_connected()) {
                g_ui.render_message(g_fpga, TRW("CONNECTING USB SD...", 40), TRW("PC detected, mounting... (B:Cancel)", 40));
            } else {
                g_ui.render_message(g_fpga, TRW("WAITING FOR PC (USB SD)", 40), TRW("Connect USB-C data cable  (B:Cancel)", 40));
            }
        } else if (screen == UiScreen::FlashGbx) {
            const bool is_gb = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
            g_ui.render_flashgbx(g_fpga, is_gb, g_flashgbx.is_cart_powered(),
                                 g_usb.is_flashgbx_usb_ready(),
                                 g_usb.is_flashgbx_connected(),
                                 g_flashgbx.tx_bytes(), g_flashgbx.rx_bytes());
        } else if (screen == UiScreen::FactoryResetChoice) {
            g_ui.render_factory_reset_choice(g_fpga, reset_choice);
        } else if (screen == UiScreen::FactoryResetPin) {
            g_ui.render_factory_reset_pin(g_fpga, reset_wipe_sd, reset_target_pin,
                                          reset_entered_pin, reset_pin_cursor, reset_pin_mismatch);
        } else if (screen == UiScreen::About) {
            g_ui.render_about(g_fpga, about_scroll, about_max_scroll);
        } else if (screen == UiScreen::DiagnosticsWarning) {
            g_ui.render_diagnostics_warning(g_fpga);
        } else if (screen == UiScreen::Diagnostics) {
            int bp = -1, bma = 0, cpu0 = -1, cpu1 = -1;
            float bv = 0.0f; bool fg_chg = false;
            g_fuel_gauge.read_status(bp, bv, fg_chg, &bma);
            float bt = g_batt_temp_c;
            uint16_t bfl = g_batt_flags;
            if (g_fuel_gauge.read_temp_and_flags(bt, bfl) == ESP_OK) {
                g_batt_temp_c = bt;
                g_batt_flags  = bfl;
            }
            const bool vbus_good = gamebub::hal::UsbDock::is_vbus_present();
            const bool bc = gamebub::hal::UsbDock::is_battery_charging() || (vbus_good && fg_chg);
            read_cpu_usage(cpu0, cpu1);

            std::string dock_status = TRW("Not docked", 28);
            if (dock_snap.dock.docked) {
                const char* fw = dock_snap.dock.firmware_version[0] ? dock_snap.dock.firmware_version : "?";
                if (dock_snap.mouse_count > 0 || dock_snap.keyboard_count > 0) {
                    dock_status = TRF("v%s (%lu pad%s%s)",
                                      fw, static_cast<unsigned long>(dock_snap.gamepad_count),
                                      dock_snap.mouse_count > 0 ? "+M" : "",
                                      dock_snap.keyboard_count > 0 ? "+KB" : "");
                } else {
                    dock_status = TRF("v%s (%lu pads)",
                                      fw, static_cast<unsigned long>(dock_snap.gamepad_count));
                }
            }
            std::string wifi_diag;
            if (wifi_st == gamebub::net::WifiState::Off) {
                wifi_diag = TRW("Radio OFF (0 mA)", 28);
            } else if (wifi_st == gamebub::net::WifiState::Active) {
                wifi_diag = g_wifi.ip_address();
            } else if (g_wifi.is_parked()) {
                wifi_diag = TRW("Idle / Parked (0 mA)", 28);
            } else {
                wifi_diag = TRW("Connecting...", 28);
            }
            g_ui.render_diagnostics(g_fpga,
                                    heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                                    heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                                    heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
                                    heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                                    cpu0, cpu1,
                                    bp, bv, bma, bc,
                                    static_cast<uint32_t>(esp_timer_get_time() / 1'000'000),
                                    wifi_diag,
                                    dock_status,
                                    g_usb.serial_string(),
                                    bt,
                                    bfl,
                                    g_usb.mode() == gamebub::hal::UsbMode::SerialJtag);
        } else if (screen == UiScreen::CoreSelect) {
            std::vector<std::string> names;
            names.reserve(cs_matches.size());
            for (const auto* c : cs_matches) names.push_back(c->name);
            g_ui.render_core_select(g_fpga, cs_rom_name, names, cs_sel);
        } else if (screen == UiScreen::LaunchCore) {
            std::vector<gamebub::ui::LaunchCoreViewItem> view;
            view.reserve(lc_items.size());
            for (const auto& it : lc_items) {
                view.push_back({it.name, it.author, it.badge, it.is_builtin});
            }
            g_ui.render_launch_core(g_fpga, view, lc_sel);
        } else if (screen == UiScreen::CoreSlotSetup && cslot_core) {
            std::vector<gamebub::ui::CoreSlotViewRow> rows;
            std::string first_missing;
            for (size_t fi : cslot_user_indices) {
                if (!cslot_core->files[fi].optional &&
                    (fi >= cslot_files.size() || cslot_files[fi].empty())) {
                    first_missing = cslot_core->files[fi].label;
                    break;
                }
            }
            const bool ready = first_missing.empty();
            const std::string banner = ready
                                           ? std::string(TRW("READY TO LAUNCH (START or A on Launch)", 40))
                                           : TRF("REQUIRED: Select %s", first_missing.c_str());
            rows.push_back({TRW("> Launch Core", 18),
                            ready ? TRW("[ READY ]", 21) : TRW("[ MISSING ]", 21),
                            true, false, !ready});
            for (size_t fi : cslot_user_indices) {
                const auto& slot = cslot_core->files[fi];
                const std::string& fp = (fi < cslot_files.size()) ? cslot_files[fi] : std::string{};
                std::string lbl = slot.optional ? slot.label : (slot.label + " *");
                std::string val;
                if (!fp.empty()) {
                    size_t sl = fp.find_last_of('/');
                    val = (sl != std::string::npos) ? fp.substr(sl + 1) : fp;
                } else {
                    val = slot.optional ? TRW("<None>", 21) : TRW("<Required>", 21);
                }
                rows.push_back({std::move(lbl), std::move(val), false, !slot.optional, !slot.optional && fp.empty()});
            }
            g_ui.render_core_slot_setup(g_fpga, cslot_core->name, banner, ready, rows, cslot_sel);
        } else if (screen == UiScreen::CoreFilePicker) {
            std::string disp_dir = cfp_dir;
            if (disp_dir.rfind("/sdcard", 0) == 0) {
                disp_dir = disp_dir.substr(7);
                if (disp_dir.empty()) disp_dir = "/";
            }
            g_ui.render_core_file_picker(g_fpga, cfp_label, disp_dir, cfp_exts_hint,
                                         cfp_entries, cfp_cursor, cfp_scroll);
        }
    };

    auto take_menu_screenshot = [&]() {
        if ((g_launcher && g_launcher->is_running()) ||
            screen == UiScreen::UsbMsc ||
            screen == UiScreen::FlashGbx ||
            screen == UiScreen::BatchScrape) {
            return;
        }
        bool& toast_redraw = g_power_dialog_open ? power_dialog_needs_redraw : needs_redraw;
        if (!g_sd.is_mounted()) {
            show_toast(TRW("Screenshot failed: no SD", 38), toast_redraw);
        } else {
            if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 72 * 1024 ||
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 40 * 1024) {
                g_scraper.disconnect_and_wait(1200);
                browser_sel_art_enqueued    = false;
                browser_sel_art_retry_at_us = 0;
            }
            std::string shot_path = make_screenshot_path();
            bool ok = false;
            if (g_ui.begin_screenshot(shot_path)) {
                render_current_screen(g_wifi.state(), false);
                ok = g_ui.end_screenshot();
            }
            show_toast(ok ? TRW("Screenshot saved!", 38) : TRW("Screenshot failed", 38), toast_redraw);
        }
    };

    auto build_fm_actions = [&]() {
        fm_actions.clear();
        fm_action_labels.clear();
        const bool has_item = (!fm_entries.empty() && fm_cursor >= 0 && fm_cursor < static_cast<int>(fm_entries.size()));
        if (has_item) {
            const auto& e = fm_entries[fm_cursor];
            if (e.is_dir) {
                fm_actions.push_back(FmAction::OpenFolder);
                fm_action_labels.push_back(TRW("Open Folder", 30));
            } else if (e.is_rom) {
                fm_actions.push_back(FmAction::PlayRom);
                fm_action_labels.push_back(TRW("Play ROM", 30));
            }
            fm_actions.push_back(FmAction::Rename);
            fm_action_labels.push_back(TRW("Rename...", 30));
            fm_actions.push_back(FmAction::MoveCut);
            fm_action_labels.push_back(TRW("Move (Cut)", 30));
            if (!e.is_dir) {
                fm_actions.push_back(FmAction::Copy);
                fm_action_labels.push_back(TRW("Copy", 30));
            }
            fm_actions.push_back(FmAction::Delete);
            fm_action_labels.push_back(TRW("Delete...", 30));
        }
        fm_actions.push_back(FmAction::NewFolder);
        fm_action_labels.push_back(TRW("New Folder...", 30));
        if (!fm_clip_path.empty()) {
            fm_actions.push_back(FmAction::PasteHere);
            fm_action_labels.push_back(fm_clip_is_move ? TRW("Paste Here (Move)", 30) : TRW("Paste Here (Copy)", 30));
            fm_actions.push_back(FmAction::ClearClipboard);
            fm_action_labels.push_back(TRW("Clear Clipboard", 30));
        }
        fm_action_sel = 0;
    };

    auto execute_fm_paste = [&]() {
        if (fm_clip_path.empty() || fm_clip_name.empty()) return;
        std::string dst = fm_dir + "/" + fm_clip_name;
        if (dst == fm_clip_path) {
            fm_clip_path.clear();
            fm_clip_name.clear();
            show_toast(TRW("Already in this folder", 38), needs_redraw);
            return;
        }
        if (fm_clip_is_dir && dst.rfind(fm_clip_path + "/", 0) == 0) {
            show_toast(TRW("Cannot move folder into self", 38), needs_redraw);
            return;
        }
        if (file_exists(dst.c_str()) || dir_exists(dst.c_str())) {
            show_toast(TRW("Target name already exists", 38), needs_redraw);
            return;
        }
        bool ok = false;
        const bool was_move = fm_clip_is_move;
        const std::string src_path = fm_clip_path;
        if (was_move) {
            if (fm_clip_is_dir) g_index.invalidate_prefix(src_path);
            else                g_index.close_index_file();
            ok = (std::rename(src_path.c_str(), dst.c_str()) == 0);
        } else {
            g_ui.render_message(g_fpga, TRW("COPYING FILE...", 40), fm_clip_name);
            ok = copy_file_chunked(src_path, dst);
        }
        if (ok) {
            g_index.invalidate_dir(fm_dir);
            if (was_move) {
                const size_t sl = src_path.find_last_of('/');
                if (sl != std::string::npos && sl > 0) {
                    g_index.invalidate_dir(src_path.substr(0, sl));
                }
                fm_clip_path.clear();
                fm_clip_name.clear();
            }
            if (src_path == "/sdcard/.gbhidden" || dst == "/sdcard/.gbhidden") {
                g_index.reload_hidden_list();
                g_index.invalidate_all_dirs();
            }
            rom_index_dirty = true;
            load_file_manager_dir(fm_dir, fm_entries);
            show_toast(was_move ? TRW("Moved!", 38) : TRW("Copied!", 38), needs_redraw);
        } else {
            show_toast(TRW("Paste failed", 38), needs_redraw);
        }
    };

    UiScreen prev_screen = screen;
    auto shrink_clear = [](auto& v) {
        if (v.capacity() > 0) {
            v.clear();
            v.shrink_to_fit();
        }
    };

    if (try_auto_boot_cart && g_launcher) {
        g_usb.poll_vbus_undock();
        const auto init_act = g_usb.consume_pending_actions();
        if (init_act.dock_changed) {
            g_launcher->set_dock_state(init_act.now_docked, g_dock_use_builtin);
        }
        const bool is_gb = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
        g_usb.get_snapshot(dock_snap);
        const auto cur_in = g_input.poll(g_fpga, &dock_snap);
        const UiScreen ret_scr = g_ui_classic ? UiScreen::Browser : UiScreen::Home;
        ESP_LOGI(TAG, "Auto-Boot Cart: direct physical launch (%s slot)", is_gb ? "GB/GBC" : "GBA");
        if (!launch_cart_unified(is_gb, nullptr, cur_in, ret_scr, /*silent_if_empty=*/true)) {
            ESP_LOGI(TAG, "Auto-Boot Cart: slot empty; falling back to GemOS boot");
            set_crash_crumb("boot_splash");
            run_boot_splash();
            open_rom_dir(cur_dir);
            rom_index_dirty = false;
            needs_redraw = true;
        }
    }

    while (true) {
        if (screen != prev_screen) {
            prev_screen = screen;
            const bool in_fm = (screen == UiScreen::FileManager || screen == UiScreen::FileAction ||
                                screen == UiScreen::FileConfirm || screen == UiScreen::TextOsk);
            if (!in_fm) {
                shrink_clear(fm_entries);
                shrink_clear(fm_actions);
                shrink_clear(fm_action_labels);
            }
            const bool in_rom_opt = (screen == UiScreen::RomOptions || screen == UiScreen::RomCheats ||
                                     screen == UiScreen::CheatSourceSelect || screen == UiScreen::TextOsk);
            if (!in_rom_opt) {
                shrink_clear(rom_opt_rows);
                shrink_clear(rom_opt_actions);
                shrink_clear(rom_opt_ext_matches);
                shrink_clear(rom_cheat_rows);
                shrink_clear(cheat_src_candidates);
                shrink_clear(cheat_src_rows);
                rom_cheats_engine.clear();
            }
            const bool in_core_launch = (screen == UiScreen::LaunchCore || screen == UiScreen::CoreSlotSetup ||
                                         screen == UiScreen::CoreFilePicker);
            if (!in_core_launch) {
                shrink_clear(lc_items);
                shrink_clear(cslot_files);
                shrink_clear(cslot_user_indices);
                shrink_clear(cfp_entries);
                shrink_clear(cfp_exts);
            }
            if (screen != UiScreen::CoreSelect) {
                shrink_clear(cs_matches);
            }
            if (screen != UiScreen::WifiScan && screen != UiScreen::TextOsk) {
                shrink_clear(wifi_nets);
            }
            if (!g_launcher || !g_launcher->is_running()) {
                shrink_clear(ingame_disc_list);
                shrink_clear(ingame_ra_items);
                ingame_ra_items_gen = 0;
            } else if (!g_ingame_menu || ingame_page != InGamePage::Achievements) {
                shrink_clear(ingame_ra_items);
                ingame_ra_items_gen = 0;
            }
        }

        // 1. Poll physical VBUS undock + pending USB Dock/PC tool commands (runs even while sleeping)
        if (screen != UiScreen::FlashGbx) {
            g_usb.poll_vbus_undock();
        }
        auto usb_act = g_usb.consume_pending_actions();
        g_usb.get_snapshot(dock_snap);

        if (usb_act.request_reboot || usb_act.request_reboot_dfu) {
            clean_reboot(usb_act.request_reboot_dfu);
        }
        if (usb_act.request_enable_debug) {
            g_usb.set_mode(gamebub::hal::UsbMode::SerialJtag);
        }
        if (usb_act.has_lcd_debug) {
            g_lcd.write_cmd(usb_act.lcd_debug_cmd,
                            {usb_act.lcd_debug_params, usb_act.lcd_debug_param_len});
        }
        if (usb_act.dock_changed) {
            last_input_us = esp_timer_get_time();
            restore_if_dimmed();
            g_wifi.clear_auto_wake_cooldown();
            const bool was_external = (g_launcher && g_launcher->is_external_display());
            if (g_launcher) {
                g_launcher->set_dock_state(usb_act.now_docked, g_dock_use_builtin);
                if (g_launcher->is_running()) {
                    g_input.sync_fpga(g_fpga, dock_snap);
                    g_input.sync_dock_hid(g_fpga, g_usb, dock_snap, g_launcher->active_external_core_id(),
                                          !g_ingame_menu && !g_power_dialog_open && !g_sleeping);
                }
            }
            const bool now_external = (g_launcher && g_launcher->is_external_display());
            if (g_sleeping) {
                if (!was_external && !now_external) {
                    exit_sleep(needs_redraw);
                    if (g_launcher && g_launcher->is_running() && g_ingame_menu) {
                        ingame_needs_redraw = true;
                    }
                } else {
                    const bool pipboy_wake = !(g_launcher && g_launcher->is_running()) &&
                                             (g_ui.theme() == gamebub::ui::UiTheme::PipBoy);
                    if (!now_external) {
                        if (pipboy_wake) {
                            g_ui.render_crt_standby_blank(g_fpga, /*show_standby_hint=*/false);
                        }
                        g_backlight.set_brightness(g_user_brightness);
                        g_backlight.set_enabled(true);
                    }
                    if (g_launcher && g_launcher->is_running() && !g_ingame_menu && !g_power_dialog_open) {
                        ra_toast_active  = false;
                        ra_toast_pending = false;
                        ra_ind_visible   = false;
                        g_ui.reset_ingame_overlays();
                        g_launcher->resume_game();
                        g_dac.set_power_down(0, false);
                        sync_perf_hud_state();
                    } else if (g_launcher && g_launcher->is_running() && g_ingame_menu) {
                        ingame_needs_redraw = true;
                    } else {
                        g_sleeping = false;
                        if (pipboy_wake) {
                            play_crt_wake_with_audio();
                        } else {
                            sync_crt_menu_audio();
                        }
                        needs_redraw = true;
                    }
                    g_sleeping = false;
                }
            }
            if (g_power_dialog_open) {
                power_dialog_needs_redraw = true;
            } else if (!(g_launcher && g_launcher->is_running())) {
                const char* msg = usb_act.now_docked
                                      ? (g_dock_use_builtin ? TRW("Docked (Built-in LCD)", 38) : TRW("Docked (HDMI TV)", 38))
                                      : TRW("Undocked", 38);
                show_toast(msg, needs_redraw);
            } else if (g_ingame_menu) {
                ingame_needs_redraw = true;
            }
        }
        if (usb_act.gamepad_toast_valid) {
            last_input_us = esp_timer_get_time();
            restore_if_dimmed();
            if (!(g_launcher && g_launcher->is_running())) {
                show_toast(TR(usb_act.gamepad_toast), needs_redraw);
                if (g_power_dialog_open) power_dialog_needs_redraw = true;
            }
        }
        if (usb_act.request_screenshot && !g_sleeping) {
            take_menu_screenshot();
        }

        // Helper to cleanly close the floating Power Menu and restore gameplay or underlying menu
        auto dismiss_power_dialog = [&]() {
            const bool was_running = (g_launcher && g_launcher->is_running());
            const bool should_resume = power_dialog_paused_game && was_running && !g_ingame_menu;
            g_power_dialog_open       = false;
            power_dialog_paused_game  = false;
            power_dialog_needs_redraw = false;

            // Wait briefly for confirm/cancel buttons to release so they don't leak into the game/menu
            const int64_t rel_t0 = esp_timer_get_time();
            while ((esp_timer_get_time() - rel_t0) < 350'000) {
                g_usb.get_snapshot(dock_snap);
                auto tmp = g_input.poll(g_fpga, &dock_snap);
                if (!tmp.a && !tmp.b && !tmp.home) break;
                vTaskDelay(pdMS_TO_TICKS(10));
            }

            if (should_resume) {
                g_osd_visible    = false;
                g_osd_is_bri     = false;
                ra_toast_active  = false;
                ra_toast_pending = false;
                ra_ind_visible   = false;
                g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                g_ui.reset_ingame_overlays();
                g_usb.get_snapshot(dock_snap);
                g_input.sync_dock_hid(g_fpga, g_usb, dock_snap, g_launcher->active_external_core_id(), /*has_focus=*/false);
                g_launcher->resume_game();
                g_dac.set_power_down(0, false);
                last_cheat_tick_us = 0;
                sync_perf_hud_state();
                g_ui.release_strip();
            } else if (was_running && g_ingame_menu) {
                ingame_needs_redraw = true;
            } else {
                needs_redraw = true;
            }
            g_usb.get_snapshot(dock_snap);
            prev            = g_input.poll(g_fpga, &dock_snap);
            prev_phys_home  = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
            prev_dock_home  = dock_home_now(dock_snap);
            home_combo_used = prev_phys_home; // Suppress HOME release trigger if held across dismissal
            last_input_us   = esp_timer_get_time();
        };

        // 2. Power button: wake when asleep, otherwise toggle the floating Retro Synthwave Power Menu
        //    (disabled during FlashGBX, USB Mass Storage, or Batch Scrape to protect active transfers)
        const int64_t pwr_t_us = esp_timer_get_time();
        const bool pwr_now     = (gpio_get_level(gamebub::rev4::PIN_BTN_POWER) == 0);
        if (!pwr_now && pwr_released_since_us == 0) {
            pwr_released_since_us = pwr_t_us;
        }
        const bool pwr_edge = pwr_now && !prev_pwr &&
                              pwr_released_since_us != 0 &&
                              (pwr_t_us - pwr_released_since_us >= 40'000) &&
                              (pwr_t_us >= pwr_cooldown_until_us);
        if (pwr_now) {
            pwr_released_since_us = 0;
        }
        if (pwr_edge &&
            screen != UiScreen::FlashGbx &&
            screen != UiScreen::UsbMsc &&
            screen != UiScreen::BatchScrape) {
            if (g_sleeping) {
                exit_sleep(needs_redraw);
                if (g_launcher && g_launcher->is_running()) {
                    if (g_ingame_menu) {
                        ingame_needs_redraw = true;
                    } else {
                        ra_toast_active  = false;
                        ra_toast_pending = false;
                        ra_ind_visible   = false;
                        g_ui.reset_ingame_overlays();
                        sync_perf_hud_state();
                    }
                }
                g_usb.get_snapshot(dock_snap);
                prev                  = g_input.poll(g_fpga, &dock_snap);
                prev_phys_home        = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                prev_dock_home        = dock_home_now(dock_snap);
                home_combo_used       = prev_phys_home;
                last_cheat_tick_us    = 0;
                last_input_us         = esp_timer_get_time();
                pwr_cooldown_until_us = last_input_us + 250'000;
                prev_pwr              = pwr_now;
                continue;
            } else if (g_power_dialog_open) {
                dismiss_power_dialog();
                pwr_cooldown_until_us = esp_timer_get_time() + 200'000;
                prev_pwr              = pwr_now;
                continue;
            } else {
                last_input_us = pwr_t_us;
                restore_if_dimmed();
                g_osd_visible = false;
                g_osd_is_bri  = false;
                g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
                    g_dac.set_power_down(0, true);
                    g_launcher->set_vblank_irq_enabled(false);
                    g_launcher->pause_game(/*darken_video=*/true);
                    g_input.sync_dock_hid(g_fpga, g_usb, dock_snap, g_launcher->active_external_core_id(), /*has_focus=*/false);
                    if (g_launcher->has_save_on_pause_slots()) {
                        g_launcher->persist_pause_saves();
                    }
                    power_dialog_paused_game = true;
                } else {
                    power_dialog_paused_game = false;
                }
                g_power_dialog_open       = true;
                power_dialog_sel          = 0;
                power_dialog_needs_redraw = true;
                prev                      = g_input.poll(g_fpga, &dock_snap);
                pwr_cooldown_until_us     = esp_timer_get_time() + 200'000;
                prev_pwr                  = pwr_now;
                continue;
            }
        }
        prev_pwr = pwr_now;

        if (g_sleeping) {
            poll_battery_if_due(last_batt_us, screen, needs_redraw);
            // PIN_BTN_POWER NEGEDGE ISR and USB dock events wake ulTaskNotifyTake instantaneously
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }

        // Apply SNTP->PCF8563 RTC write on Core 1 so all I2C0 access stays single-threaded
        if (g_sntp_rtc_dirty.exchange(false)) {
            g_rtc.write_unix_time(static_cast<time_t>(g_sntp_pending_ts.load()));
        }

        const int64_t now_us = esp_timer_get_time();

        if (screen != UiScreen::FlashGbx && (now_us - last_hp_poll_us) >= 500'000) {
            last_hp_poll_us = now_us;
            update_audio_routing(false);
        }

        // Auto-hide Volume / Brightness OSD after timeout
        if (g_osd_visible && now_us >= g_osd_until_us) {
            g_osd_visible = false;
            const bool was_bri = g_osd_is_bri;
            g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
            if (g_power_dialog_open) {
                power_dialog_needs_redraw = true;
            } else if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
                if (was_bri) {
                    g_ui.render_brightness_osd_ingame(g_fpga, g_user_brightness, true);
                } else {
                    g_ui.render_volume_osd_ingame(g_fpga, 0, false, true);
                }
                g_ui.release_strip();
                if (g_perf_osd.enabled) hud_force_redraw = true;
            } else {
                needs_redraw = true;
            }
        }

        // Auto-hide Toast notification after timeout
        if (g_toast_visible && now_us >= g_toast_until_us) {
            g_toast_visible = false;
            g_ui.set_toast(false);
            if (g_power_dialog_open) {
                power_dialog_needs_redraw = true;
            } else if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
                g_ui.render_toast_ingame(g_fpga, true);
                g_ui.release_strip();
                if (g_perf_osd.enabled) hud_force_redraw = true;
            } else {
                needs_redraw = true;
            }
        }

        // Inactivity Auto-Dim (only on built-in LCD, never while using HDMI TV output)
        {
            const int64_t dim_timeout = auto_dim_timeout_us(g_auto_dim_mode);
            const bool external_disp  = (g_launcher && g_launcher->is_external_display());
            if (!external_disp && dim_timeout > 0 && !g_screen_dimmed &&
                screen != UiScreen::BatchScrape &&
                screen != UiScreen::FlashGbx &&
                (now_us - last_input_us >= dim_timeout)) {
                g_screen_dimmed = true;
                g_backlight.set_brightness(std::min(0.10f, g_user_brightness));
                sync_crt_menu_audio();
            }
        }

        // Floating Power Menu modal (works uniformly over any OS screen, running game, or Home menu)
        if (g_power_dialog_open) {
            const bool in_game = (g_launcher && g_launcher->is_running());
            bool batt_redrew = false;
            poll_battery_if_due(last_batt_us, screen, batt_redrew);
            if (batt_redrew) power_dialog_needs_redraw = true;

            if (now_us - last_wifi_park_poll_us >= 1'000'000) {
                last_wifi_park_poll_us = now_us;
                g_wifi.poll_idle_park();
            }

            if (in_game && g_launcher->has_on_demand_files()) {
                // Keep servicing any in-flight on-demand core file requests (e.g. IDE flush) while paused
                g_launcher->poll_core_requests();
            }

            if (power_dialog_needs_redraw) {
                power_dialog_needs_redraw = false;
                g_ui.render_power_dialog(g_fpga, power_dialog_sel, in_game,
                                         g_batt_pct, g_batt_charging, /*over_ingame_menu=*/g_ingame_menu);
            }

            if (!in_game && gpio_get_level(gamebub::rev4::PIN_IRQ) == 0) {
                g_fpga.write_u32(gamebub::rev4::reg::CTRL_IRQ_PENDING, gamebub::rev4::reg::irq::BUTTON);
            }
            auto cur = g_input.poll(g_fpga, &dock_snap);
            auto edge = [](bool now, bool was) { return now && !was; };
            if (cur.merged_mask != prev.merged_mask) {
                last_input_us = now_us;
                restore_if_dimmed();
            }

            // Prompts the user to sync or skip GB/GBC physical cartridge shadow SRAM before Reboot/Power Off
            auto confirm_and_exit_shadow_cart = [&](bool is_reboot, bool& out_loaded_boot_menu) __attribute__((noinline)) -> bool {
                out_loaded_boot_menu = false;
                if (!in_game || !g_launcher->is_gb_cart_shadow() || !g_launcher->has_save_file()) {
                    return true;
                }
                if (g_launcher->is_gb_in_bios_window()) {
                    g_launcher->exit_game(/*sync_gb_cart=*/false, /*skip_save_read=*/true, {}, /*reload_boot_menu=*/false);
                    return true;
                }

                // Wait briefly for A release before showing confirmation prompt
                const int64_t rel_t0 = esp_timer_get_time();
                while ((esp_timer_get_time() - rel_t0) < 250'000) {
                    g_usb.get_snapshot(dock_snap);
                    auto s = g_input.poll(g_fpga, &dock_snap);
                    if (!s.a && !s.b) break;
                    vTaskDelay(pdMS_TO_TICKS(10));
                }

                std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> crows;
                crows.push_back({TRW("Save & Sync to Cart", 21), TRW("Write Save", 12), false, true});
                crows.push_back({is_reboot ? TRW("Skip Sync & Reboot", 21) : TRW("Skip Sync & Power Off", 21), TRW("Skip Write", 12), false, false});
                crows.push_back({TRW("Cancel", 21), TRW("Back", 12), false, false});

                int csel = 0;
                bool cdirty = true;
                g_usb.get_snapshot(dock_snap);
                auto cprev = g_input.poll(g_fpga, &dock_snap);
                int choice = 2;
                while (true) {
                    if (cdirty) {
                        cdirty = false;
                        g_ui.render_ingame_menu(
                            g_fpga,
                            is_reboot ? TRW("REBOOT: CART SAVE SYNC", 29) : TRW("POWER OFF: CART SAVE SYNC", 29),
                            crows, csel,
                            TRW("Write save changes back to cart?", 35),
                            TRW("A:Confirm  B:Cancel", 35));
                    }
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
                    g_usb.get_snapshot(dock_snap);
                    auto cs = g_input.poll(g_fpga, &dock_snap);
                    if (cs.down && !cprev.down) {
                        csel = (csel + 1) % 3;
                        cdirty = true;
                    } else if (cs.up && !cprev.up) {
                        csel = (csel + 2) % 3;
                        cdirty = true;
                    } else if (cs.b && !cprev.b) {
                        choice = 2;
                        break;
                    } else if (cs.a && !cprev.a) {
                        choice = csel;
                        break;
                    }
                    cprev = cs;
                }

                if (choice == 2) {
                    g_usb.get_snapshot(dock_snap);
                    prev = g_input.poll(g_fpga, &dock_snap);
                    power_dialog_needs_redraw = true;
                    return false;
                }

                const bool want_sync = (choice == 0);
                std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> erows;
                erows.push_back({want_sync ? TRW("Preparing cartridge save sync...", 34) : TRW("Saving SD backup...", 34), "", false, true});
                g_ui.render_ingame_menu(g_fpga,
                                        want_sync ? TRW("READING SAVE DATA...", 29) : TRW("SAVING & EXITING...", 29),
                                        erows, 0, "", TRW("Do not power off", 35));

                g_launcher->exit_game(want_sync, /*skip_save_read=*/false,
                                      [&](const char* t, const char* s) {
                                          g_ui.render_message(g_fpga, t ? TR(t) : TRW("WORKING...", 40), s ? TR(s) : "");
                                      },
                                      /*reload_boot_menu=*/want_sync);
                out_loaded_boot_menu = want_sync;

                if (want_sync && g_launcher->last_cart_sync_status() == gamebub::core::CartSyncStatus::Failed) {
                    // Abort shutdown until the user either succeeds on retry or explicitly chooses to keep SD backup
                    auto poll_btn = [&]() -> gamebub::hal::InputState {
                        g_usb.get_snapshot(dock_snap);
                        return g_input.poll(g_fpga, &dock_snap);
                    };
                    while (true) {
                        bool retry_sel = true;
                        bool want_retry = false;
                        auto prev_d = poll_btn();
                        bool dlg_dirty = true;
                        const std::string err_line = g_launcher->last_cart_sync_error().empty()
                                                         ? std::string(TRW("SRAM write-back failed", 39))
                                                         : TR(g_launcher->last_cart_sync_error());
                        while (true) {
                            if (dlg_dirty) {
                                g_ui.render_confirm_dialog(
                                    g_fpga,
                                    TRW("CARTRIDGE SAVE SYNC FAILED", 39),
                                    err_line,
                                    TRW("Your save is safely backed up on SD.", 39),
                                    TRW("Retry Sync", 17),
                                    retry_sel,
                                    /*is_danger=*/true,
                                    TRW("Reseat cartridge and retry sync?", 39),
                                    TRW("Keep SD (Menu)", 17));
                                dlg_dirty = false;
                            }
                            vTaskDelay(pdMS_TO_TICKS(16));
                            auto s = poll_btn();
                            if ((s.left && !prev_d.left) || (s.right && !prev_d.right)) {
                                retry_sel = !retry_sel;
                                dlg_dirty = true;
                            } else if (s.b && !prev_d.b) {
                                want_retry = false;
                                break;
                            } else if (s.a && !prev_d.a) {
                                want_retry = retry_sel;
                                break;
                            }
                            prev_d = s;
                        }
                        if (!want_retry) {
                            g_launcher->clear_pending_shadow_sync();
                            g_power_dialog_open       = false;
                            power_dialog_paused_game  = false;
                            power_dialog_needs_redraw = false;
                            g_ingame_menu             = false;
                            ingame_page               = InGamePage::Main;
                            ig_rows_dirty             = true;
                            g_input.clear_core_runtime_info();
                            cached_cart_probe.shadow_ready = false;
                            sync_crt_menu_audio();
                            restore_return_screen_after_game();
                            show_toast(TRW("Backup kept in .gemos/cart_saves", 38), needs_redraw);
                            g_usb.get_snapshot(dock_snap);
                            prev            = g_input.poll(g_fpga, &dock_snap);
                            prev.a          = true;
                            prev_phys_home  = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                            prev_dock_home  = dock_home_now(dock_snap);
                            home_combo_used = prev_phys_home;
                            return false;
                        }
                        g_ui.render_message(g_fpga, TRW("RETRYING CART SYNC...", 40), TRW("Do not remove cartridge", 40));
                        std::string rerr;
                        if (g_launcher->retry_shadow_save_sync(rerr)) {
                            g_ui.render_message(g_fpga, TRW("SAVE SYNCED TO CART!", 40), TRW("Continuing...", 40));
                            vTaskDelay(pdMS_TO_TICKS(400));
                            break;
                        }
                    }
                }
                return true;
            };

            if (edge(cur.vol_up, prev.vol_up)) {
                if (cur.home) adjust_brightness(+5, power_dialog_needs_redraw);
                else          adjust_volume(+5, power_dialog_needs_redraw);
            } else if (edge(cur.vol_down, prev.vol_down)) {
                if (cur.home) adjust_brightness(-5, power_dialog_needs_redraw);
                else          adjust_volume(-5, power_dialog_needs_redraw);
            }

            if (edge(cur.down, prev.down)) {
                if (!in_game) trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_NAV_TICK);
                power_dialog_sel = (power_dialog_sel + 1) % 4;
                power_dialog_needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                if (!in_game) trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_NAV_TICK);
                power_dialog_sel = (power_dialog_sel + 3) % 4;
                power_dialog_needs_redraw = true;
            } else if (edge(cur.b, prev.b) ||
                       (power_dialog_sel == 3 && edge(cur.a, prev.a))) {
                if (!in_game) trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_BACK);
                dismiss_power_dialog();
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                continue;
            } else if (edge(cur.a, prev.a)) {
                if (power_dialog_sel == 0) {
                    // Sleep Mode
                    const bool was_paused     = power_dialog_paused_game;
                    g_power_dialog_open       = false;
                    power_dialog_paused_game  = false;
                    power_dialog_needs_redraw = false;
                    if (in_game && g_launcher->is_external_display()) {
                        std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> srows;
                        srows.push_back({TRW("Press POWER to wake", 34), "", false, false});
                        g_ui.render_ingame_menu(g_fpga, TRW("SLEEP MODE", 29), srows, 0, "", TRW("Standby active", 35));
                    }
                    enter_sleep(dock_snap, /*already_paused=*/was_paused);
                    pwr_cooldown_until_us = esp_timer_get_time() + 250'000;
                    prev = cur;
                    continue;
                } else if (power_dialog_sel == 1) {
                    // Reboot System
                    if (!in_game) trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
                    bool boot_loaded = false;
                    if (!confirm_and_exit_shadow_cart(/*is_reboot=*/true, boot_loaded)) {
                        continue;
                    }
                    g_power_dialog_open = false;
                    if (g_launcher && g_launcher->is_running()) {
                        std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> rrows;
                        rrows.push_back({TRW("Flushing saves & restarting...", 34), "", false, false});
                        g_ui.render_ingame_menu(g_fpga, TRW("REBOOTING...", 29), rrows, 0, "", TRW("Do not power off", 35));
                    } else if (!in_game || boot_loaded) {
                        g_ui.render_message(g_fpga, TRW("REBOOTING...", 40), TRW("Please wait", 40));
                    }
                    vTaskDelay(pdMS_TO_TICKS(150));
                    clean_reboot(false);
                } else if (power_dialog_sel == 2) {
                    // Power Off
                    bool boot_loaded = false;
                    if (!confirm_and_exit_shadow_cart(/*is_reboot=*/false, boot_loaded)) {
                        continue;
                    }
                    g_power_dialog_open = false;
                    if (g_launcher && g_launcher->is_running()) {
                        std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> prows;
                        prows.push_back({TRW("Flushing saves & shutting down...", 34), "", false, false});
                        g_ui.render_ingame_menu(g_fpga, TRW("POWERING OFF...", 29), prows, 0, "", TRW("Do not unplug", 35));
                    } else if (!in_game || boot_loaded) {
                        g_ui.render_message(g_fpga, TRW("POWERING OFF...", 40), TRW("Goodbye", 40));
                    }
                    vTaskDelay(pdMS_TO_TICKS(250));
                    clean_power_off();
                }
            } else if (!in_game && (edge(cur.select, prev.select) || edge(cur.capture, prev.capture))) {
                take_menu_screenshot();
            }

            if (!in_game && !g_screen_dimmed && !g_sleeping && !power_dialog_needs_redraw) {
                const int64_t pd_now_us = esp_timer_get_time();
                if (pd_now_us - last_input_us >= 200'000 && g_ui.advance_crt_scanline(pd_now_us)) {
                    g_ui.arm_crt_sweep_dirty_band();
                    g_ui.render_power_dialog(g_fpga, power_dialog_sel, /*in_game=*/false,
                                             g_batt_pct, g_batt_charging);
                }
            }

            prev = cur;
            const int64_t pd_end_us = esp_timer_get_time();
            const bool pd_crt = (!in_game && !g_screen_dimmed && !g_sleeping &&
                                 (pd_end_us - last_input_us >= 200'000) && g_ui.is_crt_sweep_active());
            uint32_t pd_wait_ms = (pd_end_us - last_input_us < 1'500'000) ? 16u
                                : ((pd_end_us - last_input_us >= 3'000'000) ? 100u : 25u);
            if (pd_crt) {
                pd_wait_ms = std::min(pd_wait_ms, g_ui.next_anim_wait_ms(pd_end_us, /*allow_crt_sweep=*/true));
            }
            if (g_input.has_pending_debounce()) {
                pd_wait_ms = std::min<uint32_t>(pd_wait_ms, 8u);
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(pd_wait_ms));
            continue;
        }

        // When a game is running on the FPGA, handle active gameplay and the in-game Home menu overlay
        if (g_launcher && g_launcher->is_running()) {
            poll_battery_if_due(last_batt_us, screen, needs_redraw);
            g_ingame_cheats_page_open = (g_ingame_menu && ingame_page == InGamePage::Cheats);
            g_ra.poll_responses();
            if (!ingame_ra_items.empty() && ingame_ra_items_gen != g_ra.game_generation()) {
                shrink_clear_vec(ingame_ra_items);
                ingame_ra_items_gen = 0;
            }
            if (now_us - last_wifi_park_poll_us >= 1'000'000) {
                last_wifi_park_poll_us = now_us;
                const bool ra_active_net = ra_wants_network() && g_ra.needs_live_network();
                if (!g_ingame_menu) {
                    if (ra_active_net) {
                        // Wi-Fi needed right now (unlock upload / offline flush / 4s grace): keep alive
                        g_wifi.poll_idle_park(/*allow_park=*/false);
                    } else if (g_wifi.is_radio_awake()) {
                        // RA runs locally while parked — reclaim ra_http stack (+10 KiB) & Wi-Fi (+45 KiB, 0 mA)!
                        g_ra.release_idle_worker();
                        g_wifi.park_now();
                    }
                } else {
                    // Auto-park after 20s idle if user leaves an in-game cheat picker/OSK open (unless RA is transferring)
                    g_wifi.poll_idle_park(/*allow_park=*/!ra_active_net);
                }
            }

            if (!g_ingame_menu) {
                // Push docked USB/BT controller inputs (and optional custom-dock mouse/keyboard HID) to FPGA
                g_input.sync_fpga(g_fpga, dock_snap);
                g_input.sync_dock_hid(g_fpga, g_usb, dock_snap, g_launcher->active_external_core_id(), /*has_focus=*/true);

                // Service FPGA on-demand file I/O, button activity IRQ & optional VBlank FPS IRQ
                bool btn_irq = false;
                uint32_t vb_cnt = 0;
                const bool more_core_req = g_launcher->poll_core_requests(&btn_irq, &vb_cnt);
                hud_vblank_frames += vb_cnt;

                // Gate IMU polling at ~60 Hz so high-rate USB gamepad wakeups don't spam I2C
                if (now_us - last_imu_us >= 16'000) {
                    last_imu_us = now_us;
                    g_launcher->poll_imu();
                }

                // Tick active live RAM cheats (GBA EWRAM / Cart SRAM / SNES WRAM) at ~60 Hz
                if (g_launcher->cheats().has_active_live_ram() && (now_us - last_cheat_tick_us >= 16'000)) {
                    last_cheat_tick_us = now_us;
                    int32_t gba_keyinput = -1;
                    if (g_launcher->cheats().needs_live_keypad()) {
                        auto merged = g_input.poll(g_fpga, &dock_snap);
                        uint16_t pressed = 0;
                        if (merged.a)      pressed |= (1u << 0);
                        if (merged.b)      pressed |= (1u << 1);
                        if (merged.select) pressed |= (1u << 2);
                        if (merged.start)  pressed |= (1u << 3);
                        if (merged.right)  pressed |= (1u << 4);
                        if (merged.left)   pressed |= (1u << 5);
                        if (merged.up)     pressed |= (1u << 6);
                        if (merged.down)   pressed |= (1u << 7);
                        if (merged.r1)     pressed |= (1u << 8);
                        if (merged.l1)     pressed |= (1u << 9);
                        gba_keyinput = static_cast<int32_t>((~pressed) & 0x03FFu);
                    }
                    g_launcher->tick_live_cheats(gba_keyinput);
                }

                // RetroAchievements softcore per-frame evaluation, heartbeat & live non-blocking overlays
                if (g_ra.is_session_active()) {
                    const bool ra_due = (vb_cnt > 0 && (now_us - last_ra_frame_us >= 14'000)) ||
                                        (now_us - last_ra_frame_us >= 16'667);
                    if (ra_due) {
                        last_ra_frame_us = now_us;
                        g_ra.do_frame();
                    }
                    if (now_us - last_ra_idle_us >= 1'000'000) {
                        last_ra_idle_us = now_us;
                        g_ra.idle();
                    }

                    // Toast banner lifecycle (top or bottom edge, 2-bit monochrome safe)
                    const int64_t toast_now_us = esp_timer_get_time();
                    if (ra_toast_active && toast_now_us >= ra_toast_until_us) {
                        g_ui.clear_ra_toast_ingame(g_fpga);
                        ra_toast_active = false;
                        if (g_perf_osd.enabled) hud_force_redraw = true;
                        g_ui.release_strip();
                    }
                    if (!ra_toast_active && !ra_toast_pending && g_ra.pop_toast(ra_active_toast)) {
                        ra_toast_pending = true;
                    }
                    if (!ra_toast_active && ra_toast_pending) {
                        if (g_ui.render_ra_toast_ingame(g_fpga, ra_active_toast, g_ra.config().toast_pos)) {
                            g_ui.release_strip();
                            ra_toast_pending  = false;
                            ra_toast_active   = true;
                            ra_toast_until_us = esp_timer_get_time() +
                                                static_cast<int64_t>(ra_active_toast.duration_ms) * 1000LL;
                        }
                    }

                    // Measured progress / challenge pill indicator
                    const auto& rp = g_ra.progress_state();
                    const auto& rc = g_ra.challenge_state();
                    const bool want_ind = g_ra.config().progress_hud && !ra_toast_active && (rp.visible || rc.visible);
                    if (want_ind) {
                        const bool is_chal    = !rp.visible && rc.visible;
                        const uint32_t ach_id = rp.visible ? rp.achievement_id : rc.achievement_id;
                        const std::string& ptxt = rp.visible ? rp.progress_text : rc.title;
                        if (!ra_ind_visible || ra_ind_ach_id != ach_id || ra_ind_is_chal != is_chal || ra_ind_prog_str != ptxt) {
                            g_ui.render_ra_indicator_ingame(g_fpga, rp, rc, g_ra.config().toast_pos);
                            if (g_perf_osd.enabled) hud_force_redraw = true;
                            g_ui.release_strip();
                            ra_ind_visible  = true;
                            ra_ind_ach_id   = ach_id;
                            ra_ind_is_chal  = is_chal;
                            ra_ind_prog_str = ptxt;
                        }
                    } else if (ra_ind_visible) {
                        g_ui.clear_ra_indicator_ingame(g_fpga);
                        ra_ind_visible = false;
                        ra_ind_ach_id  = 0;
                        ra_ind_prog_str.clear();
                        if (g_perf_osd.enabled) hud_force_redraw = true;
                        g_ui.release_strip();
                    }
                }

                // Update configurable minimal diagnostic/performance HUD when enabled
                if (g_perf_osd.enabled) {
                    const bool hud_is_bottom = (g_perf_osd.position == gamebub::ui::PerfOsdPosition::BottomLeft ||
                                                g_perf_osd.position == gamebub::ui::PerfOsdPosition::BottomRight);
                    const bool toast_is_bottom = (g_ra.config().toast_pos == gamebub::net::RaToastPosition::Bottom);
                    const bool hud_yield_to_ra_toast = ra_toast_active && (hud_is_bottom == toast_is_bottom);

                    const int64_t elapsed_us = now_us - hud_window_start_us;
                    const int64_t interval   = g_perf_osd.refresh_interval_us();
                    if ((hud_force_redraw && !hud_yield_to_ra_toast) || elapsed_us >= interval) {
                        const bool full_sample = (elapsed_us >= interval);
                        if (!hud_yield_to_ra_toast) {
                            hud_force_redraw = false;
                        }

                        if (full_sample) {
                            if (g_perf_osd.has_metric(gamebub::ui::perf_metric::FPS) && elapsed_us > 100'000) {
                                uint64_t f10 = (static_cast<uint64_t>(hud_vblank_frames) * 10'000'000ULL) /
                                               static_cast<uint64_t>(elapsed_us);
                                hud_last_fps_x10 = static_cast<int>(std::min<uint64_t>(f10, 999ULL));
                            }
                            hud_vblank_frames   = 0;
                            hud_window_start_us = now_us;

                            if (g_perf_osd.has_metric(gamebub::ui::perf_metric::CPU)) {
                                read_cpu_usage(hud_last_cpu0, hud_last_cpu1);
                            }
                            if (g_perf_osd.has_metric(gamebub::ui::perf_metric::STALL)) {
                                hud_last_stall_x10 = g_launcher->read_core_stall_pct_x10();
                            }
                        }

                        if (!hud_yield_to_ra_toast) {
                            const bool want_fg = g_perf_osd.has_metric(gamebub::ui::perf_metric::BATTERY) ||
                                                 g_perf_osd.has_metric(gamebub::ui::perf_metric::POWER);
                            if (want_fg && (full_sample || (now_us - hud_last_batt_us >= 500'000))) {
                                hud_last_batt_us = now_us;
                                int bp = g_batt_pct, bma = g_batt_ma;
                                float bv = g_batt_volts;
                                bool fg_chg = g_batt_charging;
                                if (g_fuel_gauge.read_status(bp, bv, fg_chg, &bma) == ESP_OK) {
                                    g_batt_pct      = bp;
                                    g_batt_volts    = bv;
                                    g_batt_ma       = bma;
                                    g_batt_charging = gamebub::hal::UsbDock::is_battery_charging() ||
                                                      (gamebub::hal::UsbDock::is_vbus_present() && fg_chg);
                                }
                            }

                            gamebub::ui::PerfOsdSnapshot snap{};
                            snap.fps_x10       = hud_last_fps_x10;
                            snap.cpu0_pct      = hud_last_cpu0;
                            snap.cpu1_pct      = hud_last_cpu1;
                            snap.free_ram_kb   = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u);
                            snap.batt_pct      = g_batt_pct;
                            snap.batt_volts    = g_batt_volts;
                            snap.batt_ma       = g_batt_ma;
                            snap.batt_mw       = static_cast<int>(g_batt_volts * static_cast<float>(g_batt_ma));
                            snap.batt_charging = g_batt_charging;
                            snap.stall_pct_x10 = hud_last_stall_x10;
                            int dummy_min = 0;
                            std::string clk = format_clock_hhmm(dummy_min);
                            std::snprintf(snap.clock_str, sizeof(snap.clock_str), "%s", clk.c_str());

                            g_ui.render_perf_osd_ingame(g_fpga, g_perf_osd, snap);
                            g_ui.release_strip();
                        }
                    }
                }

                if (btn_irq || dock_snap.input_seq != last_dock_seq) {
                    last_dock_seq = dock_snap.input_seq;
                    last_input_us = now_us;
                    restore_if_dimmed();
                }

                bool phys_home = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                bool dock_home = dock_home_now(dock_snap);
                bool vup_now   = (gpio_get_level(gamebub::rev4::PIN_BTN_VOL_UP) == 0);
                bool vdn_now   = (gpio_get_level(gamebub::rev4::PIN_BTN_VOL_DOWN) == 0);

                if (phys_home && !prev_phys_home) {
                    home_combo_used = false;
                    last_input_us   = now_us;
                    restore_if_dimmed();
                }

                if (vup_now && !prev.vol_up) {
                    last_input_us = now_us;
                    if (phys_home) {
                        adjust_brightness(+5, needs_redraw);
                        home_combo_used = true;
                    } else {
                        adjust_volume(+5, needs_redraw);
                    }
                    if (g_perf_osd.enabled) hud_force_redraw = true;
                }
                if (vdn_now && !prev.vol_down) {
                    last_input_us = now_us;
                    if (phys_home) {
                        adjust_brightness(-5, needs_redraw);
                        home_combo_used = true;
                    } else {
                        adjust_volume(-5, needs_redraw);
                    }
                    if (g_perf_osd.enabled) hud_force_redraw = true;
                }

                const bool open_menu = (!phys_home && prev_phys_home && !home_combo_used) ||
                                       (dock_home && !prev_dock_home);
                if (open_menu) {
                    last_input_us = now_us;
                    restore_if_dimmed();
                    g_osd_visible    = false;
                    g_osd_is_bri     = false;
                    ra_toast_active  = false;
                    ra_toast_pending = false;
                    ra_ind_visible   = false;
                    g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                    g_ui.reset_ingame_overlays();
                    g_dac.set_power_down(0, true);
                    g_launcher->set_vblank_irq_enabled(false);
                    g_launcher->pause_game(/*darken_video=*/true);
                    g_input.sync_dock_hid(g_fpga, g_usb, dock_snap, g_launcher->active_external_core_id(), /*has_focus=*/false);
                    if (g_launcher->has_save_on_pause_slots()) {
                        g_launcher->persist_pause_saves();
                    }
                    g_ingame_menu       = true;
                    ingame_page         = InGamePage::Main;
                    ingame_sel          = 0;
                    ingame_notice.clear();
                    ig_rows_dirty       = true;
                    ingame_needs_redraw = true;
                    needs_redraw        = false;
                    prev                = g_input.poll(g_fpga, &dock_snap);
                    prev.home           = true;
                    prev_phys_home      = phys_home;
                    prev_dock_home      = dock_home;
                    home_combo_used     = false;
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
                    continue;
                }

                prev_phys_home = phys_home;
                prev_dock_home = dock_home;
                prev.home      = phys_home || dock_home;
                prev.vol_up    = vup_now;
                prev.vol_down  = vdn_now;
                if (more_core_req) {
                    continue; // Drain back-to-back on-demand IDE/CD sector bursts with zero sleep latency
                }
                const bool has_od    = g_launcher->has_on_demand_files();
                const bool need_60hz = g_launcher->has_active_imu() ||
                                       g_launcher->cheats().has_active_live_ram() ||
                                       g_ra.is_session_active();
                const uint32_t wait_ms = has_od ? 4u : (need_60hz ? 16u : 40u);
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
                continue;
            }

            // Keep servicing any in-flight on-demand core file requests (e.g. IDE auto-flush) while paused
            if (g_launcher->has_on_demand_files()) {
                g_launcher->poll_core_requests();
            }
            if (ingame_page == InGamePage::Achievements &&
                (ingame_ra_summary.loading || ingame_ra_items_gen != g_ra.game_generation())) {
                const auto cur_sum = g_ra.game_summary();
                const uint32_t cur_gen = g_ra.game_generation();
                if (cur_gen != ingame_ra_items_gen || !cur_sum.loading ||
                    cur_sum.identified != ingame_ra_summary.identified ||
                    cur_sum.status_text != ingame_ra_summary.status_text) {
                    ingame_ra_summary      = cur_sum;
                    ingame_ra_total        = static_cast<int>(g_ra.achievement_count());
                    if (ingame_ra_total <= 0) {
                        ingame_ra_sel = ingame_ra_scroll = 0;
                        shrink_clear_vec(ingame_ra_items);
                        ingame_ra_window_start = 0;
                    } else {
                        if (ingame_ra_sel >= ingame_ra_total) ingame_ra_sel = ingame_ra_total - 1;
                        int max_top = std::max(0, ingame_ra_total - 7);
                        ingame_ra_scroll = std::clamp(ingame_ra_scroll, 0, max_top);
                        if (ingame_ra_sel < ingame_ra_scroll) ingame_ra_scroll = ingame_ra_sel;
                        if (ingame_ra_sel >= ingame_ra_scroll + 7) ingame_ra_scroll = ingame_ra_sel - 6;
                        ingame_ra_items        = g_ra.read_achievements_window(static_cast<size_t>(ingame_ra_scroll), 7);
                        ingame_ra_window_start = ingame_ra_scroll;
                    }
                    ingame_ra_items_gen    = cur_gen;
                    ingame_needs_redraw    = true;
                }
            }

            // In-game Home menu overlay (Main / Overlay HUD / Cheats) — reuses hoisted vectors
            auto& actions = ig_actions;
            auto& rows    = ig_rows;

            auto rebuild_ingame_rows = [&]() __attribute__((noinline)) {
                actions.clear();
                rows.clear();
                ig_rows_dirty = false;
                if (ingame_page == InGamePage::Main) {
                    actions.push_back({InGameAction::Resume, 0});
                    rows.push_back({TRW("Resume Game", 34), "", false, true});

                    actions.push_back({InGameAction::Restart, 0});
                    rows.push_back({TRW("Restart Core", 34), "", false, false});

                    if (g_launcher->supports_disc_change()) {
                        actions.push_back({InGameAction::ChangeDisc, 0});
                        rows.push_back({TRW("Change Disc...", 21), TRW("Select >", 12), false, false});
                    }

                    if (g_ra.config().enabled || g_ra.is_session_active()) {
                        const auto sum = g_ra.game_summary();
                        std::string aval;
                        if (sum.identified) {
                            aval = TRF("%lu/%lu >",
                                       static_cast<unsigned long>(sum.num_unlocked),
                                       static_cast<unsigned long>(sum.num_core));
                        } else if (sum.loading) {
                            aval = TRW("Loading...", 14);
                        } else {
                            aval = TRW("Softcore >", 14);
                        }
                        actions.push_back({InGameAction::Achievements, 0});
                        rows.push_back({TRW("Achievements...", 20), std::move(aval), false, sum.identified});
                    }

                    if (g_launcher->supports_cheats() && g_launcher->has_cheats_available()) {
                        std::string cval = TRF("%u/%u On >",
                                               static_cast<unsigned>(g_launcher->cheats().enabled_count()),
                                               static_cast<unsigned>(g_launcher->cheats_supported_count()));
                        actions.push_back({InGameAction::CheatsMenu, 0});
                        rows.push_back({TRW("Cheats...", 19), std::move(cval), false, true});
                    }

                    actions.push_back({InGameAction::HudMenu, 0});
                    rows.push_back({TRW("Overlay HUD...", 21),
                                    std::string("< ") + (g_perf_osd.enabled ? TRW("On", 8) : TRW("Off", 8)) + " >",
                                    false, false});

                    if (g_launcher->supports_gb_cart_dmg_mode()) {
                        actions.push_back({InGameAction::GbCartMode, 0});
                        rows.push_back({TRW("GB Cart Mode", 17),
                                        g_launcher->gb_cart_dmg_mode()
                                            ? "< DMG >"
                                            : (std::string("< ") + TRW("GBC / Auto", 12) + " >"),
                                        false, false});
                    }
                    if (g_launcher->supports_dmg_palette()) {
                        actions.push_back({InGameAction::DmgPalette, 0});
                        rows.push_back({TRW("DMG Palette", 17), std::string("< ") + dmg_palette_label(g_launcher->dmg_palette()) + " >", false, false});
                    }
                    if (g_launcher->supports_color_correction()) {
                        actions.push_back({InGameAction::ColorProfile, 0});
                        rows.push_back({TRW("Color Profile", 15), std::string("< ") + color_profile_label(g_launcher->active_color_profile()) + " >", false, false});
                    }
                    {
                        actions.push_back({InGameAction::GhDisplayMenu, 0});
                        const bool has_wb = g_launcher->supports_gh_color_fix();
                        const bool has_fx = g_launcher->supports_gh_pixel_fx();
                        const bool is_gba = g_launcher->active_system() == gamebub::core::SystemType::GBA;
                        std::string summary;
                        if (has_wb && g_gh_color_fix != 0) summary = gh_color_fix_label(g_gh_color_fix);
                        if (has_fx) {
                            const int fx = is_gba ? g_gh_fx_gba : g_gh_fx_gb;
                            if (fx != 0) {
                                if (!summary.empty()) summary += "/";
                                summary += is_gba ? gh_fx_gba_label(fx) : gh_fx_gb_label(fx);
                            }
                        }
                        if (summary.empty() && g_gh_color_temp != 0) summary = gh_color_temp_label(g_gh_color_temp);
                        if (summary.empty()) summary = "Default";
                        if (summary.size() > 13) summary.resize(13);
                        rows.push_back({"FX / White Balance...", std::move(summary), false, true});
                    }
                    if (g_launcher->supports_gba_gbp()) {
                        actions.push_back({InGameAction::GbaGbp, 0});
                        rows.push_back({TRW("GB Player", 21),
                                        std::string("< ") + (g_launcher->gba_gbp() ? TRW("On", 8) : TRW("Off", 8)) + " >",
                                        false, false});
                    }
                    if (g_launcher->supports_rtc_override()) {
                        actions.push_back({InGameAction::RtcOverride, 0});
                        const char* lbl = gamebub::core::RomOverrides::rtc_label(
                            g_launcher->active_rtc_override(), g_launcher->active_default_rtc());
                        rows.push_back({TRW("RTC Override", 18), std::string("< ") + TR(lbl) + " >", false, false});
                    }
                    for (size_t i = 0; i < g_launcher->external_settings_count(); ++i) {
                        actions.push_back({InGameAction::ExtSetting, i});
                        rows.push_back({g_launcher->external_setting_label(i),
                                        g_launcher->external_setting_value_label(i),
                                        false, false});
                    }

                    actions.push_back({InGameAction::Exit, 0});
                    const char* exit_lbl = (g_launcher->is_gb_cart_shadow() && g_launcher->has_save_file())
                                               ? TRW("Exit Game...", 34)
                                               : (g_launcher->has_save_file() ? TRW("Save & Exit", 34) : TRW("Exit to Menu", 34));
                    rows.push_back({exit_lbl, "", true, false});
                } else if (ingame_page == InGamePage::GhDisplay) {
                    rows.push_back({"Color Temperature",
                                    std::string("< ") + gh_color_temp_label(g_gh_color_temp) + " >", false, false});
                    if (g_launcher->supports_gh_color_fix()) {
                        rows.push_back({"White Balance",
                                        std::string("< ") + gh_color_fix_label(g_gh_color_fix) + " >", false, false});
                    }
                    if (g_launcher->supports_gh_pixel_fx()) {
                        const bool is_gba = g_launcher->active_system() == gamebub::core::SystemType::GBA;
                        rows.push_back({is_gba ? "GBA Pixel FX" : "GB/GBC Pixel FX",
                                        std::string("< ") + (is_gba ? gh_fx_gba_label(g_gh_fx_gba) : gh_fx_gb_label(g_gh_fx_gb)) + " >",
                                        false, false});
                    }
                } else if (ingame_page == InGamePage::HudConfig) {
                    using namespace gamebub::ui;
                    rows.push_back({TRW("Overlay HUD", 21),
                                    std::string("< ") + (g_perf_osd.enabled ? TRW("On", 8) : TRW("Off", 8)) + " >", false, true});
                    rows.push_back({TRW("Position", 15),
                                    std::string("< ") + TR(PerfOsdConfig::position_label(g_perf_osd.position)) + " >", false, false});
                    rows.push_back({TRW("Style", 15),
                                    std::string("< ") + TR(PerfOsdConfig::style_label(g_perf_osd.style)) + " >", false, false});
                    rows.push_back({TRW("Refresh Rate", 19),
                                    std::string("< ") + TR(PerfOsdConfig::refresh_label(g_perf_osd.refresh_mode)) + " >", false, false});
                    rows.push_back({TRW("FPS Counter", 23),   g_perf_osd.has_metric(perf_metric::FPS)     ? TRW("[ ON ]", 10) : TRW("[OFF ]", 10), false, false});
                    rows.push_back({TRW("CPU Usage %", 23),   g_perf_osd.has_metric(perf_metric::CPU)     ? TRW("[ ON ]", 10) : TRW("[OFF ]", 10), false, false});
                    rows.push_back({TRW("Free SRAM", 23),     g_perf_osd.has_metric(perf_metric::RAM)     ? TRW("[ ON ]", 10) : TRW("[OFF ]", 10), false, false});
                    rows.push_back({TRW("Battery", 23),       g_perf_osd.has_metric(perf_metric::BATTERY) ? TRW("[ ON ]", 10) : TRW("[OFF ]", 10), false, false});
                    rows.push_back({TRW("Power Draw mA", 23), g_perf_osd.has_metric(perf_metric::POWER)   ? TRW("[ ON ]", 10) : TRW("[OFF ]", 10), false, false});
                    rows.push_back({TRW("Clock HH:MM", 23),   g_perf_osd.has_metric(perf_metric::CLOCK)   ? TRW("[ ON ]", 10) : TRW("[OFF ]", 10), false, false});
                    rows.push_back({TRW("FPGA Stall %", 23),  g_perf_osd.has_metric(perf_metric::STALL)   ? TRW("[ ON ]", 10) : TRW("[OFF ]", 10), false, false});
                } else if (ingame_page == InGamePage::Cheats) {
                    shrink_clear_vec(ingame_ra_items);
                    ingame_ra_items_gen = 0;
                    if (g_launcher->has_cheats()) {
                        const int total = static_cast<int>(g_launcher->cheats().count());
                        if (ingame_cheat_sel < 0) ingame_cheat_sel = 0;
                        if (ingame_cheat_sel >= total) ingame_cheat_sel = std::max(0, total - 1);
                        constexpr int kIgCheatVis = 8;
                        if (ingame_cheat_sel < ingame_cheat_scroll) ingame_cheat_scroll = ingame_cheat_sel;
                        if (ingame_cheat_sel >= ingame_cheat_scroll + kIgCheatVis) {
                            ingame_cheat_scroll = ingame_cheat_sel - kIgCheatVis + 1;
                        }
                        const int max_top = std::max(0, total - kIgCheatVis);
                        if (ingame_cheat_scroll > max_top) ingame_cheat_scroll = max_top;
                        if (ingame_cheat_scroll < 0) ingame_cheat_scroll = 0;

                        std::vector<gamebub::core::CheatMenuEntry> window;
                        g_launcher->cheats().read_catalog_window(
                            static_cast<size_t>(ingame_cheat_scroll), kIgCheatVis, window);
                        rows.reserve(window.size());
                        for (const auto& c : window) {
                            std::string val = c.enabled ? TRW("[ ON ]", 10) : (c.is_master ? TRW("[AUTO]", 10) : TRW("[OFF ]", 10));
                            rows.push_back({c.desc, std::move(val), false, c.enabled});
                        }
                    }
                } else if (ingame_page == InGamePage::ExitCartPrompt) {
                    rows.push_back({TRW("Save & Sync to Cart", 21),  TRW("Write Save", 12), false, true});
                    rows.push_back({TRW("Exit Without Syncing", 21), TRW("Skip Write", 12), false, false});
                    rows.push_back({TRW("Cancel", 21),               TRW("Back", 12),       false, false});
                } else if (ingame_page == InGamePage::GbModePrompt) {
                    rows.push_back({TRW("Switch & Reboot Game", 21), pending_gb_cart_dmg ? "DMG" : "GBC", false, true});
                    rows.push_back({TRW("Cancel", 19),               TRW("Keep Playing", 14),             false, false});
                } else if (ingame_page == InGamePage::DiscSelect) {
                    rows.reserve(ingame_disc_list.size());
                    const std::string& cur_disc = g_launcher->active_disc_path();
                    for (const auto& path : ingame_disc_list) {
                        const size_t slash = path.find_last_of('/');
                        const char* base = (slash != std::string::npos) ? path.c_str() + slash + 1 : path.c_str();
                        char clean[88]{};
                        gamebub::core::RomIndex::make_display_name(base, clean, sizeof(clean));
                        const bool inserted = (path == cur_disc);
                        rows.push_back({clean, inserted ? TRW("[IN]", 8) : "", false, inserted});
                    }
                }
            };
            if (ig_rows_dirty || (rows.empty() && ingame_page != InGamePage::Achievements)) {
                rebuild_ingame_rows();
            }

            const bool ig_cheats_paged = (ingame_page == InGamePage::Cheats && g_launcher->has_cheats());
            const int cur_total = ig_cheats_paged
                                      ? static_cast<int>(g_launcher->cheats().count())
                                      : static_cast<int>(rows.size());
            int& cur_sel = (ingame_page == InGamePage::Main)           ? ingame_sel
                         : (ingame_page == InGamePage::HudConfig)      ? ingame_hud_sel
                         : (ingame_page == InGamePage::GhDisplay)      ? ingame_gh_sel
                         : (ingame_page == InGamePage::ExitCartPrompt) ? ingame_exit_sel
                         : (ingame_page == InGamePage::GbModePrompt)   ? ingame_gbmode_sel
                         : (ingame_page == InGamePage::DiscSelect)     ? ingame_disc_sel
                                                                       : ingame_cheat_sel;
            if (cur_sel < 0 || cur_sel >= cur_total) cur_sel = 0;

            if (needs_redraw) {
                ingame_needs_redraw = true;
                needs_redraw        = false;
            }

            auto cur  = g_input.poll(g_fpga, &dock_snap);
            auto edge = [](bool now, bool was) { return now && !was; };

            if (cur.merged_mask != prev.merged_mask || dock_snap.input_seq != last_dock_seq) {
                last_dock_seq = dock_snap.input_seq;
                last_input_us = now_us;
                restore_if_dimmed();
            }

            bool phys_home = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
            bool dock_home = dock_home_now(dock_snap);
            if (phys_home && !prev_phys_home) {
                home_combo_used = false;
            }

            auto wait_close_released = [&]() {
                const int64_t deadline = esp_timer_get_time() + 250'000;
                while (esp_timer_get_time() < deadline) {
                    g_usb.get_snapshot(dock_snap);
                    auto s = g_input.poll(g_fpga, &dock_snap);
                    if (!s.a && !s.b && !s.home) break;
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            };

            auto resume_from_menu = [&]() {
                wait_close_released();
                g_ui.clear_marquee();
                if (!ra_wants_network() || !g_ra.needs_live_network()) {
                    g_wifi.park_now();
                }
                g_osd_visible    = false;
                g_osd_is_bri     = false;
                ra_toast_active  = false;
                ra_toast_pending = false;
                ra_ind_visible   = false;
                g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                g_ui.reset_ingame_overlays();
                g_usb.get_snapshot(dock_snap);
                g_input.sync_dock_hid(g_fpga, g_usb, dock_snap, g_launcher->active_external_core_id(), /*has_focus=*/false);
                g_launcher->resume_game();
                g_dac.set_power_down(0, false);
                g_ingame_menu             = false;
                g_ingame_cheats_page_open = false;
                ingame_page               = InGamePage::Main;
                shrink_clear_vec(ingame_ra_items);
                ingame_ra_items_gen = 0;
                shrink_clear_vec(ingame_disc_list);
                shrink_clear_vec(ig_rows);
                shrink_clear_vec(ig_actions);
                ig_rows_dirty       = true;
                ingame_needs_redraw = false;
                last_cheat_tick_us  = 0; // Apply any newly enabled live RAM/WRAM cheats on first resumed frame
                g_launcher->compact_cheats();
                sync_perf_hud_state();
                release_strip_if_ingame_idle();
                prev            = g_input.poll(g_fpga, &dock_snap);
                prev_phys_home  = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                prev_dock_home  = dock_home_now(dock_snap);
                home_combo_used = false;
            };

            auto execute_exit_game = [&](bool sync_gb_cart, bool skip_save_read, bool from_bios) __attribute__((noinline)) {
                g_ui.clear_marquee();
                // Clear paged achievement window BEFORE unloading game
                shrink_clear_vec(ingame_ra_items);
                ingame_ra_items_gen    = 0;
                ingame_ra_total        = 0;
                ingame_ra_window_start = -1;
                g_ingame_cheats_page_open = false;
                // Sync any pending/in-flight softcore unlocks before returning to menu (0 ms if already synced!)
                sync_ra_before_power_event(/*unload_game_first=*/true, /*timeout_ms=*/8000);
                g_ra.end_game_session();
                shrink_clear_vec(ingame_disc_list);
                ra_toast_active  = false;
                ra_toast_pending = false;
                ra_ind_visible   = false;
                g_ui.reset_ingame_overlays();
                if (!g_ra.needs_live_network()) {
                    g_wifi.park_now();
                }
                const bool sync_cart = g_launcher->is_gb_cart_shadow() && g_launcher->has_save_file() &&
                                       sync_gb_cart && !skip_save_read;
                const char* hdr_txt = from_bios ? TRW("EXITING TO MENU...", 29)
                                    : sync_cart ? TRW("READING SAVE DATA...", 29)
                                    : ((!skip_save_read && g_launcher->has_save_file())
                                           ? TRW("SAVING & EXITING...", 29)
                                           : TRW("RETURNING TO MENU...", 29));
                const char* sub_txt = from_bios ? TRW("BIOS active - cart untouched", 34)
                                    : sync_cart ? TRW("Preparing cartridge save sync...", 34)
                                                : TRW("Please wait...", 34);
                std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> erows;
                erows.push_back({sub_txt, "", false, true});
                g_ui.render_ingame_menu(g_fpga, hdr_txt, erows, 0, "", TRW("Do not power off", 35));

                g_ingame_menu       = false;
                ingame_page         = InGamePage::Main;
                shrink_clear_vec(ig_rows);
                shrink_clear_vec(ig_actions);
                ig_rows_dirty       = true;
                ingame_needs_redraw = false;
                g_osd_visible       = false;
                g_osd_is_bri        = false;
                g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);

                g_launcher->exit_game(sync_gb_cart, skip_save_read,
                                      [&](const char* t, const char* s) {
                                          g_ui.render_message(g_fpga, t ? TR(t) : TRW("WORKING...", 40), s ? TR(s) : "");
                                      });
                g_input.clear_core_runtime_info();
                cached_cart_probe.shadow_ready = false;
                sync_crt_menu_audio();

                const auto sync_st = g_launcher->last_cart_sync_status();
                if (sync_st == gamebub::core::CartSyncStatus::Synced) {
                    show_toast(TRW("Save synced & verified on cart!", 38), needs_redraw);
                } else if (sync_st == gamebub::core::CartSyncStatus::Unchanged) {
                    show_toast(TRW("No save changes - cart untouched", 38), needs_redraw);
                } else if (sync_st == gamebub::core::CartSyncStatus::Skipped) {
                    show_toast(from_bios ? TRW("Exited from BIOS (cart untouched)", 38)
                                         : TRW("Exited without syncing to cart", 38),
                               needs_redraw);
                } else if (sync_st == gamebub::core::CartSyncStatus::Failed) {
                    auto handle_sync_retry = [&]() __attribute__((noinline)) {
                        auto poll_btn = [&]() -> gamebub::hal::InputState {
                            g_usb.get_snapshot(dock_snap);
                            return g_input.poll(g_fpga, &dock_snap);
                        };
                        while (true) {
                            bool retry_sel = true;
                            bool want_retry = false;
                            auto prev_d = poll_btn();
                            bool dlg_dirty = true;
                            const std::string err_line = g_launcher->last_cart_sync_error().empty()
                                                             ? std::string(TRW("SRAM write-back failed", 39))
                                                             : TR(g_launcher->last_cart_sync_error());
                            while (true) {
                                if (dlg_dirty) {
                                    g_ui.render_confirm_dialog(
                                        g_fpga,
                                        TRW("CARTRIDGE SAVE SYNC FAILED", 39),
                                        err_line,
                                        TRW("Your save is safely backed up on SD.", 39),
                                        TRW("Retry Sync", 17),
                                        retry_sel,
                                        /*is_danger=*/true,
                                        TRW("Reseat cartridge and retry sync?", 39),
                                        TRW("Keep SD Only", 17));
                                    dlg_dirty = false;
                                }
                                vTaskDelay(pdMS_TO_TICKS(16));
                                auto s = poll_btn();
                                if ((s.left && !prev_d.left) || (s.right && !prev_d.right)) {
                                    retry_sel = !retry_sel;
                                    dlg_dirty = true;
                                } else if (s.b && !prev_d.b) {
                                    want_retry = false;
                                    break;
                                } else if (s.a && !prev_d.a) {
                                    want_retry = retry_sel;
                                    break;
                                }
                                prev_d = s;
                            }
                            if (!want_retry) {
                                g_launcher->clear_pending_shadow_sync();
                                show_toast(TRW("Backup kept in .gemos/cart_saves", 38), needs_redraw);
                                break;
                            }
                            g_ui.render_message(g_fpga, TRW("RETRYING CART SYNC...", 40), TRW("Do not remove cartridge", 40));
                            std::string rerr;
                            if (g_launcher->retry_shadow_save_sync(rerr)) {
                                show_toast(TRW("Save synced & verified on cart!", 38), needs_redraw);
                                break;
                            }
                        }
                    };
                    handle_sync_retry();
                }

                restore_return_screen_after_game();
                g_usb.get_snapshot(dock_snap);
                prev            = g_input.poll(g_fpga, &dock_snap);
                prev.a          = true;
                prev_phys_home  = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                prev_dock_home  = dock_home_now(dock_snap);
                home_combo_used = false;
            };

            auto resync_ingame_input = [&]() {
                g_usb.get_snapshot(dock_snap);
                cur       = g_input.poll(g_fpga, &dock_snap);
                phys_home = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                dock_home = dock_home_now(dock_snap);
            };

            if (edge(cur.vol_up, prev.vol_up)) {
                if (phys_home) {
                    adjust_brightness(+5, ingame_needs_redraw);
                    home_combo_used = true;
                } else {
                    adjust_volume(+5, ingame_needs_redraw);
                }
            } else if (edge(cur.vol_down, prev.vol_down)) {
                if (phys_home) {
                    adjust_brightness(-5, ingame_needs_redraw);
                    home_combo_used = true;
                } else {
                    adjust_volume(-5, ingame_needs_redraw);
                }
            }

            const bool home_close = (!phys_home && prev_phys_home && !home_combo_used) ||
                                    (dock_home && !prev_dock_home);

            if (home_close || (ingame_page == InGamePage::Main && edge(cur.b, prev.b))) {
                resume_from_menu();
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                continue;
            } else if (ingame_page == InGamePage::Achievements) {
                const int n_ra = ingame_ra_total;
                const int old_scroll = ingame_ra_scroll;
                if (edge(cur.b, prev.b)) {
                    shrink_clear_vec(ingame_ra_items);
                    ingame_ra_items_gen    = 0;
                    ingame_ra_total        = 0;
                    ingame_ra_window_start = -1;
                    ingame_page = InGamePage::Main;
                    ingame_notice.clear();
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (n_ra > 0 && edge(cur.down, prev.down)) {
                    ingame_ra_sel = (ingame_ra_sel + 1) % n_ra;
                    if (ingame_ra_sel < ingame_ra_scroll) ingame_ra_scroll = ingame_ra_sel;
                    if (ingame_ra_sel >= ingame_ra_scroll + 7) ingame_ra_scroll = ingame_ra_sel - 6;
                    ingame_needs_redraw = true;
                } else if (n_ra > 0 && edge(cur.up, prev.up)) {
                    ingame_ra_sel = (ingame_ra_sel + n_ra - 1) % n_ra;
                    if (ingame_ra_sel < ingame_ra_scroll) ingame_ra_scroll = ingame_ra_sel;
                    if (ingame_ra_sel >= ingame_ra_scroll + 7) ingame_ra_scroll = ingame_ra_sel - 6;
                    ingame_needs_redraw = true;
                } else if (n_ra > 0 && edge(cur.l1, prev.l1)) {
                    ingame_ra_sel = std::max(0, ingame_ra_sel - 7);
                    if (ingame_ra_sel < ingame_ra_scroll) ingame_ra_scroll = ingame_ra_sel;
                    ingame_needs_redraw = true;
                } else if (n_ra > 0 && edge(cur.r1, prev.r1)) {
                    ingame_ra_sel = std::min(n_ra - 1, ingame_ra_sel + 7);
                    if (ingame_ra_sel >= ingame_ra_scroll + 7) ingame_ra_scroll = ingame_ra_sel - 6;
                    ingame_needs_redraw = true;
                }
                if (ingame_page == InGamePage::Achievements && n_ra > 0 &&
                    (ingame_ra_scroll != old_scroll || ingame_ra_window_start != ingame_ra_scroll)) {
                    ingame_ra_items        = g_ra.read_achievements_window(static_cast<size_t>(ingame_ra_scroll), 7);
                    ingame_ra_window_start = ingame_ra_scroll;
                }
            } else if (ingame_page != InGamePage::Main && edge(cur.b, prev.b)) {
                if (ingame_page == InGamePage::Cheats) {
                    g_launcher->compact_cheats();
                    shrink_clear_vec(rows);
                } else if (ingame_page == InGamePage::DiscSelect) {
                    shrink_clear_vec(ingame_disc_list);
                }
                ingame_page = InGamePage::Main;
                if (!ra_wants_network() || !g_ra.needs_live_network()) g_wifi.park_now();
                ingame_notice.clear();
                rebuild_ingame_rows();
                ingame_needs_redraw = true;
            } else if (cur_total > 0 && edge(cur.down, prev.down)) {
                cur_sel = (cur_sel + 1) % cur_total;
                if (ig_cheats_paged && (cur_sel < ingame_cheat_scroll || cur_sel >= ingame_cheat_scroll + 8)) {
                    rebuild_ingame_rows();
                }
                ingame_needs_redraw = true;
            } else if (cur_total > 0 && edge(cur.up, prev.up)) {
                cur_sel = (cur_sel + cur_total - 1) % cur_total;
                if (ig_cheats_paged && (cur_sel < ingame_cheat_scroll || cur_sel >= ingame_cheat_scroll + 8)) {
                    rebuild_ingame_rows();
                }
                ingame_needs_redraw = true;
            } else if (ingame_page == InGamePage::ExitCartPrompt) {
                if (edge(cur.a, prev.a)) {
                    if (ingame_exit_sel == 0) {
                        execute_exit_game(/*sync_gb_cart=*/true, /*skip_save_read=*/false, /*from_bios=*/false);
                        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                        continue;
                    } else if (ingame_exit_sel == 1) {
                        execute_exit_game(/*sync_gb_cart=*/false, /*skip_save_read=*/true, /*from_bios=*/false);
                        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                        continue;
                    } else {
                        ingame_page = InGamePage::Main;
                        ingame_notice.clear();
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    }
                }
            } else if (ingame_page == InGamePage::GbModePrompt) {
                if (edge(cur.a, prev.a)) {
                    if (ingame_gbmode_sel == 0) {
                        g_gb_cart_dmg = pending_gb_cart_dmg;
                        g_launcher->apply_gb_cart_dmg_mode_live(g_gb_cart_dmg);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        resume_from_menu();
                        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                        continue;
                    } else {
                        ingame_page = InGamePage::Main;
                        ingame_notice.clear();
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    }
                }
            } else if (ingame_page == InGamePage::DiscSelect) {
                if (edge(cur.a, prev.a) && ingame_disc_sel >= 0 &&
                    ingame_disc_sel < static_cast<int>(ingame_disc_list.size())) {
                    const std::string chosen = ingame_disc_list[static_cast<size_t>(ingame_disc_sel)];
                    if (chosen == g_launcher->active_disc_path()) {
                        ingame_notice = TRW("Disc already inserted", 35);
                        ingame_needs_redraw = true;
                    } else {
                        std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> drows;
                        drows.push_back({TRW("Saving states & loading new disc...", 35), "", false, true});
                        g_ui.render_ingame_menu(g_fpga, TRW("CHANGING DISC...", 29), drows, 0, "", TRW("Do not power off", 35));
                        std::string msg;
                        const esp_err_t derr = g_launcher->change_disc(chosen, msg);
                        if (derr == ESP_OK) {
                            shrink_clear_vec(ingame_ra_items);
                            ingame_ra_items_gen = 0;
                            g_ra.change_disc(chosen);
                            shrink_clear_vec(ingame_disc_list);
                            resume_from_menu();
                            show_toast(TR(msg), needs_redraw, 2'400'000);
                            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                            continue;
                        }
                        ingame_notice = msg.empty() ? std::string(TRW("Disc change failed", 35)) : TR(msg);
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                        resync_ingame_input();
                    }
                }
            } else if (ingame_page == InGamePage::GhDisplay) {
                if (edge(cur.a, prev.a) || edge(cur.right, prev.right) || edge(cur.left, prev.left)) {
                    const bool back = edge(cur.left, prev.left);
                    const bool has_wb = g_launcher->supports_gh_color_fix();
                    const bool has_fx = g_launcher->supports_gh_pixel_fx();
                    const int  wb_row = has_wb ? 1 : -1;
                    const int  fx_row = has_fx ? (has_wb ? 2 : 1) : -1;
                    if (ingame_gh_sel == 0) {
                        g_gh_color_temp = (g_gh_color_temp + (back ? 2 : 1)) % 3;
                        g_lcd.set_color_temperature(g_gh_color_temp);
                    } else if (ingame_gh_sel == wb_row) {
                        g_gh_color_fix = (g_gh_color_fix + (back ? 4 : 1)) % 5;
                        g_launcher->set_gh_color_fix(g_gh_color_fix);
                        g_launcher->apply_gh_display();
                    } else if (ingame_gh_sel == fx_row) {
                        if (g_launcher->active_system() == gamebub::core::SystemType::GBA) {
                            g_gh_fx_gba = (g_gh_fx_gba + (back ? 5 : 1)) % 6;
                            g_launcher->set_gh_pixel_fx_gba(g_gh_fx_gba);
                        } else {
                            g_gh_fx_gb = (g_gh_fx_gb + (back ? 6 : 1)) % 7;
                            g_launcher->set_gh_pixel_fx_gb(g_gh_fx_gb);
                        }
                        g_launcher->apply_gh_display();
                    }
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                }
            } else if (ingame_page == InGamePage::HudConfig) {
                if (edge(cur.a, prev.a) || edge(cur.right, prev.right) || edge(cur.left, prev.left)) {
                    int dir = edge(cur.left, prev.left) ? -1 : +1;
                    if (adjust_perf_hud_row(ingame_hud_sel, dir)) {
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    }
                }
            } else if (ingame_page == InGamePage::Cheats) {
                auto sync_active_cheats_to_session = [&]() {
                    const std::string skey = g_launcher->is_physical_cart()
                                                 ? gamebub::core::CheatEngine::physical_cart_cheat_path(
                                                       g_launcher->active_physical_cart())
                                                 : g_launcher->active_rom_path();
                    if (skey.empty()) return;
                    auto sel = g_launcher->cheats().enabled_indices();
                    if (sel.empty()) session_cheats.erase(skey);
                    else             session_cheats[skey] = std::move(sel);
                };

                if (edge(cur.l1, prev.l1) && cur_total > 0) {
                    ingame_cheat_sel = std::max(0, ingame_cheat_sel - 8);
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (edge(cur.r1, prev.r1) && cur_total > 0) {
                    ingame_cheat_sel = std::min(cur_total - 1, ingame_cheat_sel + 8);
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (edge(cur.x, prev.x)) {
                    g_launcher->disable_all_cheats();
                    sync_active_cheats_to_session();
                    ingame_notice = TRW("All session cheats disabled", 35);
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (cur_total > 0 &&
                           (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right))) {
                    const size_t cidx = static_cast<size_t>(ingame_cheat_sel);
                    if (g_launcher->toggle_cheat(cidx)) {
                        sync_active_cheats_to_session();
                        gamebub::core::CheatMenuEntry ci{};
                        g_launcher->cheats().get_catalog_entry(cidx, ci);
                        if (g_launcher->cheats().system() == gamebub::core::SystemType::SNES &&
                            ci.has_live_ops) {
                            if (ci.has_rom_patches) {
                                ingame_notice = ci.enabled ? TRW("SNES RAM+ROM cheat ON", 35) : TRW("SNES RAM+ROM cheat OFF", 35);
                            } else {
                                ingame_notice = ci.enabled ? TRW("SNES RAM cheat ON", 35) : TRW("SNES RAM cheat OFF", 35);
                            }
                        } else if (ci.has_rom_patches && !g_launcher->active_rom_writes_supported_live()) {
                            ingame_notice = TRW("Saved - relaunch game to apply", 35);
                        } else if (g_launcher->cheats().system() == gamebub::core::SystemType::SNES) {
                            ingame_notice = ci.enabled ? TRW("SNES ROM ON (relaunch if cached)", 35)
                                                       : TRW("SNES ROM OFF (relaunch if cached)", 35);
                        } else {
                            ingame_notice = ci.enabled ? TRW("Cheat enabled", 35) : TRW("Cheat disabled", 35);
                        }
                    } else {
                        const auto& err = g_launcher->cheats().last_error();
                        ingame_notice = err.empty() ? std::string(TRW("Cheat unavailable", 35)) : TR(err);
                    }
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                }
            } else if (ingame_page == InGamePage::Main && !actions.empty()) {
                const InGameEntry entry = actions[ingame_sel];
                if (entry.action == InGameAction::Resume && edge(cur.a, prev.a)) {
                    resume_from_menu();
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                    continue;
                } else if (entry.action == InGameAction::Restart && edge(cur.a, prev.a)) {
                    wait_close_released();
                    g_ui.clear_marquee();
                    if (!ra_wants_network() || !g_ra.needs_live_network()) g_wifi.park_now();
                    g_osd_visible    = false;
                    g_osd_is_bri     = false;
                    ra_toast_active  = false;
                    ra_toast_pending = false;
                    ra_ind_visible   = false;
                    g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                    g_ui.reset_ingame_overlays();
                    g_launcher->restart_core();
                    g_ra.reset_game();
                    g_usb.clear_mouse_deltas();
                    g_usb.get_snapshot(dock_snap);
                    g_input.set_core_runtime_info(g_fpga, g_launcher->framework_version(),
                                                  g_launcher->input_caps(), &dock_snap);
                    ingame_boot_rtc           = g_launcher->active_has_rtc();
                    g_dac.set_power_down(0, false);
                    g_ingame_menu             = false;
                    g_ingame_cheats_page_open = false;
                    ingame_page               = InGamePage::Main;
                    shrink_clear_vec(ingame_ra_items);
                    ingame_ra_items_gen = 0;
                    shrink_clear_vec(ingame_disc_list);
                    shrink_clear_vec(ig_rows);
                    shrink_clear_vec(ig_actions);
                    ig_rows_dirty       = true;
                    ingame_needs_redraw = false;
                    last_cheat_tick_us  = 0;
                    g_launcher->compact_cheats();
                    sync_perf_hud_state();
                    release_strip_if_ingame_idle();
                    prev                = g_input.poll(g_fpga, &dock_snap);
                    prev_phys_home      = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                    prev_dock_home      = dock_home_now(dock_snap);
                    home_combo_used     = false;
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                    continue;
                } else if (entry.action == InGameAction::Achievements && edge(cur.a, prev.a)) {
                    set_crash_crumb("ra_open_ach");
                    g_launcher->compact_cheats();
                    ingame_ra_summary      = g_ra.game_summary();
                    ingame_ra_sel          = 0;
                    ingame_ra_scroll       = 0;
                    ingame_ra_total        = static_cast<int>(g_ra.achievement_count());
                    ingame_ra_items        = (ingame_ra_total > 0)
                                                 ? g_ra.read_achievements_window(0, 7)
                                                 : std::vector<gamebub::net::RaAchievementEntry>{};
                    ingame_ra_window_start = 0;
                    ingame_ra_items_gen    = g_ra.game_generation();
                    ingame_page            = InGamePage::Achievements;
                    ingame_notice.clear();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::ChangeDisc && edge(cur.a, prev.a)) {
                    ingame_disc_list = g_launcher->list_disc_candidates();
                    if (ingame_disc_list.size() < 2) {
                        ingame_disc_list.clear();
                        ingame_notice = TRW("No other discs in this folder", 35);
                    } else {
                        ingame_disc_sel = 0;
                        for (size_t i = 0; i < ingame_disc_list.size(); ++i) {
                            if (ingame_disc_list[i] == g_launcher->active_disc_path()) {
                                ingame_disc_sel = static_cast<int>(i);
                                break;
                            }
                        }
                        ingame_page = InGamePage::DiscSelect;
                        ingame_notice.clear();
                    }
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::CheatsMenu && edge(cur.a, prev.a)) {
                    g_launcher->ensure_cheats_loaded();
                    ingame_page         = InGamePage::Cheats;
                    ingame_cheat_sel    = 0;
                    ingame_cheat_scroll = 0;
                    ingame_notice.clear();
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::HudMenu) {
                    if (edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                        g_perf_osd.enabled = !g_perf_osd.enabled;
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    } else if (edge(cur.a, prev.a)) {
                        ingame_page = InGamePage::HudConfig;
                        ingame_hud_sel = 0;
                        ingame_notice.clear();
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    }
                } else if (entry.action == InGameAction::GbCartMode &&
                           (edge(cur.right, prev.right) || edge(cur.a, prev.a) || edge(cur.left, prev.left))) {
                    pending_gb_cart_dmg = !g_launcher->gb_cart_dmg_mode();
                    ingame_gbmode_sel   = 1; // Default to Cancel so accidental presses never reboot unsaved progress
                    ingame_page         = InGamePage::GbModePrompt;
                    ingame_notice.clear();
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::DmgPalette &&
                           (edge(cur.right, prev.right) || edge(cur.a, prev.a) || edge(cur.left, prev.left))) {
                    const int delta = edge(cur.left, prev.left) ? 2 : 1;
                    g_dmg_palette = (g_launcher->dmg_palette() + delta) % 3;
                    g_launcher->apply_dmg_palette_live(g_dmg_palette);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::ColorProfile &&
                           (edge(cur.right, prev.right) || edge(cur.a, prev.a) || edge(cur.left, prev.left))) {
                    const int delta = edge(cur.left, prev.left) ? 5 : 1;
                    const int next_prof = (g_launcher->active_color_profile() + delta) % 6;
                    g_launcher->apply_color_profile_live(next_prof);
                    if (g_launcher->active_system() != gamebub::core::SystemType::GB) {
                        g_color_profile = next_prof;
                        g_launcher->set_color_profile(g_color_profile);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    }
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::GhDisplayMenu && edge(cur.a, prev.a)) {
                    ingame_page = InGamePage::GhDisplay;
                    ingame_gh_sel = 0;
                    ingame_notice.clear();
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::GbaGbp &&
                           (edge(cur.right, prev.right) || edge(cur.a, prev.a) || edge(cur.left, prev.left))) {
                    g_gba_gbp = !g_launcher->gba_gbp();
                    g_launcher->apply_gba_gbp_live(g_gba_gbp);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::RtcOverride &&
                           (edge(cur.right, prev.right) || edge(cur.a, prev.a) || edge(cur.left, prev.left))) {
                    const int cur_ov = static_cast<int>(g_launcher->active_rtc_override());
                    const int delta  = edge(cur.left, prev.left) ? 2 : 1;
                    const auto next_ov = static_cast<gamebub::core::RtcOverride>((cur_ov + delta) % 3);
                    g_launcher->set_active_rtc_override(next_ov);
                    g_overrides.load();
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::ExtSetting) {
                    if (g_launcher->external_setting_is_action(entry.ext_idx)) {
                        if (edge(cur.a, prev.a)) {
                            const bool has_res   = g_launcher->external_setting_has_result(entry.ext_idx);
                            const bool do_save   = g_launcher->external_setting_save_after(entry.ext_idx);
                            const bool do_resume = g_launcher->external_setting_resume_after(entry.ext_idx);
                            g_launcher->adjust_external_setting_live(entry.ext_idx, +1);

                            std::string msg;
                            if (has_res) {
                                msg = TR(g_launcher->poll_external_action_result(entry.ext_idx));
                            }
                            if (do_save) {
                                std::string save_msg;
                                const bool save_ok = g_launcher->persist_pause_saves(&save_msg);
                                if (msg.empty()) {
                                    msg = TR(save_msg);
                                } else if (!save_ok) {
                                    msg = TRF("%s (save failed)", msg.c_str());
                                }
                            }
                            if (msg.empty()) {
                                msg = TRF("Triggered: %s", g_launcher->external_setting_label(entry.ext_idx).c_str());
                            }

                            if (do_resume) {
                                resume_from_menu();
                                show_toast(msg, needs_redraw, 2'400'000);
                                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                                continue;
                            }
                            ingame_notice = msg;
                            rebuild_ingame_rows();
                            ingame_needs_redraw = true;
                        }
                    } else if (edge(cur.right, prev.right) || edge(cur.a, prev.a) || edge(cur.left, prev.left)) {
                        const int delta = edge(cur.left, prev.left) ? -1 : +1;
                        g_launcher->adjust_external_setting_live(entry.ext_idx, delta);
                        ingame_notice.clear();
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    }
                } else if (entry.action == InGameAction::Exit && edge(cur.a, prev.a)) {
                    if (g_launcher->is_gb_cart_shadow() && g_launcher->has_save_file()) {
                        if (g_launcher->is_gb_in_bios_window()) {
                            // Still displaying the GB/GBC boot BIOS: nothing to save, cleanly exit immediately
                            execute_exit_game(/*sync_gb_cart=*/false, /*skip_save_read=*/true, /*from_bios=*/true);
                            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                            continue;
                        }
                        ingame_page = InGamePage::ExitCartPrompt;
                        ingame_exit_sel = 0;
                        ingame_notice.clear();
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    } else {
                        execute_exit_game(/*sync_gb_cart=*/true, /*skip_save_read=*/false, /*from_bios=*/false);
                        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                        continue;
                    }
                }
            }

            if (ingame_needs_redraw) {
                ingame_needs_redraw = false;
                if (ingame_page == InGamePage::Main) {
                    const bool rtc_dirty = g_launcher->supports_rtc_override() &&
                                           (g_launcher->active_has_rtc() != ingame_boot_rtc);
                    const std::string title = g_launcher->active_rom_title().empty()
                                                  ? std::string(TRW("GAME MENU", 29))
                                                  : g_launcher->active_rom_title();
                    const std::string main_note = rtc_dirty
                                                ? std::string(TRW("RTC changed - Restart Core to apply", 35))
                                                : !ingame_notice.empty()
                                                      ? ingame_notice
                                                      : ((g_launcher->is_gb_cart_shadow() && g_launcher->has_save_file())
                                                             ? std::string(TRW("Cheat Mode: Sync option on exit", 35))
                                                             : std::string());
                    g_ui.render_ingame_menu(g_fpga, title, rows, ingame_sel, main_note);
                } else if (ingame_page == InGamePage::ExitCartPrompt) {
                    g_ui.render_ingame_menu(g_fpga, TRW("EXIT CARTRIDGE CHEAT MODE", 29), rows, ingame_exit_sel,
                                            TRW("Write save changes back to cart?", 35),
                                            TRW("A:Confirm  B:Back  HOME:Resume", 35));
                } else if (ingame_page == InGamePage::GbModePrompt) {
                    const char* gb_title = pending_gb_cart_dmg ? TRW("SWITCH TO GB (DMG) MODE?", 29)
                                                               : TRW("SWITCH TO GBC/AUTO MODE?", 29);
                    g_ui.render_ingame_menu(g_fpga, gb_title, rows, ingame_gbmode_sel,
                                            TRW("Reboots game! Save in-game first.", 35),
                                            TRW("A:Confirm  B:Cancel  HOME:Resume", 35));
                } else if (ingame_page == InGamePage::DiscSelect) {
                    g_ui.render_ingame_menu(g_fpga, TRW("CHANGE DISC", 29), rows, ingame_disc_sel,
                                            ingame_notice.empty() ? std::string(TRW("Memory cards stay with the game", 35))
                                                                  : ingame_notice,
                                            TRW("A:Insert  B:Back  HOME:Resume", 35));
                } else if (ingame_page == InGamePage::GhDisplay) {
                    const char* gh_note = (g_launcher->gh_display_support() == 1)
                                              ? "Hardware Pixel FX + White Balance: LIVE"
                                              : "Rev 4 LCD Color Temp & White Balance";
                    g_ui.render_ingame_menu(g_fpga, "FX / WHITE BALANCE", rows, ingame_gh_sel,
                                            gh_note, TRW("A/L/R:Adjust  B:Back  HOME:Resume", 35));
                } else if (ingame_page == InGamePage::HudConfig) {
                    g_ui.render_ingame_menu(g_fpga, TRW("OVERLAY HUD CONFIG", 29), rows, ingame_hud_sel,
                                            "", TRW("A/L/R:Toggle  B:Back  HOME:Resume", 35));
                } else if (ingame_page == InGamePage::Achievements) {
                    ingame_ra_summary = g_ra.game_summary();
                    const uint32_t cur_gen = g_ra.game_generation();
                    if ((ingame_ra_items.empty() && ingame_ra_summary.identified) ||
                        ingame_ra_items_gen != cur_gen ||
                        ingame_ra_window_start != ingame_ra_scroll) {
                        ingame_ra_total = static_cast<int>(g_ra.achievement_count());
                        if (ingame_ra_total <= 0) {
                            ingame_ra_sel = ingame_ra_scroll = 0;
                            shrink_clear_vec(ingame_ra_items);
                            ingame_ra_window_start = 0;
                        } else {
                            if (ingame_ra_sel >= ingame_ra_total) ingame_ra_sel = ingame_ra_total - 1;
                            int max_top = std::max(0, ingame_ra_total - 7);
                            ingame_ra_scroll = std::clamp(ingame_ra_scroll, 0, max_top);
                            if (ingame_ra_sel < ingame_ra_scroll) ingame_ra_scroll = ingame_ra_sel;
                            if (ingame_ra_sel >= ingame_ra_scroll + 7) ingame_ra_scroll = ingame_ra_sel - 6;
                            ingame_ra_items        = g_ra.read_achievements_window(static_cast<size_t>(ingame_ra_scroll), 7);
                            ingame_ra_window_start = ingame_ra_scroll;
                        }
                        ingame_ra_items_gen = cur_gen;
                    }
                    set_crash_crumb("ra_render_ach");
                    g_ui.render_ra_achievements(g_fpga, ingame_ra_summary, ingame_ra_items,
                                                ingame_ra_total, ingame_ra_sel, ingame_ra_scroll,
                                                ingame_ra_window_start);
                    set_crash_crumb("ingame_menu");
                } else {
                    std::string ctitle = TRF("SESSION CHEATS (%u ON)",
                                             static_cast<unsigned>(g_launcher->cheats().enabled_count()));
                    g_ui.render_ingame_menu(g_fpga, ctitle, rows, ingame_cheat_sel,
                                            ingame_notice, TRW("A:Toggle  X:All Off  B:Back", 35),
                                            ingame_cheat_scroll,
                                            static_cast<int>(g_launcher->cheats().count()));
                }
            } else if (!g_screen_dimmed && !g_sleeping && !g_power_dialog_open) {
                g_ui.tick_marquee(g_fpga, esp_timer_get_time());
            }

            prev           = cur;
            prev_phys_home = phys_home;
            prev_dock_home = dock_home;
            const bool ig_marquee = g_ui.is_marquee_animating() && !g_screen_dimmed;
            uint32_t ig_wait_ms = ig_marquee
                                      ? 35u
                                      : ((now_us - last_input_us >= 3'000'000) ? 100u : 25u);
            if (g_input.has_pending_debounce()) {
                ig_wait_ms = std::min<uint32_t>(ig_wait_ms, 8u);
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ig_wait_ms));
            continue;
        }

        // Dedicated low-latency FlashGBX FIFO <-> USB CDC1 bridge loop (zero menu sleep latency)
        if (screen == UiScreen::FlashGbx) {
            bool any_moved = false;
            for (int burst = 0; burst < 16; ++burst) {
                if (!g_flashgbx.poll(g_fpga, g_usb)) break;
                any_moved = true;
            }
            if (any_moved) {
                last_input_us = now_us;
            }

            if (now_us - flashgbx_last_btn_us >= 25'000) {
                flashgbx_last_btn_us = now_us;
                auto cur = g_input.poll(g_fpga, &dock_snap);
                if ((cur.b && !prev.b) || (cur.home && !prev.home)) {
                    g_ui.render_message(g_fpga, TRW("EXITING FLASHGBX...", 40), TRW("Restoring USB & cartridge power", 40));
                    g_flashgbx.end(g_fpga, g_usb);
                    cached_cart_probe.valid = false;
                    sync_crt_menu_audio();
                    screen = flashgbx_return_scr;
                    needs_redraw = true;
                    g_usb.get_snapshot(dock_snap);
                    prev = g_input.poll(g_fpga, &dock_snap);
                    prev.b = true;
                    prev.home = true;
                    continue;
                }
                prev = cur;
            }

            const bool is_gb_now    = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
            const bool pwr_now_fb   = g_flashgbx.is_cart_powered();
            const bool ready_now_fb = g_flashgbx.is_active() && g_usb.is_flashgbx_usb_ready();
            const bool usb_now_fb   = g_flashgbx.is_active() && g_usb.is_flashgbx_connected();
            const uint64_t tx_now   = g_flashgbx.tx_bytes();
            const uint64_t rx_now   = g_flashgbx.rx_bytes();
            const bool state_changed = (is_gb_now != flashgbx_ui_gb) ||
                                       (pwr_now_fb != flashgbx_ui_pwr) ||
                                       (ready_now_fb != flashgbx_ui_ready) ||
                                       (usb_now_fb != flashgbx_ui_usb);
            const bool bytes_changed = (tx_now != flashgbx_ui_tx || rx_now != flashgbx_ui_rx);
            const int64_t idle_since_act_us = now_us - g_flashgbx.last_activity_us();

            // Never stall FlashGBX's 75 ms QUERY_FW_INFO handshake with a ~18 ms full-screen SPI render:
            // defer state/byte redraws until the USB bridge has been quiet for >= 300 ms (or 1 Hz during dumps).
            const bool quiet_redraw = (state_changed || bytes_changed) && !any_moved &&
                                      (idle_since_act_us >= 300'000) &&
                                      (now_us - flashgbx_last_draw_us >= 250'000);
            const bool periodic_dump_redraw = bytes_changed && (now_us - flashgbx_last_draw_us >= 1'000'000);

            if (needs_redraw || quiet_redraw || periodic_dump_redraw) {
                needs_redraw          = false;
                flashgbx_ui_gb        = is_gb_now;
                flashgbx_ui_pwr       = pwr_now_fb;
                flashgbx_ui_ready     = ready_now_fb;
                flashgbx_ui_usb       = usb_now_fb;
                flashgbx_ui_tx        = tx_now;
                flashgbx_ui_rx        = rx_now;
                flashgbx_last_draw_us = now_us;
                g_ui.render_flashgbx(g_fpga, is_gb_now, pwr_now_fb, ready_now_fb, usb_now_fb, tx_now, rx_now);
            }

            if (!any_moved) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1));
            }
            continue;
        }

        // 3. OS Menus (handheld + docked USB/Bluetooth controllers unified)
        sync_crt_menu_audio();
        g_ingame_cheats_page_open = false;
        g_ra.poll_responses();
        if (g_ra.auth_state() != ra_last_auth_state) {
            ra_last_auth_state = g_ra.auth_state();
            if (screen == UiScreen::RaSettings || screen == UiScreen::SettingsCategory) {
                if (ra_last_auth_state == gamebub::net::RaAuthState::SignedIn ||
                    ra_last_auth_state == gamebub::net::RaAuthState::Error) {
                    ra_status_override.clear();
                }
                needs_redraw = true;
            }
        }
        if (g_ra.config().enabled && g_ra.config().has_credentials() &&
            g_ra.pending_offline_unlocks() > 0 && g_wifi.is_connected()) {
            g_ra.flush_offline_queue();
        }
        if (dock_snap.gamepad_count != last_gamepad_count) {
            last_gamepad_count = dock_snap.gamepad_count;
            if (screen == UiScreen::Home || screen == UiScreen::Browser) {
                needs_redraw = true;
            }
        }
        if (gpio_get_level(gamebub::rev4::PIN_IRQ) == 0) {
            g_fpga.write_u32(gamebub::rev4::reg::CTRL_IRQ_PENDING, gamebub::rev4::reg::irq::BUTTON);
        }
        auto cur = g_input.poll(g_fpga, &dock_snap);
        auto edge = [](bool now, bool was) { return now && !was; };
        bool had_activity = (cur.merged_mask != prev.merged_mask);
        last_dock_seq = dock_snap.input_seq;
        if (had_activity) {
            restore_if_dimmed();
        }

        if (edge(cur.vol_up, prev.vol_up)) {
            if (cur.home) adjust_brightness(+5, needs_redraw);
            else          adjust_volume(+5, needs_redraw);
        } else if (edge(cur.vol_down, prev.vol_down)) {
            if (cur.home) adjust_brightness(-5, needs_redraw);
            else          adjust_volume(-5, needs_redraw);
        }

        // Global OS menu screenshot via SELECT or docked controller Capture button
        if (edge(cur.select, prev.select) || edge(cur.capture, prev.capture)) {
            take_menu_screenshot();
        }

        // Subtle Pip-Boy CRT mechanical UI SFX (only active when Pip-Boy CRT bitstream + sound enabled)
        if (crt_audio_hw_ready() &&
            screen != UiScreen::UsbMsc &&
            screen != UiScreen::BatchScrape) {
            const int pb_sound_row = (g_pipboy_banner == gamebub::ui::PipBoyBanner::VaultDoor) ? 3 : 2;
            bool on_crt_sound_row = (screen == UiScreen::PipBoyOptions && pipboy_opts_row == pb_sound_row);
            bool on_power_off_row = (screen == UiScreen::PowerMenu && (power_sel == 3 || power_sel == 5));
            if (screen == UiScreen::SettingsCategory) {
                auto sitems = settings_items_for_category(static_cast<gamebub::ui::SettingsCategory>(settings_cat));
                if (settings_sub_row >= 0 && settings_sub_row < static_cast<int>(sitems.size())) {
                    const auto si = sitems[static_cast<size_t>(settings_sub_row)];
                    if (si == gamebub::ui::SettingsItem::PowerOff) on_power_off_row = true;
                }
            }
            const bool nav_edge = edge(cur.up, prev.up) || edge(cur.down, prev.down) ||
                                  edge(cur.l1, prev.l1) || edge(cur.r1, prev.r1) ||
                                  (!on_crt_sound_row && (edge(cur.left, prev.left) || edge(cur.right, prev.right)));
            if (nav_edge) {
                trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_NAV_TICK);
            } else if (edge(cur.b, prev.b)) {
                trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_BACK);
            } else if (edge(cur.a, prev.a) || edge(cur.x, prev.x) ||
                       edge(cur.y, prev.y) || edge(cur.start, prev.start)) {
                const bool skip_confirm = on_power_off_row ||
                                          (on_crt_sound_row && edge(cur.a, prev.a)) ||
                                          (screen == UiScreen::ThemePicker && (edge(cur.a, prev.a) || edge(cur.x, prev.x)));
                if (!skip_confirm) {
                    trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
                }
            }
        }

        if (screen == UiScreen::Home) {
            if (edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                if (home_tile < 4) {
                    home_tile ^= 1;
                    needs_redraw = true;
                }
            } else if (edge(cur.down, prev.down)) {
                if (home_tile == 0)      home_tile = 2;
                else if (home_tile == 1) home_tile = 3;
                else if (home_tile == 2 || home_tile == 3) home_tile = 4;
                else                     home_tile = 0;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                if (home_tile == 4)      home_tile = 2;
                else if (home_tile == 2) home_tile = 0;
                else if (home_tile == 3) home_tile = 1;
                else                     home_tile = 4;
                needs_redraw = true;
            } else if (edge(cur.x, prev.x)) {
                open_launch_core(UiScreen::Home);
            } else if (edge(cur.y, prev.y)) {
                screen = UiScreen::Browser;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                settings_return_scr = UiScreen::Home;
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                if (home_tile == 0) {
                    screen = UiScreen::Browser;
                    needs_redraw = true;
                } else if (home_tile == 1) {
                    open_launch_core(UiScreen::Home);
                } else if (home_tile == 2) {
                    open_file_manager(UiScreen::Home);
                } else if (home_tile == 3) {
                    settings_return_scr = UiScreen::Home;
                    screen = UiScreen::Settings;
                    needs_redraw = true;
                } else {
                    power_sel = 0;
                    screen = UiScreen::PowerMenu;
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::PowerMenu) {
            if (edge(cur.b, prev.b)) {
                screen = g_ui_classic ? UiScreen::Browser : UiScreen::Home;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                power_sel = (power_sel + 1) % 6;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                power_sel = (power_sel + 5) % 6;
                needs_redraw = true;
            } else if (edge(cur.x, prev.x)) {
                open_cart_options(UiScreen::PowerMenu, cur);
            } else if (edge(cur.a, prev.a)) {
                if (power_sel == 0 && g_launcher) {
                    const bool is_gb = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
                    if (launch_cart_unified(is_gb, nullptr, cur,
                                            g_ui_classic ? UiScreen::Browser : UiScreen::Home)) {
                        continue;
                    }
                } else if (power_sel == 1 && g_launcher) {
                    open_cart_options(UiScreen::PowerMenu, cur);
                } else if (power_sel == 2) {
                    if (enter_flashgbx_mode(UiScreen::PowerMenu, cur)) {
                        continue;
                    }
                } else if (power_sel == 3) {
                    enter_sleep(dock_snap);
                    pwr_cooldown_until_us = esp_timer_get_time() + 250'000;
                    prev = cur;
                    continue;
                } else if (power_sel == 4) {
                    g_ui.render_message(g_fpga, TRW("REBOOTING...", 40), TRW("Please wait", 40));
                    clean_reboot(false);
                } else if (power_sel == 5) {
                    g_ui.render_message(g_fpga, TRW("POWERING OFF...", 40), TRW("Goodbye", 40));
                    vTaskDelay(pdMS_TO_TICKS(300));
                    clean_power_off();
                }
            }
        }
        else if (screen == UiScreen::Browser) {
            uint32_t total = g_index.count();
            if (edge(cur.start, prev.start)) {
                settings_return_scr = UiScreen::Browser;
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (edge(cur.y, prev.y)) {
                const bool now_show = !g_index.show_hidden();
                g_index.set_show_hidden(now_show);
                open_rom_dir(cur_dir, true);
                uint32_t new_total = g_index.count();
                if (now_show || new_total == 0) {
                    cursor       = 0;
                    window_start = 0;
                } else if (cursor >= new_total) {
                    cursor = new_total - 1;
                }
                browser_sel_art_hash     = 0;
                browser_sel_art_cached   = false;
                browser_sel_art_enqueued = false;
                show_toast(now_show ? TRW("Showing hidden items", 38)
                                    : TRW("Hidden items off", 38), needs_redraw);
            } else if (total > 0) {
                if (edge(cur.down, prev.down)) {
                    cursor = (cursor + 1 < total) ? cursor + 1 : 0;
                    needs_redraw = true;
                } else if (edge(cur.up, prev.up)) {
                    cursor = (cursor > 0) ? cursor - 1 : total - 1;
                    needs_redraw = true;
                } else if (edge(cur.right, prev.right)) {
                    cursor = std::min(total - 1, cursor + PAGE_SIZE);
                    needs_redraw = true;
                } else if (edge(cur.left, prev.left)) {
                    cursor = (cursor > PAGE_SIZE) ? cursor - PAGE_SIZE : 0;
                    needs_redraw = true;
                } else if (edge(cur.r1, prev.r1)) {
                    cursor = g_index.find_next_letter(cursor, true);
                    needs_redraw = true;
                } else if (edge(cur.l1, prev.l1)) {
                    cursor = g_index.find_next_letter(cursor, false);
                    needs_redraw = true;
                } else if (edge(cur.x, prev.x)) {
                    std::vector<gamebub::core::RomEntry> sel;
                    if (g_index.read_window(cursor, 1, sel) == ESP_OK && !sel.empty()) {
                        std::string full_item = cur_dir + "/" + sel[0].filename;
                        if (sel[0].flags & 0x01) {
                            // Folder: quick hide/unhide
                            const bool now_hidden = g_index.toggle_hidden(full_item);
                            open_rom_dir(cur_dir, true);
                            uint32_t new_total = g_index.count();
                            if (new_total == 0) {
                                cursor       = 0;
                                window_start = 0;
                            } else if (cursor >= new_total) {
                                cursor = new_total - 1;
                            }
                            browser_sel_art_hash     = 0;
                            browser_sel_art_cached   = false;
                            browser_sel_art_enqueued = false;
                            show_toast(now_hidden ? TRW("Folder hidden (Y to show)", 38)
                                                  : TRW("Folder unhidden", 38), needs_redraw);
                        } else {
                            // ROM: open ROM Options (Cheats download/delete, RTC, Core, Hide)
                            rom_opt_is_cart    = false;
                            rom_opt_return_scr = UiScreen::Browser;
                            rom_opt_path       = full_item;
                            rom_opt_title      = sel[0].display_name;
                            rom_opt_sys        = static_cast<gamebub::core::SystemType>(sel[0].system);
                            rom_opt_hidden     = (sel[0].flags & 0x02) != 0;
                            rom_opt_ext_matches.clear();
                            if (rom_opt_sys != gamebub::core::SystemType::GB &&
                                rom_opt_sys != gamebub::core::SystemType::GBC &&
                                rom_opt_sys != gamebub::core::SystemType::GBA) {
                                rom_opt_ext_matches = g_cores.find_matching_cores(full_item);
                            }
                            auto eff = gamebub::core::CheatEngine::infer_system(rom_opt_sys, full_item);
                            const auto tag_sys = (eff != gamebub::core::SystemType::Unknown) ? eff : rom_opt_sys;
                            switch (tag_sys) {
                                case gamebub::core::SystemType::GB:        rom_opt_sys_tag = "GB"; break;
                                case gamebub::core::SystemType::GBC:       rom_opt_sys_tag = "GBC"; break;
                                case gamebub::core::SystemType::GBA:       rom_opt_sys_tag = "GBA"; break;
                                case gamebub::core::SystemType::NES:       rom_opt_sys_tag = "NES"; break;
                                case gamebub::core::SystemType::SNES:      rom_opt_sys_tag = "SNES"; break;
                                case gamebub::core::SystemType::N64:       rom_opt_sys_tag = "N64"; break;
                                case gamebub::core::SystemType::MegaDrive: rom_opt_sys_tag = "MD"; break;
                                default:                                   rom_opt_sys_tag = "ROM"; break;
                            }
                            rom_opt_sel = 0;
                            g_overrides.load();
                            refresh_rom_options();
                            screen = UiScreen::RomOptions;
                            needs_redraw = true;
                        }
                    }
                } else if (edge(cur.a, prev.a)) {
                    std::vector<gamebub::core::RomEntry> sel;
                    if (g_index.read_window(cursor, 1, sel) == ESP_OK && !sel.empty()) {
                        if (sel[0].flags & 0x01) {
                            dir_stack.push_back({cur_dir, cursor, window_start});
                            cur_dir = cur_dir + "/" + sel[0].filename;
                            open_rom_dir(cur_dir);
                            cursor = 0;
                            window_start = 0;
                            browser_sel_art_hash     = 0;
                            browser_sel_art_enqueued = false;
                            needs_redraw = true;
                        } else {
                            auto sys = static_cast<gamebub::core::SystemType>(sel[0].system);
                            std::string full_path = cur_dir + "/" + sel[0].filename;
                            if (launch_rom_unified(sys, full_path, sel[0].display_name, cur_dir, cur, UiScreen::Browser)) {
                                continue;
                            }
                        }
                    }
                }
            }
            if (edge(cur.b, prev.b)) {
                if (!dir_stack.empty()) {
                    auto prev_dir = std::move(dir_stack.back());
                    dir_stack.pop_back();
                    cur_dir = std::move(prev_dir.path);
                    open_rom_dir(cur_dir);
                    uint32_t new_total = g_index.count();
                    cursor = (new_total > 0) ? std::min(prev_dir.cursor, new_total - 1) : 0;
                    window_start = (new_total > 0) ? std::min(prev_dir.window_start, cursor) : 0;
                    browser_sel_art_hash     = 0;
                    browser_sel_art_enqueued = false;
                    needs_redraw = true;
                } else if (!g_ui_classic) {
                    screen = UiScreen::Home;
                    needs_redraw = true;
                }
            }
            if (cursor < window_start) window_start = cursor;
            else if (cursor >= window_start + PAGE_SIZE) window_start = cursor - PAGE_SIZE + 1;
        }
        else if (screen == UiScreen::RomOptions) {
            auto open_rom_cheat_osk = [&](const std::string& initial_query) {
                if (!ensure_wifi_ready_for_action(TRW("Search online cheat database?", 39), false, cur)) {
                    needs_redraw = true;
                    return;
                }
                osk_mode       = OskMode::CheatSearch;
                osk_title      = TRW("MANUAL CHEAT SEARCH", 42);
                osk_submit_lbl = TRW("Search", 8);
                osk_text       = initial_query;
                osk_row = osk_col = 0;
                osk_shift      = false;
                screen         = UiScreen::TextOsk;
                needs_redraw   = true;
            };

            if (edge(cur.b, prev.b)) {
                rom_cheats_engine.clear();
                cheat_src_candidates.clear();
                cheat_src_rows.clear();
                cheat_last_query.clear();
                if (rom_opt_is_cart && cached_cart_probe.shadow_ready) {
                    gamebub::core::CoreLauncher::cleanup_ephemeral_cart_shadow();
                    cached_cart_probe.shadow_ready = false;
                }
                screen = rom_opt_return_scr;
                needs_redraw = true;
            } else if (!rom_opt_actions.empty() && edge(cur.down, prev.down)) {
                rom_opt_sel = (rom_opt_sel + 1) % static_cast<int>(rom_opt_actions.size());
                needs_redraw = true;
            } else if (!rom_opt_actions.empty() && edge(cur.up, prev.up)) {
                rom_opt_sel = (rom_opt_sel + static_cast<int>(rom_opt_actions.size()) - 1) % static_cast<int>(rom_opt_actions.size());
                needs_redraw = true;
            } else if (!rom_opt_actions.empty()) {
                auto act = rom_opt_actions[rom_opt_sel];
                if (act == RomOptAction::Launch && edge(cur.a, prev.a)) {
                    rom_cheats_engine.clear();
                    cheat_src_candidates.clear();
                    cheat_src_rows.clear();
                    cheat_last_query.clear();
                    if (rom_opt_is_cart) {
                        const UiScreen ret = (rom_opt_return_scr == UiScreen::PowerMenu)
                                                 ? (g_ui_classic ? UiScreen::Browser : UiScreen::Home)
                                                 : rom_opt_return_scr;
                        screen = ret;
                        if (launch_cart_unified(cached_cart_probe.is_gb_slot, &cached_cart_probe, cur, ret)) {
                            continue;
                        }
                    } else {
                        screen = UiScreen::Browser;
                        if (launch_rom_unified(rom_opt_sys, rom_opt_path, rom_opt_title, cur_dir, cur, UiScreen::Browser)) {
                            continue;
                        }
                    }
                } else if (act == RomOptAction::EnterGbCheatMode && edge(cur.a, prev.a)) {
                    enter_gb_cart_cheat_mode(cur);
                } else if (act == RomOptAction::LaunchDirectCart && edge(cur.a, prev.a)) {
                    rom_cheats_engine.clear();
                    cheat_src_candidates.clear();
                    cheat_src_rows.clear();
                    cheat_last_query.clear();
                    gamebub::core::CoreLauncher::cleanup_ephemeral_cart_shadow();
                    cached_cart_probe.shadow_ready = false;
                    const UiScreen ret = (rom_opt_return_scr == UiScreen::PowerMenu)
                                             ? (g_ui_classic ? UiScreen::Browser : UiScreen::Home)
                                             : rom_opt_return_scr;
                    screen = ret;
                    if (launch_cart_unified(true, nullptr, cur, ret)) {
                        continue;
                    }
                } else if (act == RomOptAction::ManageCheats && edge(cur.a, prev.a)) {
                    if (rom_opt_cheat_ready && !rom_cheats_engine.has_cheats()) {
                        refresh_rom_options();
                    }
                    rom_cheat_sel = 0;
                    rebuild_rom_cheat_rows();
                    screen = UiScreen::RomCheats;
                    needs_redraw = true;
                } else if (act == RomOptAction::DownloadCheats && edge(cur.a, prev.a)) {
                    if (!ensure_wifi_ready_for_action(TRW("Download cheats for this game?", 39), false, cur)) {
                        needs_redraw = true;
                    } else {
                        g_scraper.disconnect_and_wait(1500);
                        g_ra.release_idle_worker();
                        rom_cheats_engine.clear();
                        shrink_clear_vec(rom_cheat_rows);
                        shrink_clear_vec(window);
                        g_ui.release_strip();
                        set_crash_crumb("menu_cheat_search");
                        gamebub::net::ScopedWifiLease wifi_lease(g_wifi);
                        g_wifi.set_power_save(false);
                        gamebub::core::CheatSearchResult sr{};
                        auto prog = [&](const char* status) {
                            g_ui.render_message(g_fpga, TRW("FINDING CHEATS...", 40), status ? TR(status) : "");
                            g_ui.release_strip();
                        };
                        if (rom_opt_is_cart) {
                            sr = gamebub::core::CheatEngine::search_for_physical_cart(
                                cached_cart_probe.cart, prog);
                        } else {
                            sr = gamebub::core::CheatEngine::search_for_rom(
                                rom_opt_sys, rom_opt_path, prog,
                                snes_wram_direct_for_rom_opt());
                        }
                        g_wifi.set_power_save(true);
                        if (!sr.ok) {
                            g_ui.render_message(g_fpga, TRW("CHEAT SEARCH FAILED", 40),
                                                sr.error_msg.empty() ? std::string(TRW("Catalog fetch failed", 40)) : TR(sr.error_msg));
                            vTaskDelay(pdMS_TO_TICKS(1500));
                            refresh_rom_options();
                            needs_redraw = true;
                            g_usb.get_snapshot(dock_snap);
                            cur = g_input.poll(g_fpga, &dock_snap);
                        } else if (sr.candidates.empty()) {
                            g_ui.render_message(g_fpga, TRW("NO AUTO MATCH FOUND", 40), TRW("Opening manual search...", 40));
                            vTaskDelay(pdMS_TO_TICKS(900));
                            shrink_clear_vec(cheat_src_candidates);
                            shrink_clear_vec(cheat_src_rows);
                            open_rom_cheat_osk(clean_title_for_cheat_search(rom_opt_title));
                            g_usb.get_snapshot(dock_snap);
                            cur = g_input.poll(g_fpga, &dock_snap);
                        } else if (!rom_opt_cheat_ready &&
                                   (sr.candidates.size() == 1 || (sr.crc_matched && sr.exact_match))) {
                            cheat_src_catalog_sys = sr.catalog_sys;
                            download_rom_opt_candidate(sr.candidates[0].name, cur);
                        } else {
                            cheat_src_catalog_sys = sr.catalog_sys;
                            cheat_src_candidates = std::move(sr.candidates);
                            cheat_src_rows.clear();
                            cheat_src_rows.reserve(cheat_src_candidates.size());
                            for (size_t i = 0; i < cheat_src_candidates.size(); ++i) {
                                cheat_src_rows.push_back(
                                    format_cheat_candidate_row(cheat_src_candidates[i].name, i == 0));
                            }
                            if (sr.crc_matched && !sr.identified_name.empty()) {
                                cheat_src_subtitle = "CRC: " + sr.identified_name;
                            } else {
                                cheat_src_subtitle = TRW("Multiple versions - pick match:", 40);
                            }
                            cheat_src_sel = 0;
                            screen = UiScreen::CheatSourceSelect;
                            needs_redraw = true;
                            g_usb.get_snapshot(dock_snap);
                            cur = g_input.poll(g_fpga, &dock_snap);
                        }
                    }
                } else if (act == RomOptAction::SearchCheatsManual && edge(cur.a, prev.a)) {
                    cheat_src_candidates.clear();
                    cheat_src_rows.clear();
                    open_rom_cheat_osk(clean_title_for_cheat_search(rom_opt_title));
                } else if (act == RomOptAction::DeleteCheats && edge(cur.a, prev.a)) {
                    if (rom_opt_is_cart) {
                        gamebub::core::CheatEngine::delete_physical_cart_cheat_file(cached_cart_probe.cart);
                    } else {
                        gamebub::core::CheatEngine::delete_cheat_file(rom_opt_sys, rom_opt_path);
                    }
                    session_cheats.erase(rom_opt_path);
                    refresh_rom_options();
                    show_toast(TRW("Cheat file deleted", 38), needs_redraw);
                } else if (act == RomOptAction::RefreshBoxArt && edge(cur.a, prev.a)) {
                    if (!ensure_wifi_ready_for_action(TRW("Download box art for this game?", 39), false, cur)) {
                        needs_redraw = true;
                    } else {
                        const size_t sl = rom_opt_path.find_last_of('/');
                        const std::string fname = (sl == std::string::npos) ? rom_opt_path : rom_opt_path.substr(sl + 1);
                        const std::string stem  = gamebub::net::BoxArtScraper::strip_extension(fname.c_str());
                        g_scraper.disconnect_and_wait(1500);
                        if (!stem.empty()) {
                            std::remove(gamebub::net::BoxArtScraper::art_path_for(rom_opt_sys, stem.c_str()).c_str());
                        }
                        g_scraper.clear_attempted_cache();
                        g_ui.render_message(g_fpga, TRW("REFRESHING BOX ART...", 40), rom_opt_title);
                        g_ui.release_strip();
                        gamebub::net::ScopedWifiLease wifi_lease(g_wifi);
                        g_wifi.set_power_save(false);
                        const bool ok = !stem.empty() && g_scraper.scrape_sync(rom_opt_sys, stem.c_str());
                        g_scraper.disconnect_and_wait(800);
                        g_wifi.set_power_save(true);
                        g_art_dirty.store(true);
                        refresh_rom_options();
                        const char* art_toast = ok
                            ? TRW("Box art updated!", 38)
                            : (g_scraper.last_was_low_memory()
                                   ? TRW("Low memory, retry later", 38)
                                   : TRW("No box art found", 38));
                        show_toast(art_toast, needs_redraw);
                        g_usb.get_snapshot(dock_snap);
                        cur = g_input.poll(g_fpga, &dock_snap);
                    }
                } else if (act == RomOptAction::GbCartMode &&
                           (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right))) {
                    g_gb_cart_dmg = !g_gb_cart_dmg;
                    if (g_launcher) g_launcher->set_gb_cart_dmg_mode(g_gb_cart_dmg);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    refresh_rom_options();
                    needs_redraw = true;
                } else if (act == RomOptAction::DmgPalette &&
                           (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right))) {
                    const int delta = edge(cur.left, prev.left) ? 2 : 1;
                    g_dmg_palette = (g_dmg_palette + delta) % 3;
                    if (g_launcher) g_launcher->set_dmg_palette(g_dmg_palette);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    refresh_rom_options();
                    needs_redraw = true;
                } else if (act == RomOptAction::RescanCart && edge(cur.a, prev.a)) {
                    open_cart_options(rom_opt_return_scr, cur);
                } else if (act == RomOptAction::RtcOverride &&
                           (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right))) {
                    int cur_ov = static_cast<int>(g_overrides.get_rtc(rom_opt_path));
                    int delta  = edge(cur.left, prev.left) ? 2 : 1;
                    g_overrides.set_rtc(rom_opt_path, static_cast<gamebub::core::RtcOverride>((cur_ov + delta) % 3));
                    if (g_launcher) g_launcher->reload_overrides();
                    refresh_rom_options();
                    needs_redraw = true;
                } else if (act == RomOptAction::ChooseCore && edge(cur.a, prev.a) && !rom_opt_ext_matches.empty()) {
                    cs_rom_path   = rom_opt_path;
                    cs_rom_name   = rom_opt_title;
                    cs_matches    = rom_opt_ext_matches;
                    cs_sel        = 0;
                    cs_return_scr = UiScreen::RomOptions;
                    screen        = UiScreen::CoreSelect;
                    needs_redraw  = true;
                } else if (act == RomOptAction::ToggleHide && edge(cur.a, prev.a)) {
                    g_index.toggle_hidden(rom_opt_path);
                    rom_opt_hidden = !rom_opt_hidden;
                    open_rom_dir(cur_dir, true, /*show_ui_status=*/false);
                    uint32_t nt = g_index.count();
                    if (nt == 0) {
                        cursor       = 0;
                        window_start = 0;
                    } else {
                        if (cursor >= nt) cursor = nt - 1;
                        if (cursor < window_start) window_start = cursor;
                    }
                    refresh_rom_options();
                    show_toast(rom_opt_hidden ? TRW("ROM hidden", 38) : TRW("ROM unhidden", 38), needs_redraw);
                }
            }
        }
        else if (screen == UiScreen::RomCheats) {
            const int total = static_cast<int>(rom_cheats_engine.count());
            if (edge(cur.b, prev.b)) {
                sync_rom_opt_cheats_to_session();
                refresh_rom_options();
                screen = UiScreen::RomOptions;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                sync_rom_opt_cheats_to_session();
                rom_cheats_engine.clear();
                shrink_clear_vec(rom_cheat_rows);
                if (rom_opt_is_cart) {
                    const UiScreen ret = (rom_opt_return_scr == UiScreen::PowerMenu)
                                             ? (g_ui_classic ? UiScreen::Browser : UiScreen::Home)
                                             : rom_opt_return_scr;
                    screen = ret;
                    if (launch_cart_unified(cached_cart_probe.is_gb_slot, &cached_cart_probe, cur, ret)) {
                        continue;
                    }
                } else {
                    screen = UiScreen::Browser;
                    if (launch_rom_unified(rom_opt_sys, rom_opt_path, rom_opt_title, cur_dir, cur, UiScreen::Browser)) {
                        continue;
                    }
                }
            } else if (total > 0 && edge(cur.down, prev.down)) {
                rom_cheat_sel = (rom_cheat_sel + 1) % total;
                if (rom_cheat_sel < rom_cheat_scroll || rom_cheat_sel >= rom_cheat_scroll + 10) {
                    rebuild_rom_cheat_rows();
                }
                needs_redraw = true;
            } else if (total > 0 && edge(cur.up, prev.up)) {
                rom_cheat_sel = (rom_cheat_sel + total - 1) % total;
                if (rom_cheat_sel < rom_cheat_scroll || rom_cheat_sel >= rom_cheat_scroll + 10) {
                    rebuild_rom_cheat_rows();
                }
                needs_redraw = true;
            } else if (total > 0 && edge(cur.l1, prev.l1)) {
                rom_cheat_sel = std::max(0, rom_cheat_sel - 10);
                rebuild_rom_cheat_rows();
                needs_redraw = true;
            } else if (total > 0 && edge(cur.r1, prev.r1)) {
                rom_cheat_sel = std::min(total - 1, rom_cheat_sel + 10);
                rebuild_rom_cheat_rows();
                needs_redraw = true;
            } else if (edge(cur.x, prev.x)) {
                rom_cheats_engine.disable_all(nullptr);
                sync_rom_opt_cheats_to_session();
                rebuild_rom_cheat_rows();
                show_toast(TRW("All cheats disabled", 38), needs_redraw);
            } else if (total > 0 &&
                       (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right))) {
                const size_t cidx = static_cast<size_t>(rom_cheat_sel);
                if (rom_cheats_engine.toggle(nullptr, cidx)) {
                    sync_rom_opt_cheats_to_session();
                    rebuild_rom_cheat_rows();
                    needs_redraw = true;
                } else {
                    const auto& err = rom_cheats_engine.last_error();
                    show_toast(err.empty() ? std::string(TRW("Cheat unavailable", 38)) : TR(err), needs_redraw);
                }
            }
        }
        else if (screen == UiScreen::CheatSourceSelect) {
            const int total = static_cast<int>(cheat_src_candidates.size());
            if (edge(cur.b, prev.b)) {
                shrink_clear_vec(cheat_src_candidates);
                shrink_clear_vec(cheat_src_rows);
                if (rom_opt_cheat_ready && !rom_cheats_engine.has_cheats()) {
                    refresh_rom_options();
                }
                screen = UiScreen::RomOptions;
                needs_redraw = true;
            } else if (edge(cur.x, prev.x)) {
                osk_mode       = OskMode::CheatSearch;
                osk_title      = TRW("MANUAL CHEAT SEARCH", 42);
                osk_submit_lbl = TRW("Search", 8);
                osk_text       = cheat_last_query.empty() ? clean_title_for_cheat_search(rom_opt_title)
                                                          : cheat_last_query;
                osk_row = osk_col = 0;
                osk_shift      = false;
                screen         = UiScreen::TextOsk;
                needs_redraw   = true;
            } else if (total > 0 && edge(cur.down, prev.down)) {
                cheat_src_sel = (cheat_src_sel + 1) % total;
                needs_redraw = true;
            } else if (total > 0 && edge(cur.up, prev.up)) {
                cheat_src_sel = (cheat_src_sel + total - 1) % total;
                needs_redraw = true;
            } else if (total > 0 && edge(cur.l1, prev.l1)) {
                cheat_src_sel = std::max(0, cheat_src_sel - 8);
                needs_redraw = true;
            } else if (total > 0 && edge(cur.r1, prev.r1)) {
                cheat_src_sel = std::min(total - 1, cheat_src_sel + 8);
                needs_redraw = true;
            } else if (total > 0 && edge(cur.a, prev.a)) {
                const std::string chosen = cheat_src_candidates[static_cast<size_t>(cheat_src_sel)].name;
                download_rom_opt_candidate(chosen, cur);
            }
        }
        else if (screen == UiScreen::FileManager) {
            const int total = static_cast<int>(fm_entries.size());
            const int vis_cap = fm_clip_path.empty() ? 12 : 11;
            if (edge(cur.b, prev.b)) {
                if (fm_dir == "/sdcard" || fm_dir.size() <= 7) {
                    screen = fm_return_scr;
                    needs_redraw = true;
                } else {
                    size_t sl = fm_dir.find_last_of('/');
                    fm_dir = (sl != std::string::npos && sl >= 7) ? fm_dir.substr(0, sl) : "/sdcard";
                    load_file_manager_dir(fm_dir, fm_entries);
                    fm_cursor = fm_scroll = 0;
                    needs_redraw = true;
                }
            } else if (edge(cur.y, prev.y)) {
                if (!fm_clip_path.empty()) {
                    execute_fm_paste();
                    needs_redraw = true;
                } else {
                    osk_mode       = OskMode::NewFolder;
                    osk_title      = TRW("NEW FOLDER NAME", 42);
                    osk_submit_lbl = TRW("Create", 8);
                    osk_text.clear();
                    osk_row = osk_col = 0;
                    osk_shift = false;
                    screen = UiScreen::TextOsk;
                    needs_redraw = true;
                }
            } else if (edge(cur.x, prev.x)) {
                build_fm_actions();
                screen = UiScreen::FileAction;
                needs_redraw = true;
            } else if (total > 0) {
                if (edge(cur.down, prev.down)) {
                    fm_cursor = (fm_cursor + 1) % total;
                    needs_redraw = true;
                } else if (edge(cur.up, prev.up)) {
                    fm_cursor = (fm_cursor + total - 1) % total;
                    needs_redraw = true;
                } else if (edge(cur.right, prev.right)) {
                    fm_cursor = std::min(total - 1, fm_cursor + vis_cap);
                    needs_redraw = true;
                } else if (edge(cur.left, prev.left)) {
                    fm_cursor = std::max(0, fm_cursor - vis_cap);
                    needs_redraw = true;
                } else if (edge(cur.a, prev.a)) {
                    const auto& e = fm_entries[fm_cursor];
                    std::string full = fm_dir + "/" + e.name;
                    if (e.is_dir) {
                        fm_dir = full;
                        load_file_manager_dir(fm_dir, fm_entries);
                        fm_cursor = fm_scroll = 0;
                        needs_redraw = true;
                    } else if (e.is_rom) {
                        auto sys = detect_rom_sys_for_file(e.name);
                        char clean[88]{};
                        gamebub::core::RomIndex::make_display_name(e.name.c_str(), clean, sizeof(clean));
                        if (launch_rom_unified(sys, full, clean[0] ? std::string(clean) : e.name, fm_dir, cur, UiScreen::FileManager)) {
                            continue;
                        }
                    } else {
                        build_fm_actions();
                        screen = UiScreen::FileAction;
                        needs_redraw = true;
                    }
                }
            }
            if (fm_cursor < fm_scroll) fm_scroll = fm_cursor;
            else if (fm_cursor >= fm_scroll + vis_cap) fm_scroll = fm_cursor - vis_cap + 1;
            if (fm_scroll < 0) fm_scroll = 0;
        }
        else if (screen == UiScreen::FileAction) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::FileManager;
                needs_redraw = true;
            } else if (!fm_actions.empty() && edge(cur.down, prev.down)) {
                fm_action_sel = (fm_action_sel + 1) % static_cast<int>(fm_actions.size());
                needs_redraw = true;
            } else if (!fm_actions.empty() && edge(cur.up, prev.up)) {
                fm_action_sel = (fm_action_sel + static_cast<int>(fm_actions.size()) - 1) % static_cast<int>(fm_actions.size());
                needs_redraw = true;
            } else if (!fm_actions.empty() && edge(cur.a, prev.a)) {
                const FmAction chosen = fm_actions[fm_action_sel];
                const bool has_item = (!fm_entries.empty() && fm_cursor >= 0 && fm_cursor < static_cast<int>(fm_entries.size()));
                if (chosen == FmAction::OpenFolder && has_item) {
                    fm_dir = fm_dir + "/" + fm_entries[fm_cursor].name;
                    load_file_manager_dir(fm_dir, fm_entries);
                    fm_cursor = fm_scroll = 0;
                    screen = UiScreen::FileManager;
                    needs_redraw = true;
                } else if (chosen == FmAction::PlayRom && has_item) {
                    const auto& e = fm_entries[fm_cursor];
                    std::string full = fm_dir + "/" + e.name;
                    auto sys = detect_rom_sys_for_file(e.name);
                    char clean[88]{};
                    gamebub::core::RomIndex::make_display_name(e.name.c_str(), clean, sizeof(clean));
                    screen = UiScreen::FileManager;
                    if (launch_rom_unified(sys, full, clean[0] ? std::string(clean) : e.name, fm_dir, cur, UiScreen::FileManager)) {
                        continue;
                    }
                } else if (chosen == FmAction::Rename && has_item) {
                    osk_mode       = OskMode::FileRename;
                    osk_title      = TRW("RENAME ITEM", 42);
                    osk_submit_lbl = TRW("Rename", 8);
                    osk_target_id  = fm_entries[fm_cursor].name;
                    osk_text       = fm_entries[fm_cursor].name;
                    osk_row = osk_col = 0;
                    osk_shift = false;
                    screen = UiScreen::TextOsk;
                    needs_redraw = true;
                } else if (chosen == FmAction::MoveCut && has_item) {
                    fm_clip_name    = fm_entries[fm_cursor].name;
                    fm_clip_path    = fm_dir + "/" + fm_clip_name;
                    fm_clip_is_dir  = fm_entries[fm_cursor].is_dir;
                    fm_clip_is_move = true;
                    screen = UiScreen::FileManager;
                    show_toast(TRW("Cut to clipboard - go to dest & Y", 38), needs_redraw);
                } else if (chosen == FmAction::Copy && has_item) {
                    fm_clip_name    = fm_entries[fm_cursor].name;
                    fm_clip_path    = fm_dir + "/" + fm_clip_name;
                    fm_clip_is_dir  = false;
                    fm_clip_is_move = false;
                    screen = UiScreen::FileManager;
                    show_toast(TRW("Copied - go to dest & press Y", 38), needs_redraw);
                } else if (chosen == FmAction::Delete && has_item) {
                    fm_del_name        = fm_entries[fm_cursor].name;
                    fm_del_path        = fm_dir + "/" + fm_del_name;
                    fm_del_is_dir      = fm_entries[fm_cursor].is_dir;
                    fm_del_confirm_sel = false;
                    screen = UiScreen::FileConfirm;
                    needs_redraw = true;
                } else if (chosen == FmAction::NewFolder) {
                    osk_mode       = OskMode::NewFolder;
                    osk_title      = TRW("NEW FOLDER NAME", 42);
                    osk_submit_lbl = TRW("Create", 8);
                    osk_text.clear();
                    osk_row = osk_col = 0;
                    osk_shift = false;
                    screen = UiScreen::TextOsk;
                    needs_redraw = true;
                } else if (chosen == FmAction::PasteHere) {
                    screen = UiScreen::FileManager;
                    execute_fm_paste();
                    needs_redraw = true;
                } else if (chosen == FmAction::ClearClipboard) {
                    fm_clip_path.clear();
                    fm_clip_name.clear();
                    screen = UiScreen::FileManager;
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::FileConfirm) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::FileManager;
                needs_redraw = true;
            } else if (edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                fm_del_confirm_sel = !fm_del_confirm_sel;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                if (!fm_del_confirm_sel) {
                    screen = UiScreen::FileManager;
                    needs_redraw = true;
                } else {
                    g_ui.render_message(g_fpga, TRW("DELETING...", 40), fm_del_name);
                    bool ok = false;
                    if (fm_del_is_dir) {
                        g_index.invalidate_prefix(fm_del_path);
                        wipe_directory_contents(fm_del_path);
                        ok = (rmdir(fm_del_path.c_str()) == 0);
                    } else {
                        g_index.close_index_file();
                        ok = (unlink(fm_del_path.c_str()) == 0);
                    }
                    g_index.invalidate_dir(fm_dir);
                    if (fm_del_path == "/sdcard/.gbhidden") {
                        g_index.reload_hidden_list();
                        g_index.invalidate_all_dirs();
                    }
                    if (fm_clip_path == fm_del_path) {
                        fm_clip_path.clear();
                        fm_clip_name.clear();
                    }
                    rom_index_dirty = true;
                    load_file_manager_dir(fm_dir, fm_entries);
                    if (fm_cursor >= static_cast<int>(fm_entries.size())) {
                        fm_cursor = std::max(0, static_cast<int>(fm_entries.size()) - 1);
                    }
                    screen = UiScreen::FileManager;
                    show_toast(ok ? TRW("Deleted!", 38) : TRW("Delete failed", 38), needs_redraw);
                }
            }
        }
        else if (screen == UiScreen::Settings) {
            constexpr int kCatCount = static_cast<int>(gamebub::ui::SettingsCategory::Count);
            if (edge(cur.b, prev.b) || edge(cur.start, prev.start)) {
                if (g_ui_classic && settings_return_scr == UiScreen::Home) {
                    screen = UiScreen::Browser;
                } else {
                    screen = settings_return_scr;
                }
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                settings_cat = (settings_cat + 1) % kCatCount;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                settings_cat = (settings_cat + kCatCount - 1) % kCatCount;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                settings_sub_row = 0;
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::SettingsCategory) {
            using SI = gamebub::ui::SettingsItem;
            auto items = settings_items_for_category(static_cast<gamebub::ui::SettingsCategory>(settings_cat));
            const int n_items = static_cast<int>(items.size());
            if (settings_sub_row >= n_items) settings_sub_row = std::max(0, n_items - 1);

            if (edge(cur.b, prev.b)) {
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                screen = (g_ui_classic && settings_return_scr == UiScreen::Home) ? UiScreen::Browser : settings_return_scr;
                needs_redraw = true;
            } else if (n_items > 0 && edge(cur.down, prev.down)) {
                settings_sub_row = (settings_sub_row + 1) % n_items;
                needs_redraw = true;
            } else if (n_items > 0 && edge(cur.up, prev.up)) {
                settings_sub_row = (settings_sub_row + n_items - 1) % n_items;
                needs_redraw = true;
            } else if (n_items > 0) {
                switch (items[settings_sub_row]) {
                    case SI::Volume:
                        if (edge(cur.right, prev.right)) adjust_volume(+5, needs_redraw);
                        else if (edge(cur.left, prev.left)) adjust_volume(-5, needs_redraw);
                        break;
                    case SI::Brightness:
                        if (edge(cur.right, prev.right)) adjust_brightness(+5, needs_redraw, false);
                        else if (edge(cur.left, prev.left)) adjust_brightness(-5, needs_redraw, false);
                        break;
                    case SI::AutoDim:
                        if (edge(cur.right, prev.right) || edge(cur.a, prev.a)) {
                            g_auto_dim_mode = (g_auto_dim_mode + 1) % 4;
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        } else if (edge(cur.left, prev.left)) {
                            g_auto_dim_mode = (g_auto_dim_mode + 3) % 4;
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::GhDisplay:
                        if (edge(cur.a, prev.a) || edge(cur.right, prev.right)) {
                            gh_cfg_row = 0;
                            screen = UiScreen::GhDisplay;
                            needs_redraw = true;
                        }
                        break;
                    case SI::BootScreen:
                        if (edge(cur.a, prev.a) || edge(cur.right, prev.right)) {
                            boot_picker_entries = gamebub::ui::scan_boot_screens(/*create_dir_if_missing=*/true);
                            boot_picker_row = 0;
                            for (size_t i = 0; i < boot_picker_entries.size(); ++i) {
                                if (boot_picker_entries[i].id == g_boot_screen_id) {
                                    boot_picker_row = static_cast<int>(i);
                                    break;
                                }
                            }
                            screen = UiScreen::BootScreenPicker;
                            needs_redraw = true;
                        }
                        break;
                    case SI::PerfHudConfig:
                        if (edge(cur.a, prev.a)) {
                            hud_cfg_row = 0;
                            screen = UiScreen::HudConfig;
                            needs_redraw = true;
                        } else if (edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            g_perf_osd.enabled = !g_perf_osd.enabled;
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::HomeStyle:
                        if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            // Cycle Modern -> Classic -> Minimal -> Modern (Left goes backwards)
                            const bool fwd = !edge(cur.left, prev.left);
                            int style_idx = g_ui_minimal ? 2 : (g_ui_classic ? 1 : 0);
                            style_idx = (style_idx + (fwd ? 1 : 2)) % 3;
                            g_ui_classic = (style_idx == 1);
                            g_ui_minimal = (style_idx == 2);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            show_toast(g_ui_minimal ? TRW("Minimal ROM List enabled", 38)
                                                    : g_ui_classic ? TRW("Classic ROM Browser enabled", 38)
                                                                   : TRW("Modern Home Screen enabled", 38), needs_redraw);
                        }
                        break;
                    case SI::UiTheme:
                        if (edge(cur.a, prev.a)) {
                            theme_picker_row = gamebub::ui::ui_theme_catalog_index(g_ui_theme);
                            g_ui.set_theme(g_ui_theme);
                            screen = UiScreen::ThemePicker;
                            needs_redraw = true;
                        }
                        break;
                    case SI::PipBoyOptions:
                        if (edge(cur.a, prev.a)) {
                            pipboy_opts_row        = 0;
                            pipboy_opts_return_scr = UiScreen::SettingsCategory;
                            screen                 = UiScreen::PipBoyOptions;
                            needs_redraw           = true;
                        }
                        break;
                    case SI::TimeZone:
                        if (edge(cur.a, prev.a)) {
                            g_tz_auto = !g_tz_auto;
                            save_tz_settings();
                            if (g_tz_auto) trigger_auto_tz_fetch(true);
                            needs_redraw = true;
                        } else if (edge(cur.right, prev.right)) {
                            g_tz_auto = false;
                            g_tz_offset_min += 60;
                            if (g_tz_offset_min > 840) g_tz_offset_min = -720;
                            apply_timezone();
                            save_tz_settings();
                            needs_redraw = true;
                        } else if (edge(cur.left, prev.left)) {
                            g_tz_auto = false;
                            g_tz_offset_min -= 60;
                            if (g_tz_offset_min < -720) g_tz_offset_min = 840;
                            apply_timezone();
                            save_tz_settings();
                            needs_redraw = true;
                        }
                        break;
                    case SI::DmgPalette:
                        if (edge(cur.right, prev.right) || edge(cur.a, prev.a)) {
                            g_dmg_palette = (g_dmg_palette + 1) % 3;
                            if (g_launcher) g_launcher->set_dmg_palette(g_dmg_palette);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        } else if (edge(cur.left, prev.left)) {
                            g_dmg_palette = (g_dmg_palette + 2) % 3;
                            if (g_launcher) g_launcher->set_dmg_palette(g_dmg_palette);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::ColorProfile:
                        if (edge(cur.right, prev.right) || edge(cur.a, prev.a)) {
                            g_color_profile = (g_color_profile + 1) % 6;
                            if (g_launcher) g_launcher->set_color_profile(g_color_profile);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        } else if (edge(cur.left, prev.left)) {
                            g_color_profile = (g_color_profile + 5) % 6;
                            if (g_launcher) g_launcher->set_color_profile(g_color_profile);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::GbaGbp:
                        if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            g_gba_gbp = !g_gba_gbp;
                            if (g_launcher) g_launcher->set_gba_gbp(g_gba_gbp);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::AutoBootCart:
                        if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            g_auto_boot_cart = !g_auto_boot_cart;
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::DockScreen:
                        if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            g_dock_use_builtin = !g_dock_use_builtin;
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            if (dock_snap.dock.docked && g_launcher) {
                                g_launcher->set_dock_state(true, g_dock_use_builtin);
                            }
                            needs_redraw = true;
                        }
                        break;
                    case SI::DockSwapAbxy:
                        if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            g_dock_swap_abxy = !g_dock_swap_abxy;
                            g_input.set_swap_abxy(g_dock_swap_abxy);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::Language: {
                        constexpr int kLangCount = static_cast<int>(gamebub::i18n::Lang::Count);
                        if (edge(cur.a, prev.a)) {
                            lang_picker_row = static_cast<int>(g_ui_lang);
                            gamebub::i18n::set_language(g_ui_lang);
                            screen = UiScreen::LanguagePicker;
                            needs_redraw = true;
                        } else if (edge(cur.right, prev.right) || edge(cur.left, prev.left)) {
                            const int cur_i = static_cast<int>(g_ui_lang);
                            const int nxt_i = edge(cur.right, prev.right)
                                                  ? (cur_i + 1) % kLangCount
                                                  : (cur_i + kLangCount - 1) % kLangCount;
                            g_ui_lang = static_cast<gamebub::i18n::Lang>(nxt_i);
                            gamebub::i18n::set_language(g_ui_lang);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    }
                    case SI::PowerOnHold:
                        if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            g_power_on_hold = !g_power_on_hold;
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
                        break;
                    case SI::WifiRadio:
                        if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                            g_wifi.set_enabled(!g_wifi.is_enabled());
                            needs_redraw = true;
                        }
                        break;
                    case SI::WifiScan:
                        if (edge(cur.a, prev.a)) {
                            g_ui.render_message(g_fpga, TRW("SCANNING WI-FI...", 40), TRW("Please wait", 40));
                            wifi_sel = 0;
                            if (g_wifi.scan_networks(wifi_nets) != ESP_OK || wifi_nets.empty()) {
                                wifi_status = TRNW("No networks found. Press START to rescan.", 42);
                            } else {
                                wifi_status.clear();
                            }
                            screen = UiScreen::WifiScan;
                            needs_redraw = true;
                        }
                        break;
                    case SI::RetroAchievements:
                        if (edge(cur.a, prev.a)) {
                            ra_settings_row = 0;
                            ra_status_override.clear();
                            if (g_ra.config().has_credentials() &&
                                g_ra.auth_state() == gamebub::net::RaAuthState::SignedOut &&
                                g_wifi.is_connected()) {
                                g_scraper.disconnect_and_wait(1500);
                                g_ra.begin_login_with_saved_token();
                            }
                            screen = UiScreen::RaSettings;
                            needs_redraw = true;
                        }
                        break;
                    case SI::FileManager:
                        if (edge(cur.a, prev.a)) {
                            open_file_manager(UiScreen::SettingsCategory);
                        }
                        break;
                    case SI::LaunchCore:
                        if (edge(cur.a, prev.a)) {
                            open_launch_core(UiScreen::SettingsCategory);
                        }
                        break;
                    case SI::BootCart:
                        if (edge(cur.x, prev.x) && g_launcher) {
                            open_cart_options(UiScreen::SettingsCategory, cur);
                        } else if (edge(cur.a, prev.a) && g_launcher) {
                            const bool is_gb = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
                            if (launch_cart_unified(is_gb, nullptr, cur, UiScreen::SettingsCategory)) {
                                continue;
                            }
                        }
                        break;
                    case SI::CartOptions:
                        if (edge(cur.a, prev.a) && g_launcher) {
                            open_cart_options(UiScreen::SettingsCategory, cur);
                        }
                        break;
                    case SI::FlashGbx:
                        if (edge(cur.a, prev.a)) {
                            if (enter_flashgbx_mode(UiScreen::SettingsCategory, cur)) {
                                continue;
                            }
                        }
                        break;
                    case SI::BatchScrape:
                        if (edge(cur.a, prev.a)) {
                            uint32_t rom_total = 0;
                            {
                                std::vector<gamebub::core::RomEntry> chunk;
                                const uint32_t n_all = g_index.count();
                                for (uint32_t off = 0; off < n_all; off += 32) {
                                    if (g_index.read_window(off, 32, chunk) != ESP_OK) break;
                                    for (const auto& e : chunk) {
                                        if (!(e.flags & 0x01) &&
                                            gamebub::net::BoxArtScraper::is_supported(
                                                static_cast<gamebub::core::SystemType>(e.system))) {
                                            ++rom_total;
                                        }
                                    }
                                }
                            }
                            if (g_index.count() == 0) {
                                g_ui.render_message(g_fpga, TRW("FOLDER IS EMPTY", 40), TRW("Open a ROM folder first", 40));
                                vTaskDelay(pdMS_TO_TICKS(1500));
                                needs_redraw = true;
                            } else if (rom_total == 0) {
                                g_ui.render_message(g_fpga, TRW("NO ROMS IN THIS FOLDER", 40),
                                                    TRW("Open a system folder (GB, GBA...) first", 40));
                                vTaskDelay(pdMS_TO_TICKS(1800));
                                needs_redraw = true;
                            } else if (!ensure_wifi_ready_for_action(TRW("Scrape box art for this folder?", 39), false, cur)) {
                                needs_redraw = true;
                            } else {
                                g_scraper.disconnect_and_wait(1500);
                                g_scraper.clear_attempted_cache();
                                batch_idx       = 0;
                                batch_total     = g_index.count();
                                batch_found     = 0;
                                batch_rom_total = rom_total;
                                batch_rom_done  = 0;
                                g_batch_scraping.store(true);
                                if (!batch_wifi_lease) {
                                    g_wifi.acquire_network();
                                    batch_wifi_lease = true;
                                }
                                g_wifi.set_power_save(false);
                                screen = UiScreen::BatchScrape;
                                needs_redraw = true;
                            }
                        }
                        break;
                    case SI::UsbMsc:
                        if (edge(cur.a, prev.a)) {
                            if (dock_snap.dock.docked) {
                                g_ui.render_message(g_fpga, TRW("UNDOCK TO MOUNT USB SD", 40), TRW("Remove from Dock and connect to PC", 40));
                                vTaskDelay(pdMS_TO_TICKS(1800));
                                needs_redraw = true;
                            } else {
                                g_ui.render_message(g_fpga, TRW("MOUNTING USB SD...", 40), TRW("Please wait", 40));
                                g_scraper.disconnect_and_wait();
                                g_wifi.park_now();
                                g_index.invalidate_all_dirs();
                                if (g_sd.begin_usb_msc(g_usb) == ESP_OK) {
                                    usb_msc_ui_state = -1;
                                    screen = UiScreen::UsbMsc;
                                } else {
                                    const char* err_sub = g_sd.last_usb_error()[0] ? TR(g_sd.last_usb_error())
                                                                                   : TRW("Check SD card and retry", 40);
                                    g_ui.render_message(g_fpga, TRW("USB MOUNT FAILED", 40), err_sub);
                                    vTaskDelay(pdMS_TO_TICKS(2000));
                                }
                                needs_redraw = true;
                            }
                        }
                        break;
                    case SI::Diagnostics:
                        if (edge(cur.a, prev.a)) {
                            screen = UiScreen::DiagnosticsWarning;
                            needs_redraw = true;
                        }
                        break;
                    case SI::Reboot:
                        if (edge(cur.a, prev.a)) {
                            g_ui.render_message(g_fpga, TRW("REBOOTING...", 40), TRW("Please wait", 40));
                            clean_reboot(false);
                        }
                        break;
                    case SI::PowerOff:
                        if (edge(cur.a, prev.a)) {
                            g_ui.render_message(g_fpga, TRW("POWERING OFF...", 40), TRW("Goodbye", 40));
                            vTaskDelay(pdMS_TO_TICKS(300));
                            clean_power_off();
                        }
                        break;
                    case SI::About:
                        if (edge(cur.a, prev.a)) {
                            about_scroll = 0;
                            screen = UiScreen::About;
                            needs_redraw = true;
                        }
                        break;
                    case SI::FactoryReset:
                        if (edge(cur.a, prev.a)) {
                            reset_choice = 0;
                            screen = UiScreen::FactoryResetChoice;
                            needs_redraw = true;
                        }
                        break;
                    default:
                        break;
                }
            }
        }
        else if (screen == UiScreen::HudConfig) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                hud_cfg_row = (hud_cfg_row + 1) % 11;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                hud_cfg_row = (hud_cfg_row + 10) % 11;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                int dir = edge(cur.left, prev.left) ? -1 : +1;
                if (adjust_perf_hud_row(hud_cfg_row, dir)) {
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::GhDisplay) {
            constexpr int kGhRows = 4;
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                gh_cfg_row = (gh_cfg_row + 1) % kGhRows;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                gh_cfg_row = (gh_cfg_row + kGhRows - 1) % kGhRows;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                const int dir = edge(cur.left, prev.left) ? -1 : +1;
                auto cycle = [dir](int v, int n) { return (v + (dir < 0 ? n - 1 : 1)) % n; };
                switch (gh_cfg_row) {
                    case 0:
                        g_gh_color_temp = cycle(g_gh_color_temp, 3);
                        g_lcd.set_color_temperature(g_gh_color_temp); // live, panel-level, every core + UI
                        break;
                    case 1:
                        g_gh_color_fix = cycle(g_gh_color_fix, 5);
                        if (g_launcher) g_launcher->set_gh_color_fix(g_gh_color_fix);
                        break;
                    case 2:
                        g_gh_fx_gb = cycle(g_gh_fx_gb, 7);
                        if (g_launcher) g_launcher->set_gh_pixel_fx_gb(g_gh_fx_gb);
                        break;
                    case 3:
                        g_gh_fx_gba = cycle(g_gh_fx_gba, 6);
                        if (g_launcher) g_launcher->set_gh_pixel_fx_gba(g_gh_fx_gba);
                        break;
                    default: break;
                }
                save_sys_settings(g_dac.get_volume(), g_user_brightness);
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::BootScreenPicker) {
            const int cnt = static_cast<int>(boot_picker_entries.size());
            if (edge(cur.b, prev.b)) {
                shrink_clear_vec(boot_picker_entries);
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (cnt > 0 && edge(cur.down, prev.down)) {
                boot_picker_row = (boot_picker_row + 1) % cnt;
                needs_redraw = true;
            } else if (cnt > 0 && edge(cur.up, prev.up)) {
                boot_picker_row = (boot_picker_row + cnt - 1) % cnt;
                needs_redraw = true;
            } else if (cnt > 0 && edge(cur.a, prev.a)) {
                g_boot_screen_id = boot_picker_entries[static_cast<size_t>(boot_picker_row)].id;
                save_sys_settings(g_dac.get_volume(), g_user_brightness);
                needs_redraw = true;
            } else if (cnt > 0 && (edge(cur.x, prev.x) || edge(cur.start, prev.start))) {
                const auto& entry = boot_picker_entries[static_cast<size_t>(boot_picker_row)];
                if (entry.kind == gamebub::ui::BootScreenKind::BuiltinDefault) {
                    run_boot_splash(/*force_theme_default=*/true);
                } else if (entry.kind != gamebub::ui::BootScreenKind::BuiltinNone) {
                    run_custom_boot_entry(entry);
                }
                // Re-sample input so holding A/START to skip preview can never trigger a selection edge
                g_usb.get_snapshot(dock_snap);
                cur = g_input.poll(g_fpga, &dock_snap);
                needs_redraw = true;
            } else if (edge(cur.y, prev.y)) {
                boot_picker_entries = gamebub::ui::scan_boot_screens(/*create_dir_if_missing=*/true);
                if (boot_picker_entries.empty()) boot_picker_row = 0;
                else boot_picker_row = std::clamp(boot_picker_row, 0, static_cast<int>(boot_picker_entries.size()) - 1);
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::RaSettings) {
            constexpr int kRaRows = 7;
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                screen = (g_ui_classic && settings_return_scr == UiScreen::Home) ? UiScreen::Browser : settings_return_scr;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                ra_settings_row = (ra_settings_row + 1) % kRaRows;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                ra_settings_row = (ra_settings_row + kRaRows - 1) % kRaRows;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a) || edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                const bool pressed_a = edge(cur.a, prev.a);
                if (ra_settings_row == 0) {
                    const bool next_en = !g_ra.config().enabled;
                    g_ra.set_enabled(next_en);
                    if (next_en && g_ra.config().has_credentials() && g_ra.pending_offline_unlocks() > 0 && g_wifi.is_connected()) {
                        g_ra.flush_offline_queue();
                    }
                    needs_redraw = true;
                } else if (ra_settings_row == 1 && pressed_a) {
                    osk_mode       = OskMode::RaUsername;
                    osk_title      = TRW("RETROACHIEVEMENTS USERNAME", 42);
                    osk_submit_lbl = TRW("Next", 8);
                    osk_text       = g_ra.config().username;
                    osk_row        = 0;
                    osk_col        = 0;
                    osk_shift      = false;
                    screen         = UiScreen::TextOsk;
                    needs_redraw   = true;
                } else if (ra_settings_row == 2 && pressed_a) {
                    if (!file_exists("/sdcard/ra_login.txt")) {
                        ra_status_override = TRW("Create /sdcard/ra_login.txt (user/pass)", 39);
                        show_toast(TRW("/sdcard/ra_login.txt not found", 38), needs_redraw);
                    } else if (ensure_wifi_ready_for_action(TRW("Sign in to RetroAchievements?", 39), false, cur)) {
                        g_scraper.disconnect_and_wait(1500);
                        std::string err;
                        if (g_ra.begin_login_from_sd_file("/sdcard/ra_login.txt", err,
                                [&ra_status_override, &needs_redraw](bool ok, const std::string& msg) {
                                    ra_status_override = msg;
                                    if (ok && !g_ra.config().enabled) g_ra.set_enabled(true);
                                    needs_redraw = true;
                                })) {
                            ra_status_override = TRW("Imported & deleted file; signing in...", 39);
                            show_toast(TRW("ra_login.txt imported & deleted", 38), needs_redraw);
                        } else {
                            ra_status_override = err.empty() ? std::string(TRW("Invalid ra_login.txt format", 39)) : err;
                            show_toast(ra_status_override, needs_redraw);
                        }
                    } else {
                        needs_redraw = true;
                    }
                } else if (ra_settings_row == 3 && pressed_a) {
                    if (g_ra.config().has_credentials()) {
                        g_ra.logout();
                        ra_status_override = TRW("Signed out (token cleared)", 39);
                        show_toast(TRW("Signed out of RetroAchievements", 38), needs_redraw);
                    }
                } else if (ra_settings_row == 4) {
                    const auto next_pos = (g_ra.config().toast_pos == gamebub::net::RaToastPosition::Top)
                                              ? gamebub::net::RaToastPosition::Bottom
                                              : gamebub::net::RaToastPosition::Top;
                    g_ra.set_toast_position(next_pos);
                    needs_redraw = true;
                } else if (ra_settings_row == 5) {
                    g_ra.set_progress_hud(!g_ra.config().progress_hud);
                    needs_redraw = true;
                } else if (ra_settings_row == 6) {
                    g_ra.set_unlock_haptic(!g_ra.config().unlock_haptic);
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::ThemePicker) {
            constexpr int kThemeCount = static_cast<int>(gamebub::ui::UiTheme::Count);
            constexpr int kPickerRows = kThemeCount + 1; // 12 themes + "Reset Theme to Default"
            auto apply_picker_preview = [&]() {
                const auto preview_id = (theme_picker_row < kThemeCount)
                                            ? gamebub::ui::kThemeCatalog[theme_picker_row].id
                                            : gamebub::ui::UiTheme::Synthwave;
                g_ui.set_theme(preview_id);
            };
            if (edge(cur.b, prev.b)) {
                g_ui.set_theme(g_ui_theme);
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                g_ui.set_theme(g_ui_theme);
                screen = (g_ui_classic && settings_return_scr == UiScreen::Home) ? UiScreen::Browser : settings_return_scr;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                theme_picker_row = (theme_picker_row + 1) % kPickerRows;
                apply_picker_preview();
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                theme_picker_row = (theme_picker_row + kPickerRows - 1) % kPickerRows;
                apply_picker_preview();
                needs_redraw = true;
            } else if (edge(cur.r1, prev.r1)) {
                theme_picker_row = std::min(kPickerRows - 1, theme_picker_row + 4);
                apply_picker_preview();
                needs_redraw = true;
            } else if (edge(cur.l1, prev.l1)) {
                theme_picker_row = std::max(0, theme_picker_row - 4);
                apply_picker_preview();
                needs_redraw = true;
            } else if (edge(cur.x, prev.x)) {
                g_ui_theme = gamebub::ui::UiTheme::Synthwave;
                theme_picker_row = gamebub::ui::ui_theme_catalog_index(g_ui_theme);
                g_ui.set_theme(g_ui_theme);
                save_sys_settings(g_dac.get_volume(), g_user_brightness);
                sync_theme_boot_bitstream(/*play_wake_anim=*/false);
                show_toast(TRW("Theme reset to Synthwave", 38), needs_redraw);
            } else if (edge(cur.a, prev.a)) {
                const bool was_pipboy = (g_ui_theme == gamebub::ui::UiTheme::PipBoy);
                if (theme_picker_row >= kThemeCount) {
                    g_ui_theme = gamebub::ui::UiTheme::Synthwave;
                    g_ui.set_theme(g_ui_theme);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    sync_theme_boot_bitstream(/*play_wake_anim=*/false);
                    screen = UiScreen::SettingsCategory;
                    show_toast(TRW("Theme reset to Synthwave", 38), needs_redraw);
                } else {
                    const auto chosen = gamebub::ui::kThemeCatalog[theme_picker_row].id;
                    if (!was_pipboy && chosen == gamebub::ui::UiTheme::PipBoy) {
                        pipboy_confirm_sel = true;
                        screen = UiScreen::PipBoyConfirm;
                        needs_redraw = true;
                    } else if (was_pipboy && chosen == gamebub::ui::UiTheme::PipBoy) {
                        // Already active: open dedicated Pip-Boy Options sub-menu directly
                        trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
                        pipboy_opts_row        = 0;
                        pipboy_opts_return_scr = UiScreen::ThemePicker;
                        screen                 = UiScreen::PipBoyOptions;
                        needs_redraw           = true;
                    } else {
                        g_ui_theme = chosen;
                        g_ui.set_theme(g_ui_theme);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        sync_theme_boot_bitstream(/*play_wake_anim=*/false);
                        screen = UiScreen::SettingsCategory;
                        show_toast(TRF("Theme: %s", TR(gamebub::ui::ui_theme_label(g_ui_theme))), needs_redraw);
                    }
                }
                auto sitems = settings_items_for_category(static_cast<gamebub::ui::SettingsCategory>(settings_cat));
                if (settings_sub_row >= static_cast<int>(sitems.size())) {
                    settings_sub_row = std::max(0, static_cast<int>(sitems.size()) - 1);
                }
            }
        }
        else if (screen == UiScreen::LanguagePicker) {
            constexpr int kLangCount = static_cast<int>(gamebub::i18n::Lang::Count);
            auto apply_lang_preview = [&]() {
                gamebub::i18n::set_language(static_cast<gamebub::i18n::Lang>(
                    std::clamp(lang_picker_row, 0, kLangCount - 1)));
            };
            if (edge(cur.b, prev.b)) {
                gamebub::i18n::set_language(g_ui_lang);
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                gamebub::i18n::set_language(g_ui_lang);
                screen = (g_ui_classic && settings_return_scr == UiScreen::Home) ? UiScreen::Browser : settings_return_scr;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                lang_picker_row = (lang_picker_row + 1) % kLangCount;
                apply_lang_preview();
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                lang_picker_row = (lang_picker_row + kLangCount - 1) % kLangCount;
                apply_lang_preview();
                needs_redraw = true;
            } else if (edge(cur.r1, prev.r1)) {
                lang_picker_row = std::min(kLangCount - 1, lang_picker_row + 4);
                apply_lang_preview();
                needs_redraw = true;
            } else if (edge(cur.l1, prev.l1)) {
                lang_picker_row = std::max(0, lang_picker_row - 4);
                apply_lang_preview();
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                g_ui_lang = static_cast<gamebub::i18n::Lang>(std::clamp(lang_picker_row, 0, kLangCount - 1));
                gamebub::i18n::set_language(g_ui_lang);
                save_sys_settings(g_dac.get_volume(), g_user_brightness);
                screen = UiScreen::SettingsCategory;
                show_toast(TRF("Language: %s", gamebub::i18n::language_native_name(g_ui_lang)), needs_redraw);
            }
        }
        else if (screen == UiScreen::PipBoyConfirm) {
            if (edge(cur.left, prev.left) || edge(cur.right, prev.right) ||
                edge(cur.up, prev.up) || edge(cur.down, prev.down)) {
                pipboy_confirm_sel = !pipboy_confirm_sel;
                needs_redraw = true;
            } else if (edge(cur.b, prev.b)) {
                screen = UiScreen::ThemePicker;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                g_ui.set_theme(g_ui_theme);
                screen = (g_ui_classic && settings_return_scr == UiScreen::Home) ? UiScreen::Browser : settings_return_scr;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                if (pipboy_confirm_sel) {
                    g_ui_theme = gamebub::ui::UiTheme::PipBoy;
                    g_ui.set_pipboy_color(g_pipboy_color);
                    g_ui.set_pipboy_banner(g_pipboy_banner);
                    g_ui.set_pipboy_vault_num(g_pipboy_vault_num);
                    g_ui.set_pipboy_art_filter(g_pipboy_art_filter);
                    g_ui.set_theme(g_ui_theme);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    sync_theme_boot_bitstream(/*play_wake_anim=*/true);
                    // Open dedicated Pip-Boy Options sub-menu so color/banner/SFX/box-art can be tuned right away
                    pipboy_opts_row        = 0;
                    pipboy_opts_return_scr = UiScreen::SettingsCategory;
                    screen                 = UiScreen::PipBoyOptions;
                    show_toast(TRW("Pip-Boy CRT enabled", 38), needs_redraw);
                    auto sitems = settings_items_for_category(static_cast<gamebub::ui::SettingsCategory>(settings_cat));
                    if (settings_sub_row >= static_cast<int>(sitems.size())) {
                        settings_sub_row = std::max(0, static_cast<int>(sitems.size()) - 1);
                    }
                } else {
                    screen = UiScreen::ThemePicker;
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::PipBoyOptions) {
            const bool is_vdoor  = (g_pipboy_banner == gamebub::ui::PipBoyBanner::VaultDoor);
            const int kOptRows   = is_vdoor ? 5 : 4;
            const int sound_row  = is_vdoor ? 3 : 2;
            const int art_row    = is_vdoor ? 4 : 3;
            pipboy_opts_row      = std::clamp(pipboy_opts_row, 0, kOptRows - 1);

            if (edge(cur.b, prev.b)) {
                g_ui.set_theme(g_ui_theme);
                screen = pipboy_opts_return_scr;
                if (screen == UiScreen::SettingsCategory) {
                    auto sitems = settings_items_for_category(static_cast<gamebub::ui::SettingsCategory>(settings_cat));
                    if (settings_sub_row >= static_cast<int>(sitems.size())) {
                        settings_sub_row = std::max(0, static_cast<int>(sitems.size()) - 1);
                    }
                }
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                g_ui.set_theme(g_ui_theme);
                screen = (g_ui_classic && settings_return_scr == UiScreen::Home) ? UiScreen::Browser : settings_return_scr;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                pipboy_opts_row = (pipboy_opts_row + 1) % kOptRows;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                pipboy_opts_row = (pipboy_opts_row + kOptRows - 1) % kOptRows;
                needs_redraw = true;
            } else if (is_vdoor && pipboy_opts_row == 2) {
                // Vault Number row: L/R cycles iconic Vault presets, L1/R1 steps -1/+1, A opens OSK keyboard
                static constexpr const char* kPresets[] = { "4", "8", "13", "21", "33", "76", "101", "111" };
                static constexpr int kNumPresets = static_cast<int>(sizeof(kPresets) / sizeof(kPresets[0]));
                if (edge(cur.a, prev.a)) {
                    osk_mode       = OskMode::PipBoyVaultNum;
                    osk_title      = TRW("VAULT DOOR NUMBER (0-999)", 42);
                    osk_submit_lbl = TRW("Apply", 8);
                    osk_text       = g_pipboy_vault_num;
                    osk_row        = 0;
                    osk_col        = 0;
                    osk_shift      = false;
                    screen         = UiScreen::TextOsk;
                    needs_redraw   = true;
                } else if (edge(cur.left, prev.left) || edge(cur.right, prev.right)) {
                    const bool go_left = edge(cur.left, prev.left);
                    int match = -1;
                    for (int i = 0; i < kNumPresets; ++i) {
                        if (std::strcmp(g_pipboy_vault_num, kPresets[i]) == 0) { match = i; break; }
                    }
                    int nxt = 0;
                    if (match >= 0) {
                        nxt = (match + (go_left ? (kNumPresets - 1) : 1)) % kNumPresets;
                    } else {
                        const int cur_val = std::atoi(g_pipboy_vault_num);
                        if (go_left) {
                            nxt = kNumPresets - 1;
                            for (int i = kNumPresets - 1; i >= 0; --i) {
                                if (std::atoi(kPresets[i]) < cur_val) { nxt = i; break; }
                            }
                        } else {
                            nxt = 0;
                            for (int i = 0; i < kNumPresets; ++i) {
                                if (std::atoi(kPresets[i]) > cur_val) { nxt = i; break; }
                            }
                        }
                    }
                    std::snprintf(g_pipboy_vault_num, sizeof(g_pipboy_vault_num), "%s", kPresets[nxt]);
                    g_ui.set_pipboy_vault_num(g_pipboy_vault_num);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    needs_redraw = true;
                } else if (edge(cur.l1, prev.l1) || edge(cur.r1, prev.r1)) {
                    unsigned val = static_cast<unsigned>(std::clamp(std::atoi(g_pipboy_vault_num), 0, 999));
                    val = (val + (edge(cur.l1, prev.l1) ? 999u : 1u)) % 1000u;
                    std::snprintf(g_pipboy_vault_num, sizeof(g_pipboy_vault_num), "%u", val);
                    g_ui.set_pipboy_vault_num(g_pipboy_vault_num);
                    save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    needs_redraw = true;
                }
            } else {
                const bool go_left  = edge(cur.left, prev.left);
                const bool go_right = edge(cur.right, prev.right) || edge(cur.a, prev.a);
                if (go_left || go_right) {
                    if (pipboy_opts_row == 0) {
                        constexpr int kCols = static_cast<int>(gamebub::ui::PipBoyColor::Count);
                        const int cur_c = static_cast<int>(g_pipboy_color);
                        const int nxt_c = (cur_c + (go_left ? (kCols - 1) : 1)) % kCols;
                        g_pipboy_color = static_cast<gamebub::ui::PipBoyColor>(nxt_c);
                        g_ui.set_pipboy_color(g_pipboy_color);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        needs_redraw = true;
                    } else if (pipboy_opts_row == 1) {
                        constexpr int kBans = static_cast<int>(gamebub::ui::PipBoyBanner::Count);
                        const int cur_b = static_cast<int>(g_pipboy_banner);
                        const int nxt_b = (cur_b + (go_left ? (kBans - 1) : 1)) % kBans;
                        g_pipboy_banner = static_cast<gamebub::ui::PipBoyBanner>(nxt_b);
                        g_ui.set_pipboy_banner(g_pipboy_banner);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        needs_redraw = true;
                    } else if (pipboy_opts_row == sound_row) {
                        g_crt_sound_mode = (g_crt_sound_mode == 2) ? 0 : 2;
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        sync_theme_boot_bitstream(/*play_wake_anim=*/false);
                        if (g_crt_sound_mode != 2) {
                            trigger_crt_sfx(gamebub::rev4::reg::crt_audio::SFX_CONFIRM);
                        }
                        needs_redraw = true;
                    } else if (pipboy_opts_row == art_row) {
                        g_pipboy_art_filter = !g_pipboy_art_filter;
                        g_ui.set_pipboy_art_filter(g_pipboy_art_filter);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        needs_redraw = true;
                    }
                }
            }
        }
        else if (screen == UiScreen::DiagnosticsWarning) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                screen = UiScreen::Diagnostics;
                last_diag_us = 0;
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::FactoryResetChoice) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                reset_choice = (reset_choice + 1) % 3;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                reset_choice = (reset_choice + 2) % 3;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                if (reset_choice == 2) {
                    screen = UiScreen::SettingsCategory;
                    needs_redraw = true;
                } else {
                    reset_wipe_sd = (reset_choice == 1);
                    uint32_t r = esp_random();
                    for (int i = 0; i < 4; ++i) {
                        reset_target_pin[i] = static_cast<int>((r >> (i * 8)) % 10);
                        reset_entered_pin[i] = 0;
                    }
                    reset_pin_cursor = 0;
                    reset_pin_mismatch = false;
                    screen = UiScreen::FactoryResetPin;
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::FactoryResetPin) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::FactoryResetChoice;
                needs_redraw = true;
            } else if (edge(cur.left, prev.left)) {
                reset_pin_cursor = (reset_pin_cursor + 3) % 4;
                needs_redraw = true;
            } else if (edge(cur.right, prev.right)) {
                reset_pin_cursor = (reset_pin_cursor + 1) % 4;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                reset_entered_pin[reset_pin_cursor] = (reset_entered_pin[reset_pin_cursor] + 1) % 10;
                reset_pin_mismatch = false;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                reset_entered_pin[reset_pin_cursor] = (reset_entered_pin[reset_pin_cursor] + 9) % 10;
                reset_pin_mismatch = false;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                bool match = true;
                for (int i = 0; i < 4; ++i) {
                    if (reset_entered_pin[i] != reset_target_pin[i]) { match = false; break; }
                }
                if (!match) {
                    reset_pin_mismatch = true;
                    needs_redraw = true;
                } else {
                    g_scraper.disconnect_and_wait();
                    g_ui.render_message(g_fpga, TRW("FACTORY RESETTING...", 40), TRW("Erasing NVS settings...", 40));
                    nvs_flash_erase();
                    if (reset_wipe_sd) {
                        g_ui.render_message(g_fpga, TRW("WIPING SD CARD...", 40), TRW("Deleting files, please wait", 40));
                        wipe_directory_contents("/sdcard");
                    }
                    g_ui.render_message(g_fpga, TRW("FACTORY RESET DONE", 40), TRW("Rebooting...", 40));
                    vTaskDelay(pdMS_TO_TICKS(800));
                    clean_reboot(false);
                }
            }
        }
        else if (screen == UiScreen::About) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down) && about_scroll < about_max_scroll) {
                ++about_scroll;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up) && about_scroll > 0) {
                --about_scroll;
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::Diagnostics) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.x, prev.x)) {
                const bool want_jtag = (g_usb.mode() != gamebub::hal::UsbMode::SerialJtag);
                if (!want_jtag) {
                    g_ui.render_message(g_fpga, TRW("RESTORING DOCK+SERIAL", 40), TRW("Re-enumerating USB...", 40));
                    g_usb.set_mode(gamebub::hal::UsbMode::DockAndConsole);
                    show_toast(TRW("USB restored to Dock+Serial", 38), needs_redraw);
                } else if (dock_snap.dock.docked) {
                    g_ui.render_message(g_fpga, TRW("UNDOCK FIRST", 40), TRW("Serial/JTAG disables Dock support", 40));
                    vTaskDelay(pdMS_TO_TICKS(1600));
                    needs_redraw = true;
                } else {
                    auto confirm_jtag = [&]() __attribute__((noinline)) -> bool {
                        bool sel = false;
                        bool redraw = true;
                        bool confirmed = false;
                        auto mp = cur;
                        while (true) {
                            if (redraw) {
                                redraw = false;
                                g_ui.render_confirm_dialog(
                                    g_fpga,
                                    TRW("ENABLE USB SERIAL/JTAG?", 39),
                                    TRW("Normal serial monitor works in default", 39),
                                    TRW("mode. Only enable JTAG for OpenOCD or", 39),
                                    TRW("Enable JTAG", 17),
                                    sel,
                                    /*is_danger=*/true,
                                    TRW("esptool. Disables Dock until reboot!", 39),
                                    TRW("Cancel", 17));
                            }
                            g_usb.get_snapshot(dock_snap);
                            auto mc = g_input.poll(g_fpga, &dock_snap);
                            if (edge(mc.left, mp.left) || edge(mc.right, mp.right) ||
                                edge(mc.up, mp.up) || edge(mc.down, mp.down)) {
                                sel = !sel;
                                redraw = true;
                            } else if (edge(mc.b, mp.b)) {
                                confirmed = false;
                                break;
                            } else if (edge(mc.a, mp.a)) {
                                confirmed = sel;
                                break;
                            }
                            mp = mc;
                            vTaskDelay(pdMS_TO_TICKS(25));
                        }
                        for (int i = 0; i < 40; ++i) {
                            g_usb.get_snapshot(dock_snap);
                            auto mc = g_input.poll(g_fpga, &dock_snap);
                            if (!mc.a && !mc.b && !mc.x) break;
                            vTaskDelay(pdMS_TO_TICKS(20));
                        }
                        return confirmed;
                    };
                    if (confirm_jtag()) {
                        g_ui.render_message(g_fpga, TRW("ENABLING USB SERIAL/JTAG", 40), TRW("Re-enumerating USB...", 40));
                        g_usb.set_mode(gamebub::hal::UsbMode::SerialJtag);
                        show_toast(TRW("USB Serial/JTAG active (No Dock)", 38), needs_redraw);
                    } else {
                        needs_redraw = true;
                    }
                    g_usb.get_snapshot(dock_snap);
                    prev = g_input.poll(g_fpga, &dock_snap);
                    last_input_us = esp_timer_get_time();
                    continue;
                }
            } else if (now_us - last_diag_us >= 1'000'000) {
                last_diag_us = now_us;
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::CoreSelect) {
            if (edge(cur.b, prev.b)) {
                screen = cs_return_scr;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down) && !cs_matches.empty()) {
                cs_sel = (cs_sel + 1) % static_cast<int>(cs_matches.size());
                needs_redraw = true;
            } else if (edge(cur.up, prev.up) && !cs_matches.empty()) {
                cs_sel = (cs_sel + static_cast<int>(cs_matches.size()) - 1) % static_cast<int>(cs_matches.size());
                needs_redraw = true;
            } else if ((edge(cur.a, prev.a) || edge(cur.y, prev.y)) && !cs_matches.empty()) {
                const auto* chosen = cs_matches[cs_sel];
                if (edge(cur.y, prev.y)) {
                    g_cores.set_folder_core(cs_return_scr == UiScreen::FileManager ? fm_dir : cur_dir, chosen->id);
                }
                UiScreen launch_ret = (cs_return_scr == UiScreen::FileManager) ? UiScreen::FileManager : UiScreen::Browser;
                if (chosen->has_multiple_user_slots()) {
                    open_core_slot_setup(chosen, launch_ret, cs_rom_path, cs_rom_name);
                } else {
                    screen = launch_ret;
                    std::vector<std::string> files(chosen->files.size());
                    int sidx = chosen->find_user_slot_for_extension(gamebub::core::CoreRegistry::extract_ext_lower(cs_rom_path));
                    if (sidx < 0) sidx = chosen->find_file_0_index();
                    if (sidx >= 0 && static_cast<size_t>(sidx) < files.size()) {
                        files[static_cast<size_t>(sidx)] = cs_rom_path;
                    }
                    if (launch_external_with_slots(chosen, files, cs_rom_name, cur, launch_ret)) {
                        continue;
                    }
                }
            }
        }
        else if (screen == UiScreen::LaunchCore) {
            if (edge(cur.b, prev.b)) {
                screen = lc_return_scr;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down) && !lc_items.empty()) {
                lc_sel = (lc_sel + 1) % static_cast<int>(lc_items.size());
                needs_redraw = true;
            } else if (edge(cur.up, prev.up) && !lc_items.empty()) {
                lc_sel = (lc_sel + static_cast<int>(lc_items.size()) - 1) % static_cast<int>(lc_items.size());
                needs_redraw = true;
            } else if (edge(cur.right, prev.right) && !lc_items.empty()) {
                lc_sel = std::min(static_cast<int>(lc_items.size()) - 1, lc_sel + 5);
                needs_redraw = true;
            } else if (edge(cur.left, prev.left) && !lc_items.empty()) {
                lc_sel = std::max(0, lc_sel - 5);
                needs_redraw = true;
            } else if (edge(cur.a, prev.a) && !lc_items.empty()) {
                const auto& item = lc_items[lc_sel];
                if (item.is_builtin) {
                    const std::vector<std::string> exts = item.builtin_is_gba
                                                              ? std::vector<std::string>{".gba"}
                                                              : std::vector<std::string>{".gb", ".gbc"};
                    open_core_file_picker(
                        /*is_builtin=*/true, item.builtin_is_gba, nullptr, 0,
                        item.builtin_is_gba ? "GBA ROM" : "GB / GBC ROM",
                        /*optional=*/false, exts, "",
                        /*launch_on_pick=*/true,
                        UiScreen::LaunchCore, UiScreen::LaunchCore);
                } else if (item.ext) {
                    const size_t us_cnt = item.ext->user_selected_count();
                    if (us_cnt == 0) {
                        std::vector<std::string> empty_files(item.ext->files.size());
                        if (launch_external_with_slots(item.ext, empty_files, item.ext->name, cur, UiScreen::LaunchCore)) {
                            continue;
                        }
                    } else if (us_cnt == 1) {
                        size_t slot_i = 0;
                        for (size_t i = 0; i < item.ext->files.size(); ++i) {
                            if (item.ext->files[i].user_selected) { slot_i = i; break; }
                        }
                        const auto& sl = item.ext->files[slot_i];
                        std::string init_path;
                        std::vector<std::pair<uint16_t, std::string>> saved;
                        gamebub::core::load_external_core_file_paths(*item.ext, saved);
                        for (const auto& kv : saved) {
                            if (kv.first == sl.id) { init_path = kv.second; break; }
                        }
                        open_core_file_picker(
                            /*is_builtin=*/false, false, item.ext, slot_i,
                            sl.label, sl.optional, sl.extensions, init_path,
                            /*launch_on_pick=*/true,
                            UiScreen::LaunchCore, UiScreen::LaunchCore);
                    } else {
                        open_core_slot_setup(item.ext, UiScreen::LaunchCore, "", item.ext->name);
                    }
                }
            }
        }
        else if (screen == UiScreen::CoreSlotSetup) {
            const int total_rows = 1 + static_cast<int>(cslot_user_indices.size());
            auto try_launch_or_pick_missing = [&]() -> bool {
                if (!cslot_core) return false;
                for (size_t ui = 0; ui < cslot_user_indices.size(); ++ui) {
                    const size_t fi = cslot_user_indices[ui];
                    if (!cslot_core->files[fi].optional &&
                        (fi >= cslot_files.size() || cslot_files[fi].empty())) {
                        cslot_sel = static_cast<int>(ui + 1);
                        const auto& sl = cslot_core->files[fi];
                        open_core_file_picker(
                            false, false, cslot_core, fi,
                            sl.label, sl.optional, sl.extensions, "",
                            /*launch_on_pick=*/false,
                            UiScreen::CoreSlotSetup, cslot_return_scr);
                        return false;
                    }
                }
                save_cslot_file_paths();
                // Derive display title from first selected non-BIOS disk/ROM if user didn't pass one
                std::string launch_title = cslot_title;
                if (launch_title.empty() || launch_title == cslot_core->name) {
                    for (size_t fi : cslot_user_indices) {
                        if (fi < cslot_files.size() && !cslot_files[fi].empty()) {
                            size_t slash = cslot_files[fi].find_last_of('/');
                            const char* base = (slash != std::string::npos)
                                                   ? (cslot_files[fi].c_str() + slash + 1)
                                                   : cslot_files[fi].c_str();
                            char clean[88]{};
                            gamebub::core::RomIndex::make_display_name(base, clean, sizeof(clean));
                            if (clean[0]) { launch_title = clean; break; }
                        }
                    }
                }
                screen = cslot_return_scr;
                if (launch_external_with_slots(cslot_core, cslot_files, launch_title, cur, cslot_return_scr)) {
                    return true;
                }
                // On failure, stay on CoreSlotSetup so user can fix missing/wrong-size file
                screen = UiScreen::CoreSlotSetup;
                needs_redraw = true;
                return false;
            };

            if (edge(cur.b, prev.b) || !cslot_core) {
                screen = cslot_return_scr;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down) && total_rows > 0) {
                cslot_sel = (cslot_sel + 1) % total_rows;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up) && total_rows > 0) {
                cslot_sel = (cslot_sel + total_rows - 1) % total_rows;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                if (try_launch_or_pick_missing()) continue;
            } else if (edge(cur.x, prev.x) && cslot_sel > 0 &&
                       static_cast<size_t>(cslot_sel - 1) < cslot_user_indices.size()) {
                const size_t fi = cslot_user_indices[static_cast<size_t>(cslot_sel - 1)];
                if (cslot_core->files[fi].optional && fi < cslot_files.size() && !cslot_files[fi].empty()) {
                    cslot_files[fi].clear();
                    save_cslot_file_paths();
                    needs_redraw = true;
                }
            } else if (edge(cur.a, prev.a)) {
                if (cslot_sel == 0) {
                    if (try_launch_or_pick_missing()) continue;
                } else if (static_cast<size_t>(cslot_sel - 1) < cslot_user_indices.size()) {
                    const size_t fi = cslot_user_indices[static_cast<size_t>(cslot_sel - 1)];
                    const auto& sl  = cslot_core->files[fi];
                    std::string init_path = (fi < cslot_files.size()) ? cslot_files[fi] : std::string{};
                    if (init_path.empty()) {
                        std::vector<std::pair<uint16_t, std::string>> saved;
                        gamebub::core::load_external_core_file_paths(*cslot_core, saved);
                        for (const auto& kv : saved) {
                            if (kv.first == sl.id) { init_path = kv.second; break; }
                        }
                    }
                    if (init_path.empty()) {
                        // Conveniently open in the same folder as another already-selected slot (e.g. Disk 1 -> Disk 2)
                        for (const auto& other : cslot_files) {
                            if (!other.empty()) {
                                size_t sl_pos = other.find_last_of('/');
                                if (sl_pos != std::string::npos && sl_pos > 0) {
                                    init_path = other.substr(0, sl_pos + 1);
                                    break;
                                }
                            }
                        }
                    }
                    open_core_file_picker(
                        false, false, cslot_core, fi,
                        sl.label, sl.optional, sl.extensions, init_path,
                        /*launch_on_pick=*/false,
                        UiScreen::CoreSlotSetup, cslot_return_scr);
                }
            }
        }
        else if (screen == UiScreen::CoreFilePicker) {
            constexpr int kVis = 9;
            const int total = static_cast<int>(cfp_entries.size());
            auto step_up_dir = [&]() -> bool {
                if (cfp_dir == "/sdcard" || cfp_dir == "/sdcard/") return false;
                size_t sl = cfp_dir.find_last_of('/');
                if (sl == std::string::npos || sl == 0) return false;
                std::string left_name = cfp_dir.substr(sl + 1);
                std::string parent    = cfp_dir.substr(0, sl);
                if (parent.size() < 7) parent = "/sdcard";
                open_core_file_picker_dir(parent, "");
                for (int i = 0; i < static_cast<int>(cfp_entries.size()); ++i) {
                    if (cfp_entries[i].is_dir && cfp_entries[i].name == left_name) {
                        cfp_cursor = i;
                        break;
                    }
                }
                cfp_scroll = (cfp_cursor >= kVis) ? (cfp_cursor - kVis + 1) : 0;
                needs_redraw = true;
                return true;
            };

            if (edge(cur.y, prev.y)) {
                screen = cfp_return_scr;
                needs_redraw = true;
            } else if (edge(cur.b, prev.b)) {
                if (!step_up_dir()) {
                    screen = cfp_return_scr;
                    needs_redraw = true;
                }
            } else if (edge(cur.down, prev.down) && total > 0) {
                cfp_cursor = (cfp_cursor + 1) % total;
                if (cfp_cursor < cfp_scroll) cfp_scroll = cfp_cursor;
                else if (cfp_cursor >= cfp_scroll + kVis) cfp_scroll = cfp_cursor - kVis + 1;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up) && total > 0) {
                cfp_cursor = (cfp_cursor + total - 1) % total;
                if (cfp_cursor < cfp_scroll) cfp_scroll = cfp_cursor;
                else if (cfp_cursor >= cfp_scroll + kVis) cfp_scroll = cfp_cursor - kVis + 1;
                needs_redraw = true;
            } else if ((edge(cur.right, prev.right) || edge(cur.r1, prev.r1)) && total > 0) {
                cfp_cursor = std::min(total - 1, cfp_cursor + kVis);
                if (cfp_cursor >= cfp_scroll + kVis) cfp_scroll = cfp_cursor - kVis + 1;
                needs_redraw = true;
            } else if ((edge(cur.left, prev.left) || edge(cur.l1, prev.l1)) && total > 0) {
                cfp_cursor = std::max(0, cfp_cursor - kVis);
                if (cfp_cursor < cfp_scroll) cfp_scroll = cfp_cursor;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a) && total > 0 && cfp_cursor >= 0 && cfp_cursor < total) {
                const auto e = cfp_entries[cfp_cursor];
                if (e.is_none) {
                    if (cfp_launch_on_pick && cfp_ext_core) {
                        std::vector<std::string> empty_files(cfp_ext_core->files.size());
                        screen = cfp_launch_ret_scr;
                        if (launch_external_with_slots(cfp_ext_core, empty_files, cfp_ext_core->name, cur, cfp_launch_ret_scr)) {
                            continue;
                        }
                        screen = UiScreen::CoreFilePicker;
                        needs_redraw = true;
                    } else if (cslot_core && cfp_slot_idx < cslot_files.size()) {
                        cslot_files[cfp_slot_idx].clear();
                        save_cslot_file_paths();
                        screen = cfp_return_scr;
                        needs_redraw = true;
                    } else {
                        screen = cfp_return_scr;
                        needs_redraw = true;
                    }
                } else if (e.is_dir) {
                    if (e.name == "..") {
                        step_up_dir();
                    } else {
                        std::string next_dir = (cfp_dir == "/sdcard/" ? "/sdcard" : cfp_dir) + "/" + e.name;
                        open_core_file_picker_dir(next_dir, "");
                        needs_redraw = true;
                    }
                } else {
                    const std::string chosen_path = (cfp_dir == "/sdcard/" ? "/sdcard" : cfp_dir) + "/" + e.name;
                    char clean[88]{};
                    gamebub::core::RomIndex::make_display_name(e.name.c_str(), clean, sizeof(clean));
                    const std::string chosen_title = clean[0] ? std::string(clean) : e.name;

                    if (cfp_is_builtin) {
                        const std::string ext = gamebub::core::CoreRegistry::extract_ext_lower(e.name);
                        const auto bsys = cfp_builtin_is_gba
                                              ? gamebub::core::SystemType::GBA
                                              : ((ext == ".gb") ? gamebub::core::SystemType::GB
                                                                : gamebub::core::SystemType::GBC);
                        screen = cfp_launch_ret_scr;
                        if (launch_rom_unified(bsys, chosen_path, chosen_title, cfp_dir, cur, cfp_launch_ret_scr)) {
                            continue;
                        }
                        screen = UiScreen::CoreFilePicker;
                        needs_redraw = true;
                    } else if (cfp_launch_on_pick && cfp_ext_core) {
                        std::vector<std::string> files(cfp_ext_core->files.size());
                        if (cfp_slot_idx < files.size()) files[cfp_slot_idx] = chosen_path;
                        screen = cfp_launch_ret_scr;
                        if (launch_external_with_slots(cfp_ext_core, files, chosen_title, cur, cfp_launch_ret_scr)) {
                            continue;
                        }
                        screen = UiScreen::CoreFilePicker;
                        needs_redraw = true;
                    } else if (cslot_core && cfp_slot_idx < cslot_files.size()) {
                        cslot_files[cfp_slot_idx] = chosen_path;
                        save_cslot_file_paths();
                        // Advance cursor to next missing required slot, or back to Launch Core once all required are set
                        int next_missing = -1;
                        for (size_t ui = 0; ui < cslot_user_indices.size(); ++ui) {
                            const size_t fi = cslot_user_indices[ui];
                            if (!cslot_core->files[fi].optional &&
                                (fi >= cslot_files.size() || cslot_files[fi].empty())) {
                                next_missing = static_cast<int>(ui + 1);
                                break;
                            }
                        }
                        cslot_sel = (next_missing >= 0) ? next_missing : 0;
                        screen = cfp_return_scr;
                        needs_redraw = true;
                    } else {
                        screen = cfp_return_scr;
                        needs_redraw = true;
                    }
                }
            }
        }
        else if (screen == UiScreen::BatchScrape) {
            if (cur.b || !g_wifi.is_connected()) {
                const bool lost_wifi = !g_wifi.is_connected();
                g_batch_scraping.store(false);
                g_scraper.disconnect_and_wait(800);
                if (batch_wifi_lease) {
                    g_wifi.release_network();
                    batch_wifi_lease = false;
                }
                g_wifi.set_power_save(true);
                if (lost_wifi) {
                    g_ui.render_message(g_fpga, TRW("SCRAPE STOPPED", 40), TRW("Wi-Fi connection lost", 40));
                    vTaskDelay(pdMS_TO_TICKS(1500));
                }
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
                prev = g_input.poll(g_fpga, &dock_snap);
                prev.b = true;
                continue;
            } else if (batch_idx >= batch_total) {
                g_batch_scraping.store(false);
                g_scraper.disconnect_and_wait(800);
                if (batch_wifi_lease) {
                    g_wifi.release_network();
                    batch_wifi_lease = false;
                }
                g_wifi.set_power_save(true);
                g_ui.render_message(g_fpga, TRW("SCRAPE COMPLETE", 40),
                                    TRF("Cached %lu / %lu ROMs",
                                        static_cast<unsigned long>(batch_found),
                                        static_cast<unsigned long>(batch_rom_total)));
                vTaskDelay(pdMS_TO_TICKS(1500));
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else {
                std::vector<gamebub::core::RomEntry> one;
                if (g_index.read_window(batch_idx, 1, one) == ESP_OK && !one.empty() && !(one[0].flags & 0x01)) {
                    auto sys = static_cast<gamebub::core::SystemType>(one[0].system);
                    if (gamebub::net::BoxArtScraper::is_supported(sys)) {
                        std::string stem = gamebub::net::BoxArtScraper::strip_extension(one[0].filename);
                        ++batch_rom_done;
                        if (g_scraper.is_cached(sys, stem.c_str())) {
                            ++batch_found;
                        } else {
                            g_ui.render_message(g_fpga,
                                                TRF("SCRAPING %lu/%lu (Hold B:Cancel)",
                                                    static_cast<unsigned long>(batch_rom_done),
                                                    static_cast<unsigned long>(batch_rom_total)),
                                                one[0].display_name);
                            g_ui.release_strip();
                            if (g_scraper.scrape_sync(sys, stem.c_str())) {
                                ++batch_found;
                            }
                        }
                    }
                }
                ++batch_idx;
            }
        }
        else if (screen == UiScreen::UsbMsc) {
            const int st_now = g_usb.is_usb_mounted() ? 2 : (g_usb.is_usb_connected() ? 1 : 0);
            if (st_now != usb_msc_ui_state) {
                usb_msc_ui_state = st_now;
                needs_redraw = true;
            }
            if (edge(cur.b, prev.b)) {
                g_ui.render_message(g_fpga, TRW("REMOUNTING SD...", 40), TRW("Stopping USB drive...", 40));
                esp_err_t sd_err = g_sd.end_usb_msc(g_usb);
                if (sd_err == ESP_OK) {
                    g_ui.render_message(g_fpga, TRW("REMOUNTING SD...", 40), TRW("Scanning cores...", 40));
                    g_cores.scan("/sdcard/cores");
                    lc_items.clear();
                    cslot_core   = nullptr;
                    cfp_ext_core = nullptr;
                    cs_matches.clear();
                    sync_core_extensions_to_rom_index();
                    g_index.reload_hidden_list();
                    g_overrides.load();
                    if (g_launcher) g_launcher->reload_overrides();
                    g_scraper.clear_attempted_cache();
                    if (!dir_exists(cur_dir.c_str())) {
                        dir_stack.clear();
                        cur_dir = dir_exists("/sdcard/roms") ? "/sdcard/roms" : "/sdcard";
                    }
                    g_ui.render_message(g_fpga, TRW("REMOUNTING SD...", 40), TRW("Checking ROM index...", 40));
                    open_rom_dir(cur_dir, /*force_rebuild=*/false, /*show_ui_status=*/false);
                } else {
                    g_ui.render_message(g_fpga, TRW("SD REMOUNT FAILED", 40), TRW("Check SD card and retry", 40));
                    vTaskDelay(pdMS_TO_TICKS(1500));
                }
                cursor = 0;
                window_start = 0;
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
                g_usb.get_snapshot(dock_snap);
                prev = g_input.poll(g_fpga, &dock_snap);
                prev.b = true;
                continue;
            }
        }
        else if (screen == UiScreen::WifiScan) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::SettingsCategory;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                g_ui.render_message(g_fpga, TRW("SCANNING WI-FI...", 40), TRW("Please wait", 40));
                wifi_sel = 0;
                if (g_wifi.scan_networks(wifi_nets) != ESP_OK || wifi_nets.empty()) {
                    wifi_status = TRNW("No networks found. Press START to rescan.", 42);
                } else {
                    wifi_status.clear();
                }
                needs_redraw = true;
            } else if (!wifi_nets.empty()) {
                if (edge(cur.down, prev.down)) {
                    wifi_sel = (wifi_sel + 1) % static_cast<int>(wifi_nets.size());
                    needs_redraw = true;
                } else if (edge(cur.up, prev.up)) {
                    wifi_sel = (wifi_sel + static_cast<int>(wifi_nets.size()) - 1) % static_cast<int>(wifi_nets.size());
                    needs_redraw = true;
                } else if (edge(cur.a, prev.a)) {
                    osk_target_id = wifi_nets[wifi_sel].ssid;
                    osk_text.clear();
                    if (!wifi_nets[wifi_sel].secured) {
                        g_wifi.connect_and_save(osk_target_id, "");
                        screen = UiScreen::SettingsCategory;
                    } else {
                        osk_mode       = OskMode::WifiPassword;
                        osk_title      = TRF("PASS: %s", osk_target_id.c_str());
                        osk_submit_lbl = TRW("Connect", 8);
                        osk_row = osk_col = 0;
                        osk_shift = false;
                        screen = UiScreen::TextOsk;
                    }
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::TextOsk) {
            auto osk_cancel_screen = [&]() -> UiScreen {
                if (osk_mode == OskMode::WifiPassword) return UiScreen::WifiScan;
                if (osk_mode == OskMode::PipBoyVaultNum) return UiScreen::PipBoyOptions;
                if (osk_mode == OskMode::RaUsername || osk_mode == OskMode::RaPassword) {
                    std::fill(osk_text.begin(), osk_text.end(), '\0');
                    osk_text.clear();
                    return UiScreen::RaSettings;
                }
                if (osk_mode == OskMode::CheatSearch) {
                    return cheat_src_candidates.empty() ? UiScreen::RomOptions : UiScreen::CheatSourceSelect;
                }
                return UiScreen::FileManager;
            };

            auto submit_osk = [&]() {
                if (osk_mode == OskMode::WifiPassword) {
                    g_wifi.connect_and_save(osk_target_id, osk_text);
                    screen = UiScreen::SettingsCategory;
                    needs_redraw = true;
                } else if (osk_mode == OskMode::RaUsername) {
                    if (osk_text.empty()) {
                        show_toast(TRW("Enter your RA username", 38), needs_redraw);
                    } else {
                        ra_osk_username = osk_text;
                        osk_mode        = OskMode::RaPassword;
                        osk_title       = TRF("RA PASS: %s", ra_osk_username.c_str());
                        osk_submit_lbl  = TRW("Sign In", 8);
                        osk_text.clear();
                        osk_row = osk_col = 0;
                        osk_shift = false;
                        needs_redraw = true;
                    }
                } else if (osk_mode == OskMode::RaPassword) {
                    if (osk_text.empty()) {
                        show_toast(TRW("Enter your RA password", 38), needs_redraw);
                    } else {
                        std::string pw = osk_text;
                        std::fill(osk_text.begin(), osk_text.end(), '\0');
                        osk_text.clear();
                        if (ensure_wifi_ready_for_action(TRW("Sign in to RetroAchievements?", 39), false, cur)) {
                            g_scraper.disconnect_and_wait(1500);
                            shrink_clear_vec(window);
                            g_ui.release_strip();
                            g_ra.begin_login_with_password(ra_osk_username, pw,
                                [&ra_status_override, &needs_redraw](bool ok, const std::string& msg) {
                                    ra_status_override = msg;
                                    if (ok && !g_ra.config().enabled) g_ra.set_enabled(true);
                                    needs_redraw = true;
                                });
                            ra_status_override = TRW("Signing in to RetroAchievements...", 39);
                        }
                        std::fill(pw.begin(), pw.end(), '\0');
                        pw.clear();
                        screen = UiScreen::RaSettings;
                        needs_redraw = true;
                    }
                } else if (osk_mode == OskMode::PipBoyVaultNum) {
                    char clean[4]{};
                    size_t n = 0;
                    for (char c : osk_text) {
                        if (c >= '0' && c <= '9' && n < 3) clean[n++] = c;
                    }
                    if (n == 0) {
                        show_toast(TRW("Enter 1-3 digits (0-999)", 38), needs_redraw);
                    } else {
                        clean[n] = '\0';
                        std::memcpy(g_pipboy_vault_num, clean, sizeof(g_pipboy_vault_num));
                        g_ui.set_pipboy_vault_num(g_pipboy_vault_num);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                        screen = UiScreen::PipBoyOptions;
                        show_toast(TRF("Vault #%s set!", g_pipboy_vault_num), needs_redraw);
                    }
                } else if (osk_mode == OskMode::CheatSearch) {
                    if (!ensure_wifi_ready_for_action(TRW("Search online cheat database?", 39), false, cur)) {
                        screen = UiScreen::RomOptions;
                        needs_redraw = true;
                        return;
                    }
                    g_scraper.disconnect_and_wait(1500);
                    g_ra.release_idle_worker();
                    rom_cheats_engine.clear();
                    shrink_clear_vec(rom_cheat_rows);
                    shrink_clear_vec(window);
                    g_ui.release_strip();
                    set_crash_crumb("osk_cheat_search");
                    gamebub::net::ScopedWifiLease wifi_lease(g_wifi);
                    g_wifi.set_power_save(false);
                    const auto eff = rom_opt_is_cart
                                         ? rom_opt_sys
                                         : gamebub::core::CheatEngine::infer_system(rom_opt_sys, rom_opt_path);
                    auto sr = gamebub::core::CheatEngine::search_catalog_by_query(
                        eff, osk_text,
                        [&](const char* status) {
                            g_ui.render_message(g_fpga, TRW("SEARCHING CHEATS...", 40), status ? TR(status) : "");
                            g_ui.release_strip();
                        },
                        snes_wram_direct_for_rom_opt());
                    g_wifi.set_power_save(true);
                    if (!sr.ok || sr.candidates.empty()) {
                        g_ui.render_message(g_fpga,
                                            sr.ok ? TRW("NO MATCHES FOUND", 40) : TRW("SEARCH FAILED", 40),
                                            sr.ok ? TRW("Try a shorter or alternate game title", 40)
                                                  : TR(sr.error_msg.c_str()));
                        vTaskDelay(pdMS_TO_TICKS(1100));
                        needs_redraw = true;
                    } else {
                        cheat_last_query      = sr.identified_name;
                        cheat_src_catalog_sys = sr.catalog_sys;
                        cheat_src_candidates  = std::move(sr.candidates);
                        cheat_src_rows.clear();
                        cheat_src_rows.reserve(cheat_src_candidates.size());
                        for (size_t i = 0; i < cheat_src_candidates.size(); ++i) {
                            cheat_src_rows.push_back(
                                format_cheat_candidate_row(cheat_src_candidates[i].name, i == 0));
                        }
                        cheat_src_subtitle = TRF("Search: %s", sr.identified_name.c_str());
                        cheat_src_sel = 0;
                        screen = UiScreen::CheatSourceSelect;
                        needs_redraw = true;
                    }
                    g_usb.get_snapshot(dock_snap);
                    cur = g_input.poll(g_fpga, &dock_snap);
                } else if (osk_mode == OskMode::NewFolder) {
                    if (!is_valid_filename(osk_text)) {
                        show_toast(TRW("Invalid folder name", 38), needs_redraw);
                    } else {
                        std::string target = fm_dir + "/" + osk_text;
                        bool ok = (mkdir(target.c_str(), 0755) == 0);
                        if (ok) g_index.invalidate_dir(fm_dir);
                        rom_index_dirty = true;
                        load_file_manager_dir(fm_dir, fm_entries);
                        for (size_t i = 0; i < fm_entries.size(); ++i) {
                            if (fm_entries[i].name == osk_text) { fm_cursor = static_cast<int>(i); break; }
                        }
                        screen = UiScreen::FileManager;
                        show_toast(ok ? TRW("Folder created!", 38) : TRW("Create folder failed", 38), needs_redraw);
                    }
                } else if (osk_mode == OskMode::FileRename) {
                    if (!is_valid_filename(osk_text)) {
                        show_toast(TRW("Invalid file name", 38), needs_redraw);
                    } else if (osk_text == osk_target_id) {
                        screen = UiScreen::FileManager;
                        needs_redraw = true;
                    } else {
                        std::string src = fm_dir + "/" + osk_target_id;
                        std::string dst = fm_dir + "/" + osk_text;
                        if (file_exists(dst.c_str()) || dir_exists(dst.c_str())) {
                            show_toast(TRW("Name already exists", 38), needs_redraw);
                        } else {
                            g_index.invalidate_prefix(src);
                            bool ok = (std::rename(src.c_str(), dst.c_str()) == 0);
                            if (ok) {
                                g_index.invalidate_dir(fm_dir);
                                if (src == "/sdcard/.gbhidden" || dst == "/sdcard/.gbhidden") {
                                    g_index.reload_hidden_list();
                                    g_index.invalidate_all_dirs();
                                }
                                if (fm_clip_path == src) {
                                    fm_clip_path = dst;
                                    fm_clip_name = osk_text;
                                }
                            }
                            rom_index_dirty = true;
                            load_file_manager_dir(fm_dir, fm_entries);
                            for (size_t i = 0; i < fm_entries.size(); ++i) {
                                if (fm_entries[i].name == osk_text) { fm_cursor = static_cast<int>(i); break; }
                            }
                            screen = UiScreen::FileManager;
                            show_toast(ok ? TRW("Renamed!", 38) : TRW("Rename failed", 38), needs_redraw);
                        }
                    }
                }
            };

            if (edge(cur.down, prev.down)) {
                osk_row = (osk_row + 1) % 5;
                if (osk_row == 4 && osk_col > 3) osk_col = 3;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                osk_row = (osk_row + 4) % 5;
                if (osk_row == 4 && osk_col > 3) osk_col = 3;
                needs_redraw = true;
            } else if (edge(cur.right, prev.right)) {
                int max_c = (osk_row == 4) ? 4 : 12;
                osk_col = (osk_col + 1) % max_c;
                needs_redraw = true;
            } else if (edge(cur.left, prev.left)) {
                int max_c = (osk_row == 4) ? 4 : 12;
                osk_col = (osk_col + max_c - 1) % max_c;
                needs_redraw = true;
            } else if (edge(cur.y, prev.y)) {
                screen = osk_cancel_screen();
                needs_redraw = true;
            } else if (edge(cur.b, prev.b)) {
                if (!osk_text.empty()) {
                    osk_text.pop_back();
                    needs_redraw = true;
                } else {
                    screen = osk_cancel_screen();
                    needs_redraw = true;
                }
            } else if (edge(cur.start, prev.start)) {
                submit_osk();
            } else if (edge(cur.a, prev.a)) {
                if (osk_row < 4) {
                    const char** keys = osk_shift ? OSK_UPPER : OSK_LOWER;
                    const char ch = keys[osk_row][osk_col];
                    if (osk_mode == OskMode::PipBoyVaultNum) {
                        if (ch >= '0' && ch <= '9' && osk_text.size() < 3) {
                            osk_text.push_back(ch);
                            needs_redraw = true;
                        }
                    } else if (osk_text.size() < 63) {
                        osk_text.push_back(ch);
                        needs_redraw = true;
                    }
                } else {
                    if (osk_col == 0) {
                        osk_shift = !osk_shift;
                        needs_redraw = true;
                    } else if (osk_col == 1) {
                        if (!osk_text.empty()) osk_text.pop_back();
                        needs_redraw = true;
                    } else if (osk_col == 2) {
                        if (osk_mode != OskMode::PipBoyVaultNum && osk_text.size() < 63) {
                            osk_text.push_back(' ');
                            needs_redraw = true;
                        }
                    } else if (osk_col == 3) {
                        submit_osk();
                    }
                }
            }
        }

        if (now_us - last_wifi_park_poll_us >= 1'000'000) {
            last_wifi_park_poll_us = now_us;
            if (screen != UiScreen::BatchScrape && screen != UiScreen::WifiScan) {
                g_wifi.poll_idle_park();
            }
        }
        const gamebub::net::WifiState wifi_st_now = g_wifi.state();
        if (wifi_st_now != last_wifi_state) {
            const bool became_active = (wifi_st_now == gamebub::net::WifiState::Active &&
                                        last_wifi_state != gamebub::net::WifiState::Active);
            const bool left_active   = (last_wifi_state == gamebub::net::WifiState::Active &&
                                        wifi_st_now != gamebub::net::WifiState::Active);
            last_wifi_state = wifi_st_now;
            if (became_active) {
                trigger_auto_tz_fetch();
                browser_sel_art_enqueued = false;
            } else if (left_active) {
                g_scraper.disconnect_now();
            }
            needs_redraw = true;
        }
        const bool wifi_conn_now = g_wifi.is_connecting();
        if (wifi_conn_now != last_wifi_connecting) {
            last_wifi_connecting = wifi_conn_now;
            if (screen == UiScreen::Browser && browser_art_showing_waking) {
                needs_redraw = true;
            }
        }
        if (g_tz_dirty.exchange(false) && g_tz_auto) {
            g_tz_offset_min = g_tz_detected_min.load();
            apply_timezone();
            save_tz_settings();
            needs_redraw = true;
        }
        poll_battery_if_due(last_batt_us, screen, needs_redraw);
        if ((screen == UiScreen::Browser || screen == UiScreen::Home) && (++clk_tick >= 30)) {
            clk_tick = 0;
            int cur_min = -1;
            format_clock_hhmm(cur_min);
            if (cur_min != last_clock_min) needs_redraw = true;
        }
        const bool art_dirty = g_art_dirty.exchange(false);
        if (art_dirty || g_scraper.is_busy()) {
            g_ui.release_art_cache();
        }
        if (screen == UiScreen::Browser) {
            const uint32_t cur_seq = g_art_done_seq.load();
            if (cur_seq != browser_art_seen_seq) {
                browser_art_seen_seq = cur_seq;
                if (art_dirty || browser_art_showing_loading) {
                    needs_redraw = true;
                }
            } else if (art_dirty) {
                needs_redraw = true;
            }
            if (browser_sel_art_retry_at_us != 0 && now_us >= browser_sel_art_retry_at_us) {
                needs_redraw = true;
            }
        }
        if (screen == UiScreen::RomOptions && rom_opt_is_cart) {
            const uint32_t cur_seq = g_art_done_seq.load();
            const bool seq_changed = (cur_seq != cart_art_seen_seq);
            if (seq_changed) cart_art_seen_seq = cur_seq;
            if (art_dirty || seq_changed ||
                (cart_info_view.art_loading && (now_us - cart_art_req_us > 20'000'000LL))) {
                const bool landed = !cart_info_view.art_path.empty() &&
                                    file_exists(cart_info_view.art_path.c_str());
                if (landed) {
                    cart_info_view.art_loading = false;
                    needs_redraw = true;
                } else if (cart_info_view.art_loading &&
                           ((seq_changed && g_art_done_hash.load() == cart_art_path_hash) ||
                            (now_us - cart_art_req_us > 20'000'000LL))) {
                    cart_info_view.art_loading = false;
                    needs_redraw = true;
                }
            }
        }

        if (had_activity) {
            last_input_us = esp_timer_get_time();
        }

        const bool crt_screen_ok = (screen != UiScreen::BatchScrape &&
                                    screen != UiScreen::FlashGbx &&
                                    screen != UiScreen::UsbMsc &&
                                    screen != UiScreen::WifiScan &&
                                    screen != UiScreen::Diagnostics) &&
                                   !g_scraper.is_busy();

        if (needs_redraw && !(g_launcher && g_launcher->is_running())) {
            needs_redraw = false;
            g_ui.clear_crt_dirty_band();
            render_current_screen(wifi_st_now, true);
            last_wifi_connecting = g_wifi.is_connecting();
        } else if (!g_screen_dimmed && !g_sleeping && !g_power_dialog_open &&
                   !(g_launcher && g_launcher->is_running())) {
            const int64_t anim_now_us = esp_timer_get_time();
            const bool marq_step = g_ui.tick_marquee(g_fpga, anim_now_us);
            const bool crt_sweep_step = crt_screen_ok && (anim_now_us - last_input_us >= 220'000) &&
                                        g_ui.advance_crt_scanline(anim_now_us);
            if (crt_sweep_step || (marq_step && g_ui.is_crt_animating())) {
                if (crt_sweep_step && marq_step && g_ui.is_crt_animating()) {
                    g_ui.arm_crt_sweep_dirty_band();
                    g_ui.expand_crt_marquee_dirty_band();
                } else if (crt_sweep_step) {
                    g_ui.arm_crt_sweep_dirty_band();
                } else {
                    g_ui.arm_crt_marquee_dirty_band();
                }
                render_current_screen(wifi_st_now, /*allow_scrape_enqueue=*/false);
            }
        }

        prev = cur;
        const int64_t loop_end_us = esp_timer_get_time();
        const int64_t since_in_us = loop_end_us - last_input_us;
        const bool marquee_busy   = g_ui.is_marquee_animating() && !g_screen_dimmed;
        const bool crt_busy       = g_ui.is_crt_sweep_active() && !g_screen_dimmed && !g_sleeping &&
                                    crt_screen_ok && (since_in_us >= 220'000);
        const bool debounce_busy  = g_input.has_pending_debounce();
        const bool idle = (screen != UiScreen::BatchScrape &&
                           screen != UiScreen::FlashGbx &&
                           screen != UiScreen::WifiScan) &&
                          !g_osd_visible && !g_toast_visible &&
                          !marquee_busy && !crt_busy && !debounce_busy &&
                          (since_in_us > 5'000'000);
        uint32_t wait_ms = idle ? 100u : ((since_in_us < 1'500'000) ? 16u : 30u);
        if (marquee_busy || crt_busy) {
            wait_ms = std::min(wait_ms, g_ui.next_anim_wait_ms(loop_end_us, crt_busy));
        }
        if (debounce_busy) {
            wait_ms = std::min<uint32_t>(wait_ms, 8u);
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

std::atomic<int> gemos_alloc_probe_depth{0};

static void heap_alloc_failed_hook(size_t requested_size, uint32_t caps, const char* function_name) {
    if (xPortInIsrContext()) return;
    if (gemos_alloc_probe_depth.load(std::memory_order_relaxed) > 0) return; // expected fallback probe
    // Record the failure in the RTC breadcrumb (cheap, no allocation) so a following panic reset can be
    // attributed to an out-of-memory abort even when the throttled log line below never gets printed.
    if (g_crash_crumb.magic == kCrashCrumbMagic) {
        g_crash_crumb.last_fail_size = static_cast<uint32_t>(requested_size);
        ++g_crash_crumb.fail_count;
    }
    static std::atomic<bool> s_in_hook{false};
    if (s_in_hook.exchange(true, std::memory_order_acq_rel)) return;
    static std::atomic<int64_t> s_last_log_us{0};
    const int64_t now = esp_timer_get_time();
    const int64_t prev = s_last_log_us.load(std::memory_order_relaxed);
    if (now - prev >= 250'000LL) {
        s_last_log_us.store(now, std::memory_order_relaxed);
        ESP_LOGW("heap_alloc", "Alloc failed: size=%u caps=0x%08lx fn=%s (free=%u, largest=%u)",
                 static_cast<unsigned>(requested_size),
                 static_cast<unsigned long>(caps),
                 function_name ? function_name : "?",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    }
    s_in_hook.store(false, std::memory_order_release);
}

extern "C" void app_main(void) {
    // Capture all boot logs from the very beginning so opening the USB COM monitor replays them
    gamebub::hal::UsbDock::install_log_hook();
    heap_caps_register_failed_alloc_callback(&heap_alloc_failed_hook);

    // 0. Init NVS and check official v1.1.0 deep-sleep 1s power-on hold BEFORE powering hardware
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    uint8_t saved_vol = 179;
    float saved_bri = 0.75f;
    load_sys_settings(saved_vol, saved_bri);

    // If Power-On Hold is enabled and this was a cold power-on reset, puts SD to sleep and enters
    // deep sleep immediately; otherwise releases all deep-sleep GPIO pad holds.
    gamebub::hal::DeepSleep::confirm_power_on(g_power_on_hold);

    // Configure Power button (GPIO 8) as open-drain input/output, released HIGH, falling-edge wakeup IRQ
    gpio_config_t pwr_cfg{};
    pwr_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_BTN_POWER);
    pwr_cfg.mode         = GPIO_MODE_INPUT_OUTPUT_OD;
    pwr_cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
    pwr_cfg.intr_type    = GPIO_INTR_NEGEDGE;
    ESP_ERROR_CHECK(gpio_config(&pwr_cfg));
    gpio_set_level(gamebub::rev4::PIN_BTN_POWER, 1);

    // Configure Cartridge slot switch (GPIO 14 input) & power (GPIO 15 output OFF)
    gpio_config_t cart_sw_cfg{};
    cart_sw_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_CART_SWITCH);
    cart_sw_cfg.mode         = GPIO_MODE_INPUT;
    ESP_ERROR_CHECK(gpio_config(&cart_sw_cfg));

    gpio_config_t cart_pwr_cfg{};
    cart_pwr_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_CART_POWER);
    cart_pwr_cfg.mode         = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&cart_pwr_cfg));
    gpio_set_level(gamebub::rev4::PIN_CART_POWER, 0);

    // Configure Status LED (GPIO 42 output OFF, active-HIGH; blinked on critical power/thermal alerts)
    gpio_config_t led_cfg{};
    led_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_LED);
    led_cfg.mode         = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&led_cfg));
    gpio_set_level(gamebub::rev4::PIN_LED, 0);

    // Configure shared active-low FPGA/MCU IRQ line (GPIO 6, falling-edge wakeup)
    gpio_config_t irq_cfg{};
    irq_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_IRQ);
    irq_cfg.mode         = GPIO_MODE_INPUT;
    irq_cfg.pull_up_en   = GPIO_PULLUP_DISABLE;
    irq_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    irq_cfg.intr_type    = GPIO_INTR_NEGEDGE;
    ESP_ERROR_CHECK(gpio_config(&irq_cfg));

    // Install shared GPIO ISR service once before UsbDock and FPGA IRQ handlers register
    ESP_ERROR_CHECK(gpio_install_isr_service(0));

    // Start Game Bub USB Dock + CDC ACM Console stack early so dock handshake & serial logs are live
    g_usb.init();

    const esp_reset_reason_t rst_reason = esp_reset_reason();
    ESP_LOGI(TAG, "Booting GEM OS v" GEM_OS_VERSION " (Rev 4, C++20 / ESP-IDF 6.1, SN=%s, reset=%s)",
             g_usb.serial_string(), reset_reason_name(rst_reason));
    {
        char note[480];
        if (g_crash_crumb.magic == kCrashCrumbMagic) {
            g_crash_crumb.phase[sizeof(g_crash_crumb.phase) - 1] = '\0';
            std::snprintf(note, sizeof(note), "reset=%s last_phase='%s' free=%lu largest=%lu stack_hwm=%lu failed_allocs=%lu last_fail=%luB",
                          reset_reason_name(rst_reason), g_crash_crumb.phase,
                          static_cast<unsigned long>(g_crash_crumb.free_sram),
                          static_cast<unsigned long>(g_crash_crumb.largest_sram),
                          static_cast<unsigned long>(g_crash_crumb.stack_hwm),
                          static_cast<unsigned long>(g_crash_crumb.fail_count),
                          static_cast<unsigned long>(g_crash_crumb.last_fail_size));
        } else {
            std::snprintf(note, sizeof(note), "reset=%s (no breadcrumb)", reset_reason_name(rst_reason));
        }
        if (const PanicCapture* pc = panic_capture_take()) {
            size_t len = std::strlen(note);
            if (len < sizeof(note) - 1) {
                const int w = std::snprintf(
                    note + len, sizeof(note) - len,
                    " | panic: '%s' cause=%lu pc=0x%08lx vaddr=0x%08lx task=%s bt=",
                    pc->reason, static_cast<unsigned long>(pc->exccause), static_cast<unsigned long>(pc->pc),
                    static_cast<unsigned long>(pc->excvaddr), pc->task);
                if (w > 0) len = std::min<size_t>(sizeof(note) - 1, len + static_cast<size_t>(w));
            }
            for (uint32_t i = 0; i < pc->depth && len + 12 < sizeof(note); ++i) {
                const int w = std::snprintf(
                    note + len, sizeof(note) - len, "%s%lx",
                    i ? ":" : "", static_cast<unsigned long>(pc->bt[i]));
                if (w <= 0) break;
                len = std::min<size_t>(sizeof(note) - 1, len + static_cast<size_t>(w));
            }
        }
        gamebub::hal::UsbDock::set_boot_note(note);
    }
    const bool abnormal_rst = (rst_reason == ESP_RST_PANIC || rst_reason == ESP_RST_INT_WDT ||
                               rst_reason == ESP_RST_TASK_WDT || rst_reason == ESP_RST_WDT ||
                               rst_reason == ESP_RST_BROWNOUT);
    if (abnormal_rst && g_crash_crumb.magic == kCrashCrumbMagic) {
        g_crash_crumb.phase[sizeof(g_crash_crumb.phase) - 1] = '\0';
        ESP_LOGW(TAG, "Previous abnormal reset (%s) breadcrumb: phase='%s' free=%lu largest=%lu stack_hwm=%lu",
                 reset_reason_name(rst_reason),
                 g_crash_crumb.phase,
                 static_cast<unsigned long>(g_crash_crumb.free_sram),
                 static_cast<unsigned long>(g_crash_crumb.largest_sram),
                 static_cast<unsigned long>(g_crash_crumb.stack_hwm));
    }
    set_crash_crumb("boot_init");

    // 1. Mount internal stock 'system_data' FAT partition (/system) & SD card (/sdcard)
    gamebub::hal::SdCard::mount_system_data("/system");
    g_sd.mount("/sdcard");
    gamebub::core::CoreLauncher::cleanup_ephemeral_cart_shadow();
    ESP_LOGI(TAG, "Built-in cores: GB, GBC, GBA (/system)");
    g_cores.scan("/sdcard/cores");
    sync_core_extensions_to_rom_index();
    g_overrides.load();

    // 2. Power up FPGA FIRST (matches stock device/mod.rs init order)
    ESP_ERROR_CHECK(g_fpga.init());

    // 3. Init backlight PWM & ILI9806E LCD (after FPGA power rail is up)
    ESP_ERROR_CHECK(g_backlight.init());
    g_backlight.set_brightness(saved_bri);
    g_lcd.set_color_temperature(g_gh_color_temp); // [GHogan42] cached; init() applies it once the panel is up
    ESP_ERROR_CHECK(g_lcd.init());

    // 4. Init I2C0, PCF8563 RTC & TLV320DAC3101 Audio DAC
    i2c_master_bus_config_t i2c_cfg{};
    i2c_cfg.i2c_port   = I2C_NUM_0;
    i2c_cfg.sda_io_num = gamebub::rev4::PIN_I2C_SDA;
    i2c_cfg.scl_io_num = gamebub::rev4::PIN_I2C_SCL;
    i2c_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_cfg.flags.enable_internal_pullup = true;

    i2c_master_bus_handle_t i2c_bus = nullptr;
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_cfg, &i2c_bus));
    if (g_rtc.init(i2c_bus) == ESP_OK) g_rtc.sync_system_clock_from_rtc();
    if (g_fuel_gauge.init(i2c_bus) == ESP_OK) {
        bool fg_chg = false;
        g_fuel_gauge.read_status(g_batt_pct, g_batt_volts, fg_chg, &g_batt_ma);
        g_batt_charging = gamebub::hal::UsbDock::is_battery_charging() ||
                          (gamebub::hal::UsbDock::is_vbus_present() && fg_chg);
        g_fuel_gauge.read_temp_and_flags(g_batt_temp_c, g_batt_flags);
    }
    g_imu.init(i2c_bus);
    load_tz_settings();
    apply_timezone();

    if (g_dac.init(i2c_bus) == ESP_OK) {
        g_dac.configure_interrupts();
        g_dac.set_power_down(0, true);
        g_dac.set_volume(saved_vol);
        g_dac.set_mute(saved_vol == 0);
        update_audio_routing(true);
    } else {
        ESP_LOGE(TAG, "TLV320DAC3101 init failed!");
    }

    // 5. Load unified Vivado boot.bit.hs from /sdcard/system or internal /system (CRT1 + PCM1 audio)
    static gamebub::core::CoreLauncher launcher(g_fpga, g_lcd, g_backlight);
    g_launcher = &launcher;
    g_launcher->set_dac(&g_dac);
    g_launcher->set_imu(&g_imu);
    g_launcher->set_dmg_palette(g_dmg_palette);
    g_launcher->set_gb_cart_dmg_mode(g_gb_cart_dmg);
    g_launcher->set_color_profile(g_color_profile);
    g_launcher->set_gba_gbp(g_gba_gbp);
    g_launcher->set_gh_color_fix(g_gh_color_fix);
    g_launcher->set_gh_pixel_fx_gb(g_gh_fx_gb);
    g_launcher->set_gh_pixel_fx_gba(g_gh_fx_gba);
    g_launcher->set_use_crt_boot(want_crt_boot_bitstream());
    g_launcher->load_boot_menu();

    // 6. Init direct GPIO buttons & internal-SRAM strip renderer
    ESP_ERROR_CHECK(g_input.init());
    g_input.set_swap_abxy(g_dock_swap_abxy);
    if (!g_ui.init()) ESP_LOGE(TAG, "Failed to allocate 11.5 KB DMA strip buffer!");
    g_ui.set_pipboy_color(g_pipboy_color);
    g_ui.set_pipboy_banner(g_pipboy_banner);
    g_ui.set_pipboy_vault_num(g_pipboy_vault_num);
    g_ui.set_pipboy_art_filter(g_pipboy_art_filter);
    g_ui.set_theme(g_ui_theme);

    // 7. Start Core 0 networking: Wi-Fi (NVS + fallback /sdcard/wifi.cfg) + Box Art Scraper + RetroAchievements
    gamebub::net::BoxArtScraper::log_sram_regions("pre_wifi");
    g_wifi.init("/sdcard/wifi.cfg", [](time_t synced_ts) {
        g_sntp_pending_ts.store(static_cast<int64_t>(synced_ts));
        g_sntp_rtc_dirty.store(true);
    });
    g_ra.init(&g_wifi);
    g_ra.set_haptic_callback([]() {
        if (g_launcher && g_ra.active_profile_has_ra_tap()) {
            g_launcher->ra_pulse_haptic(gamebub::net::ra_tap::HAPTIC_ADDR);
        }
    });
    g_ra.set_reclaim_ram_callback([]() {
        g_ui.release_strip();
        if (g_launcher) g_launcher->release_transient_ram(/*allow_compact_cheats=*/!g_ingame_cheats_page_open);
    });
    g_scraper.start(
        [](const std::string& path, bool ok) {
            g_art_done_hash.store(fnv1a_32(path));
            g_art_done_seq.fetch_add(1);
            if (ok) g_art_dirty.store(true);
            if (g_ui_task_hdl) xTaskNotifyGive(g_ui_task_hdl);
        },
        [](bool active) {
            if (active) {
                g_wifi.acquire_network();
                g_wifi.set_power_save(false);
            } else {
                g_wifi.release_network();
                if (!g_batch_scraping.load()) {
                    g_wifi.set_power_save(true);
                }
            }
        });

    // 8. Launch Core 1 real-time UI & game launcher task and wire USB/Wi-Fi/FPGA/Power IRQ wakeups
    xTaskCreatePinnedToCore(&ui_task, "ui_task", 16 * 1024, nullptr, 5, &g_ui_task_hdl, 1);
    gamebub::net::BoxArtScraper::log_sram_regions("post_wifi");
    g_usb.set_notify_task(g_ui_task_hdl);
    g_wifi.set_notify_task(g_ui_task_hdl);
    g_ra.set_notify_task(g_ui_task_hdl);
    ESP_ERROR_CHECK(gpio_isr_handler_add(gamebub::rev4::PIN_IRQ, &fpga_irq_isr, nullptr));
    ESP_ERROR_CHECK(gpio_isr_handler_add(gamebub::rev4::PIN_BTN_POWER, &fpga_irq_isr, nullptr));
}
