#pragma once

#include <cstdint>
#include <driver/gpio.h>

namespace gamebub::rev4 {

// --- System & Controls ---
constexpr gpio_num_t PIN_LED          = GPIO_NUM_42;
constexpr gpio_num_t PIN_IRQ          = GPIO_NUM_6;
constexpr gpio_num_t PIN_BTN_HOME     = GPIO_NUM_0;
constexpr gpio_num_t PIN_BTN_VOL_UP   = GPIO_NUM_2;
constexpr gpio_num_t PIN_BTN_VOL_DOWN = GPIO_NUM_1;
constexpr gpio_num_t PIN_BTN_POWER    = GPIO_NUM_8;
constexpr gpio_num_t PIN_VBUS_PGOOD   = GPIO_NUM_9;
constexpr gpio_num_t PIN_BATT_CHG     = GPIO_NUM_3;

// --- LCD (ILI9806E on SPI3, 5 MHz, 9-bit SPI) ---
constexpr gpio_num_t PIN_LCD_BACKLIGHT = GPIO_NUM_45;
constexpr gpio_num_t PIN_LCD_RESET     = GPIO_NUM_13;
constexpr gpio_num_t PIN_LCD_CS        = GPIO_NUM_12;
constexpr gpio_num_t PIN_LCD_SPI_CLK   = GPIO_NUM_11;
constexpr gpio_num_t PIN_LCD_SPI_D0    = GPIO_NUM_10;

// --- FPGA Control & Quad SPI (SPI2) ---
constexpr gpio_num_t PIN_FPGA_POWER     = GPIO_NUM_46;
constexpr gpio_num_t PIN_FPGA_INIT_B    = GPIO_NUM_18;
constexpr gpio_num_t PIN_FPGA_DONE      = GPIO_NUM_16;
constexpr gpio_num_t PIN_FPGA_PROGRAM_B = GPIO_NUM_17;
constexpr gpio_num_t PIN_FPGA_SPI_CS    = GPIO_NUM_21;
constexpr gpio_num_t PIN_FPGA_SPI_CLK   = GPIO_NUM_48;
constexpr gpio_num_t PIN_FPGA_SPI_D0    = GPIO_NUM_34;
constexpr gpio_num_t PIN_FPGA_SPI_D1    = GPIO_NUM_33;
constexpr gpio_num_t PIN_FPGA_SPI_D2    = GPIO_NUM_47;
constexpr gpio_num_t PIN_FPGA_SPI_D3    = GPIO_NUM_26;

// --- I2C0 (400 kHz: PCF8563 RTC @ 0x51, BQ27427, LSM6DS3TRC, TLV320DAC3101) ---
constexpr gpio_num_t PIN_I2C_SCL       = GPIO_NUM_4;
constexpr gpio_num_t PIN_I2C_SDA       = GPIO_NUM_5;
constexpr gpio_num_t PIN_DAC_RESET     = GPIO_NUM_7;
constexpr uint8_t    I2C_ADDR_RTC      = 0x51;

// --- SDMMC (4-bit SDIO) ---
constexpr gpio_num_t PIN_SDIO_CLK      = GPIO_NUM_38;
constexpr gpio_num_t PIN_SDIO_CMD      = GPIO_NUM_37;
constexpr gpio_num_t PIN_SDIO_D0       = GPIO_NUM_39;
constexpr gpio_num_t PIN_SDIO_D1       = GPIO_NUM_40;
constexpr gpio_num_t PIN_SDIO_D2       = GPIO_NUM_35;
constexpr gpio_num_t PIN_SDIO_D3       = GPIO_NUM_36;
constexpr gpio_num_t PIN_SD_DETECT     = GPIO_NUM_41;

// --- Cartridge Slot ---
constexpr gpio_num_t PIN_CART_SWITCH   = GPIO_NUM_14;
constexpr gpio_num_t PIN_CART_POWER    = GPIO_NUM_15;

// --- FPGA Register Map ---
namespace reg {
    constexpr uint32_t INFO_FRAMEWORK_VER = 0xF100'0000;
    constexpr uint32_t INFO_SYSCLK_HZ     = 0xF100'0004;
    constexpr uint32_t INFO_VIDEO_DIM     = 0xF100'0100;
    constexpr uint32_t INFO_VIDEO_DEPTH   = 0xF100'0104;
    constexpr uint32_t INFO_INPUT_CAPS    = 0xF100'0108;

    constexpr uint32_t CTRL_IRQ_ENABLE    = 0xF100'1000;
    constexpr uint32_t CTRL_IRQ_PENDING   = 0xF100'1004;
    constexpr uint32_t CTRL_BUTTON_FORCE  = 0xF100'1008;
    constexpr uint32_t CTRL_DOCK          = 0xF100'100C;
    constexpr uint32_t CTRL_FOCUS         = 0xF100'1010;
    constexpr uint32_t CTRL_VIBRATE       = 0xF100'1014;
    constexpr uint32_t CTRL_VIDEO_FILTER  = 0xF100'1018;
    // [GHogan42] Display registers. Only present in bitstreams built with fpga/ghogan42_display/ patch
    // (stock framework bitstreams ignore writes and read back 0).
    constexpr uint32_t CTRL_GH_COLOR_FIX    = 0xF100'1020; // 0=None 1=D75 2=Custom1 3=Custom2
    constexpr uint32_t CTRL_GH_PIXEL_EFFECT = 0xF100'1024; // hw mode 0..11 (see core_launcher)
    constexpr uint32_t CTRL_GH_DMG_SHADOW_BG= 0xF100'1028; // 0x00RRGGBB DMG shadow background

