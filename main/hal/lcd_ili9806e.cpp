#include "hal/lcd_ili9806e.hpp"
#include "hal/board_rev4.hpp"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "ili9806e";

void LcdIli9806e::wait_sleep_guard() {
    int64_t elapsed = esp_timer_get_time() - last_sleep_change_us_;
    if (elapsed < SLEEP_CHANGE_DELAY_US) {
        int64_t rem_ms = (SLEEP_CHANGE_DELAY_US - elapsed + 999) / 1000;
        vTaskDelay(pdMS_TO_TICKS(rem_ms));
    }
}

esp_err_t LcdIli9806e::write_cmd(uint8_t cmd, std::span<const uint8_t> params) {
    uint8_t data[16]{};
    if (9 + 9 * params.size() > sizeof(data) * 8) return ESP_ERR_INVALID_SIZE;

    data[0] = cmd >> 1;
    data[1] = static_cast<uint8_t>((cmd & 1u) << 7);
    size_t bit_idx = 9;

    auto push_bit = [&](uint8_t bit) {
        data[bit_idx / 8] |= static_cast<uint8_t>((bit & 1u) << (7 - (bit_idx % 8)));
        ++bit_idx;
    };

    for (uint8_t p : params) {
        push_bit(1);
        for (int i = 0; i < 8; ++i) push_bit(static_cast<uint8_t>((p >> (7 - i)) & 1u));
    }

    spi_transaction_t t{};
    t.length    = ((bit_idx + 7) / 8) * 8;
    t.tx_buffer = data;

    gpio_set_level(PIN_LCD_CS, 0);
    esp_err_t err = spi_device_polling_transmit(spi_, &t);
    gpio_set_level(PIN_LCD_CS, 1);
    return err;
}

