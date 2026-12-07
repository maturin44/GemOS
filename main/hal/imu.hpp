#pragma once

#include <cstdint>
#include <driver/i2c_master.h>
#include <esp_err.h>

namespace gamebub::hal {

class ImuLsm6ds3trc {
public:
    esp_err_t init(i2c_master_bus_handle_t bus);
    esp_err_t enable_accel(bool en);
    esp_err_t enable_gyro(bool en);
    esp_err_t read_accel(float& out_x, float& out_y, float& out_z);
    esp_err_t read_gyro(float& out_x, float& out_y, float& out_z);
    bool is_ready() const { return ready_; }

private:
    i2c_master_dev_handle_t dev_{nullptr};
    bool ready_{false};
};

} // namespace gamebub::hal