    constexpr uint32_t CTRL_CMD_HOST      = 0xF100'1100;
    constexpr uint32_t CTRL_CMD_CORE      = 0xF100'1104;

    constexpr uint32_t CTRL_INPUT_SLOT_BASE   = 0xF100'1400; // 4 slots x 16 bytes (0x10 stride)
    constexpr uint32_t CTRL_INPUT_RUMBLE_BASE = 0xF100'1500;

    constexpr uint32_t STATUS_BUTTON      = 0xF100'2000;
    constexpr uint32_t STATUS_CART_SWITCH = 0xF100'2004;

    constexpr uint32_t CMD_HOST_BASE      = 0xF000'0000;
    constexpr uint32_t CMD_CORE_BASE      = 0xF000'1000;
    constexpr uint32_t OVERLAY_BASE       = 0xF200'0000;

    namespace dock {
        constexpr uint32_t DOCKED              = 1u << 0;
        constexpr uint32_t USE_INTERNAL_SCREEN = 1u << 1;
    } // namespace dock

    namespace input_caps {
        constexpr uint32_t NUM_SLOTS_MASK = 0x0Fu;
        constexpr uint32_t RUMBLE         = 1u << 6;
        constexpr uint32_t EXTENDED       = 1u << 7;
    } // namespace input_caps

    namespace irq {
        constexpr uint32_t CORE_VBLANK        = 1u << 0;
        constexpr uint32_t BUTTON             = 1u << 1;
        constexpr uint32_t SPI_REQ_OVERFLOW   = 1u << 2;
        constexpr uint32_t SPI_RESP_UNDERFLOW = 1u << 3;
        constexpr uint32_t CORE_REQUEST       = 1u << 4;
    } // namespace irq

    // Custom Pip-Boy CRT menu bitstream (boot_crt.bit.hs) hardware audio synth
    namespace crt_audio {
        constexpr uint32_t BASE           = 0x0700'0000;
        constexpr uint32_t MAGIC          = BASE + 0x00;
        constexpr uint32_t CTRL           = BASE + 0x04;
        constexpr uint32_t VOL            = BASE + 0x08;
        constexpr uint32_t TRIG           = BASE + 0x0C;
        constexpr uint32_t STATUS         = BASE + 0x10;

        constexpr uint32_t MAGIC_EXPECTED = 0x4352'5431; // "CRT1"
        constexpr uint32_t CTRL_MASTER    = 1u << 0;
        constexpr uint32_t CTRL_HUM       = 1u << 1;
        constexpr uint32_t CTRL_SFX       = 1u << 2;
        constexpr uint32_t DEFAULT_VOL    = 0x0000'E600; // static=0x00, sfx=0xE6, hum=0x00 (SFX only, zero idle hiss)

        constexpr uint32_t SFX_STOP       = 0u;
        constexpr uint32_t SFX_POWER_ON   = 1u;
        constexpr uint32_t SFX_POWER_OFF  = 2u;
        constexpr uint32_t SFX_NAV_TICK   = 3u;
        constexpr uint32_t SFX_CONFIRM    = 4u;
        constexpr uint32_t SFX_BACK       = 5u;
    } // namespace crt_audio

    // Unified launcher bitstream hardware PCM audio FIFO (0x0700_0020..0x0700_1FFF)
    namespace pcm_audio {
        constexpr uint32_t BASE           = 0x0700'0000;
        constexpr uint32_t MAGIC          = BASE + 0x0020;
        constexpr uint32_t CTRL           = BASE + 0x0024;
        constexpr uint32_t STATUS         = BASE + 0x0028;
        constexpr uint32_t DATA_WINDOW    = BASE + 0x1000; // 4 KiB burst-write window (up to 1024 words/xfer)

        constexpr uint32_t MAGIC_EXPECTED = 0x5043'4D31; // "PCM1"
        constexpr uint32_t CTRL_EN        = 1u << 0;
        constexpr uint32_t CTRL_STEREO    = 1u << 1;
        constexpr uint32_t RATE_48K       = 0u << 2;
        constexpr uint32_t RATE_24K       = 1u << 2;
        constexpr uint32_t RATE_16K       = 2u << 2;
        constexpr uint32_t RATE_12K       = 3u << 2;
        constexpr uint32_t CTRL_CLEAR     = 1u << 4;
        constexpr uint32_t VOL_SHIFT      = 8u;
        constexpr uint32_t FIFO_CAPACITY  = 4096u; // 32-bit words (8192 mono or 4096 stereo samples)
    } // namespace pcm_audio
} // namespace reg

// --- ARGB1555 Pixel Helper ---
constexpr uint16_t rgb888_to_argb1555(uint8_t r, uint8_t g, uint8_t b, bool opaque = true) {
    return (opaque ? 0x8000u : 0x0000u)
         | ((static_cast<uint16_t>(r) & 0xF8u) << 7)
         | ((static_cast<uint16_t>(g) & 0xF8u) << 2)
         | ((static_cast<uint16_t>(b) & 0xF8u) >> 3);
}

} // namespace gamebub::rev4
