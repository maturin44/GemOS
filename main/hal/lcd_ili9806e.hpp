#pragma once

#include <cstdint>
#include <span>
#include <driver/spi_master.h>
#include <esp_err.h>

namespace gamebub::hal {

class LcdIli9806e {
public:
    esp_err_t init();
    esp_err_t exit_sleep();
    esp_err_t enter_sleep();
    esp_err_t write_cmd(uint8_t cmd, std::span<const uint8_t> params = {});

    // [GHogan42] Panel color temperature via the ILI9806E "Digital 3 Gamma" (En_3G) macro table.
    // preset: 0 = Normal (feature disabled, stock behavior), 1 = Warm (cuts blue), 2 = Cool (cuts red).
    // Ported from ghogan42/gamebub `ili9806e.rs::set_color_temperature` (CERN-OHL-S / GPL-3.0).
    // Cached so init() can re-apply it after a panel reset.
    esp_err_t set_color_temperature(int preset);
    int       color_temperature() const { return color_temp_; }

private:
    static constexpr int64_t SLEEP_CHANGE_DELAY_US = 120'000;

    spi_device_handle_t spi_{nullptr};
    int64_t last_sleep_change_us_{0};
    int     color_temp_{0};

    esp_err_t select_page(uint8_t page);
    esp_err_t write_gamma_ramp(uint8_t page, uint8_t last_reg, uint8_t r_mag, uint8_t b_mag);

    void wait_sleep_guard();
};

} // namespace gamebub::hal
