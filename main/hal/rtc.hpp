#pragma once

#include <cstdint>
#include <ctime>
#include <driver/i2c_master.h>
#include <esp_err.h>

namespace gamebub::hal {

class Pcf8563Rtc {
public:
    esp_err_t init(i2c_master_bus_handle_t bus);
    esp_err_t read_unix_time(time_t& out_ts);
    esp_err_t write_unix_time(time_t ts);
    esp_err_t sync_system_clock_from_rtc();

private:
    i2c_master_dev_handle_t dev_{nullptr};

    static uint8_t decode_bcd(uint8_t bcd) { return static_cast<uint8_t>((bcd & 0x0F) + 10 * ((bcd >> 4) & 0x0F)); }
    static uint8_t encode_bcd(uint8_t val) { return static_cast<uint8_t>(((val / 10) << 4) | (val % 10)); }
};

} // namespace gamebub::hal
