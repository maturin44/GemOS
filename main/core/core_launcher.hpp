#pragma once

#include "core/cheats.hpp"
#include "core/core_registry.hpp"
#include "core/rom_index.hpp"
#include "core/rom_overrides.hpp"
#include "hal/backlight.hpp"
#include "hal/dac.hpp"
#include "hal/fpga_bus.hpp"
#include "hal/imu.hpp"
#include "hal/lcd_ili9806e.hpp"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <esp_err.h>

namespace gamebub::core {

enum class DisplayMode : uint8_t {
    None = 0,
    Internal,
    External,
};

struct PhysicalCartProbeResult {
    bool                 valid{false};
    bool                 is_gb_slot{false};
    PhysicalCartInfo     cart{};
    GbPhysicalHookInfo   gb_hook{};
    std::vector<uint8_t> gb_cart_low; // 0x900 bytes when is_gb_slot && valid
};

// Launches GB/GBC/GBA/external cores on the FPGA, manages .sav load/persist,
// dock HDMI/built-in display switching, on-demand core file I/O, and boot.bit.hs.
class CoreLauncher {
public:
    using LoadProgressCallback = std::function<void(uint8_t pct, bool bar_only)>;

    CoreLauncher(hal::FpgaBus& fpga, hal::LcdIli9806e& lcd, hal::Backlight& bl);

    // Resolves /sdcard/system/<name> first, then internal flash /system/<name>
    static std::string resolve_system_file(const char* filename);

    // Programs boot.bit.hs (with LCD sleep/wake guard when on internal display)
    esp_err_t load_boot_menu();

    // Launches a GB/GBC or GBA ROM from SD card
    esp_err_t launch_rom(SystemType sys, const std::string& rom_path);
    esp_err_t launch_external_core(const ExternalCoreInfo& core, const std::string& rom_path);

    // Identifies a physical GB/GBC/GBA cartridge (header + full-ROM CRC32 + GB hook geometry) without booting it
    bool      probe_physical_cart(bool is_gb_cart, PhysicalCartProbeResult& out);
    esp_err_t launch_physical_cart(
        bool is_gb_cart,
        const PhysicalCartProbeResult* preprobed = nullptr,
        const std::function<std::vector<uint16_t>(const std::string&)>& session_lookup = {});

    // Halts active core, saves .sav & external settings back to SD card, and reloads boot.bit.hs
    esp_err_t exit_game();
    esp_err_t pause_game(bool darken_video = false);
    esp_err_t resume_game();
    esp_err_t restart_core();

    // Dock & Display mode management (TV HDMI vs Built-in LCD while docked)
    void        set_dac(hal::DacTlv320* dac) { dac_ = dac; }
    void        set_dock_state(bool docked, bool use_builtin_screen);
    DisplayMode display_mode() const { return display_mode_; }
    bool        is_external_display() const { return display_mode_ == DisplayMode::External; }
    bool        is_docked() const { return docked_; }

    // Active FPGA bitstream runtime info (read from INFO_FRAMEWORK_VER & INFO_INPUT_CAPS)
    uint32_t framework_version() const { return framework_ver_; }
    uint32_t input_caps() const { return input_caps_; }

    // Live in-game settings exposed via the Home menu overlay
    esp_err_t apply_color_profile_live(int profile_idx);
    esp_err_t apply_dmg_palette_live(int palette_idx);
    esp_err_t apply_gba_gbp_live(bool enabled);
    esp_err_t set_active_rtc_override(RtcOverride mode);
    void      reload_overrides() { overrides_.load(); }

    // External community core settings.json exposed live in the Home menu
    size_t      external_settings_count() const { return active_ext_settings_.size(); }
    std::string external_setting_label(size_t idx) const;
    std::string external_setting_value_label(size_t idx) const;
    bool        external_setting_is_action(size_t idx) const;
    esp_err_t   adjust_external_setting_live(size_t idx, int delta);

    void set_imu(hal::ImuLsm6ds3trc* imu) { imu_ = imu; }
    void set_dmg_palette(int idx)   { dmg_palette_ = idx; }
    void set_color_profile(int idx) { color_profile_ = idx; }
    void set_gba_gbp(bool en)       { gba_gbp_ = en; }
    void set_progress_callback(LoadProgressCallback cb) { progress_cb_ = std::move(cb); }
    void poll_imu();

