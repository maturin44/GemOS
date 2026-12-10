#include "hal/deep_sleep.hpp"
#include "hal/board_rev4.hpp"
#include "hal/sdcard.hpp"

#include <cstdint>
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_rom_gpio.h>
#include <esp_rom_sys.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_wake_stub.h>
#include <soc/gpio_reg.h>
#include <soc/io_mux_reg.h>
#include <soc/rtc_cntl_reg.h>
#include <soc/soc.h>

namespace gamebub::hal {

using namespace gamebub::rev4;

namespace {

constexpr uint32_t POWER_HOLD_MS = 900;
constexpr uint32_t RTC_IO_TOUCH_PAD0_ADDR = DR_REG_RTCIO_BASE + 0x84u;

RTC_IRAM_ATTR inline void release_holds_raw() {
    *reinterpret_cast<volatile uint32_t*>(RTC_CNTL_PAD_HOLD_REG)     = 0;
    *reinterpret_cast<volatile uint32_t*>(RTC_CNTL_DIG_PAD_HOLD_REG) = 0;

    volatile uint32_t* pwc_reg = reinterpret_cast<volatile uint32_t*>(RTC_CNTL_PWC_REG);
    *pwc_reg = (*pwc_reg) & ~(1u << RTC_CNTL_PAD_FORCE_HOLD_S);

    volatile uint32_t* dig_iso_reg = reinterpret_cast<volatile uint32_t*>(RTC_CNTL_DIG_ISO_REG);
    *dig_iso_reg = ((*dig_iso_reg) & ~(1u << RTC_CNTL_DG_PAD_AUTOHOLD_EN_S))
                 | (1u << RTC_CNTL_DG_PAD_FORCE_UNHOLD_S)
                 | (1u << RTC_CNTL_CLR_DG_PAD_AUTOHOLD_S);
}

RTC_IRAM_ATTR inline void wake_stub_init_pin(uint32_t gpio) {
    volatile uint32_t* io_mux =
        reinterpret_cast<volatile uint32_t*>(PERIPHS_IO_MUX_GPIO0_U + gpio * 4u);
    *io_mux = (1u << MCU_SEL_S) | (1u << FUN_PU_S) | (1u << FUN_IE_S);

    if (gpio <= 14u) {
        volatile uint32_t* rtc_pad =
            reinterpret_cast<volatile uint32_t*>(RTC_IO_TOUCH_PAD0_ADDR + gpio * 4u);
        *rtc_pad = (*rtc_pad) & ~(1u << 19);
    }
}

RTC_IRAM_ATTR inline uint32_t wake_stub_read_pin(uint32_t gpio) {
    uint32_t in_val = *reinterpret_cast<volatile uint32_t*>(GPIO_IN_REG);
    return (in_val >> gpio) & 1u;
}

extern "C" void RTC_IRAM_ATTR gemos_deep_sleep_wake_stub(void) {
    esp_default_wake_deep_sleep();

    constexpr uint32_t pwr_gpio = static_cast<uint32_t>(PIN_BTN_POWER);
    wake_stub_init_pin(pwr_gpio);

    for (uint32_t i = 0; i < (POWER_HOLD_MS / 10u); ++i) {
        esp_rom_delay_us(10'000);
        if (wake_stub_read_pin(pwr_gpio) != 0u) {
            if (pwr_gpio <= 14u) {
                volatile uint32_t* rtc_pad =
                    reinterpret_cast<volatile uint32_t*>(RTC_IO_TOUCH_PAD0_ADDR + pwr_gpio * 4u);
                *rtc_pad = (*rtc_pad) | (1u << 19);
            }
            esp_wake_stub_sleep(&gemos_deep_sleep_wake_stub);
            return;
        }
    }

    // Power button held continuously: invalidate bootloader fast-boot retain memory
    // so DFU entry still works after waking from deep sleep.
    *reinterpret_cast<volatile uint32_t*>(0x600F'FFF0u) = 0;
    *reinterpret_cast<volatile uint32_t*>(0x600F'FFFCu) = 0;

    release_holds_raw();
}

void isolate_unpowered_pins() {
    static constexpr gpio_num_t kUnpoweredPins[] = {
        PIN_FPGA_INIT_B,
        PIN_FPGA_DONE,
        PIN_FPGA_PROGRAM_B,
        PIN_FPGA_SPI_CS,
        PIN_FPGA_SPI_CLK,
        PIN_FPGA_SPI_D0,
        PIN_FPGA_SPI_D1,
        PIN_FPGA_SPI_D2,
        PIN_FPGA_SPI_D3,
        PIN_LCD_BACKLIGHT,
        PIN_LCD_RESET,
        PIN_LCD_CS,
        PIN_LCD_SPI_CLK,
        PIN_LCD_SPI_D0,
        PIN_CART_SWITCH,
        PIN_CART_POWER,
    };
    for (gpio_num_t pin : kUnpoweredPins) {
        gpio_set_direction(pin, GPIO_MODE_DISABLE);
        gpio_pulldown_dis(pin);
        gpio_pullup_dis(pin);
    }
}

void apply_holds() {
    esp_set_deep_sleep_wake_stub(&gemos_deep_sleep_wake_stub);

    static constexpr gpio_num_t kLowHoldPins[] = {
        PIN_LED,
        PIN_FPGA_POWER,
        PIN_DAC_RESET,
    };
    for (gpio_num_t pin : kLowHoldPins) {
        esp_rom_gpio_pad_select_gpio(static_cast<uint32_t>(pin));
        gpio_set_direction(pin, GPIO_MODE_OUTPUT);
        gpio_set_level(pin, 0);
        gpio_hold_en(pin);
    }

    gpio_pullup_dis(PIN_LED);
    gpio_pulldown_en(PIN_LED);
    gpio_deep_sleep_hold_en();
}

} // namespace

void DeepSleep::release_holds() {
    release_holds_raw();
}

[[noreturn]] void DeepSleep::enter() {
    isolate_unpowered_pins();
    apply_holds();

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_enable_ext0_wakeup(PIN_BTN_POWER, 0);
    esp_deep_sleep_start();
}

void DeepSleep::confirm_power_on(bool enabled_in_nvs) {
    if (enabled_in_nvs && esp_reset_reason() == ESP_RST_POWERON) {
        SdCard::init_idle();
        enter();
    }
    release_holds();
}

} // namespace gamebub::hal
