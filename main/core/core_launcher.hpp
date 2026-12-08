#pragma once

#include "core/core_registry.hpp"
#include "core/rom_index.hpp"
#include "hal/backlight.hpp"
#include "hal/fpga_bus.hpp"
#include "hal/imu.hpp"
#include "hal/lcd_ili9806e.hpp"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <esp_err.h>

namespace gamebub::core {

// Launches GB/GBC/GBA ROMs on the FPGA, manages .sav load/persist, and returns to boot.bit.hs.
class CoreLauncher {
public:
    using LoadProgressCallback = std::function<void(uint8_t pct, bool bar_only)>;

    CoreLauncher(hal::FpgaBus& fpga, hal::LcdIli9806e& lcd, hal::Backlight& bl);

    // Resolves /sdcard/system/<name> first, then internal flash /system/<name>
    static std::string resolve_system_file(const char* filename);

    // Programs boot.bit.hs (with LCD sleep/wake guard)
    esp_err_t load_boot_menu();

    // Launches a GB/GBC or GBA ROM from SD card
    esp_err_t launch_rom(SystemType sys, const std::string& rom_path);
    esp_err_t launch_external_core(const ExternalCoreInfo& core, const std::string& rom_path);
    esp_err_t launch_physical_cart(bool is_gb_cart);

    // Halts active core, saves .sav back to SD card, and reloads boot.bit.hs
    esp_err_t exit_game();
    esp_err_t pause_game();
    esp_err_t resume_game();

    void set_imu(hal::ImuLsm6ds3trc* imu) { imu_ = imu; }
    void set_dmg_palette(int idx)   { dmg_palette_ = idx; }
    void set_color_profile(int idx) { color_profile_ = idx; }
    void set_progress_callback(LoadProgressCallback cb) { progress_cb_ = std::move(cb); }
    void poll_imu();
    bool is_running() const { return running_; }

private:
    hal::FpgaBus&     fpga_;
    hal::LcdIli9806e& lcd_;
    hal::Backlight&   bl_;

    bool        running_{false};
    bool        lcd_awake_{false};
    bool        backlight_deferred_{false};
    bool        drew_progress_{false};
    int64_t     lcd_wake_us_{0};
    SystemType  active_sys_{SystemType::Unknown};
    std::string   active_sav_path_;
    uint32_t      active_sav_size_{0};
    uint16_t      active_sav_file_id_{1};
    uint32_t      active_sav_addr_{0x4000'0000};
    hal::WordSize active_sav_word_size_{hal::WordSize::Bits16};
    uint32_t      active_sav_max_hz_{10'000'000};
    bool          active_has_rtc_{false};
    bool          active_has_accel_{false};
    bool          active_has_gyro_{false};
    hal::ImuLsm6ds3trc*  imu_{nullptr};
    LoadProgressCallback progress_cb_;
    int           dmg_palette_{0};
    int           color_profile_{1};

    esp_err_t reprogram_with_lcd_guard(const std::string& bit_path, uint32_t sysclk_hz,
                                       bool defer_backlight = false);
    void ensure_lcd_backlight_ready();
    void clear_overlay_fast();
    esp_err_t run_cmd(std::span<const uint32_t> req, std::span<uint32_t> resp = {}, uint32_t timeout_ms = 100);
    esp_err_t poll_status(uint32_t expected, uint32_t timeout_ms = 200);
    esp_err_t start_core_execution(uint32_t setup_timeout_ms = 500);
    esp_err_t load_file_to_fpga(uint16_t file_id, const std::string& path,
                                uint32_t addr, uint32_t max_hz, hal::WordSize ws,
                                uint32_t* out_size = nullptr,
                                void (*chunk_cb)(void*, const uint8_t*, size_t) = nullptr,
                                void* cb_ctx = nullptr,
                                uint32_t max_bytes = 0,
                                bool show_progress = false);
    esp_err_t clear_file_slot(uint16_t file_id, uint32_t addr, uint32_t len,
                              uint32_t max_hz, hal::WordSize ws);
    esp_err_t write_dmg_palette(int palette_idx);
    esp_err_t write_color_correction(uint32_t base_addr, int profile_idx);

    esp_err_t launch_gb(const std::string& rom_path, bool is_dmg);
    esp_err_t launch_gba(const std::string& rom_path);
    esp_err_t launch_nes(const std::string& rom_path);
    esp_err_t launch_snes(const std::string& rom_path);
};

} // namespace gamebub::core
