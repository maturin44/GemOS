#pragma once

#include "hal/fpga_bus.hpp"
#include "hal/usb_dock.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <esp_err.h>

namespace gamebub::hal {

struct InputState {
    uint32_t raw_fpga{0};
    uint32_t merged_mask{0}; // Unified bitmask across handheld + dock controllers for activity detection
    bool a{false};
    bool b{false};
    bool x{false};
    bool y{false};
    bool up{false};
    bool down{false};
    bool left{false};
    bool right{false};
    bool start{false};
    bool select{false};
    bool l1{false};
    bool r1{false};
    bool home{false};
    bool capture{false};
    bool vol_up{false};
    bool vol_down{false};
};

class Input {
public:
    esp_err_t init();

    // Polls handheld buttons + optionally merges all connected dock gamepads (with swap_abxy_).
    // Applies zero-latency eager-press + sustained-release debouncing to eliminate tactile dome bounce.
    InputState poll(FpgaBus& fpga, const DockSnapshot* dock = nullptr);
    bool has_pending_debounce() const { return debounce_pending_; }

    // Checks physical HOME button OR System/Guide button on any connected dock controller.
    bool is_home_pressed(const DockSnapshot* dock = nullptr) const;
    bool is_capture_pressed(const DockSnapshot* dock = nullptr) const;

    void set_swap_abxy(bool swap) { swap_abxy_ = swap; }
    bool swap_abxy() const { return swap_abxy_; }

    // Configure FPGA core input mode from INFO_FRAMEWORK_VER & INFO_INPUT_CAPS (matches stock input/mod.rs)
    void set_core_runtime_info(FpgaBus& fpga, uint32_t framework_ver, uint32_t input_caps, const DockSnapshot* dock = nullptr);
    void clear_core_runtime_info();

    // Syncs connected dock gamepads to the active FPGA core's input registers (zero SPI writes if unchanged)
    void sync_fpga(FpgaBus& fpga, const DockSnapshot& dock);

    // Optional backwards-compatible USB Mouse / Keyboard passthrough for cores supporting
    // apolkosnik's dock HID convention (Minimig, Minimig040, 3DO). Complete no-op on stock dock firmware.
    void sync_dock_hid(FpgaBus& fpga, UsbDock& usb, const DockSnapshot& dock,
                       const std::string& active_core_id, bool has_focus);
    void reset_dock_hid();

private:
    enum class CoreInputMode : uint8_t { None, Legacy, Basic, Extended };
    static constexpr size_t NUM_MENU_BUTTONS = 16;

    bool                                   swap_abxy_{false};
    CoreInputMode                          core_mode_{CoreInputMode::None};
    size_t                                 ext_num_slots_{0};
    uint32_t                               last_raw_fpga_{0};
    uint32_t                               debounced_mask_{0};
    std::array<int64_t, NUM_MENU_BUTTONS>  lockout_until_us_{};
    std::array<int64_t, NUM_MENU_BUTTONS>  release_since_us_{};
    int64_t                                last_poll_us_{0};
    bool                                   debounce_pending_{false};
    uint32_t                               prev_basic_{0};
    std::array<std::array<uint32_t, 3>, 4> prev_ext_{};
    std::array<uint32_t, 2>                prev_mouse_btn_{0, 0};
    std::array<uint32_t, 8>                kb_held_{};
    bool                                   hid_had_active_{false};
    bool                                   last_synced_valid_{false};
    uint32_t                               last_synced_seq_{0};
    bool                                   last_synced_swap_{false};
};

} // namespace gamebub::hal
