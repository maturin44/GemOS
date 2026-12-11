#pragma once

#include <cstdint>
#include <driver/i2c_master.h>
#include <esp_err.h>

namespace gamebub::hal {

class FuelGaugeBq27427 {
public:
    // BQ27427 Flags() (0x06) bit masks
    static constexpr uint16_t FLAG_OT        = (1u << 15); // Over-temperature
    static constexpr uint16_t FLAG_UT        = (1u << 14); // Under-temperature
    static constexpr uint16_t FLAG_FC        = (1u << 9);  // Full-charged
    static constexpr uint16_t FLAG_CHG       = (1u << 8);  // Fast charging allowed
    static constexpr uint16_t FLAG_ITPOR     = (1u << 5);  // Power-on reset / needs init
    static constexpr uint16_t FLAG_CFGUPMODE = (1u << 4);  // Config update mode active
    static constexpr uint16_t FLAG_SOCF      = (1u << 1);  // State-of-charge final threshold
    static constexpr uint16_t FLAG_DSG       = (1u << 0);  // Discharging

    esp_err_t init(i2c_master_bus_handle_t bus);
    esp_err_t read_status(int& out_pct, float& out_volts, bool& out_charging, int* out_ma = nullptr);
    esp_err_t read_temp_and_flags(float& out_temp_c, uint16_t& out_flags);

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
