#pragma once

namespace gamebub::hal {

// Official Game Bub v1.1.0 deep-sleep 1-second power-on hold support.
class DeepSleep {
public:
    // Called early in app_main() right after nvs_flash_init().
    // If enabled_in_nvs is true and this is a cold power-on reset, puts the SD card
    // into standby and immediately enters deep sleep so the RTC wake stub requires
    // a continuous ~1-second power button hold to wake. Otherwise releases pad holds.
    static void confirm_power_on(bool enabled_in_nvs);

    // Release all digital and RTC pad holds latched during deep sleep.
    static void release_holds();

    // Isolate unpowered pins (FPGA/LCD/cart), hold LED/FPGA_POWER/DAC_RESET low,
    // arm the RTC wake stub on PIN_BTN_POWER (EXT0 low), and enter deep sleep.
    [[noreturn]] static void enter();
};

} // namespace gamebub::hal