    // Enable/disable FPGA CORE_VBLANK IRQ for real hardware FPS measurement in the minimal HUD
    void set_vblank_irq_enabled(bool enabled);
    // Read hardware FPGA bus stall % (x10, e.g. 12 => "1.2%") for GB/GBC/GBA, or -1 if unsupported
    int  read_core_stall_pct_x10();

    // Fast-path poll (checks PIN_IRQ GPIO first) for on-demand core file requests, button IRQ & VBlank IRQ
    void poll_core_requests(bool* out_button_activity = nullptr, uint32_t* out_vblank_count = nullptr);

    // Session cheats (unified pre-launch, in-game live download/toggle, and physical GB/GBC/GBA cart support)
    void                      set_pending_cheats(const std::string& rom_path, std::vector<uint16_t> indices);
    bool                      supports_cheats() const;
    bool                      physical_cart_hook_ready() const;
    bool                      active_snes_wram_direct() const;
    bool                      active_rom_writes_supported_live() const;
    bool                      has_cheats() const { return cheats_.has_cheats(); }
    const CheatEngine&        cheats() const { return cheats_; }
    const PhysicalCartInfo&   active_physical_cart() const { return active_phys_cart_; }
    const GbPhysicalHookInfo& active_gb_physical_hook() const { return active_gb_phys_hook_; }
    bool                      reload_cheats_live();
    bool                      toggle_cheat(size_t idx);
    void                      disable_all_cheats();
    void                      tick_live_cheats(int32_t merged_gba_keyinput = -1);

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
    bool supports_gba_gbp() const {
        return active_sys_ == SystemType::GBA;
    }
    bool supports_rtc_override() const {
        return !active_is_physical_cart_ && !active_rom_path_.empty() &&
               (active_sys_ == SystemType::GBA || active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC);
    }
    int active_color_profile() const { return active_color_profile_; }
    int dmg_palette() const { return dmg_palette_; }
    bool gba_gbp() const { return gba_gbp_; }
    RtcOverride active_rtc_override() const { return active_rtc_override_; }
    bool active_default_rtc() const { return active_default_rtc_; }
    bool active_has_rtc() const { return active_has_rtc_; }
    const std::string& active_rom_path() const { return active_rom_path_; }
    const std::string& active_rom_title() const { return active_rom_title_; }
    static void cleanup_ephemeral_cart_shadow();

private:
    struct OnDemandEntry {
        uint16_t    id{0};
        std::string path;
        bool        read_only{true};
        uint32_t    exact_size{0};
        uint32_t    max_size{0};
        uint32_t    max_transfer_khz{5000};
    };

    hal::FpgaBus&     fpga_;
    hal::LcdIli9806e& lcd_;
    hal::Backlight&   bl_;
    hal::DacTlv320*   dac_{nullptr};

    DisplayMode   display_mode_{DisplayMode::None};
    bool          docked_{false};
    bool          dock_use_builtin_screen_{false};
    uint32_t      framework_ver_{0};
    uint32_t      input_caps_{0};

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
    bool          active_gb_shadow_mode_{false};
    uint32_t      active_gb_shadow_hdr_crc_{0};
    uint32_t      active_gb_shadow_init_sram_crc_{0};
    uint32_t      active_gb_shadow_sram_size_{0};
    PhysicalCartInfo     active_phys_cart_{};
    GbPhysicalHookInfo   active_gb_phys_hook_{};
    std::vector<uint8_t> active_gb_phys_low_;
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
    bool          gba_gbp_{true};

