#include "hal/sdcard.hpp"
#include "hal/board_rev4.hpp"
#include "hal/usb_console.hpp"

#include <cstdlib>
#include <driver/sdmmc_host.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/usb_dwc_struct.h>
#include <soc/usb_wrap_struct.h>
#include <tinyusb.h>
#include <tinyusb_default_config.h>
#include <tinyusb_msc.h>
#include <tusb.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "sdcard";

static void msc_noop_event_cb(tinyusb_msc_storage_handle_t, tinyusb_msc_event_t*, void*) {}

esp_err_t SdCard::mount(const char* mount_point) {
    mount_point_ = mount_point;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg{};
    mount_cfg.format_if_mount_failed = false;
    mount_cfg.max_files              = 24;
    mount_cfg.allocation_unit_size   = 16 * 1024;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    sdmmc_slot_config_t slot_cfg = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_cfg.width = 4;
    slot_cfg.clk   = PIN_SDIO_CLK;
    slot_cfg.cmd   = PIN_SDIO_CMD;
    slot_cfg.d0    = PIN_SDIO_D0;
    slot_cfg.d1    = PIN_SDIO_D1;
    slot_cfg.d2    = PIN_SDIO_D2;
    slot_cfg.d3    = PIN_SDIO_D3;
    slot_cfg.cd    = PIN_SD_DETECT;
    slot_cfg.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(mount_point_, &host, &slot_cfg, &mount_cfg, &card_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
        card_ = nullptr;
        return err;
    }

    ESP_LOGI(TAG, "Mounted SD card (%s) at %s", card_->cid.name, mount_point_);
    return ESP_OK;
}

void SdCard::unmount() {
    if (card_) {
        esp_vfs_fat_sdcard_unmount(mount_point_, card_);
        card_ = nullptr;
    }
}

esp_err_t SdCard::begin_usb_msc() {
    if (usb_msc_active_) return ESP_OK;

    // 1. Release SD card from FatFs so the PC has exclusive block-level access
    unmount();

    // 2. Initialize raw SDMMC card handle for TinyUSB MSC
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    sdmmc_slot_config_t slot_cfg = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_cfg.width = 4;
    slot_cfg.clk   = PIN_SDIO_CLK;
    slot_cfg.cmd   = PIN_SDIO_CMD;
    slot_cfg.d0    = PIN_SDIO_D0;
    slot_cfg.d1    = PIN_SDIO_D1;
    slot_cfg.d2    = PIN_SDIO_D2;
    slot_cfg.d3    = PIN_SDIO_D3;
    slot_cfg.cd    = PIN_SD_DETECT;
    slot_cfg.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK) { mount(mount_point_); return err; }

    err = sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot_cfg);
    if (err != ESP_OK) { sdmmc_host_deinit(); mount(mount_point_); return err; }

    usb_card_ = static_cast<sdmmc_card_t*>(std::calloc(1, sizeof(sdmmc_card_t)));
    if (!usb_card_) { sdmmc_host_deinit(); mount(mount_point_); return ESP_ERR_NO_MEM; }

    err = sdmmc_card_init(&host, usb_card_);
    if (err != ESP_OK) {
        std::free(usb_card_);
        usb_card_ = nullptr;
        sdmmc_host_deinit();
        mount(mount_point_);
        return err;
    }

    // 3. Install TinyUSB MSC driver with auto_mount_off=1 so Windows Eject and
    //    tud_umount_cb() never mount /data behind our back (or touch FatFs/SDMMC
    //    from the TinyUSB task) while we own the SD lifecycle ourselves.
    tinyusb_msc_driver_config_t drv_cfg{};
    drv_cfg.user_flags.auto_mount_off = 1;
    drv_cfg.callback                  = &msc_noop_event_cb;
    drv_cfg.callback_arg              = nullptr;
    err = tinyusb_msc_install_driver(&drv_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        std::free(usb_card_);
        usb_card_ = nullptr;
        sdmmc_host_deinit();
        mount(mount_point_);
        return err;
    }
    msc_driver_installed_ = (err == ESP_OK);

    tinyusb_msc_storage_config_t msc_cfg{};
    msc_cfg.medium.card          = usb_card_;
    msc_cfg.mount_point          = TINYUSB_MSC_STORAGE_MOUNT_USB;
    msc_cfg.fat_fs.do_not_format = true;
    err = tinyusb_msc_new_storage_sdmmc(&msc_cfg, &msc_hdl_);
    if (err != ESP_OK) {
        if (msc_driver_installed_) {
            tinyusb_msc_uninstall_driver();
            msc_driver_installed_ = false;
        }
        std::free(usb_card_);
        usb_card_ = nullptr;
        sdmmc_host_deinit();
        mount(mount_point_);
        return err;
    }

    ESP_LOGI(TAG, "Starting USB Mass Storage (detaching USB Serial/JTAG console)");

    // Cleanly detach USB Serial/JTAG before TinyUSB OTG claims the internal PHY
    usb_serial_jtag_prepare_for_otg();

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        tinyusb_msc_delete_storage(msc_hdl_);
        msc_hdl_ = nullptr;
        if (msc_driver_installed_) {
            tinyusb_msc_uninstall_driver();
            msc_driver_installed_ = false;
        }
        std::free(usb_card_);
        usb_card_ = nullptr;
        sdmmc_host_deinit();
        usb_serial_jtag_restore(false);
        mount(mount_point_);
        return err;
    }

    usb_msc_active_ = true;
    return ESP_OK;
}

