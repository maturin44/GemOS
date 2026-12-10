#include "hal/backlight.hpp"
#include "hal/board_rev4.hpp"
#include "hal/dac.hpp"
#include "hal/deep_sleep.hpp"
#include "hal/fpga_bus.hpp"
#include "hal/input.hpp"
#include "hal/lcd_ili9806e.hpp"
#include "hal/fuel_gauge.hpp"
#include "hal/imu.hpp"
#include "hal/rtc.hpp"
#include "hal/sdcard.hpp"
#include "hal/usb_console.hpp"
#include "hal/usb_dock.hpp"
#include "core/core_launcher.hpp"
#include "core/raii.hpp"
#include "core/core_registry.hpp"
#include "core/rom_index.hpp"
#include "net/wifi_mgr.hpp"
#include "net/scraper.hpp"
#include "ui/menu_renderer.hpp"
#include "version.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_private/system_internal.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static constexpr const char* TAG = "gem_os";
static constexpr const char* NVS_SYS = "gb_sys";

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
static TaskHandle_t                    g_ui_task_hdl = nullptr;
static int   g_batt_pct      = -1;
static bool  g_batt_charging = false;
static gamebub::core::RomIndex         g_index;
static gamebub::core::CoreRegistry     g_cores;
static gamebub::net::WifiManager       g_wifi;
static gamebub::net::BoxArtScraper     g_scraper;
static gamebub::ui::MenuRenderer       g_ui;
static gamebub::core::CoreLauncher*    g_launcher = nullptr;
static std::atomic<bool>               g_art_dirty{false};
static std::atomic<bool>               g_batch_scraping{false};
static bool                            g_hp_plugged  = false;
static bool                            g_sleeping    = false;
static bool                            g_ingame_menu = false;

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
static int   g_color_profile   = 1;     // 0:Off, 1:GBC/GBA, 2:AGS-101, 3:NDS, 4:DS Lite, 5:NSO GBA
static bool  g_gba_gbp         = true;  // GBA Game Boy Player support (v1.1.0 default ON)
static bool  g_dock_use_builtin = false;// false: TV (HDMI), true: Built-in screen while docked
static bool  g_dock_swap_abxy  = false; // Swap A/B & X/Y on docked controllers
static bool  g_power_on_hold   = false; // 1-second power-on hold (deep sleep wake stub)
static int   g_auto_dim_mode   = 1;     // 0:1 min, 1:3 min, 2:5 min, 3:Never
static float g_user_brightness = 0.75f;
static bool  g_screen_dimmed   = false;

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
    char buf[28];
    if (abs_m % 60 == 0) {
        std::snprintf(buf, sizeof(buf), "%sUTC%c%d", g_tz_auto ? "Auto (" : "", sign, abs_m / 60);
    } else {
        std::snprintf(buf, sizeof(buf), "%sUTC%c%d:%02d", g_tz_auto ? "Auto (" : "", sign, abs_m / 60, abs_m % 60);
    }
    std::string out(buf);
    if (g_tz_auto) out += ")";
    return out;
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

static void tz_fetch_task(void*) {
    int detected = 0;
    if (g_wifi.fetch_auto_tz_offset_min(detected)) {
        g_tz_detected_min.store(detected);
        g_tz_dirty.store(true);
    }
    g_tz_fetching.store(false);
    vTaskDelete(nullptr);
}

static void trigger_auto_tz_fetch() {
    if (!g_tz_auto || !g_wifi.is_connected()) return;
    if (!g_tz_fetching.exchange(true)) {
        if (xTaskCreatePinnedToCore(&tz_fetch_task, "tz_fetch", 4096, nullptr, 3, nullptr, 0) != pdPASS) {
            g_tz_fetching.store(false);
        }
    }
}

enum class UiScreen {
    Browser,
    Settings,
    WifiScan,
    WifiOsk,
    UsbMsc,
    BatchScrape,
    FactoryResetChoice,
    FactoryResetPin,
    About,
    DiagnosticsWarning,
    Diagnostics,
    CoreSelect
};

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

static const char* dmg_palette_label(int idx) {
    static constexpr const char* kNames[3] = { "Grayscale", "DMG Green", "GB Pocket" };
    return kNames[std::clamp(idx, 0, 2)];
}

static const char* color_profile_label(int idx) {
    static constexpr const char* kNames[6] = {
        "Off (Identity)", "GBC / GBA", "GBA AGS-101", "Nintendo DS", "DS Lite", "NSO GBA"
    };
    return kNames[std::clamp(idx, 0, 5)];
}

static const char* auto_dim_label(int mode) {
    static constexpr const char* kNames[4] = { "1 min", "3 min", "5 min", "Never" };
    return kNames[std::clamp(mode, 0, 3)];
}

static int64_t auto_dim_timeout_us(int mode) {
    static constexpr int64_t kTimeouts[4] = {
        60'000'000LL, 180'000'000LL, 300'000'000LL, 0LL
    };
    return kTimeouts[std::clamp(mode, 0, 3)];
}

static void save_sys_settings(uint8_t volume, float brightness) {
    g_user_brightness = std::clamp(brightness, 0.10f, 1.0f);
    gamebub::core::ScopedNvs nvs(NVS_SYS, NVS_READWRITE);
    if (!nvs) return;
    nvs_set_u8(nvs.handle, "volume",   volume);
    nvs_set_u8(nvs.handle, "bright",   static_cast<uint8_t>(g_user_brightness * 100.0f + 0.5f));
    nvs_set_u8(nvs.handle, "dmg_pal",  static_cast<uint8_t>(std::clamp(g_dmg_palette, 0, 2)));
    nvs_set_u8(nvs.handle, "col_prf",  static_cast<uint8_t>(std::clamp(g_color_profile, 0, 5)));
    nvs_set_u8(nvs.handle, "gba_gbp",  g_gba_gbp ? 1 : 0);
    nvs_set_u8(nvs.handle, "dk_lcd",   g_dock_use_builtin ? 1 : 0);
    nvs_set_u8(nvs.handle, "dk_swap",  g_dock_swap_abxy ? 1 : 0);
    nvs_set_u8(nvs.handle, "auto_dim", static_cast<uint8_t>(std::clamp(g_auto_dim_mode, 0, 3)));
    nvs_set_u8(nvs.handle, "pwr_hold", g_power_on_hold ? 1 : 0);
    nvs_commit(nvs.handle);
}

static void load_sys_settings(uint8_t& volume, float& brightness) {
    volume             = 180;
    brightness         = 0.75f;
    g_dmg_palette      = 0;
    g_color_profile    = 1;
    g_gba_gbp          = true;
    g_dock_use_builtin = false;
    g_dock_swap_abxy   = false;
    g_auto_dim_mode    = 1;
    g_power_on_hold    = false;

    gamebub::core::ScopedNvs nvs(NVS_SYS, NVS_READONLY);
    if (nvs) {
        uint8_t v = 180, b = 75, dp = 0, cp = 1, gbp = 1, dl = 0, ds = 0, ad = 1, ph = 0;
        if (nvs_get_u8(nvs.handle, "volume",   &v)   == ESP_OK) volume = v;
        if (nvs_get_u8(nvs.handle, "bright",   &b)   == ESP_OK) brightness = std::clamp(b / 100.0f, 0.10f, 1.0f);
        if (nvs_get_u8(nvs.handle, "dmg_pal",  &dp)  == ESP_OK) g_dmg_palette = std::clamp<int>(dp, 0, 2);
        if (nvs_get_u8(nvs.handle, "col_prf",  &cp)  == ESP_OK) g_color_profile = std::clamp<int>(cp, 0, 5);
        if (nvs_get_u8(nvs.handle, "gba_gbp",  &gbp) == ESP_OK) g_gba_gbp = (gbp != 0);
        if (nvs_get_u8(nvs.handle, "dk_lcd",   &dl)  == ESP_OK) g_dock_use_builtin = (dl != 0);
        if (nvs_get_u8(nvs.handle, "dk_swap",  &ds)  == ESP_OK) g_dock_swap_abxy = (ds != 0);
        if (nvs_get_u8(nvs.handle, "auto_dim", &ad)  == ESP_OK) g_auto_dim_mode = std::clamp<int>(ad, 0, 3);
        if (nvs_get_u8(nvs.handle, "pwr_hold", &ph)  == ESP_OK) g_power_on_hold = (ph != 0);
    }
    g_user_brightness = brightness;
}

