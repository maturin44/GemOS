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
#include "hal/lk_cart_client.hpp"

#include <algorithm>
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

enum class CartSyncStatus : uint8_t {
    None = 0,
    Unchanged,
    Skipped,
    Synced,
    Failed,
};

struct PhysicalCartProbeResult {
    bool                  valid{false};
    bool                  is_gb_slot{false};
    bool                  shadow_ready{false};
    bool                  shadow_supported{false};
    PhysicalCartInfo      cart{};
    hal::GbCartHeaderInfo gb_hdr{};
    std::string           shadow_rom_path;
    std::string           shadow_error;
};

// Launches GB/GBC/GBA/external cores on the FPGA, manages .sav load/persist,
// dock HDMI/built-in display switching, on-demand core file I/O, and boot.bit.hs.
class CoreLauncher {
public:
    using LoadProgressCallback = std::function<void(uint8_t pct, bool bar_only)>;

    CoreLauncher(hal::FpgaBus& fpga, hal::LcdIli9806e& lcd, hal::Backlight& bl);
    ~CoreLauncher();

    // Resolves /sdcard/system/<name> first, then internal flash /system/<name>
    static std::string resolve_system_file(const char* filename);

    // Programs unified boot.bit.hs (with CRT1+PCM1 audio; falls back to embedded boot_crt.bit.hs if needed)
    void      set_use_crt_boot(bool enable) { use_crt_boot_ = enable; }
    bool      use_crt_boot() const { return use_crt_boot_; }
    bool      is_crt_boot_active() const { return crt_boot_active_; }
    bool      is_pcm_boot_active() const { return pcm_boot_active_; }
    uint32_t  crt_boot_generation() const { return crt_boot_gen_; }
    esp_err_t load_boot_menu();

    // Launches a GB/GBC or GBA ROM from SD card
    esp_err_t launch_rom(SystemType sys, const std::string& rom_path);
    esp_err_t launch_external_core(const ExternalCoreInfo& core, const std::string& rom_path);
    esp_err_t launch_external_core(const ExternalCoreInfo& core,
                                   const std::vector<std::string>& selected_files,
                                   const std::string& display_title = {});
    const std::string& last_launch_error() const { return last_launch_error_; }

    // Physical cartridge identification probe (GB/GBC via LK header+CRC32, GBA via ARM7TDMI probe)
    // and stock-faithful direct hardware boot (zero pre-boot probe when preprobed == nullptr).
    bool      probe_physical_cart(bool is_gb_cart, PhysicalCartProbeResult& out);
    esp_err_t launch_physical_cart(
        bool is_gb_cart,
        const PhysicalCartProbeResult* preprobed = nullptr,
        const std::function<std::vector<uint16_t>(const std::string&)>& session_lookup = {},
        bool compute_ra_hash = false);

    // Opt-in GB/GBC Cartridge Cheat Mode via official Lesserkuma fw_cart_backup.bin:
    // dumps ROM to an ephemeral SD temp file + computes full CRC32, syncs SRAM before launch,
    // runs with full SD-ROM cheat engine, and atomically writes & verifies changed SRAM on exit.
    bool      prepare_gb_cart_cheat_mode(PhysicalCartProbeResult& out);
    esp_err_t launch_gb_cart_cheat_mode(
        const PhysicalCartProbeResult& prepared,
        const std::function<std::vector<uint16_t>(const std::string&)>& session_lookup = {});
    bool               retry_shadow_save_sync(std::string& out_err);
    void               clear_pending_shadow_sync();
    CartSyncStatus     last_cart_sync_status() const { return last_cart_sync_status_; }
    const std::string& last_cart_sync_error() const { return last_cart_sync_error_; }
    const std::string& last_cart_backup_path() const { return pending_sync_sav_path_; }

    // True while a GB/GBC core is still within its initial boot BIOS animation window (< 3.5 s unpaused)
    bool is_gb_in_bios_window() const;

