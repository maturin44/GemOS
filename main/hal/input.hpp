#pragma once

#include "hal/fpga_bus.hpp"
#include "hal/usb_dock.hpp"
#include <array>
#include <cstdint>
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
    InputState poll(FpgaBus& fpga, const DockSnapshot* dock = nullptr);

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

private:
    enum class CoreInputMode : uint8_t { None, Legacy, Basic, Extended };

    bool                              swap_abxy_{false};
    CoreInputMode                     core_mode_{CoreInputMode::None};
    size_t                            ext_num_slots_{0};
    uint32_t                          prev_basic_{0};
    std::array<std::array<uint32_t, 3>, 4> prev_ext_{};
};

} // namespace gamebub::hal
