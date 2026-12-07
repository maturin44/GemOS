#pragma once

#include <esp_err.h>

namespace gamebub::hal {

class Backlight {
public:
    esp_err_t init();
    void set_enabled(bool enabled);
    void set_brightness(float brightness);
    float brightness() const { return brightness_; }

private:
    static constexpr float MIN_DUTY = 0.001f;
    static constexpr float GAMMA    = 1.8f;
    static constexpr uint32_t MAX_DUTY = (1u << 11) - 1u;

    bool  enabled_{false};
    float brightness_{0.75f};

    void update();
};

} // namespace gamebub::hal
