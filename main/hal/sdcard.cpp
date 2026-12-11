#include "hal/sdcard.hpp"
#include "hal/board_rev4.hpp"
#include "hal/crash_log.hpp"
#include "hal/usb_dock.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <driver/sdmmc_host.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdmmc_cmd.h>
#include <tinyusb_msc.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "sdcard";

static void msc_noop_event_cb(tinyusb_msc_storage_handle_t, tinyusb_msc_event_t*, void*) {}

static sdmmc_slot_config_t make_sd_slot_cfg() {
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
    return slot_cfg;
}

void SdCard::init_idle() {
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    sdmmc_slot_config_t slot_cfg = make_sd_slot_cfg();
    if (sdmmc_host_init() != ESP_OK) return;
    if (sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot_cfg) == ESP_OK) {
        auto* tmp = static_cast<sdmmc_card_t*>(std::calloc(1, sizeof(sdmmc_card_t)));
        if (tmp) {
            if (sdmmc_card_init(&host, tmp) == ESP_OK) {
                sdmmc_card_deinit(tmp);
            }
            std::free(tmp);
        }
    }
    sdmmc_host_deinit();
}

esp_err_t SdCard::mount(const char* mount_point) {
    mount_point_ = mount_point;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg{};
    mount_cfg.format_if_mount_failed = false;
    mount_cfg.max_files              = 24;
    mount_cfg.allocation_unit_size   = 16 * 1024;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    sdmmc_slot_config_t slot_cfg = make_sd_slot_cfg();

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

esp_err_t SdCard::begin_usb_msc(UsbDock& usb) {
    if (usb_msc_active_) return ESP_OK;
    last_usb_err_[0] = '\0';

    // Remember active USB mode (DockAndConsole normally, or SerialJtag if enabled in Diagnostics)
    prev_usb_mode_ = (usb.mode() == UsbMode::SerialJtag) ? UsbMode::SerialJtag : UsbMode::DockAndConsole;

    // 1. Release SD card from FatFs and initialize raw SDMMC handle BEFORE detaching USB so
    //    diagnostic logs flush over COM9 and SD failures never unnecessarily bounce USB.
    crash_log_set_stage("msc:unmount");
    unmount();
    vTaskDelay(pdMS_TO_TICKS(50));

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    sdmmc_slot_config_t slot_cfg = make_sd_slot_cfg();
    bool usb_detached = false;
    bool card_inited  = false;

    auto fail_step = [&](const char* step, esp_err_t e, bool deinit_host) -> esp_err_t {
        std::snprintf(last_usb_err_, sizeof(last_usb_err_), "%s: %s", step, esp_err_to_name(e));
        if (msc_hdl_) {
            tinyusb_msc_delete_storage(msc_hdl_);
            msc_hdl_ = nullptr;
        }
        if (msc_driver_installed_) {
            tinyusb_msc_uninstall_driver();
            msc_driver_installed_ = false;
        }
        if (usb_card_) {
            if (card_inited) {
                sdmmc_card_deinit(usb_card_);
                card_inited = false;
            }
            std::free(usb_card_);
            usb_card_ = nullptr;
        }
        if (deinit_host) {
            sdmmc_host_deinit();
        }
        if (usb_detached) {
            usb.set_mode(prev_usb_mode_);
        }
        crash_log_clear_stage();
        ESP_LOGE(TAG, "USB MSC start failed at %s", last_usb_err_);
        mount(mount_point_);
        return e;
    };

    crash_log_set_stage("msc:sdmmc_host");
    esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK) return fail_step("sdmmc_host", err, false);

    crash_log_set_stage("msc:sdmmc_slot");
    err = sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot_cfg);
    if (err != ESP_OK) return fail_step("sdmmc_slot", err, true);

    usb_card_ = static_cast<sdmmc_card_t*>(std::calloc(1, sizeof(sdmmc_card_t)));
    if (!usb_card_) return fail_step("card_alloc", ESP_ERR_NO_MEM, true);

    crash_log_set_stage("msc:card_init");
    err = sdmmc_card_init(&host, usb_card_);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "USB MSC sdmmc_card_init(40MHz) failed (%s), retrying...", esp_err_to_name(err));
        sdmmc_card_deinit(usb_card_);
        vTaskDelay(pdMS_TO_TICKS(100));
        std::memset(usb_card_, 0, sizeof(sdmmc_card_t));
        err = sdmmc_card_init(&host, usb_card_);
        if (err != ESP_OK) {
            sdmmc_card_deinit(usb_card_);
            host.max_freq_khz = SDMMC_FREQ_DEFAULT;
            std::memset(usb_card_, 0, sizeof(sdmmc_card_t));
            err = sdmmc_card_init(&host, usb_card_);
        }
    }
    if (err != ESP_OK) return fail_step("card_init", err, true);
    card_inited = true;

    ESP_LOGI(TAG, "USB MSC SD ready (sectors=%lu, blk=%u, dma_free=%u, dma_largest=%u); switching USB to Pure MSC",
             static_cast<unsigned long>(usb_card_->csd.capacity),
             static_cast<unsigned>(usb_card_->csd.sector_size),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)));
    // Give the host COM monitor a brief window to receive the pre-switch status line before SE0
    vTaskDelay(pdMS_TO_TICKS(40));

    // 2. Stop active TinyUSB or Serial/JTAG session before registering MSC storage
    crash_log_set_stage("msc:usb_off");
    usb.set_mode(UsbMode::Off);
    usb_detached = true;

    // 3. Install TinyUSB MSC driver with auto_mount_off=1 so Windows Eject and
    //    tud_umount_cb() never mount /data behind our back while we own the SD lifecycle.
    crash_log_set_stage("msc:drv_init");
    tinyusb_msc_driver_config_t drv_cfg{};
    drv_cfg.user_flags.auto_mount_off = 1;
    drv_cfg.callback                  = &msc_noop_event_cb;
    drv_cfg.callback_arg              = nullptr;
    err = tinyusb_msc_install_driver(&drv_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return fail_step("msc_drv", err, true);
    msc_driver_installed_ = (err == ESP_OK);

    crash_log_set_stage("msc:storage_new");
    tinyusb_msc_storage_config_t msc_cfg{};
    msc_cfg.medium.card          = usb_card_;
    msc_cfg.mount_point          = TINYUSB_MSC_STORAGE_MOUNT_USB;
    msc_cfg.fat_fs.do_not_format = true;
    err = tinyusb_msc_new_storage_sdmmc(&msc_cfg, &msc_hdl_);
    if (err != ESP_OK) return fail_step("msc_storage", err, true);

    // 4. Reinstall TinyUSB in pure single-interface MassStorage mode (distinct VID/PID & BOT hex serial)
    crash_log_set_stage("msc:usb_msc");
    err = usb.set_mode(UsbMode::MassStorage);
    if (err != ESP_OK) return fail_step("usb_msc", err, true);

    crash_log_set_stage("msc:active");
    ESP_LOGI(TAG, "USB Mass Storage active (Pure MSC, sectors=%lu, blk=%u)",
             static_cast<unsigned long>(usb_card_->csd.capacity),
             static_cast<unsigned>(usb_card_->csd.sector_size));
    usb_msc_active_ = true;
    return ESP_OK;
}

