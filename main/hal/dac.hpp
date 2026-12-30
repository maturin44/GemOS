#pragma once

#include <cstdint>
#include <driver/i2c_master.h>
#include <esp_err.h>

namespace gamebub::hal {

class DacTlv320 {
public:
    static constexpr uint8_t I2C_ADDR = 0x18;

    esp_err_t init(i2c_master_bus_handle_t bus);
    esp_err_t reset();
    esp_err_t reset_hold();
    void      deinit();

    esp_err_t set_volume(uint8_t volume);
    uint8_t   get_volume() const { return volume_; }

    esp_err_t set_mute(bool mute);
    bool      get_mute() const { return mute_; }

    esp_err_t set_headphones_enabled(bool enabled);
    esp_err_t set_speakers_enabled(bool enabled);
    esp_err_t set_power_down(size_t index, bool power_down);

    esp_err_t configure_headphone_detection(bool enabled);
    esp_err_t configure_interrupts();
    uint8_t   read_interrupt_status();
    bool      get_headphones_detected();

private:
    esp_err_t set_page(uint8_t page);
    esp_err_t write_reg(uint8_t page, uint8_t reg, uint8_t data);
    esp_err_t read_reg(uint8_t page, uint8_t reg, uint8_t& out);

    i2c_master_dev_handle_t dev_{nullptr};
    uint8_t page_{0};
    uint8_t volume_{0};
    bool    mute_{true};
    bool    power_down_[2]{false, false};
};

} // namespace gamebub::hal
