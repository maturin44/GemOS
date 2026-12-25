#pragma once

#include "core/rom_index.hpp"
#include "hal/fpga_bus.hpp"
#include "hal/perf_osd.hpp"
#include "net/ra_client.hpp"
#include "net/wifi_mgr.hpp"
#include "ui/i18n.hpp"
#include "ui/ui_theme.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace gamebub::ui {

enum class SettingsCategory : int {
    DisplayAudio = 0,
    Emulation,
    DockInput,
    NetworkStorage,
    System,
    Count
};

enum class SettingsItem : int {
    Volume = 0,
    Brightness,
    AutoDim,
    PerfHudConfig,
    HomeStyle,
    UiTheme,
    PipBoyOptions,
    TimeZone,
    DmgPalette,
    ColorProfile,
    GbaGbp,
    DockScreen,
    DockSwapAbxy,
    PowerOnHold,
    WifiRadio,
    WifiScan,
    RetroAchievements,
    FileManager,
    LaunchCore,
    BootCart,
    CartOptions,
    FlashGbx,
    BatchScrape,
    UsbMsc,
    Diagnostics,
    Reboot,
    PowerOff,
    About,
    FactoryReset,
    Language,
    GhDisplay,     // FX / White Balance submenu (Emulation & Cores)
    BootScreen,    // Custom & built-in boot screen picker (Display & Audio)
    AutoBootCart,  // Auto-boot physical cartridge on power-on (Emulation & Cores)
    Count
};

struct RaSettingsView {
    bool                 enabled{false};
    bool                 signed_in{false};
    bool                 signing_in{false};
    std::string          username;
    uint32_t             softcore_points{0};
    std::string          status_line;
    size_t               pending_sync_count{0};
    net::RaToastPosition toast_pos{net::RaToastPosition::Top};
    bool                 progress_hud{true};
    bool                 unlock_haptic{true};
};

struct SettingsViewState {
    uint8_t     volume{179};
    float       brightness{0.75f};
    std::string auto_dim_label;
    std::string tz_label;
    std::string dmg_pal_label;
    std::string color_prof_label;
    bool        gba_gbp{true};
    bool        auto_boot_cart{false};
    bool        dock_use_builtin{false};
    bool        dock_swap_abxy{false};
    bool        power_on_hold{false};
    bool        usb_jtag_mode{false};
    bool        ui_classic{false};
    bool        ui_minimal{false};
    UiTheme     ui_theme{UiTheme::Synthwave};
    std::string pipboy_opts_summary;
    std::string boot_screen_name;
    bool        perf_osd_enabled{false};
    std::string perf_osd_summary;
    bool           docked{false};
    std::string    dock_fw;
    uint32_t       dock_serial{0};
    uint32_t       dock_gamepads{0};
    net::WifiState wifi_state{net::WifiState::Off};
    bool           wifi_parked{false};
    std::string    ssid;
    std::string    ip;
    bool           ra_enabled{false};
    std::string    ra_summary;
};

// [GHogan42] Display Tuning screen: pre-formatted labels so the renderer stays dumb.
struct GhDisplayView {
    std::string temp_label;
    std::string fix_label;
    std::string fx_gb_label;
    std::string fx_gba_label;
    int         fpga_support{-1}; // -1 unknown (no core started yet), 0 stock bitstream, 1 patched bitstream
};

struct HomeViewState {
    std::string    clock_str;
    int            batt_pct{-1};
    bool           batt_charging{false};
    net::WifiState wifi_state{net::WifiState::Off};
    bool           docked{false};
    uint32_t       dock_gamepads{0};
    bool           dock_use_builtin{false};
    bool           is_gb_cart{false};
    size_t         ext_core_count{0};
    bool           sd_mounted{false};
};

struct FileManagerEntry {
    std::string name;
    bool        is_dir{false};
    uint64_t    size_bytes{0};
    bool        is_rom{false};
};

struct LaunchCoreViewItem {
    std::string name;
    std::string author;
    std::string badge;
    bool        is_builtin{false};
};

struct CoreSlotViewRow {
    std::string label;
    std::string value;
    bool        is_launch{false};
    bool        is_required{false};
    bool        is_missing{false};
};

struct CoreFilePickerEntry {
    std::string name;
    bool        is_none{false};
    bool        is_dir{false};
    uint64_t    size_bytes{0};
};

