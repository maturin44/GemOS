#pragma once

#include "core/core_registry.hpp"
#include "core/rom_index.hpp"
#include "core/rom_overrides.hpp"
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
    esp_err_t pause_game(bool darken_video = false);
    esp_err_t resume_game();
    esp_err_t restart_core();

    // Live in-game settings exposed via the Home menu overlay
    esp_err_t apply_color_profile_live(int profile_idx);
    esp_err_t apply_dmg_palette_live(int palette_idx);
    esp_err_t set_active_rtc_override(RtcOverride mode);
    void      reload_overrides() { overrides_.load(); }

    void set_imu(hal::ImuLsm6ds3trc* imu) { imu_ = imu; }
    void set_dmg_palette(int idx)   { dmg_palette_ = idx; }
    void set_color_profile(int idx) { color_profile_ = idx; }
    void set_progress_callback(LoadProgressCallback cb) { progress_cb_ = std::move(cb); }
    void poll_imu();

    bool is_running() const { return running_; }
    SystemType active_system() const { return active_sys_; }
    bool is_physical_cart() const { return active_is_physical_cart_; }
    bool has_save_file() const { return active_sav_size_ > 0 && !active_sav_path_.empty(); }
    bool supports_color_correction() const {
        return active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC || active_sys_ == SystemType::GBA;
    }
    bool supports_dmg_palette() const {
        return active_sys_ == SystemType::GB || (active_sys_ == SystemType::GBC && active_is_physical_cart_);
    }
    bool supports_rtc_override() const {
        return !active_is_physical_cart_ && !active_rom_path_.empty() &&
               (active_sys_ == SystemType::GBA || active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC);
    }
    int active_color_profile() const { return active_color_profile_; }
    int dmg_palette() const { return dmg_palette_; }
    RtcOverride active_rtc_override() const { return active_rtc_override_; }
    bool active_default_rtc() const { return active_default_rtc_; }
    bool active_has_rtc() const { return active_has_rtc_; }
    const std::string& active_rom_title() const { return active_rom_title_; }

private:
    hal::FpgaBus&     fpga_;
    hal::LcdIli9806e& lcd_;
    hal::Backlight&   bl_;

    RomOverrides  overrides_;
    bool          running_{false};
    bool          lcd_awake_{false};
    bool          backlight_deferred_{false};
    bool          drew_progress_{false};
    int64_t       lcd_wake_us_{0};
    SystemType    active_sys_{SystemType::Unknown};
    std::string   active_rom_path_;
    std::string   active_rom_title_;
    bool          active_is_physical_cart_{false};
    std::string   active_sav_path_;
    uint32_t      active_sav_size_{0};
    uint16_t      active_sav_file_id_{1};
    uint32_t      active_sav_addr_{0x4000'0000};
    hal::WordSize active_sav_word_size_{hal::WordSize::Bits16};
    uint32_t      active_sav_max_hz_{10'000'000};
    uint32_t      active_cart_cfg_base_{0};
    bool          active_has_rumble_{false};
    bool          active_default_rtc_{false};
    RtcOverride   active_rtc_override_{RtcOverride::Auto};
    bool          active_has_rtc_{false};
    bool          active_has_accel_{false};
    bool          active_has_gyro_{false};
    hal::ImuLsm6ds3trc*  imu_{nullptr};
    LoadProgressCallback progress_cb_;
    int           dmg_palette_{0};
    int           color_profile_{1};
    int           active_color_profile_{1};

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
    void      sync_hw_sysclk();
    esp_err_t verify_rom_in_sdram(const std::string& rom_path, uint32_t rom_size);
    esp_err_t write_dmg_palette(int palette_idx);
    esp_err_t write_color_correction(uint32_t base_addr, int profile_idx);
    void      write_gb_rtc_from_save_or_localtime();
    void      apply_active_cart_cfg_and_rtc(bool init_rtc);

    esp_err_t launch_gb(const std::string& rom_path, bool is_dmg);
    esp_err_t launch_gba(const std::string& rom_path);
    esp_err_t launch_nes(const std::string& rom_path);
    esp_err_t launch_snes(const std::string& rom_path);
};

} // namespace gamebub::core
