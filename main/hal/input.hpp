#pragma once

#include "hal/fpga_bus.hpp"
#include <cstdint>
#include <esp_err.h>

namespace gamebub::hal {

struct InputState {
    uint32_t raw_fpga{0};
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
    bool vol_up{false};
    bool vol_down{false};
};

class Input {
public:
    esp_err_t init();
    InputState poll(FpgaBus& fpga);
    bool is_home_pressed() const;
};

} // namespace gamebub::hal