struct CartInfoView {
    std::string display_title;
    std::string subtitle;
    std::string header_title;
    std::string hw_spec;
    std::string crc_text;
    std::string sys_badge;
    std::string cheat_status;
    std::string art_path;
    bool        art_loading{false};
    bool        wifi_off{false};
    bool        cheat_ready{false};
    bool        cheat_mode{false};
};

class MenuRenderer {
public:
    static constexpr uint16_t WIDTH   = 360;
    static constexpr uint16_t HEIGHT  = 240;
    static constexpr uint16_t STRIP_H = 16;

    MenuRenderer() = default;
    ~MenuRenderer();
    MenuRenderer(const MenuRenderer&) = delete;
    MenuRenderer& operator=(const MenuRenderer&) = delete;

    bool init();
    bool ensure_strip();
    void release_strip();
    void release_art_cache();
    void set_allow_art_cache(bool allow) {
        allow_art_cache_ = allow;
        if (!allow) release_art_cache();
    }
    bool has_strip() const { return strip_ != nullptr; }

    void set_theme(UiTheme t);
    UiTheme theme() const { return theme_; }
    void set_pipboy_color(PipBoyColor c) {
        if (static_cast<uint8_t>(c) >= static_cast<uint8_t>(PipBoyColor::Count)) {
            c = PipBoyColor::Green;
        }
        pipboy_color_ = c;
    }
    PipBoyColor pipboy_color() const { return pipboy_color_; }
    void set_pipboy_banner(PipBoyBanner b) {
        if (static_cast<uint8_t>(b) >= static_cast<uint8_t>(PipBoyBanner::Count)) {
            b = PipBoyBanner::VaultTecStat;
        }
        pipboy_banner_ = b;
    }
    PipBoyBanner pipboy_banner() const { return pipboy_banner_; }
    void set_pipboy_vault_num(const char* num) {
        size_t len = 0;
        if (num) {
            for (const char* s = num; *s && len < 3; ++s) {
                if (*s >= '0' && *s <= '9') {
                    pipboy_vault_num_[len++] = *s;
                }
            }
        }
        if (len == 0) {
            pipboy_vault_num_[0] = '3';
            pipboy_vault_num_[1] = '3';
            len = 2;
        }
        pipboy_vault_num_[len] = '\0';
    }
    const char* pipboy_vault_num() const { return pipboy_vault_num_; }
    void set_pipboy_art_filter(bool enabled) {
        if (pipboy_art_filter_ != enabled) {
            pipboy_art_filter_ = enabled;
            release_art_cache();
        }
    }
    bool pipboy_art_filter() const { return pipboy_art_filter_; }

    // Streaming PNG screenshot capture (zero full-frame SRAM buffer).
    // Call begin_screenshot(), re-render the current screen, then end_screenshot().
    bool begin_screenshot(const std::string& path);
    bool end_screenshot();
    bool is_capturing_screenshot() const { return cap_fp_ != nullptr; }

    // Set volume / brightness OSD state so menu renders composite it with zero flicker
    void set_volume_osd(bool visible, uint8_t volume, bool headphones) {
        osd_visible_ = visible;
        osd_is_bri_  = false;
        osd_volume_  = volume;
        osd_hp_      = headphones;
    }
    void set_brightness_osd(bool visible, float brightness) {
        osd_visible_ = visible;
        osd_is_bri_  = true;
        osd_bri_     = brightness;
    }

    // Set brief toast notification (e.g. "Screenshot saved") composited on all menu screens
    void set_toast(bool visible, const std::string& message = "") {
        toast_visible_ = visible && !message.empty();
        toast_msg_     = message;
    }

    // Standalone OSDs for in-game transparent overlay only
    void render_volume_osd_ingame(hal::FpgaBus& fpga, uint8_t volume, bool headphones, bool clear_transparent);
    void render_brightness_osd_ingame(hal::FpgaBus& fpga, float brightness, bool clear_transparent);
    void render_toast_ingame(hal::FpgaBus& fpga, bool clear_transparent);

    // Configurable minimal in-game performance / diagnostic HUD (2-bit monochrome overlay)
    void render_perf_osd_ingame(hal::FpgaBus& fpga, const PerfOsdConfig& cfg, const PerfOsdSnapshot& snap);
    void clear_perf_osd_ingame(hal::FpgaBus& fpga);