    // Active ROM SDRAM geometry, VBlank IRQ telemetry, FPGA stall delta, and session cheats
    uint32_t      active_rom_sdram_base_{0x3000'0000};
    uint32_t      active_rom_size_{0};
    bool          vblank_irq_enabled_{false};
    uint32_t      prev_stat_stalls_{0};
    uint32_t      prev_stat_cycles_{0};
    bool          has_prev_stats_{false};
    CheatEngine           cheats_;
    std::string           pending_cheat_rom_;
    std::vector<uint16_t> pending_cheat_indices_;
    void                  apply_pending_cheats_before_start(const std::string& rom_path);
    void                  prepare_stream_rom_cheats(SystemType eff_sys,
                                                    const std::string& rom_path,
                                                    uint32_t rom_sdram_base,
                                                    uint32_t rom_size,
                                                    uint32_t sav_size,
                                                    bool snes_wram_direct,
                                                    std::vector<std::pair<uint32_t, uint8_t>>& out_overrides);

    // External community core active settings & on-demand file I/O state
    std::string                                active_ext_core_id_;
    std::vector<CoreSettingSpec>               active_ext_settings_;
    std::vector<std::pair<uint16_t, uint32_t>> active_ext_setting_vals_;
    std::vector<OnDemandEntry>                 on_demand_files_;
    int                                        open_od_fd_{-1};
    uint16_t                                   open_od_id_{0xFFFFu};

    esp_err_t reprogram_with_lcd_guard(const std::string& bit_path, uint32_t sysclk_hz,
                                       bool defer_backlight = false);
    void      apply_dock_fpga_reg();
    void      ensure_lcd_backlight_ready();
    void      clear_overlay_fast();
    void      close_on_demand_file();
    int       ensure_on_demand_open(uint16_t file_id, const OnDemandEntry*& out_entry, uint32_t& out_err_status);
    void      handle_single_core_request();
    void      send_external_setting(const CoreSettingSpec& spec, uint32_t val);

    esp_err_t run_cmd(std::span<const uint32_t> req, std::span<uint32_t> resp = {}, uint32_t timeout_ms = 100);
    esp_err_t poll_status(uint32_t expected, uint32_t timeout_ms = 200);
    esp_err_t start_core_execution(uint32_t setup_timeout_ms = 500, bool already_running = false);
    esp_err_t load_file_to_fpga(uint16_t file_id, const std::string& path,
                                uint32_t addr, uint32_t max_hz, hal::WordSize ws,
                                uint32_t* out_size = nullptr,
                                void (*chunk_cb)(void*, const uint8_t*, size_t) = nullptr,
                                void* cb_ctx = nullptr,
                                uint32_t max_bytes = 0,
                                bool show_progress = false,
                                const std::vector<std::pair<uint32_t, uint8_t>>* rom_overrides = nullptr);
    esp_err_t clear_file_slot(uint16_t file_id, uint32_t addr, uint32_t len,
                              uint32_t max_hz, hal::WordSize ws);
    void      sync_hw_sysclk_and_runtime_info();
    esp_err_t verify_rom_in_sdram(const std::string& rom_path, uint32_t rom_size);
    bool      read_physical_gb_cart(PhysicalCartInfo& out_cart, uint8_t out_low[0x900]);
    bool      dump_physical_gb_cart_rom(const std::string& dst_path, uint32_t expected_crc32,
                                        uint32_t& out_rom_size, uint32_t& out_sram_size);
    bool      read_physical_gb_cart_sram(const std::string& dst_path, uint32_t expected_sram_size,
                                         uint32_t& out_sram_crc);
    bool      write_physical_gb_cart_sram(const std::string& src_path, uint32_t expected_hdr_crc,
                                          uint32_t expected_sram_size);
    bool      read_physical_gba_cart(uint8_t out_hdr[192], PhysicalCartInfo& out_cart);
    bool      boot_physical_gb_with_bios_hook(const uint8_t cart_low[0x900], bool is_cgb);
    esp_err_t write_dmg_palette(int palette_idx);
    esp_err_t write_color_correction(uint32_t base_addr, int profile_idx);
    void      write_gb_rtc_from_save_or_localtime();
    void      write_gba_rtc_from_save_or_localtime();
    void      apply_active_cart_cfg_and_rtc(bool init_rtc);

    esp_err_t launch_gb(const std::string& rom_path, bool is_dmg);
    esp_err_t launch_gba(const std::string& rom_path);
    esp_err_t launch_nes(const std::string& rom_path);
    esp_err_t launch_snes(const std::string& rom_path);
};

} // namespace gamebub::core