esp_err_t LcdIli9806e::init() {
    gpio_config_t cfg{};
    cfg.pin_bit_mask = (1ULL << PIN_LCD_RESET) | (1ULL << PIN_LCD_CS);
    cfg.mode         = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&cfg));
    gpio_set_level(PIN_LCD_CS, 1);
    gpio_set_level(PIN_LCD_RESET, 1);

    spi_bus_config_t bus_cfg{};
    bus_cfg.mosi_io_num     = PIN_LCD_SPI_D0;
    bus_cfg.miso_io_num     = -1;
    bus_cfg.sclk_io_num     = PIN_LCD_SPI_CLK;
    bus_cfg.quadwp_io_num   = -1;
    bus_cfg.quadhd_io_num   = -1;
    bus_cfg.data4_io_num    = -1;
    bus_cfg.data5_io_num    = -1;
    bus_cfg.data6_io_num    = -1;
    bus_cfg.data7_io_num    = -1;
    bus_cfg.max_transfer_sz = 64;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus_cfg, SPI_DMA_DISABLED));

    spi_device_interface_config_t dev_cfg{};
    dev_cfg.clock_speed_hz = 5'000'000;
    dev_cfg.mode           = 0;
    dev_cfg.spics_io_num   = -1;
    dev_cfg.queue_size     = 1;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI3_HOST, &dev_cfg, &spi_));

    gpio_set_level(PIN_LCD_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(1));
    gpio_set_level(PIN_LCD_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(PIN_LCD_RESET, 1);
    last_sleep_change_us_ = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(5));

    auto c1 = [&](uint8_t cmd, uint8_t val) { uint8_t v[1] = {val}; return write_cmd(cmd, v); };

    const uint8_t p1[] = {0xFF, 0x98, 0x06, 0x04, 0x01};
    ESP_ERROR_CHECK(write_cmd(0xFF, p1));
    ESP_ERROR_CHECK(c1(0x08, 0x10));
    ESP_ERROR_CHECK(c1(0x20, 0x00));
    ESP_ERROR_CHECK(c1(0x21, 0x0F));
    ESP_ERROR_CHECK(c1(0x30, 0x02));
    ESP_ERROR_CHECK(c1(0x31, 0x02));

    ESP_ERROR_CHECK(c1(0x60, 0x07));
    ESP_ERROR_CHECK(c1(0x61, 0x06));
    ESP_ERROR_CHECK(c1(0x62, 0x06));
    ESP_ERROR_CHECK(c1(0x63, 0x04));

    ESP_ERROR_CHECK(c1(0x40, 0x14));
    ESP_ERROR_CHECK(c1(0x41, 0x33));
    ESP_ERROR_CHECK(c1(0x42, 0x01));
    ESP_ERROR_CHECK(c1(0x43, 0x09));
    ESP_ERROR_CHECK(c1(0x44, 0x06));
    ESP_ERROR_CHECK(c1(0x45, 0x0A));
    ESP_ERROR_CHECK(c1(0x46, 0x44));
    ESP_ERROR_CHECK(c1(0x47, 0x44));

    ESP_ERROR_CHECK(c1(0x50, 0x78));
    ESP_ERROR_CHECK(c1(0x51, 0x78));
    ESP_ERROR_CHECK(c1(0x52, 0x00));
    ESP_ERROR_CHECK(c1(0x53, 0x3A));
    ESP_ERROR_CHECK(c1(0x54, 0x00));
    ESP_ERROR_CHECK(c1(0x55, 0x3A));
    ESP_ERROR_CHECK(c1(0x57, 0x50));

    const uint8_t pos_gamma[16] = {
        0x00, 0x13, 0x19, 0x0C, 0x06, 0x0A, 0x06, 0x04,
        0x09, 0x08, 0x12, 0x06, 0x0E, 0x0E, 0x09, 0x00
    };
    for (uint8_t i = 0; i < 16; ++i) ESP_ERROR_CHECK(c1(static_cast<uint8_t>(0xA0 + i), pos_gamma[i]));

    const uint8_t neg_gamma[16] = {
        0x00, 0x0D, 0x18, 0x0D, 0x06, 0x09, 0x07, 0x05,
        0x08, 0x0E, 0x12, 0x09, 0x0E, 0x0E, 0x08, 0x00
    };
    for (uint8_t i = 0; i < 16; ++i) ESP_ERROR_CHECK(c1(static_cast<uint8_t>(0xC0 + i), neg_gamma[i]));

    const uint8_t p7[] = {0xFF, 0x98, 0x06, 0x04, 0x07};
    ESP_ERROR_CHECK(write_cmd(0xFF, p7));
    ESP_ERROR_CHECK(c1(0x17, 0x32));
    ESP_ERROR_CHECK(c1(0x18, 0x1D));
    ESP_ERROR_CHECK(c1(0x26, 0xB2));
    ESP_ERROR_CHECK(c1(0x02, 0x77));
    ESP_ERROR_CHECK(c1(0xE1, 0x79));
    ESP_ERROR_CHECK(c1(0xB3, 0x10));

    const uint8_t p6[] = {0xFF, 0x98, 0x06, 0x04, 0x06};
    ESP_ERROR_CHECK(write_cmd(0xFF, p6));
    const uint8_t p6_00_1D[30] = {
        0x20, 0x04, 0x00, 0x00, 0x01, 0x01, 0x88, 0x04, 0x01, 0x90,
        0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0x55, 0x53, 0x01, 0x0D,
        0x0D, 0x43, 0x0B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    for (uint8_t i = 0; i < 30; ++i) ESP_ERROR_CHECK(c1(i, p6_00_1D[i]));
    const uint8_t p6_20_27[8] = {0x01, 0x23, 0x45, 0x67, 0x01, 0x23, 0x45, 0x67};
    for (uint8_t i = 0; i < 8; ++i) ESP_ERROR_CHECK(c1(static_cast<uint8_t>(0x20 + i), p6_20_27[i]));
    const uint8_t p6_30_40[17] = {
        0x02, 0x22, 0x11, 0xAA, 0xBB, 0x66, 0x00, 0x22, 0x22,
        0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22
    };
    for (uint8_t i = 0; i < 17; ++i) ESP_ERROR_CHECK(c1(static_cast<uint8_t>(0x30 + i), p6_30_40[i]));
    ESP_ERROR_CHECK(c1(0x52, 0x10));
    ESP_ERROR_CHECK(c1(0x53, 0x12));
    ESP_ERROR_CHECK(c1(0x54, 0x13));

    const uint8_t p0[] = {0xFF, 0x98, 0x06, 0x04, 0x00};
    ESP_ERROR_CHECK(write_cmd(0xFF, p0));
    ESP_ERROR_CHECK(c1(0x36, 0x01));
    ESP_ERROR_CHECK(c1(0x3A, 0x70));

    ESP_LOGI(TAG, "ILI9806E initialized");
    // [GHogan42] Re-apply the cached color temperature preset after a panel reset.
    if (color_temp_ != 0) set_color_temperature(color_temp_);
    return ESP_OK;
}