    // Reset tracked in-game overlay bounds after full overlay clears (game launch/resume/menu)
    void reset_ingame_overlays();

    // Live non-blocking RetroAchievements in-game toast & progress/challenge indicator (2-bit monochrome safe)
    bool render_ra_toast_ingame(hal::FpgaBus& fpga, const net::RaToast& toast, net::RaToastPosition pos);
    void clear_ra_toast_ingame(hal::FpgaBus& fpga);
    void render_ra_indicator_ingame(hal::FpgaBus& fpga,
                                    const net::RaProgressState& prog,
                                    const net::RaChallengeState& chal,
                                    net::RaToastPosition toast_pos);
    void clear_ra_indicator_ingame(hal::FpgaBus& fpga);

    // Modern retro synthwave OS Home screen + Power & Cart screen + Power button modal
    void render_home(hal::FpgaBus& fpga, int selected_tile, const HomeViewState& st);
    void render_power_menu(hal::FpgaBus& fpga, int selected_row, bool is_gb_cart);
    void render_power_dialog(hal::FpgaBus& fpga,
                             int selected_row,
                             bool in_game,
                             int batt_pct,
                             bool batt_charging,
                             bool over_ingame_menu = false);

    // Traditional SD File Manager + modal action & delete confirmation dialogs
    void render_file_manager(hal::FpgaBus& fpga,
                             const std::string& cur_path,
                             const std::vector<FileManagerEntry>& entries,
                             int cursor_idx,
                             int scroll_top,
                             const std::string& clipboard_banner,
                             const std::string& footer_hint);
    void render_file_action(hal::FpgaBus& fpga,
                            const std::string& item_name,
                            bool is_dir,
                            const std::vector<std::string>& actions,
                            int selected_idx);
    void render_confirm_dialog(hal::FpgaBus& fpga,
                               const std::string& title,
                               const std::string& line1,
                               const std::string& line2,
                               const std::string& confirm_label,
                               bool confirm_selected,
                               bool is_danger = true,
                               const std::string& line3 = "",
                               const std::string& cancel_label = "Cancel");

    void render_menu(hal::FpgaBus& fpga,
                     const std::string& header_title,
                     const std::string& footer_status,
                     net::WifiState wifi_state,
                     const std::vector<core::RomEntry>& visible_rows,
                     uint32_t selected_in_window,
                     bool show_art_panel,
                     const std::string& selected_art_path,
                     const std::string& clock_str,
                     uint32_t cursor_idx,
                     uint32_t total_items,
                     int batt_pct,
                     bool batt_charging,
                     bool docked = false,
                     uint32_t dock_gamepads = 0,
                     const char* art_placeholder = nullptr,
                     bool show_hidden = false);

    void render_splash(hal::FpgaBus& fpga);
    void render_about(hal::FpgaBus& fpga, int scroll_offset, int& out_max_scroll);
    void render_diagnostics_warning(hal::FpgaBus& fpga);
    void render_diagnostics(hal::FpgaBus& fpga,
                            size_t sram_free, size_t sram_min, size_t sram_total,
                            size_t sram_largest,
                            int cpu0_pct, int cpu1_pct,
                            int batt_pct, float batt_volts, int batt_ma, bool batt_charging,
                            uint32_t uptime_sec, const std::string& wifi_ip,
                            const std::string& dock_status = "Not docked",
                            const std::string& hw_serial = "",
                            float batt_temp_c = -999.0f,
                            uint16_t batt_flags = 0,
                            bool usb_jtag_mode = false);
    void render_flashgbx(hal::FpgaBus& fpga,
                         bool is_gb_slot,
                         bool cart_powered,
                         bool usb_ready,
                         bool usb_connected,
                         uint64_t tx_bytes,
                         uint64_t rx_bytes);
    void render_core_select(hal::FpgaBus& fpga,
                            const std::string& rom_name,
                            const std::vector<std::string>& core_names,
                            int selected_idx);
    void render_launch_core(hal::FpgaBus& fpga,
                            const std::vector<LaunchCoreViewItem>& items,
                            int selected_idx);
    void render_core_slot_setup(hal::FpgaBus& fpga,
                                const std::string& core_name,
                                const std::string& status_banner,
                                bool ready_to_launch,
                                const std::vector<CoreSlotViewRow>& rows,
                                int selected_idx);
    void render_core_file_picker(hal::FpgaBus& fpga,
                                 const std::string& slot_label,
                                 const std::string& display_dir,
                                 const std::string& exts_hint,
                                 const std::vector<CoreFilePickerEntry>& entries,
                                 int cursor_idx,
                                 int scroll_top);
    void render_factory_reset_choice(hal::FpgaBus& fpga, int selected_opt);
    void render_factory_reset_pin(hal::FpgaBus& fpga,
                                  bool wipe_sd,
                                  const int target_pin[4],
                                  const int entered_pin[4],
                                  int cursor_pos,
                                  bool mismatch);
    void render_message(hal::FpgaBus& fpga, const std::string& title, const std::string& subtitle);
    void render_loading_progress(hal::FpgaBus& fpga,
                                 const std::string& title,
                                 const std::string& subtitle,
                                 uint8_t pct,
                                 bool bar_only = false);

