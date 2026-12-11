#include "hal/fuel_gauge.hpp"

#include <algorithm>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

static constexpr const char* TAG = "fuel_gauge";
static constexpr uint8_t  BQ_ADDR    = 0x55;
static constexpr uint16_t BQ_CHIP_ID = 0x0427;

esp_err_t FuelGaugeBq27427::read_std(uint8_t cmd, uint16_t& out) {
    uint8_t buf[2]{};
    esp_err_t err = i2c_master_transmit_receive(dev_, &cmd, 1, buf, 2, 50);
    esp_rom_delay_us(66);
    if (err == ESP_OK) {
        out = static_cast<uint16_t>(buf[0]) | (static_cast<uint16_t>(buf[1]) << 8);
    }
    return err;
}

esp_err_t FuelGaugeBq27427::write_ctrl(uint16_t subcmd) {
    uint8_t b0[2] = {0x00, static_cast<uint8_t>(subcmd & 0xFF)};
    uint8_t b1[2] = {0x01, static_cast<uint8_t>((subcmd >> 8) & 0xFF)};
    esp_err_t err = i2c_master_transmit(dev_, b0, 2, 50);
    esp_rom_delay_us(66);
    if (err != ESP_OK) return err;
    err = i2c_master_transmit(dev_, b1, 2, 50);
    esp_rom_delay_us(66);
    return err;
}

esp_err_t FuelGaugeBq27427::read_ctrl(uint16_t subcmd, uint16_t& out) {
    esp_err_t err = write_ctrl(subcmd);
    if (err != ESP_OK) return err;
    return read_std(0x00, out);
}

esp_err_t FuelGaugeBq27427::write_ext(uint8_t subclass, uint8_t offset, const uint8_t* data, size_t len) {
    uint8_t ctrl[2] = {0x61, 0x00};
    uint8_t cls[2]  = {0x3E, subclass};
    uint8_t blk[2]  = {0x3F, static_cast<uint8_t>(offset / 32)};
    if (i2c_master_transmit(dev_, ctrl, 2, 50) != ESP_OK) return ESP_FAIL;
    if (i2c_master_transmit(dev_, cls, 2, 50) != ESP_OK) return ESP_FAIL;
    if (i2c_master_transmit(dev_, blk, 2, 50) != ESP_OK) return ESP_FAIL;
    vTaskDelay(pdMS_TO_TICKS(5));

    for (size_t i = 0; i < len; ++i) {
        uint8_t reg = static_cast<uint8_t>(0x40 + ((offset + i) % 32));
        uint8_t wr[2] = {reg, data[i]};
        if (i2c_master_transmit(dev_, wr, 2, 50) != ESP_OK) return ESP_FAIL;
    }

    uint8_t base = 0x40;
    uint8_t block[32]{};
    if (i2c_master_transmit_receive(dev_, &base, 1, block, 32, 50) != ESP_OK) return ESP_FAIL;
    uint8_t sum = 0;
    for (uint8_t v : block) sum = static_cast<uint8_t>(sum + v);
    uint8_t csum[2] = {0x60, static_cast<uint8_t>(255 - sum)};
    if (i2c_master_transmit(dev_, csum, 2, 50) != ESP_OK) return ESP_FAIL;
    vTaskDelay(pdMS_TO_TICKS(5));
    return ESP_OK;
}

esp_err_t FuelGaugeBq27427::fix_cc_gain() {
    uint8_t ctrl[2] = {0x61, 0x00};
    uint8_t cls[2]  = {0x3E, 105};
    uint8_t blk[2]  = {0x3F, 0};
    if (i2c_master_transmit(dev_, ctrl, 2, 50) != ESP_OK) return ESP_FAIL;
    if (i2c_master_transmit(dev_, cls, 2, 50) != ESP_OK) return ESP_FAIL;
    if (i2c_master_transmit(dev_, blk, 2, 50) != ESP_OK) return ESP_FAIL;
    vTaskDelay(pdMS_TO_TICKS(5));

    uint8_t reg_cc = 0x40 + 5;
    uint8_t cc = 0;
    if (i2c_master_transmit_receive(dev_, &reg_cc, 1, &cc, 1, 50) != ESP_OK) return ESP_FAIL;
    if ((cc & 0x80) == 0) return ESP_OK;

    uint8_t reg_cs = 0x60;
    uint8_t cs = 0;
    if (i2c_master_transmit_receive(dev_, &reg_cs, 1, &cs, 1, 50) != ESP_OK) return ESP_FAIL;

    uint8_t wr_cc[2] = {reg_cc, static_cast<uint8_t>(cc ^ 0x80)};
    uint8_t wr_cs[2] = {reg_cs, static_cast<uint8_t>(cs ^ 0x80)};
    if (i2c_master_transmit(dev_, wr_cc, 2, 50) != ESP_OK) return ESP_FAIL;
    if (i2c_master_transmit(dev_, wr_cs, 2, 50) != ESP_OK) return ESP_FAIL;
    vTaskDelay(pdMS_TO_TICKS(5));
    return ESP_OK;
}