esp_err_t LcdIli9806e::select_page(uint8_t page) {
    const uint8_t p[] = {0xFF, 0x98, 0x06, 0x04, page};
    return write_cmd(0xFF, p);
}

// [GHogan42] Writes a "Digital Gamma Control" macro table (page 2, regs 0x00..=last_reg) as a linear ramp.
// The nibble is sign-magnitude (bit 3 = cut, bits 2:0 = magnitude), and acts as a ~constant code offset per
// step, so a linear ramp of the magnitude over register index keeps the output ratio (and thus gray ramp
// neutrality) roughly constant. Per the datasheet, writing 0x00..=last_reg in order latches the table.
// Ported from ghogan42/gamebub `ili9806e.rs::write_gamma_ramp`.
esp_err_t LcdIli9806e::write_gamma_ramp(uint8_t page, uint8_t last_reg, uint8_t r_mag, uint8_t b_mag) {
    esp_err_t err = select_page(page);
    if (err != ESP_OK) return err;
    auto scale = [last_reg](uint8_t mag, uint8_t reg) -> uint8_t {
        const uint16_t n = static_cast<uint16_t>(((mag & 0x7u) * reg + last_reg / 2) / last_reg);
        return static_cast<uint8_t>(0x8u | (n & 0x7u));
    };
    for (uint16_t reg = 0; reg <= last_reg; ++reg) {
        const uint8_t v[1] = {static_cast<uint8_t>((scale(r_mag, static_cast<uint8_t>(reg)) << 4) |
                                                   scale(b_mag, static_cast<uint8_t>(reg)))};
        err = write_cmd(static_cast<uint8_t>(reg), v);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

esp_err_t LcdIli9806e::set_color_temperature(int preset) {
    if (preset < 0 || preset > 2) preset = 0;
    color_temp_ = preset;
    if (!spi_) return ESP_ERR_INVALID_STATE; // applied by init() once the panel is up

    uint8_t r = 0, b = 0;
    bool enable = false;
    if (preset == 1)      { enable = true; r = 0; b = 7; } // Warm: cut blue only
    else if (preset == 2) { enable = true; r = 7; b = 0; } // Cool: cut red only (unverified upstream)

    esp_err_t err = write_gamma_ramp(0x02, 0x3F, r, b);
    if (err == ESP_OK) {
        const uint8_t d3ge[1] = {static_cast<uint8_t>(enable ? 1 : 0)};
        err = write_cmd(0x40, d3ge); // Digital 3 Gamma Enable, still page 2
    }
    // Always return to page 0 (matches init()'s convention).
    const esp_err_t err2 = select_page(0x00);
    return (err != ESP_OK) ? err : err2;
}

esp_err_t LcdIli9806e::exit_sleep() {
    wait_sleep_guard();
    ESP_ERROR_CHECK(write_cmd(0x11));
    last_sleep_change_us_ = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_ERROR_CHECK(write_cmd(0x29));
    return ESP_OK;
}

esp_err_t LcdIli9806e::enter_sleep() {
    wait_sleep_guard();
    ESP_ERROR_CHECK(write_cmd(0x28));
    ESP_ERROR_CHECK(write_cmd(0x10));
    last_sleep_change_us_ = esp_timer_get_time();
    return ESP_OK;
}

} // namespace gamebub::hal