    struct InGameMenuRow {
        std::string label;
        std::string value;
        bool        is_danger{false};
        bool        is_accent{false};
    };

    void render_ingame_menu(hal::FpgaBus& fpga,
                            const std::string& title,
                            const std::vector<InGameMenuRow>& rows,
                            int selected_idx,
                            const std::string& notice = "",
                            const std::string& footer_hint = "",
                            int window_start = 0,
                            int total_override = -1);

    // Per-ROM Options screen (Launch, Manage/Download/Delete Cheats, RTC Override, Core, Hide)
    void render_rom_options(hal::FpgaBus& fpga,
                            const std::string& rom_title,
                            const std::string& sys_tag,
                            const std::string& cheat_status,
                            bool cheat_ready,
                            const std::vector<InGameMenuRow>& rows,
                            int selected_idx,
                            const char* header_title = "ROM OPTIONS");

    // Dedicated Physical Cartridge Info & Cheats screen with header/CRC32 metadata & box art card
    void render_cart_options(hal::FpgaBus& fpga,
                             const CartInfoView& info,
                             const std::vector<InGameMenuRow>& rows,
                             int selected_idx);

    // Pre-game Cheat Manager screen (same toggles & badges as In-Game Home Menu Cheats)
    void render_rom_cheats(hal::FpgaBus& fpga,
                           const std::string& rom_title,
                           size_t enabled_cnt,
                           size_t ready_cnt,
                           const std::vector<InGameMenuRow>& rows,
                           int selected_idx,
                           int window_start = 0,
                           int total_override = -1);

    // Pre-game Cheat Version / Source Picker (shown on ambiguous matches or manual source change)
    void render_cheat_sources(hal::FpgaBus& fpga,
                              const std::string& subtitle,
                              const std::vector<InGameMenuRow>& rows,
                              int selected_idx,
                              const std::string& selected_full_name);

    // Categorized Settings Hub + Category Sub-Menu + In-Game HUD Configurator
    void render_settings_hub(hal::FpgaBus& fpga,
                             int selected_cat,
                             const SettingsViewState& st);
    void render_settings_category(hal::FpgaBus& fpga,
                                  SettingsCategory cat,
                                  const std::vector<SettingsItem>& items,
                                  int selected_row,
                                  const SettingsViewState& st);
    void render_hud_config(hal::FpgaBus& fpga,
                           const PerfOsdConfig& cfg,
                           int selected_row);
    void render_gh_display(hal::FpgaBus& fpga,
                           const GhDisplayView& view,
                           int selected_row);
    void render_boot_screen_picker(hal::FpgaBus& fpga,
                                   const std::vector<struct BootScreenEntry>& entries,
                                   int selected_row,
                                   const std::string& active_id,
                                   bool pcm_audio_ready);
    void render_ra_settings(hal::FpgaBus& fpga,
                            const RaSettingsView& view,
                            int selected_row);
    void render_ra_achievements(hal::FpgaBus& fpga,
                                const net::RaGameSummary& summary,
                                const std::vector<net::RaAchievementView>& items,
                                int selected_idx,
                                int scroll_top,
                                int window_start = 0,
                                int total_override = -1);
    void render_ra_achievements(hal::FpgaBus& fpga,
                                const net::RaGameSummary& summary,
                                const std::vector<net::RaAchievementEntry>& window_items,
                                int total_items,
                                int selected_idx,
                                int scroll_top,
                                int window_start);
    void render_theme_picker(hal::FpgaBus& fpga,
                             int selected_row,
                             UiTheme saved_theme);
    void render_language_picker(hal::FpgaBus& fpga,
                                int selected_row,
                                i18n::Lang saved_lang);
    void render_pipboy_options(hal::FpgaBus& fpga,
                               int selected_row,
                               PipBoyColor color,
                               PipBoyBanner banner,
                               const char* vault_num,
                               bool crt_sound_on,
                               bool art_filter_on);

