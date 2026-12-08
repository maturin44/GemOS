#pragma once

#include "core/rom_index.hpp"
#include "hal/fpga_bus.hpp"
#include "net/wifi_mgr.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace gamebub::ui {

enum class SettingsItem : int {
    Volume = 0,
    Brightness,
    TimeZone,
    DmgPalette,
    ColorProfile,
    WifiRadio,
    WifiScan,
    BootCart,
    BatchScrape,
    UsbMsc,
    Diagnostics,
    Reboot,
    PowerOff,
    About,
    FactoryReset,
    Count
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

    // Streaming PNG screenshot capture (zero full-frame SRAM buffer).
    // Call begin_screenshot(), re-render the current screen, then end_screenshot().
    bool begin_screenshot(const std::string& path);
    bool end_screenshot();
    bool is_capturing_screenshot() const { return cap_fp_ != nullptr; }

    // Set volume OSD state so menu renders composite it with zero flicker
    void set_volume_osd(bool visible, uint8_t volume, bool headphones) {
        osd_visible_ = visible;
        osd_volume_  = volume;
        osd_hp_      = headphones;
    }

    // Set brief toast notification (e.g. "Screenshot saved") composited on all menu screens
    void set_toast(bool visible, const std::string& message = "") {
        toast_visible_ = visible && !message.empty();
        toast_msg_     = message;
    }

    // Standalone volume OSD for in-game transparent overlay only
    void render_volume_osd_ingame(hal::FpgaBus& fpga, uint8_t volume, bool headphones, bool clear_transparent);

    void render_menu(hal::FpgaBus& fpga,
                     const std::string& header_title,
                     const std::string& footer_status,
                     bool wifi_enabled,
                     bool wifi_connected,
                     const std::vector<core::RomEntry>& visible_rows,
                     uint32_t selected_in_window,
                     bool show_art_panel,
                     const std::string& selected_art_path,
                     const std::string& clock_str,
                     uint32_t cursor_idx,
                     uint32_t total_items,
                     int batt_pct,
                     bool batt_charging);

    void render_splash(hal::FpgaBus& fpga);
    void render_about(hal::FpgaBus& fpga, int scroll_offset, int& out_max_scroll);
    void render_diagnostics_warning(hal::FpgaBus& fpga);
    void render_diagnostics(hal::FpgaBus& fpga,
                            size_t sram_free, size_t sram_min, size_t sram_total,
                            size_t sram_largest,
                            int cpu0_pct, int cpu1_pct,
                            int batt_pct, float batt_volts, int batt_ma, bool batt_charging,
                            uint32_t uptime_sec, const std::string& wifi_ip);
    void render_core_select(hal::FpgaBus& fpga,
                            const std::string& rom_name,
                            const std::vector<std::string>& core_names,
                            int selected_idx);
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
                            const std::string& notice = "");

    void render_settings(hal::FpgaBus& fpga,
                         int selected_row,
                         uint8_t volume,
                         float brightness,
                         bool wifi_enabled,
                         bool wifi_connected,
                         const std::string& ssid,
                         const std::string& ip,
                         const std::string& tz_label,
                         const std::string& dmg_pal_label,
                         const std::string& color_prof_label);

    void render_wifi_scan(hal::FpgaBus& fpga,
                          const std::vector<net::WifiNetwork>& networks,
                          int selected_idx,
                          const std::string& status_line);

    void render_osk(hal::FpgaBus& fpga,
                    const std::string& title,
                    const std::string& input_text,
                    int row,
                    int col,
                    bool shift);

private:
    uint16_t* strip_{nullptr};
    bool      osd_visible_{false};
    uint8_t   osd_volume_{180};
    bool      osd_hp_{false};
    bool      toast_visible_{false};
    std::string toast_msg_;

    // Active streaming PNG screenshot state (opaque pointers to avoid pulling <png.h> into header)
    FILE*       cap_fp_{nullptr};
    void*       cap_png_{nullptr};
    void*       cap_info_{nullptr};
    uint8_t*    cap_row_rgb_{nullptr};
    bool        cap_ok_{false};
    std::string cap_tmp_path_;
    std::string cap_final_path_;

    void fill_rect_in_strip(int strip_y, int x, int y, int w, int h, uint16_t color);
    void draw_char_in_strip(int strip_y, int x, int y, char c, uint16_t fg);
    void draw_text_in_strip(int strip_y, int x, int y, const char* text, uint16_t fg, int max_chars);
    void draw_header_bar(int strip_y, const char* title, uint16_t title_col, int max_chars = 36);
    void draw_footer_bar(int strip_y, const char* hint, int max_chars = 42);
    void draw_volume_osd_in_strip(int strip_y, uint8_t volume, bool headphones, bool mono_2bit = false);
    void draw_toast_in_strip(int strip_y, bool mono_2bit = false);
    void draw_overlays_in_strip(int strip_y, bool mono_2bit = false);
    void flush_strip(hal::FpgaBus& fpga, int sy);
};

} // namespace gamebub::ui