esp_err_t SdCard::end_usb_msc() {
    if (!usb_msc_active_) return ESP_OK;

    // 1. Disconnect USB OTG while the TinyUSB task is still alive so the host stops
    //    sending new SCSI transfers and any queued deferred SDMMC writes complete cleanly
    //    before tinyusb_driver_uninstall() deletes the TinyUSB task.
    if (tud_inited()) {
        tud_disconnect();
    }
    vTaskDelay(pdMS_TO_TICKS(150));

    // 2. Force USB_WRAP AHB/PHY clocks ON and clear DWC2 clock-gating bits so
    //    dwc2_core_deinit() -> reset_core() cannot stall even if the host suspended
    //    the USB port after Eject.
    USB_WRAP.otg_conf.ahb_clk_force_on = 1;
    USB_WRAP.otg_conf.phy_clk_force_on = 1;
    USB_DWC.pcgcctl_reg.stoppclk       = 0;
    USB_DWC.pcgcctl_reg.gatehclk       = 0;
    USB_DWC.pcgcctl_reg.pwrclmp        = 0;
    USB_DWC.pcgcctl_reg.rstpdwnmodule  = 0;

    // 3. Uninstall TinyUSB FIRST (stops TinyUSB task, resets DWC2, releases USB PHY),
    //    then delete MSC storage and uninstall the MSC driver with zero task races.
    esp_err_t tusb_err = tinyusb_driver_uninstall();

    esp_err_t del_err = ESP_OK;
    if (msc_hdl_) {
        del_err = tinyusb_msc_delete_storage(msc_hdl_);
        msc_hdl_ = nullptr;
    }
    if (msc_driver_installed_) {
        tinyusb_msc_uninstall_driver();
        msc_driver_installed_ = false;
    }

    if (usb_card_) {
        std::free(usb_card_);
        usb_card_ = nullptr;
    }
    esp_err_t sd_deinit_err = sdmmc_host_deinit();
    usb_msc_active_ = false;

    // 4. Restore internal USB PHY back from USB OTG to USB Serial/JTAG so host COM port returns
    usb_serial_jtag_restore(false);

    ESP_LOGI(TAG, "USB Mass Storage stopped (tusb=%s, msc_del=%s, sd_deinit=%s), remounting SD",
             esp_err_to_name(tusb_err), esp_err_to_name(del_err), esp_err_to_name(sd_deinit_err));

    vTaskDelay(pdMS_TO_TICKS(50));
    esp_err_t err = mount(mount_point_);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Initial SD remount failed (%s), retrying...", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(150));
        err = mount(mount_point_);
    }
    return err;
}

esp_err_t SdCard::mount_system_data(const char* mount_point) {
    esp_vfs_fat_mount_config_t cfg{};
    cfg.format_if_mount_failed = false;
    cfg.max_files              = 6;
    cfg.allocation_unit_size   = 4096;

    esp_err_t err = esp_vfs_fat_spiflash_mount_ro(mount_point, "system_data", &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount internal system_data partition: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Mounted internal system_data FAT partition at %s", mount_point);
    return ESP_OK;
}

} // namespace gamebub::hal
