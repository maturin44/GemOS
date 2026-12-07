#pragma once

#include <cstdint>
#include <driver/i2c_master.h>
#include <esp_err.h>

namespace gamebub::hal {

class FuelGaugeBq27427 {
public:
    esp_err_t init(i2c_master_bus_handle_t bus);
    esp_err_t read_status(int& out_pct, float& out_volts, bool& out_charging, int* out_ma = nullptr);

private:
    i2c_master_dev_handle_t dev_{nullptr};
    bool ready_{false};

    esp_err_t read_std(uint8_t cmd, uint16_t& out);
    esp_err_t write_ctrl(uint16_t subcmd);
    esp_err_t read_ctrl(uint16_t subcmd, uint16_t& out);
    esp_err_t write_ext(uint8_t subclass, uint8_t offset, const uint8_t* data, size_t len);
    esp_err_t fix_cc_gain();
};

} // namespace gamebub::hal