esp_err_t FuelGaugeBq27427::init(i2c_master_bus_handle_t bus) {
    i2c_device_config_t cfg{};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address  = BQ_ADDR;
    cfg.scl_speed_hz    = 400'000;
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &dev_);
    if (err != ESP_OK) return err;

    uint16_t id = 0;
    if (read_ctrl(0x0001, id) != ESP_OK || id != BQ_CHIP_ID) {
        ESP_LOGW(TAG, "BQ27427 not detected (id=0x%04X)", id);
        i2c_master_bus_rm_device(dev_);
        dev_ = nullptr;
        return ESP_ERR_NOT_FOUND;
    }

    uint16_t flags = 0;
    if (read_std(0x06, flags) == ESP_OK && (flags & FLAG_ITPOR)) {
        ESP_LOGI(TAG, "Configuring BQ27427 fuel gauge (ITPOR set)");
        if (write_ctrl(0x0013) == ESP_OK) {
            bool in_cfg = false;
            for (int i = 0; i < 10; ++i) {
                vTaskDelay(pdMS_TO_TICKS(500));
                if (read_std(0x06, flags) == ESP_OK && (flags & FLAG_CFGUPMODE)) {
                    in_cfg = true;
                    break;
                }
            }
            if (in_cfg) {
                write_ctrl(0x0031); // CHEM_B (4.2V)
                uint8_t cap[2]  = {0x0B, 0xB8}; // 3000 mAh
                uint8_t eng[2]  = {0x2B, 0x5C}; // 11100 mWh
                uint8_t term[2] = {0x0C, 0xE4}; // 3300 mV
                uint8_t tap[2]  = {0x02, 0x58}; // 600 (0.1h)
                write_ext(82, 6,  cap,  2);
                write_ext(82, 8,  eng,  2);
                write_ext(82, 10, term, 2);
                write_ext(82, 21, tap,  2);
                fix_cc_gain();
                write_ctrl(0x0042); // SOFT_RESET
            } else {
                ESP_LOGW(TAG, "BQ27427 timed out waiting for CFGUPMODE; skipping extended config");
            }
        }
    }

    ready_ = true;
    ESP_LOGI(TAG, "BQ27427 ready");
    return ESP_OK;
}

esp_err_t FuelGaugeBq27427::read_status(int& out_pct, float& out_volts, bool& out_charging, int* out_ma) {
    if (!ready_) return ESP_ERR_INVALID_STATE;
    uint16_t soc = 0, mv = 0, flags = 0, cur_u = 0;
    esp_err_t err = read_std(0x1C, soc);
    if (err != ESP_OK) return err;
    if ((err = read_std(0x04, mv)) != ESP_OK) return err;
    if ((err = read_std(0x06, flags)) != ESP_OK) return err;
    if ((err = read_std(0x10, cur_u)) != ESP_OK) return err;

    out_pct = std::clamp(static_cast<int>(soc) + 1, 0, 100);
    out_volts = static_cast<float>(mv) / 1000.0f;
    int16_t cur_ma = static_cast<int16_t>(cur_u);
    if (out_ma) *out_ma = static_cast<int>(cur_ma);
    out_charging = ((flags & FLAG_DSG) == 0) || (cur_ma > 20);
    return ESP_OK;
}

esp_err_t FuelGaugeBq27427::read_temp_and_flags(float& out_temp_c, uint16_t& out_flags) {
    if (!ready_) return ESP_ERR_INVALID_STATE;
    uint16_t raw_k = 0, flags = 0;
    esp_err_t err = read_std(0x02, raw_k);
    if (err != ESP_OK) return err;
    if ((err = read_std(0x06, flags)) != ESP_OK) return err;
    out_temp_c = (static_cast<float>(raw_k) / 10.0f) - 273.15f;
    out_flags  = flags;
    return ESP_OK;
}

} // namespace gamebub::hal
