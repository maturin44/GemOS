#include "hal/dac.hpp"
#include "hal/board_rev4.hpp"

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "dac";

esp_err_t DacTlv320::set_page(uint8_t page) {
    if (!dev_) return ESP_ERR_INVALID_STATE;
    if (page_ == page) return ESP_OK;
    uint8_t buf[2] = {0x00, page};
    esp_err_t err = i2c_master_transmit(dev_, buf, sizeof(buf), 50);
    if (err == ESP_OK) page_ = page;
    return err;
}

esp_err_t DacTlv320::write_reg(uint8_t page, uint8_t reg, uint8_t data) {
    esp_err_t err = set_page(page);
    if (err != ESP_OK) return err;
    uint8_t buf[2] = {reg, data};
    return i2c_master_transmit(dev_, buf, sizeof(buf), 50);
}

esp_err_t DacTlv320::read_reg(uint8_t page, uint8_t reg, uint8_t& out) {
    esp_err_t err = set_page(page);
    if (err != ESP_OK) return err;
    return i2c_master_transmit_receive(dev_, &reg, 1, &out, 1, 50);
}

esp_err_t DacTlv320::reset() {
    gpio_set_level(PIN_DAC_RESET, 0);
    esp_rom_delay_us(1);
    gpio_set_level(PIN_DAC_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(2));
    page_ = 0;
    return ESP_OK;
}

esp_err_t DacTlv320::reset_hold() {
    gpio_set_level(PIN_DAC_RESET, 0);
    return ESP_OK;
}

void DacTlv320::deinit() {
    if (dev_) {
        configure_headphone_detection(false);
        set_speakers_enabled(false);
        set_headphones_enabled(false);
        write_reg(0, 0x3F, 0x00); // Power down DAC L/R channels
        write_reg(0, 0x0B, 0x00); // Power down NDAC
        write_reg(0, 0x0C, 0x00); // Power down MDAC
    }
    reset_hold();
}

esp_err_t DacTlv320::init(i2c_master_bus_handle_t bus) {
    gpio_config_t cfg{};
    cfg.pin_bit_mask = (1ULL << PIN_DAC_RESET);
    cfg.mode         = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&cfg));

    i2c_device_config_t dev_cfg{};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.device_address  = I2C_ADDR;
    dev_cfg.scl_speed_hz    = 400'000;
    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &dev_);
    if (err != ESP_OK) return err;

    constexpr uint16_t dosr = 128;
    constexpr uint8_t  mdac = 2;
    constexpr uint8_t  ndac = 1;

    reset();

    auto fail_init = [&](esp_err_t e) -> esp_err_t {
        if (dev_) {
            i2c_master_bus_rm_device(dev_);
            dev_ = nullptr;
        }
        return e;
    };

    // Clock settings: CODEC_CLKIN = MCLK
    if ((err = write_reg(0, 0x04, 0x00)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(0, 0x0B, static_cast<uint8_t>(0x80 | ndac))) != ESP_OK) return fail_init(err);
    if ((err = write_reg(0, 0x0C, static_cast<uint8_t>(0x80 | mdac))) != ESP_OK) return fail_init(err);
    if ((err = write_reg(0, 0x0D, static_cast<uint8_t>((dosr >> 8) & 0xFF))) != ESP_OK) return fail_init(err);
    if ((err = write_reg(0, 0x0E, static_cast<uint8_t>(dosr & 0xFF))) != ESP_OK) return fail_init(err);

    // Codec interface: DSP, 16-bit, BCLK/WCLK as inputs
    if ((err = write_reg(0, 0x1B, 0x40)) != ESP_OK) return fail_init(err);

    // Processing block PRB_P7 + adaptive filtering (matches stock dac.rs)
    if ((err = write_reg(0, 0x3C, 0x07)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(8, 0x01, 0x04)) != ESP_OK) return fail_init(err);
    if ((err = set_page(0)) != ESP_OK) return fail_init(err);

    // DAC volume control via register
    if ((err = write_reg(0, 0x74, 0x00)) != ESP_OK) return fail_init(err);

    // Analog blocks: 1.5V common-mode, depop, mixer routing
    if ((err = write_reg(1, 0x1F, 0x0C)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(1, 0x21, 0x3A)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(1, 0x23, 0x44)) != ESP_OK) return fail_init(err);

    // Output driver gains (HPL/HPR 0 dB, Speakers +6 dB)
    if ((err = write_reg(1, 0x28, 0x06)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(1, 0x29, 0x06)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(1, 0x2A, 0x04)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(1, 0x2B, 0x04)) != ESP_OK) return fail_init(err);

    // Digital volume 0 dB
    if ((err = write_reg(0, 0x41, 0x00)) != ESP_OK) return fail_init(err);
    if ((err = write_reg(0, 0x42, 0x00)) != ESP_OK) return fail_init(err);

    // Power up DAC L/R channels
    if ((err = write_reg(0, 0x3F, 0xD4)) != ESP_OK) return fail_init(err);

    if ((err = configure_headphone_detection(true)) != ESP_OK) return fail_init(err);

    ESP_LOGI(TAG, "TLV320DAC3101 initialized");
    return ESP_OK;
}