    // Halts active core, optionally saves .sav / syncs physical GB cart SRAM, and reloads boot.bit.hs
    esp_err_t exit_game(bool sync_gb_cart = true,
                        bool skip_save_read = false,
                        const std::function<void(const char* title, const char* subtitle)>& status_cb = {},
                        bool reload_boot_menu = true);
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
    esp_err_t apply_gb_cart_dmg_mode_live(bool dmg);
    esp_err_t apply_gba_gbp_live(bool enabled);

    // [GHogan42] Display tuning:
    // - White-Point Fix (0:None, 1:D75, 2:Custom 1, 3:Custom 2, 4:D65): composes directly into
    //   the GB/GBC/GBA ColorCorrection 3x3 matrix on stock/RA-taps bitstreams (LCD only, neutral on HDMI),
    //   and automatically defers to the hardware WhitePointFix register when a patched bitstream is loaded.
    // - Pixel FX: requires a core bitstream built with fpga/ghogan42_display/ (auto-detected via 0x1020).
    void set_gh_color_fix(int mode)    { gh_color_fix_ = std::clamp(mode, 0, 4); }
    void set_gh_pixel_fx_gb(int mode)  { gh_fx_gb_  = std::clamp(mode, 0, 6); }
    void set_gh_pixel_fx_gba(int mode) { gh_fx_gba_ = std::clamp(mode, 0, 5); }
    int  gh_color_fix() const          { return gh_color_fix_; }
    int  gh_pixel_fx_gb() const        { return gh_fx_gb_; }
    int  gh_pixel_fx_gba() const       { return gh_fx_gba_; }
    // -1 = not probed yet (no core started since boot), 0 = stock bitstream, 1 = patched bitstream.
    int  gh_display_support() const    { return gh_fpga_support_; }
    // True when the running core is a GB/GBC/GBA core on a patched bitstream (pixel effects usable).
    bool supports_gh_pixel_fx() const {
        return running_ && gh_fpga_support_ == 1 &&
               (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC || active_sys_ == SystemType::GBA);
    }
    // Works live on ALL GB/GBC/GBA cores (via ColorCorrection matrix LUT) and on any patched FPGA core.
    bool supports_gh_color_fix() const {
        if (!running_) return false;
        if (gh_fpga_support_ == 1) return true;
        return active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC || active_sys_ == SystemType::GBA;
    }
    // Probes for the patched registers (write/read-back) and applies current color fix / pixel FX.
    esp_err_t apply_gh_display();
    esp_err_t set_active_rtc_override(RtcOverride mode);
    void      reload_overrides() { overrides_.load(); }

    // External community core settings.json exposed live in the Home menu
    const std::string& active_external_core_id() const { return active_ext_core_id_; }
    const std::string& active_external_core_dir() const { return active_ext_dir_; }
    const std::string& active_external_core_version() const { return active_ext_core_ver_; }
    std::string        active_ra_rom_path() const;
    std::string        active_ra_rom_hash() const;
    std::string        active_ra_rom_hash_fallback() const;
    bool               ra_read_bus(uint32_t addr, uint8_t* out, size_t len);
    void               ra_pulse_haptic(uint32_t haptic_reg_addr);
    size_t             external_settings_count() const { return active_ext_settings_.size(); }
    std::string        external_setting_label(size_t idx) const;
    std::string        external_setting_value_label(size_t idx) const;
    bool               external_setting_is_action(size_t idx) const;
    bool               external_setting_save_after(size_t idx) const;
    bool               external_setting_resume_after(size_t idx) const;
    bool               external_setting_has_result(size_t idx) const;
    std::string        poll_external_action_result(size_t idx);
    esp_err_t          adjust_external_setting_live(size_t idx, int delta);
    bool               has_save_on_pause_slots() const;
    bool               persist_pause_saves(std::string* out_summary = nullptr);

    // Multi-disc external cores (files.json "disc"): swap the disc while the game is paused.
    bool                     supports_disc_change() const {
        return running_ && active_disc_idx_ >= 0 && !active_disc_path_.empty();
    }
    const std::string&       active_disc_path() const { return active_disc_path_; }
    std::vector<std::string> list_disc_candidates() const;   // sibling discs of the same game
    esp_err_t                change_disc(const std::string& new_path, std::string& out_msg);

