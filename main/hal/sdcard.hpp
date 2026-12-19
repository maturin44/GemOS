#pragma once

#include "hal/usb_dock.hpp"

#include <string>
#include <esp_err.h>
#include <sdmmc_cmd.h>
#include <tinyusb_msc.h>

namespace gamebub::hal {

class SdCard {
public:
    esp_err_t mount(const char* mount_point = "/sdcard");
    void unmount();
    bool is_mounted() const { return card_ != nullptr; }

    // Convert a VFS path under the mounted SD card (e.g. "/sdcard/roms/disk.hdf")
    // into its native FatFs path (e.g. "1:/roms/disk.hdf") for unsigned 32-bit (0..4 GiB-1) I/O.
    static bool to_fatfs_path(const std::string& vfs_path, std::string& out_fat_path);

    esp_err_t begin_usb_msc(UsbDock& usb);
    esp_err_t end_usb_msc(UsbDock& usb);
    bool is_usb_msc_active() const { return usb_msc_active_; }
    const char* last_usb_error() const { return last_usb_err_; }

    // Briefly initializes then releases the SD card so its internal controller enters
    // low-power standby before cold-boot deep sleep.
    static void init_idle();

    // Mounts the stock read-only internal flash 'system_data' FAT partition at /system
    static esp_err_t mount_system_data(const char* mount_point = "/system");

private:
    sdmmc_card_t*                card_{nullptr};
    sdmmc_card_t*                usb_card_{nullptr};
    tinyusb_msc_storage_handle_t msc_hdl_{nullptr};
    bool                         msc_driver_installed_{false};
    bool                         usb_msc_active_{false};
    UsbMode                      prev_usb_mode_{UsbMode::DockAndConsole};
    const char*                  mount_point_{"/sdcard"};
    char                         last_usb_err_[128]{};
};

} // namespace gamebub::hal
