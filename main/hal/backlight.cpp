#include "hal/backlight.hpp"
#include "hal/board_rev4.hpp"

#include <algorithm>
#include <cmath>
#include <driver/ledc.h>
#include <esp_log.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "backlight";

esp_err_t Backlight::init() {
    ledc_timer_config_t timer_cfg{};
    timer_cfg.speed_mode      = LEDC_LOW_SPEED_MODE;
    timer_cfg.duty_resolution = LEDC_TIMER_11_BIT;
    timer_cfg.timer_num       = LEDC_TIMER_1;
    timer_cfg.freq_hz         = 20000;
    timer_cfg.clk_cfg         = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    ledc_channel_config_t ch_cfg{};
    ch_cfg.gpio_num   = PIN_LCD_BACKLIGHT;
    ch_cfg.speed_mode = LEDC_LOW_SPEED_MODE;
    ch_cfg.channel    = LEDC_CHANNEL_1;
    ch_cfg.timer_sel  = LEDC_TIMER_1;
    ch_cfg.duty       = 0;
    ch_cfg.hpoint     = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));

    enabled_ = false;
    update();
    return ESP_OK;
}

void Backlight::set_enabled(bool enabled) {
    enabled_ = enabled;
    update();
}

void Backlight::set_brightness(float brightness) {
    brightness_ = std::clamp(brightness, 0.0f, 1.0f);
    update();
}

void Backlight::update() {
    uint32_t duty = 0;
    if (enabled_) {
        float max_d = static_cast<float>(MAX_DUTY);
        float val = (max_d * (1.0f - MIN_DUTY) * std::pow(brightness_, GAMMA)) + (MIN_DUTY * max_d);
        duty = static_cast<uint32_t>(std::clamp(val, 0.0f, max_d));
    }
    ESP_LOGI(TAG, "Backlight %s: %.2f (duty %lu / %lu)",
             enabled_ ? "ON" : "OFF", brightness_,
             static_cast<unsigned long>(duty), static_cast<unsigned long>(MAX_DUTY));
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
}

} // namespace gamebub::hal