    void set_imu(hal::ImuLsm6ds3trc* imu) { imu_ = imu; }
    void set_dmg_palette(int idx)      { dmg_palette_ = idx; }
    void set_gb_cart_dmg_mode(bool en) { gb_cart_dmg_mode_ = en; }
    void set_color_profile(int idx)    { color_profile_ = idx; }
    void set_gba_gbp(bool en)          { gba_gbp_ = en; }
    void set_progress_callback(LoadProgressCallback cb) { progress_cb_ = std::move(cb); }
    void poll_imu();
    bool has_active_imu() const { return running_ && imu_ && imu_->is_ready() && (active_has_accel_ || active_has_gyro_); }

    // Enable/disable FPGA CORE_VBLANK IRQ for real hardware FPS measurement in the minimal HUD
    void set_vblank_irq_enabled(bool enabled);
    // Read hardware FPGA bus stall % (x10, e.g. 12 => "1.2%") for GB/GBC/GBA, or -1 if unsupported
    int  read_core_stall_pct_x10();

    // Fast-path poll (checks PIN_IRQ GPIO first) for on-demand core file requests, button IRQ & VBlank IRQ.
    // Returns true if a CORE_REQUEST was serviced and PIN_IRQ remains asserted (more requests ready).
    bool poll_core_requests(bool* out_button_activity = nullptr, uint32_t* out_vblank_count = nullptr);
    bool has_on_demand_files() const { return !on_demand_files_.empty(); }

    // Session cheats (SD ROMs + native physical GBA EWRAM/BIOS cheats; physical GB/GBC runs pure stock hardware)
    void                    set_pending_cheats(const std::string& rom_path, std::vector<uint16_t> indices);
    bool                    supports_cheats() const;
    bool                    active_snes_wram_direct() const;
    bool                    active_rom_writes_supported_live() const;
    bool                    has_cheats() const { return cheats_.has_cheats(); }
    bool                    has_cheats_available() const { return cheats_.has_cheats(); }
    size_t                  cheats_supported_count() const { return cheats_.supported_count(); }
    const CheatEngine&      cheats() const { return cheats_; }
    const PhysicalCartInfo& active_physical_cart() const { return active_phys_cart_; }
    bool                    ensure_cheats_loaded();
    void                    compact_cheats();
    bool                    toggle_cheat(size_t idx);
    void                    disable_all_cheats();
    void                    tick_live_cheats(int32_t merged_gba_keyinput = -1);

