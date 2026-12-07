#include "hal/input.hpp"
#include "hal/board_rev4.hpp"

#include <driver/gpio.h>

namespace gamebub::hal {

using namespace gamebub::rev4;

esp_err_t Input::init() {
    gpio_config_t cfg{};
    cfg.pin_bit_mask = (1ULL << PIN_BTN_HOME)
                     | (1ULL << PIN_BTN_VOL_UP)
                     | (1ULL << PIN_BTN_VOL_DOWN);
    cfg.mode         = GPIO_MODE_INPUT;
    cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    return gpio_config(&cfg);
}

bool Input::is_home_pressed() const {
    return gpio_get_level(PIN_BTN_HOME) == 0;
}

InputState Input::poll(FpgaBus& fpga) {
    InputState s{};
    uint32_t b = 0;
    if (fpga.read_u32(reg::STATUS_BUTTON, b) == ESP_OK) {
        s.raw_fpga = b;
        s.select = (b & (1u << 0))  != 0;
        s.start  = (b & (1u << 1))  != 0;
        s.r1     = (b & (1u << 2))  != 0;
        s.l1     = (b & (1u << 3))  != 0;
        s.right  = (b & (1u << 4))  != 0;
        s.left   = (b & (1u << 5))  != 0;
        s.down   = (b & (1u << 6))  != 0;
        s.up     = (b & (1u << 7))  != 0;
        s.y      = (b & (1u << 8))  != 0;
        s.x      = (b & (1u << 9))  != 0;
        s.b      = (b & (1u << 10)) != 0;
        s.a      = (b & (1u << 11)) != 0;
    }
    s.home     = (gpio_get_level(PIN_BTN_HOME) == 0);
    s.vol_up   = (gpio_get_level(PIN_BTN_VOL_UP) == 0);
    s.vol_down = (gpio_get_level(PIN_BTN_VOL_DOWN) == 0);
    return s;
}

} // namespace gamebub::hal