    void render_settings(hal::FpgaBus& fpga,
                         int selected_row,
                         const SettingsViewState& st);

    void render_wifi_scan(hal::FpgaBus& fpga,
                          const std::vector<net::WifiNetwork>& networks,
                          int selected_idx,
                          const std::string& status_line);

    void render_osk(hal::FpgaBus& fpga,
                    const std::string& title,
                    const std::string& input_text,
                    int row,
                    int col,
                    bool shift,
                    const std::string& submit_label = "Connect",
                    bool mono_2bit = false,
                    bool mask_input = false);

    // Smooth pixel-clipped ping-pong marquee for highlighted long list items.
    // Repaints only the 8 scanlines of the highlighted text box (zero full-frame redraw or SD I/O)
    // and settles after 3 full cycles so idle menus drop cleanly back into low-power sleep.
    void clear_marquee() {
        marquee_.active        = false;
        marquee_.finished      = false;
        marquee_frame_armed_   = false;
    }
    bool is_marquee_animating() const { return marquee_.active && !marquee_.finished; }
    bool tick_marquee(hal::FpgaBus& fpga, int64_t now_us);

    // Pip-Boy CRT animated rolling phosphor scanline sweep (active ONLY on UiTheme::PipBoy)
    bool is_crt_animating() const { return ui_theme_has_crt_curve(theme_); }
    bool is_crt_sweep_active() const { return is_crt_animating() && crt_sweep_y_ >= 0; }
    bool advance_crt_scanline(int64_t now_us);
    uint32_t next_anim_wait_ms(int64_t now_us, bool allow_crt_sweep) const;
    void arm_crt_sweep_dirty_band();
    void arm_crt_marquee_dirty_band();
    void expand_crt_marquee_dirty_band();
    void set_crt_dirty_band(int y0, int y1);
    void set_crt_dirty_src_band(int src_y0, int src_y1);
    void expand_crt_dirty_src_band(int src_y0, int src_y1);
    void clear_crt_dirty_band() { crt_dirty_y0_ = 0; crt_dirty_y1_ = HEIGHT - 1; }
    void set_crt_scanline_y(int y) {
        if (y >= 0) {
            crt_sweep_y_    = y % (HEIGHT + 28);
            crt_sweep_y_q4_ = crt_sweep_y_ << 4;
        } else {
            crt_sweep_y_    = -1;
            crt_sweep_y_q4_ = -16;
        }
    }
    void trigger_crt_sweep_now(int64_t now_us) {
        crt_prev_sweep_y_  = -1;
        crt_sweep_y_       = 0;
        crt_sweep_y_q4_    = 0;
        crt_sweep_step_q4_ = 28;
        crt_last_step_us_  = now_us;
        crt_next_sweep_us_ = 0;
    }

    // Pip-Boy CRT vintage tube collapse (sleep / power-off) & warm-up bloom (wake) animations
    void render_crt_standby_blank(hal::FpgaBus& fpga, bool show_standby_hint = false);
    void play_crt_sleep_anim(hal::FpgaBus& fpga, bool show_standby_hint = false);
    void play_crt_wake_anim(hal::FpgaBus& fpga);
    void render_crt_power_frame(hal::FpgaBus& fpga,
                                int half_w, int half_h,
                                int beam_boost_q8,
                                int dot_radius_px, int dot_bright_q8,
                                int y_lo = 0, int y_hi = HEIGHT - 1);
    // Pip-Boy CRT full-boot sequence (replaces normal GEM OS splash on cold boot only)
    void render_pipboy_boot_terminal(hal::FpgaBus& fpga, int visible_lines, bool show_cursor,
                                     int last_line_chars = -1);
    void render_pipboy_boot_mascot(hal::FpgaBus& fpga, int title_chars = -1, bool show_sub = true);

private:
    struct MarqueeState {
        enum class Phase : uint8_t { HoldStart, ScrollForward, HoldEnd, ScrollBack };
        bool        active{false};
        bool        finished{false};
        std::string text;
        int         clip_x{0};
        int         clip_w{0};
        int         y{0};
        uint16_t    fg{0};
        uint16_t    bg{0};
        int         overflow_px{0};
        int         offset_px{0};
        Phase       phase{Phase::HoldStart};
        int64_t     phase_since_us{0};
        int64_t     last_step_us{0};
        int         cycles_done{0};
    };

