idf_component_register(
    SRCS
        "main.cpp"
        "panic_capture.cpp"
        "nothrow_new.cpp"
        "hal/fpga_bus.cpp"
        "hal/lcd_ili9806e.cpp"
        "hal/backlight.cpp"
        "hal/dac.cpp"
        "hal/input.cpp"
        "hal/sdcard.cpp"
        "hal/rtc.cpp"
        "hal/fuel_gauge.cpp"
        "hal/imu.cpp"
        "hal/usb_console.cpp"
        "hal/usb_dock.cpp"
        "hal/flashgbx.cpp"
        "hal/lk_cart_client.cpp"
        "hal/deep_sleep.cpp"
        "core/heatshrink.cpp"
        "core/rom_index.cpp"
        "core/rom_overrides.cpp"
        "core/core_registry.cpp"
        "core/core_launcher.cpp"
        "core/cheats.cpp"
        "net/wifi_mgr.cpp"
        "net/paged_inflate.cpp"
        "net/scraper.cpp"
        "net/ra_mem.cpp"
        "net/ra_client.cpp"
        "ui/menu_renderer.cpp"
        "ui/boot_screen.cpp"
        "ui/i18n.cpp"
        "ui/font_unicode.cpp"
    INCLUDE_DIRS "."
    EMBED_FILES
        "assets/boot_crt.bit.hs"
    REQUIRES
        efuse
        esp_driver_gpio
        esp_driver_spi
        esp_driver_i2c
        esp_driver_sdmmc
        esp_driver_ledc
        esp_driver_usb_serial_jtag
        esp_wifi
        esp_http_client
        esp-tls
        mbedtls
        nvs_flash
        fatfs
        sdmmc
        esp_netif
        esp_event
        esp_timer
        lwip
        wear_levelling
        esp_tinyusb
        rcheevos
)

target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu++20 -Wall -Wextra -Wno-missing-field-initializers)
target_compile_definitions(${COMPONENT_LIB} PRIVATE GEM_OS_VERSION="${PROJECT_VER}")

# Capture the crash site (PC / cause / backtrace) in RTC memory on panic; shown in the next boot banner.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