esp_err_t SdCard::end_usb_msc(UsbDock& usb) {
    if (!usb_msc_active_) return ESP_OK;

    // 1. Disconnect USB & uninstall TinyUSB FIRST so no SCSI task touches MSC storage
    crash_log_set_stage("msc:end_usb_off");
    usb.set_mode(UsbMode::Off);

    crash_log_set_stage("msc:end_del");
    esp_err_t del_err = ESP_OK;
    if (msc_hdl_) {
        del_err = tinyusb_msc_delete_storage(msc_hdl_);
        msc_hdl_ = nullptr;
    }
    crash_log_set_stage("msc:end_uninst");
    if (msc_driver_installed_) {
        tinyusb_msc_uninstall_driver();
        msc_driver_installed_ = false;
    }
    crash_log_set_stage("msc:end_sd_deinit");
    if (usb_card_) {
        sdmmc_card_deinit(usb_card_);
        std::free(usb_card_);
        usb_card_ = nullptr;
    }
    esp_err_t sd_deinit_err = sdmmc_host_deinit();
    usb_msc_active_ = false;

    // 2. Restore previous USB mode (Dock + CDC Console normally)
    crash_log_set_stage("msc:end_usb_rest");
    usb.set_mode(prev_usb_mode_);

    ESP_LOGI(TAG, "USB Mass Storage stopped (msc_del=%s, sd_deinit=%s), remounting SD",
             esp_err_to_name(del_err), esp_err_to_name(sd_deinit_err));

    crash_log_set_stage("msc:end_remount");
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_err_t err = mount(mount_point_);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Initial SD remount failed (%s), retrying...", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(150));
        err = mount(mount_point_);
    }
    crash_log_clear_stage();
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