static void restore_if_dimmed() {
    if (g_screen_dimmed) {
        g_screen_dimmed = false;
        g_backlight.set_brightness(g_user_brightness);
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

static void adjust_volume(int delta, bool& needs_redraw) {
    restore_if_dimmed();
    int v = static_cast<int>(g_dac.get_volume()) + delta;
    v = std::clamp(v, 0, 255);
    g_dac.set_volume(static_cast<uint8_t>(v));
    save_sys_settings(static_cast<uint8_t>(v), g_user_brightness);

    g_osd_visible  = true;
    g_osd_is_bri   = false;
    g_osd_until_us = esp_timer_get_time() + 1'600'000;
    g_ui.set_volume_osd(true, static_cast<uint8_t>(v), g_hp_plugged);

    if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
        g_ui.render_volume_osd_ingame(g_fpga, static_cast<uint8_t>(v), g_hp_plugged, false);
    } else {
        needs_redraw = true; // Composited cleanly into the menu / Home overlay with zero flicker
    }
}

static void adjust_brightness(float delta, bool& needs_redraw) {
    g_screen_dimmed = false;
    g_user_brightness = std::clamp(g_user_brightness + delta, 0.10f, 1.0f);
    g_backlight.set_brightness(g_user_brightness);
    save_sys_settings(g_dac.get_volume(), g_user_brightness);

    g_osd_visible  = true;
    g_osd_is_bri   = true;
    g_osd_until_us = esp_timer_get_time() + 1'600'000;
    g_ui.set_brightness_osd(true, g_user_brightness);

    if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
        g_ui.render_brightness_osd_ingame(g_fpga, g_user_brightness, false);
    } else {
        needs_redraw = true;
    }
}

