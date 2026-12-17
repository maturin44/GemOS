#include "hal/sdcard.hpp"
#include "hal/board_rev4.hpp"
#include "hal/usb_dock.hpp"
#include "ui/i18n.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <diskio_impl.h>
#include <diskio_sdmmc.h>
#include <driver/sdmmc_host.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdmmc_cmd.h>
#include <tinyusb_msc.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "sdcard";

static std::atomic<int>         s_sd_pdrv{-1};
static std::atomic<const char*> s_sd_mount_point{"/sdcard"};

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
    if (card_) return ESP_OK;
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
        s_sd_pdrv.store(-1, std::memory_order_release);
        return err;
    }

    const BYTE pdrv = card_ ? ff_diskio_get_pdrv_card(card_) : FF_DRV_NOT_USED;
    s_sd_mount_point.store(mount_point_, std::memory_order_release);
    s_sd_pdrv.store((pdrv != FF_DRV_NOT_USED) ? static_cast<int>(pdrv) : -1,
                    std::memory_order_release);

    ESP_LOGI(TAG, "Mounted SD card (%s) at %s (FatFs %d:)",
             card_->cid.name, mount_point_, s_sd_pdrv.load(std::memory_order_relaxed));
    return ESP_OK;
}

void SdCard::unmount() {
    s_sd_pdrv.store(-1, std::memory_order_release);
    if (card_) {
        esp_vfs_fat_sdcard_unmount(mount_point_, card_);
        card_ = nullptr;
    }
}

bool SdCard::to_fatfs_path(const std::string& vfs_path, std::string& out_fat_path) {
    const int pdrv = s_sd_pdrv.load(std::memory_order_acquire);
    if (pdrv < 0 || pdrv > 9) return false;
    const char* mp = s_sd_mount_point.load(std::memory_order_acquire);
    if (!mp || mp[0] == '\0') return false;

    size_t mp_len = std::strlen(mp);
    while (mp_len > 1 && mp[mp_len - 1] == '/') --mp_len;
    if (vfs_path.size() < mp_len || vfs_path.compare(0, mp_len, mp, mp_len) != 0) {
        return false;
    }

    char drv[3] = {static_cast<char>('0' + pdrv), ':', '\0'};
    if (vfs_path.size() == mp_len) {
        out_fat_path.assign(drv);
        out_fat_path.push_back('/');
        return true;
    }
    if (vfs_path[mp_len] != '/') {
        return false;
    }
    out_fat_path.assign(drv);
    out_fat_path.append(vfs_path, mp_len, std::string::npos);
    while (out_fat_path.size() > 3 && out_fat_path.back() == '/') {
        out_fat_path.pop_back();
    }
    return true;
}

esp_err_t SdCard::begin_usb_msc(UsbDock& usb) {
    if (usb_msc_active_) return ESP_OK;
    last_usb_err_[0] = '\0';

    // Remember active USB mode (DockAndConsole normally, or SerialJtag if enabled in Diagnostics)
    prev_usb_mode_ = (usb.mode() == UsbMode::SerialJtag) ? UsbMode::SerialJtag : UsbMode::DockAndConsole;

    // 1. Release SD card from FatFs and initialize raw SDMMC handle BEFORE detaching USB so
    //    SD failures never unnecessarily bounce the active USB connection.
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
        ESP_LOGE(TAG, "USB MSC start failed at %s", last_usb_err_);
        mount(mount_point_);
        return e;
    };

    esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK) return fail_step(TRW("SD host init", 16), err, false);

    err = sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot_cfg);
    if (err != ESP_OK) return fail_step(TRW("SD slot init", 16), err, true);

    usb_card_ = static_cast<sdmmc_card_t*>(std::calloc(1, sizeof(sdmmc_card_t)));
    if (!usb_card_) return fail_step(TRW("Out of memory", 16), ESP_ERR_NO_MEM, true);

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
    if (err != ESP_OK) return fail_step(TRW("SD card init", 16), err, true);
    card_inited = true;

    // 2. Stop active TinyUSB or Serial/JTAG session before registering MSC storage
    usb.set_mode(UsbMode::Off);
    usb_detached = true;

    // 3. Install TinyUSB MSC driver with auto_mount_off=1 so Windows Eject and
    //    tud_umount_cb() never mount /data behind our back while we own the SD lifecycle.
    tinyusb_msc_driver_config_t drv_cfg{};
    drv_cfg.user_flags.auto_mount_off = 1;
    drv_cfg.callback                  = &msc_noop_event_cb;
    drv_cfg.callback_arg              = nullptr;
    err = tinyusb_msc_install_driver(&drv_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return fail_step(TRW("USB MSC driver", 16), err, true);
    msc_driver_installed_ = (err == ESP_OK);

    tinyusb_msc_storage_config_t msc_cfg{};
    msc_cfg.medium.card          = usb_card_;
    msc_cfg.mount_point          = TINYUSB_MSC_STORAGE_MOUNT_USB;
    msc_cfg.fat_fs.do_not_format = true;
    err = tinyusb_msc_new_storage_sdmmc(&msc_cfg, &msc_hdl_);
    if (err != ESP_OK) return fail_step(TRW("USB storage", 16), err, true);

    // 4. Reinstall TinyUSB in pure single-interface MassStorage mode (distinct VID/PID & BOT hex serial)
    err = usb.set_mode(UsbMode::MassStorage);
    if (err != ESP_OK) return fail_step(TRW("USB MSC mode", 16), err, true);

    ESP_LOGI(TAG, "USB Mass Storage active (sectors=%lu, blk=%u)",
             static_cast<unsigned long>(usb_card_->csd.capacity),
             static_cast<unsigned>(usb_card_->csd.sector_size));
    usb_msc_active_ = true;
    return ESP_OK;
}

esp_err_t SdCard::end_usb_msc(UsbDock& usb) {
    if (!usb_msc_active_) return ESP_OK;

    // 1. Disconnect USB & uninstall TinyUSB FIRST so no SCSI task touches MSC storage
    usb.set_mode(UsbMode::Off);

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
        sdmmc_card_deinit(usb_card_);
        std::free(usb_card_);
        usb_card_ = nullptr;
    }
    esp_err_t sd_deinit_err = sdmmc_host_deinit();
    usb_msc_active_ = false;

    // 2. Restore previous USB mode (Dock + CDC Console normally)
    usb.set_mode(prev_usb_mode_);

    ESP_LOGI(TAG, "USB Mass Storage stopped (msc_del=%s, sd_deinit=%s), remounting SD",
             esp_err_to_name(del_err), esp_err_to_name(sd_deinit_err));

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
