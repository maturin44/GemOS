#include "hal/sdcard.hpp"
#include "hal/board_rev4.hpp"
#include "hal/usb_console.hpp"

#include <cstdlib>
#include <driver/sdmmc_host.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <tinyusb.h>
#include <tinyusb_default_config.h>
#include <tinyusb_msc.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "sdcard";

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

    // 3. Expose SD card via TinyUSB v2.4+ Mass Storage API
    tinyusb_msc_storage_config_t msc_cfg{};
    msc_cfg.medium.card = usb_card_;
    err = tinyusb_msc_new_storage_sdmmc(&msc_cfg, &msc_hdl_);
    if (err != ESP_OK) {
        std::free(usb_card_);
        usb_card_ = nullptr;
        sdmmc_host_deinit();
        mount(mount_point_);
        return err;
    }

    // Cleanly detach USB Serial/JTAG before TinyUSB OTG claims the internal PHY
    usb_serial_jtag_prepare_for_otg();

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        tinyusb_msc_delete_storage(msc_hdl_);
        msc_hdl_ = nullptr;
        std::free(usb_card_);
        usb_card_ = nullptr;
        sdmmc_host_deinit();
        usb_serial_jtag_restore(false);
        mount(mount_point_);
        return err;
    }

    usb_msc_active_ = true;
    ESP_LOGI(TAG, "USB Mass Storage active");
    return ESP_OK;
}

esp_err_t SdCard::end_usb_msc() {
    if (!usb_msc_active_) return ESP_OK;

    if (msc_hdl_) {
        tinyusb_msc_delete_storage(msc_hdl_);
        msc_hdl_ = nullptr;
    }
    tinyusb_driver_uninstall();

    if (usb_card_) {
        std::free(usb_card_);
        usb_card_ = nullptr;
    }
    sdmmc_host_deinit();
    usb_msc_active_ = false;

    // Restore internal USB PHY back from USB OTG to USB Serial/JTAG so host COM port returns
    usb_serial_jtag_restore(false);

    ESP_LOGI(TAG, "USB Mass Storage stopped, remounting SD card");
    return mount(mount_point_);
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