    static constexpr int CRT_PREV_H = 8; // Max 6 prior rows needed across 16-row strip boundary
    static constexpr int CRT_OUT_H  = 8; // Transient DMA batch (5,760 B live / 720 B capture; 0 B idle)

    uint16_t* strip_{nullptr};
    uint16_t* crt_prev_{nullptr};       // Transient per-frame 8-row history (5,760 B; 0 B idle)
    uint16_t* crt_out_{nullptr};        // Transient per-frame warped output (5,760 B / 720 B; 0 B idle)
    int       crt_out_cap_{0};
    bool      crt_frame_active_{false};
    int       crt_next_emit_y_{0};
    int       crt_sweep_y_{48};
    int       crt_sweep_y_q4_{48 << 4};
    int       crt_prev_sweep_y_{-1};
    int       crt_dirty_y0_{0};
    int       crt_dirty_y1_{HEIGHT - 1};
    int       crt_sweep_step_q4_{24};
    int64_t   crt_last_step_us_{0};
    int64_t   crt_next_sweep_us_{0};
    uint32_t  crt_rng_{0x51A7BEEFu};
    UiTheme      theme_{UiTheme::Synthwave};
    PipBoyColor  pipboy_color_{PipBoyColor::Green};
    PipBoyBanner pipboy_banner_{PipBoyBanner::VaultTecStat};
    char         pipboy_vault_num_[4]{"33"};
    bool         pipboy_art_filter_{true};
    bool         osd_visible_{false};
    bool         osd_is_bri_{false};
    uint8_t      osd_volume_{179};
    bool         osd_hp_{false};
    float        osd_bri_{0.75f};
    bool         toast_visible_{false};
    std::string  toast_msg_;

    MarqueeState marquee_{};
    bool         marquee_frame_armed_{false};
    bool         strip_warned_{false};

    // Track last in-game performance HUD, Volume/Brightness OSD & RetroAchievements overlay strip bounds
    int       last_hud_y0_{-1};
    int       last_hud_y1_{-1};
    int       last_osd_y0_{-1};
    int       last_osd_y1_{-1};
    int       osd_ingame_y_{8};
    int       last_ra_toast_y0_{-1};
    int       last_ra_toast_y1_{-1};
    bool      ra_toast_active_{false};
    bool      ra_toast_is_trophy_{false};
    bool      ra_toast_is_warn_{false};
    int       ra_toast_box_y_{8};
    char      ra_toast_title_[96]{};
    char      ra_toast_sub_[112]{};
    char      ra_toast_pts_[20]{};
    int       last_ra_ind_y0_{-1};
    int       last_ra_ind_y1_{-1};
    bool      ra_ind_active_{false};
    int       ra_ind_box_y_{0};
    char      ra_ind_pill_[32]{};
    void      draw_ra_toast_in_strip(int sy);
    void      draw_ra_indicator_in_strip(int sy, int avoid_x0 = -1, int avoid_x1 = -1);
    void      draw_active_meter_osd_in_strip(int sy);
    void      render_meter_osd_ingame(hal::FpgaBus& fpga, bool is_bri,
                                      uint8_t volume, bool headphones, float brightness,
                                      bool clear_transparent);

    // Active streaming PNG screenshot state (opaque pointers to avoid pulling <png.h> into header)
    FILE*       cap_fp_{nullptr};
    void*       cap_png_{nullptr};
    void*       cap_info_{nullptr};
    uint8_t*    cap_row_rgb_{nullptr};
    bool        cap_ok_{false};
    std::string cap_tmp_path_;
    std::string cap_final_path_;