    bool is_running() const { return running_; }
    SystemType active_system() const { return active_sys_; }
    bool is_physical_cart() const { return active_is_physical_cart_; }
    bool is_gb_cart_shadow() const { return active_gb_cart_shadow_; }
    bool has_save_file() const {
        if (active_sav_size_ > 0 && !active_sav_path_.empty()) return true;
        if (!active_ext_writable_slots_.empty()) return true;
        for (const auto& f : on_demand_files_) {
            if (!f.read_only) return true;
        }
        return false;
    }
    bool supports_color_correction() const {
        return active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC || active_sys_ == SystemType::GBA;
    }
    bool supports_dmg_palette() const {
        return active_sys_ == SystemType::GB;
    }
    bool supports_gb_cart_dmg_mode() const {
        return running_ && active_is_physical_cart_ &&
               (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC);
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
    bool gb_cart_dmg_mode() const { return gb_cart_dmg_mode_; }
    bool gba_gbp() const { return gba_gbp_; }
    RtcOverride active_rtc_override() const { return active_rtc_override_; }
    bool active_default_rtc() const { return active_default_rtc_; }
    bool active_has_rtc() const { return active_has_rtc_; }
    const std::string& active_rom_path() const { return active_rom_path_; }
    const std::string& active_rom_title() const { return active_rom_title_; }
    static void cleanup_ephemeral_cart_shadow();
    // Release transient DMA buffers and disabled cheat catalog entries when another
    // subsystem needs contiguous SRAM; both reload lazily on demand.
    void release_transient_ram(bool allow_compact_cheats = true) {
        free_od_dma_buf();
        if (allow_compact_cheats) {
            compact_cheats();
        }
    }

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
    bool          active_gb_cart_shadow_{false};
    PhysicalCartInfo active_phys_cart_{};
    hal::GbCartHeaderInfo shadow_gb_hdr_{};
    uint32_t      shadow_pre_sav_crc32_{0};
    std::string   shadow_backup_sav_path_;
    CartSyncStatus last_cart_sync_status_{CartSyncStatus::None};
    std::string   last_cart_sync_error_;
    bool          pending_sync_valid_{false};
    hal::GbCartHeaderInfo pending_sync_hdr_{};
    std::string   pending_sync_sav_path_;
    uint32_t      pending_sync_crc32_{0};
    int64_t       gb_unpaused_run_us_{0};
    int64_t       gb_run_segment_start_us_{0};
    std::string   active_sav_path_;
    uint32_t      active_sav_size_{0};
    uint16_t      active_sav_file_id_{1};
    uint32_t      active_sav_addr_{0x4000'0000};
    hal::WordSize active_sav_word_size_{hal::WordSize::Bits16};
    uint32_t      active_sav_max_hz_{10'000'000};
    uint32_t      ra_read_hz_{10'000'000};
    bool          ra_underflow_cleared_{false};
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
    bool          gb_cart_dmg_mode_{false}; // false = GBC/Auto (stock default), true = DMG
    int           color_profile_{1};
    int           active_color_profile_{1};
    bool          gba_gbp_{true};
    int           gh_color_fix_{0};
    int           gh_fx_gb_{0};
    int           gh_fx_gba_{0};
    int           gh_fpga_support_{-1};

    // Active ROM SDRAM geometry, VBlank IRQ telemetry, FPGA stall delta, and session cheats
    uint32_t      active_rom_sdram_base_{0x3000'0000};
    uint32_t      active_rom_size_{0};
    bool          vblank_irq_enabled_{false};
    uint32_t      prev_stat_stalls_{0};
    uint32_t      prev_stat_cycles_{0};
    bool          has_prev_stats_{false};
    CheatEngine           cheats_;
    void                  clear_cheats_state() { cheats_.clear(); }
    std::string           pending_cheat_rom_;
    std::vector<uint16_t> pending_cheat_indices_;
    void                  apply_pending_cheats_before_start(const std::string& rom_path);
    // Builds the persistent SD cheat catalog (cold path of CheatEngine::load_for_rom) BEFORE the core bitstream
    // and ROM are loaded, while internal RAM is still at its most contiguous. The later load_for_rom() call then
    // only has to read the small cache. No-op when no .cht exists or the cache is already valid.
    void                  prewarm_cheat_catalog(SystemType sys, const std::string& rom_path, uint32_t sav_size,
                                                bool is_cgb, const GbaBiosHookInfo* gba_bios,
                                                bool snes_wram_direct, const std::string* explicit_cht = nullptr);
    void                  prepare_stream_rom_cheats(SystemType eff_sys,
                                                    const std::string& rom_path,
                                                    uint32_t rom_sdram_base,
                                                    uint32_t rom_size,
                                                    uint32_t sav_size,
                                                    bool snes_wram_direct,
                                                    std::vector<std::pair<uint32_t, uint8_t>>& out_overrides);

    // External community core active settings, writable slots & on-demand file I/O state
    struct WritableSlot {
        uint16_t      id{0};
        std::string   label;
        std::string   path;
        uint32_t      address{0};
        uint32_t      max_size{0};
        hal::WordSize word_size{hal::WordSize::Bits32};
        uint32_t      max_hz{10'000'000};
        bool          save_on_pause{false};
        bool          per_disc{false};   // named after the disc (e.g. save states) -> swapped on Change Disc
        size_t        slot_idx{0};       // index into active_ext_files_
    };
    std::string                                   last_launch_error_;
    std::string                                   active_ext_core_id_;
    std::string                                   active_ext_core_ver_;
    std::vector<CoreSettingSpec>                  active_ext_settings_;
    std::vector<std::pair<uint16_t, uint32_t>>    active_ext_setting_vals_;
    std::vector<std::pair<uint16_t, std::string>> active_ext_file_paths_;
    std::vector<WritableSlot>                     active_ext_writable_slots_;
    std::vector<CoreFileSlot>                     active_ext_files_;
    std::string                                   active_ext_dir_;
    int                                           active_disc_idx_{-1};
    std::string                                   active_disc_path_;
    struct OnDemandHandle;
    static constexpr size_t                       MAX_OPEN_OD = 4;
    std::vector<OnDemandEntry>                    on_demand_files_;
    OnDemandHandle*                               od_handles_[MAX_OPEN_OD]{};
    uint32_t                                      od_lru_seq_{0};
    uint8_t*                                      od_dma_buf_{nullptr};
    size_t                                        od_dma_buf_sz_{0};
    bool                                          active_cart_powered_{false};
    bool                                          use_crt_boot_{false};
    bool                                          crt_boot_active_{false};
    bool                                          pcm_boot_active_{false};
    uint32_t                                      crt_boot_gen_{0};

    esp_err_t reprogram_with_lcd_guard_impl(const std::function<esp_err_t()>& prog_fn,
                                            bool is_boot_core, uint32_t sysclk_hz,
                                            bool defer_backlight = false);
    esp_err_t reprogram_with_lcd_guard(const std::string& bit_path, uint32_t sysclk_hz,
                                       bool defer_backlight = false);
    esp_err_t reprogram_with_lcd_guard_mem(const uint8_t* data, size_t size, bool is_hs,
                                           const char* label, bool is_boot_core,
                                           uint32_t sysclk_hz, bool defer_backlight = false);
    void      apply_dock_fpga_reg();
    void      ensure_lcd_backlight_ready();
    void      clear_overlay_fast();
    void      sync_on_demand_file();
    void      close_on_demand_handle(OnDemandHandle*& slot_ptr);
    void      close_on_demand_file();
    bool      ensure_od_dma_buf();
    void      free_od_dma_buf();
    OnDemandHandle* ensure_on_demand_open(uint16_t file_id, const OnDemandEntry*& out_entry, uint32_t& out_err_status);
    void      handle_single_core_request();
    void      send_external_setting(const CoreSettingSpec& spec, uint32_t val);
    bool      persist_external_writable_slots(
                  bool only_save_on_pause,
                  const std::function<void(const char* title, const char* subtitle)>& status_cb,
                  std::vector<std::string>* out_saved_labels = nullptr,
                  bool only_per_disc = false);

    esp_err_t run_cmd(std::span<const uint32_t> req, std::span<uint32_t> resp = {}, uint32_t timeout_ms = 100);
    esp_err_t poll_status(uint32_t expected, uint32_t timeout_ms = 200, bool service_core_requests = false);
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
    enum class GbaCartScanMode : uint8_t {
        HeaderOnly    = 0,
        FullCrcAndMd5 = 1,
        FastMd5Only   = 2,
    };
    bool      read_physical_gba_cart(uint8_t out_hdr[192], PhysicalCartInfo& out_cart, GbaCartScanMode mode);
    esp_err_t write_dmg_palette(int palette_idx);
    esp_err_t write_color_correction(uint32_t base_addr, int profile_idx);
    void      write_gb_rtc_from_save_or_localtime();
    void      write_gba_rtc_from_save_or_localtime();
    void      apply_active_cart_cfg_and_rtc(bool init_rtc);

    esp_err_t launch_gb(const std::string& rom_path,
                        bool is_dmg,
                        const std::string* explicit_cht_path = nullptr,
                        const std::string& cheat_key = {});
    esp_err_t launch_gba(const std::string& rom_path);
    esp_err_t launch_nes(const std::string& rom_path);
    esp_err_t launch_snes(const std::string& rom_path);
};

} // namespace gamebub::core