static void show_toast(const std::string& msg, bool& needs_redraw, int64_t duration_us = 1'800'000) {
    g_toast_visible  = true;
    g_toast_until_us = esp_timer_get_time() + duration_us;
    g_ui.set_toast(true, msg);
    needs_redraw = true;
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

static void prepare_peripherals_for_reboot() {
    if (g_launcher && g_launcher->is_running()) {
        g_launcher->exit_game();
    }
    g_scraper.disconnect_and_wait();
    g_usb.set_mode(gamebub::hal::UsbMode::Off);
    g_backlight.set_enabled(false);
    g_lcd.enter_sleep();
    // Hold DAC in reset so it doesn't interfere with I2C on reboot (matches stock mod.rs)
    g_dac.reset_hold();
    gpio_set_level(gamebub::rev4::PIN_FPGA_POWER, 0);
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

static void clean_power_off() {
    ESP_LOGI(TAG, "Powering off cleanly (hold_mode=%d)", g_power_on_hold ? 1 : 0);
    if (g_launcher && g_launcher->is_running()) {
        g_launcher->exit_game();
    }
    g_scraper.disconnect_and_wait();
    g_usb.set_mode(gamebub::hal::UsbMode::Off);
    g_dac.deinit();
    g_backlight.set_enabled(false);
    g_lcd.enter_sleep();
    g_sd.unmount();

    if (g_power_on_hold) {
        // Official v1.1.0 deep-sleep 1s power-on hold mode
        gpio_set_level(gamebub::rev4::PIN_FPGA_POWER, 0);
        gpio_set_level(gamebub::rev4::PIN_CART_POWER, 0);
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

static void enter_sleep() {
    ESP_LOGI(TAG, "Entering sleep mode");
    g_sleeping = true;
    g_screen_dimmed = false;
    g_scraper.disconnect_now();
    if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
        g_launcher->pause_game();
        g_dac.set_power_down(0, true);
    }
    if (!g_launcher || !g_launcher->is_external_display()) {
        g_backlight.set_enabled(false);
        g_lcd.enter_sleep();
    }
}

static void exit_sleep(bool& needs_redraw) {
    ESP_LOGI(TAG, "Waking from sleep mode");
    if (!g_launcher || !g_launcher->is_external_display()) {
        g_lcd.exit_sleep();
        vTaskDelay(pdMS_TO_TICKS(150));
        g_backlight.set_brightness(g_user_brightness);
        g_backlight.set_enabled(true);
    }
    if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
        g_launcher->resume_game();
        g_dac.set_power_down(0, false);
    } else {
        needs_redraw = true;
    }
    g_sleeping = false;
}

static void poll_battery_if_due(int64_t& last_batt_us, UiScreen screen, bool& needs_redraw) {
    int64_t now_us = esp_timer_get_time();
    if (now_us - last_batt_us < 30'000'000) return;
    last_batt_us = now_us;

    const bool vbus_good = gamebub::hal::UsbDock::is_vbus_present();
    const bool pin_chg   = gamebub::hal::UsbDock::is_battery_charging();
    int np = g_batt_pct;
    float nv = 4.0f;
    bool fg_chg = g_batt_charging;
    if (g_fuel_gauge.read_status(np, nv, fg_chg) == ESP_OK) {
        const bool nc = pin_chg || (vbus_good && fg_chg);
        if (np != g_batt_pct || nc != g_batt_charging) {
            g_batt_pct = np;
            g_batt_charging = nc;
            if (screen == UiScreen::Browser && !(g_launcher && g_launcher->is_running())) {
                needs_redraw = true;
            }
        }
        if (nv > 1.0f && nv <= 3.3f && !vbus_good && !nc) {
            ESP_LOGW(TAG, "Battery critically low (%.2fV), saving and powering off", nv);
            g_ingame_menu = false;
            if (g_launcher && g_launcher->is_running()) g_launcher->exit_game();
            clean_power_off();
        }
    }
}

static void ui_task(void*) {
    constexpr uint32_t PAGE_SIZE = 13;
    constexpr int kSettingsCount = static_cast<int>(gamebub::ui::SettingsItem::Count);

    auto dock_home_now = [](const gamebub::hal::DockSnapshot& snap) -> bool {
        if (snap.gamepad_count == 0) return false;
        for (const auto& gp : snap.gamepads) {
            if (gp.connected && gp.state.system) return true;
        }
        return false;
    };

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

    // Display embedded GEM OS 8-bit splash logo (~1.2s, zero-heap streaming),
    // responding immediately if the dock finishes enumerating mid-splash.
    g_ui.render_splash(g_fpga);
    {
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

    std::string cur_dir = dir_exists("/sdcard/roms") ? "/sdcard/roms" : "/sdcard";
    std::vector<DirHistoryEntry> dir_stack;
    g_index.open_directory(cur_dir);

    UiScreen screen       = UiScreen::Browser;
    uint32_t cursor       = 0;
    uint32_t window_start = 0;
    int settings_row      = 0;
    int reset_choice      = 0;
    int about_scroll      = 0;
    int about_max_scroll  = 0;
    int64_t last_diag_us  = 0;
    std::string cs_rom_path;
    std::string cs_rom_name;
    std::vector<const gamebub::core::ExternalCoreInfo*> cs_matches;
    int cs_sel            = 0;
    bool reset_wipe_sd    = false;
    int reset_target_pin[4]  = {0, 0, 0, 0};
    int reset_entered_pin[4] = {0, 0, 0, 0};
    int reset_pin_cursor  = 0;
    bool reset_pin_mismatch = false;

    std::vector<gamebub::net::WifiNetwork> wifi_nets;
    int wifi_sel          = 0;
    std::string wifi_status;

    uint32_t batch_idx    = 0;
    uint32_t batch_total  = 0;
    uint32_t batch_found  = 0;

    std::string osk_ssid;
    std::string osk_pass;
    int osk_row           = 0;
    int osk_col           = 0;
    bool osk_shift        = false;

    int  ingame_sel          = 0;
    bool ingame_boot_rtc     = false;
    bool ingame_needs_redraw = false;

    bool needs_redraw      = true;
    bool last_wifi         = false;
    int  last_clock_min    = -1;
    uint32_t clk_tick      = 0;
    bool prev_pwr          = false;
    bool prev_phys_home    = false;
    bool prev_dock_home    = false;
    bool home_combo_used   = false;
    uint32_t hp_poll_tick  = 0;
    uint32_t last_dock_seq = 0;
    int64_t last_batt_us   = esp_timer_get_time();
    int64_t last_input_us  = esp_timer_get_time();
    int64_t last_imu_us    = esp_timer_get_time();
    gamebub::hal::DockSnapshot dock_snap{};
    gamebub::hal::InputState prev{};
    std::vector<gamebub::core::RomEntry> window;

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

    auto render_current_screen = [&](bool wifi_now, bool allow_scrape_enqueue) {
        if (screen == UiScreen::Browser) {
            std::string art;
            bool show_art_panel = false;
            if (g_index.count() > 0) {
                g_index.read_window(window_start, PAGE_SIZE, window);
                uint32_t rel = cursor - window_start;
                if (rel < window.size() && !(window[rel].flags & 0x01)) {
                    auto sys = static_cast<gamebub::core::SystemType>(window[rel].system);
                    if (gamebub::net::BoxArtScraper::is_supported(sys)) {
                        show_art_panel = true;
                        std::string stem = gamebub::net::BoxArtScraper::strip_extension(window[rel].filename);
                        art = gamebub::net::BoxArtScraper::art_path_for(sys, stem.c_str());
                        if (allow_scrape_enqueue && wifi_now) g_scraper.enqueue(sys, stem.c_str(), true);
                    }
                }
                // Prefetch next 2 visible supported ROMs in the background so scrolling feels instant
                if (allow_scrape_enqueue && wifi_now) {
                    for (uint32_t pf = 1; pf <= 2 && (rel + pf) < window.size(); ++pf) {
                        const auto& entry = window[rel + pf];
                        if (!(entry.flags & 0x01)) {
                            auto psys = static_cast<gamebub::core::SystemType>(entry.system);
                            if (gamebub::net::BoxArtScraper::is_supported(psys)) {
                                std::string pstem = gamebub::net::BoxArtScraper::strip_extension(entry.filename);
                                g_scraper.enqueue(psys, pstem.c_str(), false);
                            }
                        }
                    }
                }
            } else {
                window.clear();
            }

            char footer[64];
            std::snprintf(footer, sizeof(footer), "A:Play B:Back SEL:Shot START:Menu");

            std::string clk_str = format_clock_hhmm(last_clock_min);
            g_ui.render_menu(g_fpga, std::string("GEM OS v" GEM_OS_VERSION "  ") + cur_dir, footer,
                             g_wifi.is_enabled(), wifi_now, window, cursor - window_start,
                             show_art_panel, art, clk_str,
                             cursor, g_index.count(), g_batt_pct, g_batt_charging,
                             dock_snap.dock.docked, dock_snap.gamepad_count);
        } else if (screen == UiScreen::Settings) {
            gamebub::ui::SettingsViewState st{};
            st.volume           = g_dac.get_volume();
            st.brightness       = g_user_brightness;
            st.auto_dim_label   = auto_dim_label(g_auto_dim_mode);
            st.tz_label         = format_tz_label();
            st.dmg_pal_label    = dmg_palette_label(g_dmg_palette);
            st.color_prof_label = color_profile_label(g_color_profile);
            st.gba_gbp          = g_gba_gbp;
            st.dock_use_builtin = g_dock_use_builtin;
            st.dock_swap_abxy   = g_dock_swap_abxy;
            st.power_on_hold    = g_power_on_hold;
            st.docked           = dock_snap.dock.docked;
            st.dock_fw          = dock_snap.dock.firmware_version;
            st.dock_serial      = dock_snap.dock.serial;
            st.dock_gamepads    = dock_snap.gamepad_count;
            st.wifi_enabled     = g_wifi.is_enabled();
            st.wifi_connected   = wifi_now;
            st.ssid             = g_wifi.current_ssid();
            st.ip               = g_wifi.ip_address();
            g_ui.render_settings(g_fpga, settings_row, st);
        } else if (screen == UiScreen::WifiScan) {
            g_ui.render_wifi_scan(g_fpga, wifi_nets, wifi_sel, wifi_status);
        } else if (screen == UiScreen::WifiOsk) {
            g_ui.render_osk(g_fpga, "PASS: " + osk_ssid, osk_pass, osk_row, osk_col, osk_shift);
        } else if (screen == UiScreen::UsbMsc) {
            g_ui.render_message(g_fpga, "USB SD CARD MOUNTED", "Eject drive on PC, then press B");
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
            const bool vbus_good = gamebub::hal::UsbDock::is_vbus_present();
            const bool bc = gamebub::hal::UsbDock::is_battery_charging() || (vbus_good && fg_chg);
            read_cpu_usage(cpu0, cpu1);

            std::string dock_status = "Not docked";
            if (dock_snap.dock.docked) {
                char dbuf[40];
                const char* fw = dock_snap.dock.firmware_version[0] ? dock_snap.dock.firmware_version : "?";
                std::snprintf(dbuf, sizeof(dbuf), "v%s (%lu pads)",
                              fw, static_cast<unsigned long>(dock_snap.gamepad_count));
                dock_status = dbuf;
            }
            g_ui.render_diagnostics(g_fpga,
                                    heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                                    heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                                    heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
                                    heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                                    cpu0, cpu1,
                                    bp, bv, bma, bc,
                                    static_cast<uint32_t>(esp_timer_get_time() / 1'000'000),
                                    g_wifi.ip_address(),
                                    dock_status,
                                    g_usb.serial_string());
        } else if (screen == UiScreen::CoreSelect) {
            std::vector<std::string> names;
            names.reserve(cs_matches.size());
            for (const auto* c : cs_matches) names.push_back(c->name);
            g_ui.render_core_select(g_fpga, cs_rom_name, names, cs_sel);
        }
    };

    auto take_menu_screenshot = [&]() {
        if ((g_launcher && g_launcher->is_running()) ||
            screen == UiScreen::UsbMsc ||
            screen == UiScreen::BatchScrape) {
            return;
        }
        if (!g_sd.is_mounted()) {
            show_toast("Screenshot failed: no SD", needs_redraw);
        } else {
            std::string shot_path = make_screenshot_path();
            bool ok = false;
            if (g_ui.begin_screenshot(shot_path)) {
                render_current_screen(g_wifi.is_connected(), false);
                ok = g_ui.end_screenshot();
            }
            show_toast(ok ? "Screenshot saved!" : "Screenshot failed", needs_redraw);
        }
    };

    auto on_game_launched = [&](const gamebub::hal::InputState& cur_in) {
        g_usb.get_snapshot(dock_snap);
        g_input.set_core_runtime_info(g_fpga, g_launcher->framework_version(),
                                      g_launcher->input_caps(), &dock_snap);
        g_ingame_menu     = false;
        ingame_boot_rtc   = g_launcher->active_has_rtc();
        g_osd_visible     = false;
        g_osd_is_bri      = false;
        g_toast_visible   = false;
        g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
        g_ui.set_toast(false);
        g_dac.set_power_down(0, false);
        prev            = cur_in;
        prev_phys_home  = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
        prev_dock_home  = dock_home_now(dock_snap);
        home_combo_used = false;
        last_dock_seq   = dock_snap.input_seq;
        last_imu_us     = esp_timer_get_time();
        last_input_us   = last_imu_us;
    };

    while (true) {
        // 1. Poll physical VBUS undock + pending USB Dock/PC tool commands (runs even while sleeping)
        g_usb.poll_vbus_undock();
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
            const bool was_external = (g_launcher && g_launcher->is_external_display());
            if (g_launcher) {
                g_launcher->set_dock_state(usb_act.now_docked, g_dock_use_builtin);
                if (g_launcher->is_running()) {
                    g_input.sync_fpga(g_fpga, dock_snap);
                }
            }
            const bool now_external = (g_launcher && g_launcher->is_external_display());
            if (g_sleeping) {
                // If set_dock_state() already woke the built-in LCD (External -> Internal),
                // avoid double-waking the panel; only wake LCD when staying on Internal.
                if (!was_external && !now_external) {
                    exit_sleep(needs_redraw);
                } else {
                    if (!now_external) {
                        g_backlight.set_brightness(g_user_brightness);
                        g_backlight.set_enabled(true);
                    }
                    if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
                        g_launcher->resume_game();
                        g_dac.set_power_down(0, false);
                    } else {
                        needs_redraw = true;
                    }
                    g_sleeping = false;
                }
            }
            if (!(g_launcher && g_launcher->is_running())) {
                const char* msg = usb_act.now_docked
                                      ? (g_dock_use_builtin ? "Docked (Built-in LCD)" : "Docked (HDMI TV)")
                                      : "Undocked";
                show_toast(msg, needs_redraw);
            } else if (g_ingame_menu) {
                ingame_needs_redraw = true;
            }
        }
        if (usb_act.gamepad_toast_valid) {
            last_input_us = esp_timer_get_time();
            restore_if_dimmed();
            if (!(g_launcher && g_launcher->is_running())) {
                show_toast(usb_act.gamepad_toast, needs_redraw);
            }
        }
        if (usb_act.request_screenshot && !g_sleeping) {
            take_menu_screenshot();
        }

        // 2. Power button sleep / wake toggle
        bool pwr_now = (gpio_get_level(gamebub::rev4::PIN_BTN_POWER) == 0);
        if (pwr_now && !prev_pwr) {
            if (g_sleeping) {
                exit_sleep(needs_redraw);
                last_input_us = esp_timer_get_time();
            } else {
                enter_sleep();
            }
            prev_pwr = pwr_now;
            vTaskDelay(pdMS_TO_TICKS(250)); // Debounce power button
            continue;
        }
        prev_pwr = pwr_now;

        if (g_sleeping) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }

        if (g_usb.mode() == gamebub::hal::UsbMode::SerialJtag) {
            gamebub::hal::usb_serial_jtag_poll_reconnect_log();
        }

        // Apply SNTP->PCF8563 RTC write on Core 1 so all I2C0 access stays single-threaded
        if (g_sntp_rtc_dirty.exchange(false)) {
            g_rtc.write_unix_time(static_cast<time_t>(g_sntp_pending_ts.load()));
        }

        if (++hp_poll_tick >= 10) {
            hp_poll_tick = 0;
            update_audio_routing(false);
        }

        const int64_t now_us = esp_timer_get_time();

        // Auto-hide Volume / Brightness OSD after timeout
        if (g_osd_visible && now_us >= g_osd_until_us) {
            g_osd_visible = false;
            const bool was_bri = g_osd_is_bri;
            g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
            if (g_launcher && g_launcher->is_running() && !g_ingame_menu) {
                if (was_bri) {
                    g_ui.render_brightness_osd_ingame(g_fpga, g_user_brightness, true);
                } else {
                    g_ui.render_volume_osd_ingame(g_fpga, 0, false, true);
                }
            } else {
                needs_redraw = true;
            }
        }

        // Auto-hide Toast notification after timeout
        if (g_toast_visible && now_us >= g_toast_until_us) {
            g_toast_visible = false;
            g_ui.set_toast(false);
            if (!(g_launcher && g_launcher->is_running())) {
                needs_redraw = true;
            }
        }

        // Inactivity Auto-Dim (only on built-in LCD, never while using HDMI TV output)
        {
            const int64_t dim_timeout = auto_dim_timeout_us(g_auto_dim_mode);
            const bool external_disp  = (g_launcher && g_launcher->is_external_display());
            if (!external_disp && dim_timeout > 0 && !g_screen_dimmed &&
                screen != UiScreen::BatchScrape &&
                (now_us - last_input_us >= dim_timeout)) {
                g_screen_dimmed = true;
                g_backlight.set_brightness(std::min(0.10f, g_user_brightness));
            }
        }

        // When a game is running on the FPGA, handle active gameplay and the in-game Home menu overlay
        if (g_launcher && g_launcher->is_running()) {
            poll_battery_if_due(last_batt_us, screen, needs_redraw);

            if (!g_ingame_menu) {
                // Push docked USB/BT controller inputs to the active FPGA core immediately
                g_input.sync_fpga(g_fpga, dock_snap);

                // Service FPGA on-demand file I/O & button activity IRQ
                bool btn_irq = false;
                g_launcher->poll_core_requests(&btn_irq);

                // Gate IMU polling at ~60 Hz so high-rate USB gamepad wakeups don't spam I2C
                if (now_us - last_imu_us >= 16'000) {
                    last_imu_us = now_us;
                    g_launcher->poll_imu();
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
                        adjust_brightness(+0.10f, needs_redraw);
                        home_combo_used = true;
                    } else {
                        adjust_volume(+16, needs_redraw);
                    }
                }
                if (vdn_now && !prev.vol_down) {
                    last_input_us = now_us;
                    if (phys_home) {
                        adjust_brightness(-0.10f, needs_redraw);
                        home_combo_used = true;
                    } else {
                        adjust_volume(-16, needs_redraw);
                    }
                }

                const bool open_menu = (!phys_home && prev_phys_home && !home_combo_used) ||
                                       (dock_home && !prev_dock_home);
                if (open_menu) {
                    last_input_us = now_us;
                    restore_if_dimmed();
                    g_osd_visible = false;
                    g_osd_is_bri  = false;
                    g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                    g_dac.set_power_down(0, true);
                    g_launcher->pause_game(/*darken_video=*/true);
                    g_ingame_menu       = true;
                    ingame_sel          = 0;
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
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                continue;
            }

            // In-game Home menu overlay (core paused, game darkened behind transparent backdrop)
            enum class InGameAction {
                Resume,
                Restart,
                DmgPalette,
                ColorProfile,
                GbaGbp,
                RtcOverride,
                ExtSetting,
                Exit
            };
            struct InGameEntry {
                InGameAction action;
                size_t       ext_idx{0};
            };
            std::vector<InGameEntry> actions;
            std::vector<gamebub::ui::MenuRenderer::InGameMenuRow> rows;
            const size_t ext_count = g_launcher->external_settings_count();
            actions.reserve(8 + ext_count);
            rows.reserve(8 + ext_count);

            auto rebuild_ingame_rows = [&]() {
                actions.clear();
                rows.clear();
                actions.push_back({InGameAction::Resume, 0});
                rows.push_back({"Resume Game", "", false, true});

                actions.push_back({InGameAction::Restart, 0});
                rows.push_back({"Restart Core", "", false, false});

                if (g_launcher->supports_dmg_palette()) {
                    actions.push_back({InGameAction::DmgPalette, 0});
                    rows.push_back({"DMG Palette", std::string("< ") + dmg_palette_label(g_launcher->dmg_palette()) + " >", false, false});
                }
                if (g_launcher->supports_color_correction()) {
                    actions.push_back({InGameAction::ColorProfile, 0});
                    rows.push_back({"Color Profile", std::string("< ") + color_profile_label(g_launcher->active_color_profile()) + " >", false, false});
                }
                if (g_launcher->supports_gba_gbp()) {
                    actions.push_back({InGameAction::GbaGbp, 0});
                    rows.push_back({"GB Player", g_launcher->gba_gbp() ? "< On >" : "< Off >", false, false});
                }
                if (g_launcher->supports_rtc_override()) {
                    actions.push_back({InGameAction::RtcOverride, 0});
                    const char* lbl = gamebub::core::RomOverrides::rtc_label(
                        g_launcher->active_rtc_override(), g_launcher->active_default_rtc());
                    rows.push_back({"RTC Override", std::string("< ") + lbl + " >", false, false});
                }
                for (size_t i = 0; i < g_launcher->external_settings_count(); ++i) {
                    actions.push_back({InGameAction::ExtSetting, i});
                    rows.push_back({g_launcher->external_setting_label(i),
                                    g_launcher->external_setting_value_label(i),
                                    false, false});
                }

                actions.push_back({InGameAction::Exit, 0});
                rows.push_back({g_launcher->has_save_file() ? "Save & Exit" : "Exit to Menu", "", true, false});
            };
            rebuild_ingame_rows();

            if (ingame_sel < 0 || ingame_sel >= static_cast<int>(actions.size())) {
                ingame_sel = 0;
            }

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
                g_osd_visible = false;
                g_osd_is_bri  = false;
                g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                g_launcher->resume_game();
                g_dac.set_power_down(0, false);
                g_ingame_menu       = false;
                ingame_needs_redraw = false;
                g_usb.get_snapshot(dock_snap);
                prev            = g_input.poll(g_fpga, &dock_snap);
                prev_phys_home  = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                prev_dock_home  = dock_home_now(dock_snap);
                home_combo_used = false;
            };

            if (edge(cur.vol_up, prev.vol_up)) {
                if (phys_home) {
                    adjust_brightness(+0.10f, ingame_needs_redraw);
                    home_combo_used = true;
                } else {
                    adjust_volume(+16, ingame_needs_redraw);
                }
            } else if (edge(cur.vol_down, prev.vol_down)) {
                if (phys_home) {
                    adjust_brightness(-0.10f, ingame_needs_redraw);
                    home_combo_used = true;
                } else {
                    adjust_volume(-16, ingame_needs_redraw);
                }
            }

            const bool close_menu = edge(cur.b, prev.b) ||
                                    (!phys_home && prev_phys_home && !home_combo_used) ||
                                    (dock_home && !prev_dock_home);

            if (close_menu) {
                resume_from_menu();
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                continue;
            } else if (edge(cur.down, prev.down)) {
                ingame_sel = (ingame_sel + 1) % static_cast<int>(actions.size());
                ingame_needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                ingame_sel = (ingame_sel + static_cast<int>(actions.size()) - 1) % static_cast<int>(actions.size());
                ingame_needs_redraw = true;
            } else {
                const InGameEntry entry = actions[ingame_sel];
                if (entry.action == InGameAction::Resume && edge(cur.a, prev.a)) {
                    resume_from_menu();
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                    continue;
                } else if (entry.action == InGameAction::Restart && edge(cur.a, prev.a)) {
                    wait_close_released();
                    g_osd_visible = false;
                    g_osd_is_bri  = false;
                    g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                    g_launcher->restart_core();
                    g_usb.get_snapshot(dock_snap);
                    g_input.set_core_runtime_info(g_fpga, g_launcher->framework_version(),
                                                  g_launcher->input_caps(), &dock_snap);
                    ingame_boot_rtc     = g_launcher->active_has_rtc();
                    g_dac.set_power_down(0, false);
                    g_ingame_menu       = false;
                    ingame_needs_redraw = false;
                    prev                = g_input.poll(g_fpga, &dock_snap);
                    prev_phys_home      = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                    prev_dock_home      = dock_home_now(dock_snap);
                    home_combo_used     = false;
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                    continue;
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
                    // Persist global Color Profile for GBC/GBA (keep DMG experiments from overwriting it)
                    if (g_launcher->active_system() != gamebub::core::SystemType::GB) {
                        g_color_profile = next_prof;
                        g_launcher->set_color_profile(g_color_profile);
                        save_sys_settings(g_dac.get_volume(), g_user_brightness);
                    }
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
                    rebuild_ingame_rows();
                    ingame_needs_redraw = true;
                } else if (entry.action == InGameAction::ExtSetting) {
                    if (g_launcher->external_setting_is_action(entry.ext_idx)) {
                        if (edge(cur.a, prev.a)) {
                            g_launcher->adjust_external_setting_live(entry.ext_idx, +1);
                            rebuild_ingame_rows();
                            ingame_needs_redraw = true;
                        }
                    } else if (edge(cur.right, prev.right) || edge(cur.a, prev.a) || edge(cur.left, prev.left)) {
                        const int delta = edge(cur.left, prev.left) ? -1 : +1;
                        g_launcher->adjust_external_setting_live(entry.ext_idx, delta);
                        rebuild_ingame_rows();
                        ingame_needs_redraw = true;
                    }
                } else if (entry.action == InGameAction::Exit && edge(cur.a, prev.a)) {
                    const std::string& title = g_launcher->active_rom_title();
                    g_ui.render_message(g_fpga,
                                        g_launcher->has_save_file() ? "SAVING & EXITING..." : "RETURNING TO MENU...",
                                        title.empty() ? "Please wait" : title);
                    g_ingame_menu       = false;
                    ingame_needs_redraw = false;
                    g_osd_visible       = false;
                    g_osd_is_bri        = false;
                    g_ui.set_volume_osd(false, g_dac.get_volume(), g_hp_plugged);
                    g_launcher->exit_game();
                    g_input.clear_core_runtime_info();
                    screen       = UiScreen::Browser;
                    needs_redraw = true;
                    g_usb.get_snapshot(dock_snap);
                    prev            = g_input.poll(g_fpga, &dock_snap);
                    prev.a          = true;
                    prev_phys_home  = (gpio_get_level(gamebub::rev4::PIN_BTN_HOME) == 0);
                    prev_dock_home  = dock_home_now(dock_snap);
                    home_combo_used = false;
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(16));
                    continue;
                }
            }

            if (ingame_needs_redraw) {
                ingame_needs_redraw = false;
                const bool rtc_dirty = g_launcher->supports_rtc_override() &&
                                       (g_launcher->active_has_rtc() != ingame_boot_rtc);
                const std::string title = g_launcher->active_rom_title().empty()
                                              ? std::string("GAME MENU")
                                              : g_launcher->active_rom_title();
                g_ui.render_ingame_menu(g_fpga, title, rows, ingame_sel,
                                        rtc_dirty ? "RTC changed - Restart Core to apply" : "");
            }

            prev           = cur;
            prev_phys_home = phys_home;
            prev_dock_home = dock_home;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
            continue;
        }

        // 3. OS Menus (handheld + docked USB/Bluetooth controllers unified)
        auto cur = g_input.poll(g_fpga, &dock_snap);
        auto edge = [](bool now, bool was) { return now && !was; };
        bool had_activity = (cur.merged_mask != prev.merged_mask) ||
                            (dock_snap.input_seq != last_dock_seq);
        if (had_activity) {
            last_dock_seq = dock_snap.input_seq;
            restore_if_dimmed();
        }

        if (edge(cur.vol_up, prev.vol_up)) {
            if (cur.home) adjust_brightness(+0.10f, needs_redraw);
            else          adjust_volume(+16, needs_redraw);
        } else if (edge(cur.vol_down, prev.vol_down)) {
            if (cur.home) adjust_brightness(-0.10f, needs_redraw);
            else          adjust_volume(-16, needs_redraw);
        }

        // Global OS menu screenshot via SELECT or docked controller Capture button
        if (edge(cur.select, prev.select) || edge(cur.capture, prev.capture)) {
            take_menu_screenshot();
        }

        if (screen == UiScreen::Browser) {
            uint32_t total = g_index.count();
            if (edge(cur.start, prev.start)) {
                screen = UiScreen::Settings;
                settings_row = 0;
                needs_redraw = true;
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
                        g_index.toggle_hidden(full_item);
                        g_index.open_directory(cur_dir, true);
                        uint32_t new_total = g_index.count();
                        if (new_total == 0) cursor = 0;
                        else if (cursor >= new_total) cursor = new_total - 1;
                        needs_redraw = true;
                    }
                } else if (edge(cur.y, prev.y)) {
                    g_index.set_show_hidden(!g_index.show_hidden());
                    g_index.open_directory(cur_dir, true);
                    uint32_t new_total = g_index.count();
                    if (new_total == 0) cursor = 0;
                    else if (cursor >= new_total) cursor = new_total - 1;
                    needs_redraw = true;
                } else if (edge(cur.a, prev.a)) {
                    std::vector<gamebub::core::RomEntry> sel;
                    if (g_index.read_window(cursor, 1, sel) == ESP_OK && !sel.empty()) {
                        if (sel[0].flags & 0x01) {
                            dir_stack.push_back({cur_dir, cursor, window_start});
                            cur_dir = cur_dir + "/" + sel[0].filename;
                            g_index.open_directory(cur_dir);
                            cursor = 0;
                            window_start = 0;
                            needs_redraw = true;
                        } else if (g_launcher) {
                            auto sys = static_cast<gamebub::core::SystemType>(sel[0].system);
                            std::string full_path = cur_dir + "/" + sel[0].filename;
                            if (sys == gamebub::core::SystemType::GB ||
                                sys == gamebub::core::SystemType::GBC ||
                                sys == gamebub::core::SystemType::GBA) {
                                std::string rom_title = sel[0].display_name;
                                g_ui.render_message(g_fpga, "LOADING GAME...", rom_title);
                                g_scraper.disconnect_and_wait(1500);
                                g_launcher->set_progress_callback([rom_title](uint8_t pct, bool bar_only) {
                                    g_ui.render_loading_progress(g_fpga, "LOADING GAME...", rom_title, pct, bar_only);
                                });
                                esp_err_t lerr = g_launcher->launch_rom(sys, full_path);
                                g_launcher->set_progress_callback(nullptr);
                                if (lerr == ESP_OK) {
                                    on_game_launched(cur);
                                    continue;
                                }
                                needs_redraw = true;
                            } else {
                                auto matches = g_cores.find_matching_cores(full_path);
                                if (matches.empty()) {
                                    g_ui.render_message(g_fpga, "NO SUPPORTED CORE FOUND", "Drop a core into /sdcard/cores/");
                                    vTaskDelay(pdMS_TO_TICKS(1600));
                                    needs_redraw = true;
                                } else {
                                    const gamebub::core::ExternalCoreInfo* chosen = nullptr;
                                    if (matches.size() == 1) {
                                        chosen = matches[0];
                                    } else {
                                        std::string pref_id = g_cores.get_folder_core(cur_dir);
                                        for (const auto* c : matches) {
                                            if (!pref_id.empty() && c->id == pref_id) { chosen = c; break; }
                                        }
                                    }
                                    if (chosen) {
                                        std::string rom_title = sel[0].display_name;
                                        g_ui.render_message(g_fpga, "LOADING GAME...", rom_title);
                                        g_scraper.disconnect_and_wait(1500);
                                        g_launcher->set_progress_callback([rom_title](uint8_t pct, bool bar_only) {
                                            g_ui.render_loading_progress(g_fpga, "LOADING GAME...", rom_title, pct, bar_only);
                                        });
                                        esp_err_t lerr = g_launcher->launch_external_core(*chosen, full_path);
                                        g_launcher->set_progress_callback(nullptr);
                                        if (lerr == ESP_OK) {
                                            on_game_launched(cur);
                                            continue;
                                        }
                                        needs_redraw = true;
                                    } else {
                                        cs_rom_path = full_path;
                                        cs_rom_name = sel[0].display_name;
                                        cs_matches  = std::move(matches);
                                        cs_sel      = 0;
                                        screen      = UiScreen::CoreSelect;
                                        needs_redraw = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (edge(cur.b, prev.b) && !dir_stack.empty()) {
                auto prev_dir = std::move(dir_stack.back());
                dir_stack.pop_back();
                cur_dir = std::move(prev_dir.path);
                g_index.open_directory(cur_dir);
                uint32_t new_total = g_index.count();
                cursor = (new_total > 0) ? std::min(prev_dir.cursor, new_total - 1) : 0;
                window_start = (new_total > 0) ? std::min(prev_dir.window_start, cursor) : 0;
                needs_redraw = true;
            }
            if (cursor < window_start) window_start = cursor;
            else if (cursor >= window_start + PAGE_SIZE) window_start = cursor - PAGE_SIZE + 1;
        }
        else if (screen == UiScreen::Settings) {
            using SI = gamebub::ui::SettingsItem;
            if (edge(cur.b, prev.b) || edge(cur.start, prev.start)) {
                screen = UiScreen::Browser;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                settings_row = (settings_row + 1) % kSettingsCount;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                settings_row = (settings_row + kSettingsCount - 1) % kSettingsCount;
                needs_redraw = true;
            } else {
                switch (static_cast<SI>(settings_row)) {
                    case SI::Volume:
                        if (edge(cur.right, prev.right)) adjust_volume(+16, needs_redraw);
                        else if (edge(cur.left, prev.left)) adjust_volume(-16, needs_redraw);
                        break;
                    case SI::Brightness:
                        if (edge(cur.right, prev.right)) {
                            g_screen_dimmed = false;
                            g_user_brightness = std::clamp(g_user_brightness + 0.10f, 0.10f, 1.0f);
                            g_backlight.set_brightness(g_user_brightness);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        } else if (edge(cur.left, prev.left)) {
                            g_screen_dimmed = false;
                            g_user_brightness = std::clamp(g_user_brightness - 0.10f, 0.10f, 1.0f);
                            g_backlight.set_brightness(g_user_brightness);
                            save_sys_settings(g_dac.get_volume(), g_user_brightness);
                            needs_redraw = true;
                        }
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
                    case SI::TimeZone:
                        if (edge(cur.a, prev.a)) {
                            g_tz_auto = !g_tz_auto;
                            save_tz_settings();
                            if (g_tz_auto) trigger_auto_tz_fetch();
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
                            g_ui.render_message(g_fpga, "SCANNING WI-FI...", "Please wait");
                            wifi_sel = 0;
                            if (g_wifi.scan_networks(wifi_nets) != ESP_OK || wifi_nets.empty()) {
                                wifi_status = "No networks found. Press START to rescan.";
                            }
                            screen = UiScreen::WifiScan;
                            needs_redraw = true;
                        }
                        break;
                    case SI::BootCart:
                        if (edge(cur.a, prev.a) && g_launcher) {
                            bool is_gb = (gpio_get_level(gamebub::rev4::PIN_CART_SWITCH) == 1);
                            g_scraper.disconnect_and_wait(1500);
                            g_ui.render_message(g_fpga, "BOOTING CARTRIDGE...",
                                                is_gb ? "Detected: GB / GBC Slot" : "Detected: GBA Slot");
                            if (g_launcher->launch_physical_cart(is_gb) == ESP_OK) {
                                on_game_launched(cur);
                                continue;
                            }
                            needs_redraw = true;
                        }
                        break;
                    case SI::BatchScrape:
                        if (edge(cur.a, prev.a)) {
                            if (!g_wifi.is_connected()) {
                                g_ui.render_message(g_fpga, "WI-FI NOT CONNECTED", "Connect to Wi-Fi first");
                                vTaskDelay(pdMS_TO_TICKS(1500));
                                needs_redraw = true;
                            } else if (g_index.count() == 0) {
                                g_ui.render_message(g_fpga, "FOLDER IS EMPTY", "Open a ROM folder first");
                                vTaskDelay(pdMS_TO_TICKS(1500));
                                needs_redraw = true;
                            } else {
                                batch_idx   = 0;
                                batch_total = g_index.count();
                                batch_found = 0;
                                g_batch_scraping.store(true);
                                g_wifi.set_power_save(false);
                                screen = UiScreen::BatchScrape;
                                needs_redraw = true;
                            }
                        }
                        break;
                    case SI::UsbMsc:
                        if (edge(cur.a, prev.a)) {
                            if (dock_snap.dock.docked) {
                                g_ui.render_message(g_fpga, "UNDOCK TO MOUNT USB SD", "Remove from Dock and connect to PC");
                                vTaskDelay(pdMS_TO_TICKS(1800));
                                needs_redraw = true;
                            } else {
                                g_ui.render_message(g_fpga, "MOUNTING USB SD...", "Please wait");
                                g_scraper.disconnect_and_wait();
                                if (g_sd.begin_usb_msc(g_usb) == ESP_OK) {
                                    screen = UiScreen::UsbMsc;
                                } else {
                                    g_ui.render_message(g_fpga, "USB MOUNT FAILED", "Check SD card and retry");
                                    vTaskDelay(pdMS_TO_TICKS(1500));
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
                            g_ui.render_message(g_fpga, "REBOOTING...", "Please wait");
                            clean_reboot(false);
                        }
                        break;
                    case SI::PowerOff:
                        if (edge(cur.a, prev.a)) {
                            g_ui.render_message(g_fpga, "POWERING OFF...", "Goodbye");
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
        else if (screen == UiScreen::DiagnosticsWarning) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                screen = UiScreen::Diagnostics;
                last_diag_us = 0;
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::FactoryResetChoice) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (edge(cur.down, prev.down)) {
                reset_choice = (reset_choice + 1) % 3;
                needs_redraw = true;
            } else if (edge(cur.up, prev.up)) {
                reset_choice = (reset_choice + 2) % 3;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                if (reset_choice == 2) {
                    screen = UiScreen::Settings;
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
                    g_ui.render_message(g_fpga, "FACTORY RESETTING...", "Erasing NVS settings...");
                    nvs_flash_erase();
                    if (reset_wipe_sd) {
                        g_ui.render_message(g_fpga, "WIPING SD CARD...", "Deleting files, please wait");
                        wipe_directory_contents("/sdcard");
                    }
                    g_ui.render_message(g_fpga, "FACTORY RESET DONE", "Rebooting...");
                    vTaskDelay(pdMS_TO_TICKS(800));
                    clean_reboot(false);
                }
            }
        }
        else if (screen == UiScreen::About) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::Settings;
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
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (now_us - last_diag_us >= 1'000'000) {
                last_diag_us = now_us;
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::CoreSelect) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::Browser;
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
                    g_cores.set_folder_core(cur_dir, chosen->id);
                }
                g_ui.render_message(g_fpga, "LOADING GAME...", cs_rom_name);
                g_scraper.disconnect_and_wait(1500);
                screen = UiScreen::Browser;
                g_launcher->set_progress_callback([title = cs_rom_name](uint8_t pct, bool bar_only) {
                    g_ui.render_loading_progress(g_fpga, "LOADING GAME...", title, pct, bar_only);
                });
                esp_err_t lerr = g_launcher->launch_external_core(*chosen, cs_rom_path);
                g_launcher->set_progress_callback(nullptr);
                if (lerr == ESP_OK) {
                    on_game_launched(cur);
                    continue;
                }
                needs_redraw = true;
            }
        }
        else if (screen == UiScreen::BatchScrape) {
            if (cur.b || !g_wifi.is_connected()) {
                const bool lost_wifi = !g_wifi.is_connected();
                g_batch_scraping.store(false);
                g_scraper.disconnect_now();
                g_wifi.set_power_save(true);
                if (lost_wifi) {
                    g_ui.render_message(g_fpga, "SCRAPE STOPPED", "Wi-Fi connection lost");
                    vTaskDelay(pdMS_TO_TICKS(1500));
                }
                screen = UiScreen::Settings;
                needs_redraw = true;
                prev = g_input.poll(g_fpga, &dock_snap);
                prev.b = true;
                continue;
            } else if (batch_idx >= batch_total) {
                g_batch_scraping.store(false);
                g_scraper.disconnect_now();
                g_wifi.set_power_save(true);
                char done_msg[48];
                std::snprintf(done_msg, sizeof(done_msg), "Cached %lu / %lu items",
                              static_cast<unsigned long>(batch_found),
                              static_cast<unsigned long>(batch_total));
                g_ui.render_message(g_fpga, "SCRAPE COMPLETE", done_msg);
                vTaskDelay(pdMS_TO_TICKS(1500));
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else {
                std::vector<gamebub::core::RomEntry> one;
                if (g_index.read_window(batch_idx, 1, one) == ESP_OK && !one.empty() && !(one[0].flags & 0x01)) {
                    auto sys = static_cast<gamebub::core::SystemType>(one[0].system);
                    if (gamebub::net::BoxArtScraper::is_supported(sys)) {
                        std::string stem = gamebub::net::BoxArtScraper::strip_extension(one[0].filename);
                        char hdr[48];
                        std::snprintf(hdr, sizeof(hdr), "SCRAPING %lu/%lu (Hold B:Cancel)",
                                      static_cast<unsigned long>(batch_idx + 1),
                                      static_cast<unsigned long>(batch_total));
                        g_ui.render_message(g_fpga, hdr, one[0].display_name);
                        if (g_scraper.scrape_sync(sys, stem.c_str())) {
                            ++batch_found;
                        }
                    }
                }
                ++batch_idx;
            }
        }
        else if (screen == UiScreen::UsbMsc) {
            if (edge(cur.b, prev.b)) {
                g_ui.render_message(g_fpga, "REMOUNTING SD...", "Stopping USB drive...");
                esp_err_t sd_err = g_sd.end_usb_msc(g_usb);
                if (sd_err == ESP_OK) {
                    g_ui.render_message(g_fpga, "REMOUNTING SD...", "Scanning cores...");
                    g_cores.scan("/sdcard/cores");
                    gamebub::core::RomIndex::set_extra_extensions(g_cores.known_extensions());
                    g_index.reload_hidden_list();
                    if (g_launcher) g_launcher->reload_overrides();
                    g_scraper.clear_attempted_cache();
                    if (!dir_exists(cur_dir.c_str())) {
                        dir_stack.clear();
                        cur_dir = dir_exists("/sdcard/roms") ? "/sdcard/roms" : "/sdcard";
                    }
                    g_ui.render_message(g_fpga, "REMOUNTING SD...", "Re-indexing ROMs...");
                    g_index.open_directory(cur_dir, true);
                } else {
                    g_ui.render_message(g_fpga, "SD REMOUNT FAILED", "Check SD card and retry");
                    vTaskDelay(pdMS_TO_TICKS(1500));
                }
                cursor = 0;
                window_start = 0;
                screen = UiScreen::Settings;
                needs_redraw = true;
                g_usb.get_snapshot(dock_snap);
                prev = g_input.poll(g_fpga, &dock_snap);
                prev.b = true;
                continue;
            }
        }
        else if (screen == UiScreen::WifiScan) {
            if (edge(cur.b, prev.b)) {
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (edge(cur.start, prev.start)) {
                g_ui.render_message(g_fpga, "SCANNING WI-FI...", "Please wait");
                wifi_sel = 0;
                if (g_wifi.scan_networks(wifi_nets) != ESP_OK || wifi_nets.empty()) {
                    wifi_status = "No networks found. Press START to rescan.";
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
                    osk_ssid = wifi_nets[wifi_sel].ssid;
                    osk_pass.clear();
                    if (!wifi_nets[wifi_sel].secured) {
                        g_wifi.connect_and_save(osk_ssid, "");
                        screen = UiScreen::Settings;
                    } else {
                        osk_row = 0;
                        osk_col = 0;
                        osk_shift = false;
                        screen = UiScreen::WifiOsk;
                    }
                    needs_redraw = true;
                }
            }
        }
        else if (screen == UiScreen::WifiOsk) {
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
            } else if (edge(cur.b, prev.b)) {
                if (!osk_pass.empty()) {
                    osk_pass.pop_back();
                    needs_redraw = true;
                } else {
                    screen = UiScreen::WifiScan;
                    needs_redraw = true;
                }
            } else if (edge(cur.start, prev.start)) {
                g_wifi.connect_and_save(osk_ssid, osk_pass);
                screen = UiScreen::Settings;
                needs_redraw = true;
            } else if (edge(cur.a, prev.a)) {
                if (osk_row < 4) {
                    const char** keys = osk_shift ? OSK_UPPER : OSK_LOWER;
                    if (osk_pass.size() < 63) osk_pass.push_back(keys[osk_row][osk_col]);
                    needs_redraw = true;
                } else {
                    if (osk_col == 0) {
                        osk_shift = !osk_shift;
                    } else if (osk_col == 1) {
                        if (!osk_pass.empty()) osk_pass.pop_back();
                    } else if (osk_col == 2) {
                        if (osk_pass.size() < 63) osk_pass.push_back(' ');
                    } else if (osk_col == 3) {
                        g_wifi.connect_and_save(osk_ssid, osk_pass);
                        screen = UiScreen::Settings;
                    }
                    needs_redraw = true;
                }
            }
        }

        bool wifi_now = g_wifi.is_connected();
        if (wifi_now != last_wifi) {
            last_wifi = wifi_now;
            if (wifi_now) trigger_auto_tz_fetch();
            needs_redraw = true;
        }
        if (g_tz_dirty.exchange(false) && g_tz_auto) {
            g_tz_offset_min = g_tz_detected_min.load();
            apply_timezone();
            save_tz_settings();
            needs_redraw = true;
        }
        poll_battery_if_due(last_batt_us, screen, needs_redraw);
        if (screen == UiScreen::Browser && (++clk_tick >= 30)) {
            clk_tick = 0;
            int cur_min = -1;
            format_clock_hhmm(cur_min);
            if (cur_min != last_clock_min) needs_redraw = true;
        }
        if (g_art_dirty.exchange(false) && screen == UiScreen::Browser) needs_redraw = true;

        if (had_activity) {
            last_input_us = esp_timer_get_time();
        }

        if (needs_redraw && !(g_launcher && g_launcher->is_running())) {
            needs_redraw = false;
            render_current_screen(wifi_now, true);
        }

        prev = cur;
        const bool idle = (screen == UiScreen::Browser || screen == UiScreen::Settings) &&
                          !g_osd_visible && !g_toast_visible &&
                          (esp_timer_get_time() - last_input_us > 5'000'000);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(idle ? 100 : 30));
    }
}

extern "C" void app_main(void) {
    // 0. Init NVS and check official v1.1.0 deep-sleep 1s power-on hold BEFORE powering hardware
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    uint8_t saved_vol = 180;
    float saved_bri = 0.75f;
    load_sys_settings(saved_vol, saved_bri);

    // If Power-On Hold is enabled and this was a cold power-on reset, puts SD to sleep and enters
    // deep sleep immediately; otherwise releases all deep-sleep GPIO pad holds.
    gamebub::hal::DeepSleep::confirm_power_on(g_power_on_hold);

    // Configure Power button (GPIO 8) as open-drain input/output, released HIGH
    gpio_config_t pwr_cfg{};
    pwr_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_BTN_POWER);
    pwr_cfg.mode         = GPIO_MODE_INPUT_OUTPUT_OD;
    pwr_cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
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

    // Configure shared active-low FPGA/MCU IRQ line (GPIO 6, falling-edge wakeup)
    gpio_config_t irq_cfg{};
    irq_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_IRQ);
    irq_cfg.mode         = GPIO_MODE_INPUT;
    irq_cfg.pull_up_en   = GPIO_PULLUP_DISABLE;
    irq_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    irq_cfg.intr_type    = GPIO_INTR_NEGEDGE;
    ESP_ERROR_CHECK(gpio_config(&irq_cfg));

    // Start Game Bub USB Dock + CDC ACM Console stack early so dock handshake & serial logs are live
    g_usb.init();

    ESP_LOGI(TAG, "Booting GEM OS v" GEM_OS_VERSION " (Rev 4, C++20 / ESP-IDF 6.1, SN=%s)",
             g_usb.serial_string());

    // 1. Mount internal stock 'system_data' FAT partition (/system) & SD card (/sdcard)
    gamebub::hal::SdCard::mount_system_data("/system");
    g_sd.mount("/sdcard");
    g_cores.scan("/sdcard/cores");
    gamebub::core::RomIndex::set_extra_extensions(g_cores.known_extensions());

    // 2. Power up FPGA FIRST (matches stock device/mod.rs init order)
    ESP_ERROR_CHECK(g_fpga.init());

    // 3. Init backlight PWM & ILI9806E LCD (after FPGA power rail is up)
    ESP_ERROR_CHECK(g_backlight.init());
    g_backlight.set_brightness(saved_bri);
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
        float bv = 0.0f;
        bool fg_chg = false;
        g_fuel_gauge.read_status(g_batt_pct, bv, fg_chg);
        g_batt_charging = gamebub::hal::UsbDock::is_battery_charging() ||
                          (gamebub::hal::UsbDock::is_vbus_present() && fg_chg);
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

    // 5. Load stock boot.bit.hs straight from /system (internal flash)
    static gamebub::core::CoreLauncher launcher(g_fpga, g_lcd, g_backlight);
    g_launcher = &launcher;
    g_launcher->set_dac(&g_dac);
    g_launcher->set_imu(&g_imu);
    g_launcher->set_dmg_palette(g_dmg_palette);
    g_launcher->set_color_profile(g_color_profile);
    g_launcher->set_gba_gbp(g_gba_gbp);
    g_launcher->load_boot_menu();

    // 6. Init direct GPIO buttons & internal-SRAM strip renderer
    ESP_ERROR_CHECK(g_input.init());
    g_input.set_swap_abxy(g_dock_swap_abxy);
    if (!g_ui.init()) ESP_LOGE(TAG, "Failed to allocate 11.5 KB DMA strip buffer!");

    // 7. Start Core 0 networking: Wi-Fi (NVS + fallback /sdcard/wifi.cfg) + Box Art Scraper
    g_wifi.init("/sdcard/wifi.cfg", [](time_t synced_ts) {
        g_sntp_pending_ts.store(static_cast<int64_t>(synced_ts));
        g_sntp_rtc_dirty.store(true);
    });
    g_scraper.start(
        [](const std::string& path, bool ok) {
            (void)path;
            if (ok) g_art_dirty.store(true);
        },
        [](bool active) {
            if (active) {
                g_wifi.set_power_save(false);
            } else if (!g_batch_scraping.load()) {
                g_wifi.set_power_save(true);
            }
        });

    // 8. Launch Core 1 real-time UI & game launcher task and wire USB/FPGA IRQ wakeups
    xTaskCreatePinnedToCore(&ui_task, "ui_task", 12 * 1024, nullptr, 5, &g_ui_task_hdl, 1);
    g_usb.set_notify_task(g_ui_task_hdl);
    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err == ESP_OK || isr_err == ESP_ERR_INVALID_STATE) {
        gpio_isr_handler_add(gamebub::rev4::PIN_IRQ, &fpga_irq_isr, nullptr);
    }
}