    // Transient Pip-Boy CRT-only selected box-art pixel cache (0 B on all other themes,
    // 0 B while scraping/in-game/outside browser, strictly SRAM-guarded). Stores 1 B/px
    // luma indices when Pip-Boy monochrome art filter is enabled (~14-24 KiB max) or
    // 2 B/px ARGB1555 when full-color art is selected (~28-47 KiB max).
    void*       art_cache_buf_{nullptr};
    std::string art_cache_path_;
    uint16_t    art_cache_w_{0};
    uint16_t    art_cache_h_{0};
    bool        art_cache_mono_{false};
    bool        allow_art_cache_{true};

    const ThemePalette& pal() const { return theme_palette(theme_, pipboy_color_); }
    void sync_crt_buffer();
    void release_crt_frame_buffers();
    bool ensure_art_cache(const std::string& path, uint16_t max_w, uint16_t max_h, bool mono_filter);
    void fill_rect_in_strip(int strip_y, int x, int y, int w, int h, uint16_t color);
    void draw_sprite_4bpp_in_strip(int strip_y, int x, int y, int w, int h,
                                   const uint8_t* data4bpp, const uint16_t* palette16);
    void draw_sprite_4bpp_scaled_in_strip(int strip_y, int x, int y, int w, int h,
                                          const uint8_t* data4bpp, const uint16_t* palette16,
                                          int scale);
    void draw_glyph8x8_in_strip(int strip_y, int x, int y, const uint8_t* glyph, uint16_t fg,
                                int clip_x0 = 0, int clip_x1 = WIDTH);
    void draw_unicode_glyph_in_strip(int strip_y, int x, int y, uint32_t cp, uint16_t fg,
                                     int clip_x0 = 0, int clip_x1 = WIDTH);
    void draw_char_in_strip(int strip_y, int x, int y, char c, uint16_t fg);
    void draw_text_px_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg, int max_px);
    void draw_text_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg, int max_chars);
    void draw_micro_text_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg);
    void draw_text_clipped_in_strip(int strip_y, int clip_x, int clip_w,
                                    int text_x, int y, const char* text, uint16_t fg);
    void configure_marquee(const std::string& text, int clip_x, int clip_w, int y, uint16_t fg, uint16_t bg);
    int  active_marquee_offset() const { return (cap_fp_ || !marquee_.active) ? 0 : marquee_.offset_px; }
    void paint_marquee_box(hal::FpgaBus& fpga);
    void draw_header_divider(int strip_y, int y, uint16_t left_col, uint16_t right_col);
    void draw_header_theme_badge_right(int strip_y);
    void draw_pipboy_hero_banner_at(int strip_y, int y_off, const char* hero_sub,
                                    PipBoyBanner banner, const char* vault_num);
    void draw_home_hero_banner(int strip_y, const char* hero_sub);
    void draw_header_bar(int strip_y, const char* title, uint16_t title_col, int max_chars = 38);
    void draw_footer_bar(int strip_y, const char* hint, int max_chars = 43);
    void draw_meter_osd_in_strip(int strip_y, const char* prefix, int pct, bool warn_zero, bool mono_2bit, int osd_y = 8);
    void draw_volume_osd_in_strip(int strip_y, uint8_t volume, bool headphones, bool mono_2bit = false, int osd_y = 8);
    void draw_brightness_osd_in_strip(int strip_y, float brightness, bool mono_2bit = false, int osd_y = 8);
    void draw_toast_in_strip(int strip_y, bool mono_2bit = false);
    void draw_overlays_in_strip(int strip_y, bool mono_2bit = false);
    void draw_settings_row_in_strip(int sy, int ry, SettingsItem item, bool sel, const SettingsViewState& st);
    void write_strip_raw(hal::FpgaBus& fpga, int y_start, int rows, const uint16_t* buf);
    bool crt_src_range_needed(int src_y0, int src_y1) const;
    void crt_src_to_out_band(int src_y0, int src_y1, int& out_y0, int& out_y1) const;
    void warp_crt_row(int y_out, int cur_sy, int cur_rows, uint16_t* dst_row) const;
    void flush_strip(hal::FpgaBus& fpga, int sy, bool allow_crt = true);
};

} // namespace gamebub::ui