esp_err_t DacTlv320::set_volume(uint8_t volume) {
    volume_ = volume;
    esp_err_t err = set_mute(volume == 0);
    if (err != ESP_OK) return err;

    uint8_t val = static_cast<uint8_t>(117 - ((static_cast<int32_t>(volume) * 117) / 255));
    if ((err = write_reg(1, 0x24, val)) != ESP_OK) return err;
    if ((err = write_reg(1, 0x25, val)) != ESP_OK) return err;
    if ((err = write_reg(1, 0x26, val)) != ESP_OK) return err;
    if ((err = write_reg(1, 0x27, val)) != ESP_OK) return err;
    return ESP_OK;
}

esp_err_t DacTlv320::set_mute(bool mute) {
    mute_ = mute;
    return write_reg(0, 0x40, mute ? 0x0C : 0x00);
}

esp_err_t DacTlv320::set_headphones_enabled(bool enabled) {
    return write_reg(1, 0x1F, enabled ? 0xC2 : 0x02);
}

esp_err_t DacTlv320::set_speakers_enabled(bool enabled) {
    return write_reg(1, 0x20, enabled ? 0xC6 : 0x06);
}

esp_err_t DacTlv320::set_power_down(size_t index, bool power_down) {
    if (index < 2) power_down_[index] = power_down;
    bool any = power_down_[0] || power_down_[1];
    return write_reg(1, 0x2E, any ? 0x80 : 0x00);
}

esp_err_t DacTlv320::configure_headphone_detection(bool enabled) {
    uint8_t val = static_cast<uint8_t>((enabled ? 0x80u : 0x00u) | (0b011u << 2));
    esp_err_t err = write_reg(0, 0x43, val);
    if (err != ESP_OK) return err;
    return write_reg(1, 0x2E, enabled ? 0x0B : 0x00);
}

esp_err_t DacTlv320::configure_interrupts() {
    esp_err_t err = write_reg(0, 0x30, 0x80);
    if (err != ESP_OK) return err;
    err = write_reg(0, 0x33, 0x14);
    if (err != ESP_OK) return err;
    (void)read_interrupt_status();
    return ESP_OK;
}

uint8_t DacTlv320::read_interrupt_status() {
    uint8_t val = 0;
    if (read_reg(0, 0x2C, val) != ESP_OK) return 0;
    return val;
}

bool DacTlv320::get_headphones_detected() {
    uint8_t val = 0;
    if (read_reg(0, 0x43, val) != ESP_OK) return false;
    return (val & 0x20) != 0;
}

} // namespace gamebub::hal
