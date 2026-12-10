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

private:
    static constexpr int64_t SLEEP_CHANGE_DELAY_US = 120'000;

    spi_device_handle_t spi_{nullptr};
    int64_t last_sleep_change_us_{0};

    void wait_sleep_guard();
};

} // namespace gamebub::hal
