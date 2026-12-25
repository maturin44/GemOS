#include "hal/imu.hpp"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

static constexpr const char* TAG = "imu";
static constexpr uint8_t IMU_ADDR     = 0x6A;
static constexpr uint8_t REG_WHO_AM_I = 0x0F;
static constexpr uint8_t REG_CTRL1_XL = 0x10;
static constexpr uint8_t REG_CTRL2_G  = 0x11;
static constexpr uint8_t REG_CTRL3_C  = 0x12;
static constexpr uint8_t REG_OUTX_L_G = 0x22;
static constexpr uint8_t REG_OUTX_L_X = 0x28;

esp_err_t ImuLsm6ds3trc::init(i2c_master_bus_handle_t bus) {
    i2c_device_config_t cfg{};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address  = IMU_ADDR;
    cfg.scl_speed_hz    = 400'000;
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &dev_);
    if (err != ESP_OK) return err;

    uint8_t who = 0;
    if (i2c_master_transmit_receive(dev_, &REG_WHO_AM_I, 1, &who, 1, 50) != ESP_OK || who != 0x6A) {
        ESP_LOGW(TAG, "LSM6DS3TRC not detected (WHO_AM_I=0x%02X)", who);
        i2c_master_bus_rm_device(dev_);
        dev_ = nullptr;
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t rst[2] = {REG_CTRL3_C, 0x01};
    i2c_master_transmit(dev_, rst, 2, 50);
    for (int i = 0; i < 20; ++i) {
        uint8_t v = 1;
        if (i2c_master_transmit_receive(dev_, &REG_CTRL3_C, 1, &v, 1, 50) == ESP_OK && (v & 1) == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    uint8_t c3[2] = {REG_CTRL3_C, 0x54};
    if ((err = i2c_master_transmit(dev_, c3, 2, 50)) != ESP_OK) {
        i2c_master_bus_rm_device(dev_);
        dev_ = nullptr;
        return err;
    }
    ready_ = true;
    ESP_LOGI(TAG, "LSM6DS3TRC ready");
    return ESP_OK;
}

esp_err_t ImuLsm6ds3trc::enable_accel(bool en) {
    if (!ready_) return ESP_ERR_INVALID_STATE;
    uint8_t cmd[2] = {REG_CTRL1_XL, static_cast<uint8_t>(en ? 0x48 : 0x00)};
    return i2c_master_transmit(dev_, cmd, 2, 50);
}

esp_err_t ImuLsm6ds3trc::enable_gyro(bool en) {
    if (!ready_) return ESP_ERR_INVALID_STATE;
    uint8_t cmd[2] = {REG_CTRL2_G, static_cast<uint8_t>(en ? 0x48 : 0x00)};
    return i2c_master_transmit(dev_, cmd, 2, 50);
}

esp_err_t ImuLsm6ds3trc::read_accel(float& out_x, float& out_y, float& out_z) {
    if (!ready_) return ESP_ERR_INVALID_STATE;
    uint8_t d[6]{};
    esp_err_t err = i2c_master_transmit_receive(dev_, &REG_OUTX_L_X, 1, d, 6, 20);
    if (err != ESP_OK) return err;
    int16_t raw0 = static_cast<int16_t>(d[0] | (d[1] << 8));
    int16_t raw1 = static_cast<int16_t>(d[2] | (d[3] << 8));
    int16_t raw2 = static_cast<int16_t>(d[4] | (d[5] << 8));
    constexpr float SCALE = 4.0f / 32768.0f;
    // Matches stock imu.rs: X and Y swapped due to board orientation
    out_y = static_cast<float>(raw0) * SCALE;
    out_x = static_cast<float>(raw1) * SCALE;
    out_z = static_cast<float>(raw2) * SCALE;
    return ESP_OK;
}

esp_err_t ImuLsm6ds3trc::read_gyro(float& out_x, float& out_y, float& out_z) {
    if (!ready_) return ESP_ERR_INVALID_STATE;
    uint8_t d[6]{};
    esp_err_t err = i2c_master_transmit_receive(dev_, &REG_OUTX_L_G, 1, d, 6, 20);
    if (err != ESP_OK) return err;
    int16_t raw0 = static_cast<int16_t>(d[0] | (d[1] << 8));
    int16_t raw1 = static_cast<int16_t>(d[2] | (d[3] << 8));
    int16_t raw2 = static_cast<int16_t>(d[4] | (d[5] << 8));
    constexpr float SCALE = 1000.0f / 32768.0f;
    out_x = static_cast<float>(raw0) * SCALE;
    out_y = static_cast<float>(raw1) * SCALE;
    out_z = static_cast<float>(raw2) * SCALE;
    return ESP_OK;
}

} // namespace gamebub::hal
