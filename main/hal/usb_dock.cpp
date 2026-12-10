#include "hal/usb_dock.hpp"
#include "hal/board_rev4.hpp"
#include "hal/usb_console.hpp"
#include "version.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <driver/gpio.h>
#include <esp_efuse.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <soc/usb_dwc_struct.h>
#include <soc/usb_wrap_struct.h>
#include <tinyusb.h>
#include <tinyusb_cdc_acm.h>
#include <tinyusb_console.h>
#include <tusb.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "usb_dock";

namespace {

constexpr uint16_t USB_VID_GAMEBUB = 0x1209;
constexpr uint16_t USB_PID_GAMEBUB = 0xB010;
constexpr uint16_t VENDOR_ITF_NUM  = 0;

constexpr uint8_t REQ_GET_INFO           = 0;
constexpr uint8_t REQ_REBOOT             = 1;
constexpr uint8_t REQ_ENABLE_DEBUG       = 2;
constexpr uint8_t REQ_DOCK_BEGIN         = 3;
constexpr uint8_t REQ_GAMEPAD_CONNECT    = 4;
constexpr uint8_t REQ_GAMEPAD_DISCONNECT = 5;
constexpr uint8_t REQ_GAMEPAD_DATA       = 6;
constexpr uint8_t REQ_SCREENSHOT         = 7;
constexpr uint8_t REQ_LCD_DEBUG          = 8;

UsbDock*          s_instance = nullptr;
SemaphoreHandle_t s_mutex    = nullptr;

DockSnapshot      s_snap{};
PendingUsbActions s_pending{};
int64_t           s_deferred_reboot_us = 0;
bool              s_deferred_reboot_dfu = false;
int64_t           s_deferred_debug_us  = 0;
volatile bool     s_vbus_lost_flag     = false;
// VBUS edge tracking (stock interrupt.rs: DockEnd only on a PGOOD good->lost transition)
bool              s_vbus_prev          = false;
int64_t           s_vbus_fall_us       = 0;  // time VBUS was seen going good->lost (0 = none pending)
int64_t           s_susp_since_us      = 0;  // fallback: USB suspended while docked without VBUS
constexpr int64_t kVbusLostDebounceUs  = 50'000;
constexpr int64_t kSuspendUndockUs     = 1'000'000;

// Static descriptor storage kept alive for the lifetime of TinyUSB
tusb_desc_device_t s_desc_device{};
uint8_t            s_desc_config[160]{};
const char*        s_desc_strings[7]{};
uint8_t            s_ctrl_buf[256]{};

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

int16_t read_le16s(const uint8_t* p) {
    uint16_t u = static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    return static_cast<int16_t>(u);
}

void write_le32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void parse_semver(const char* s, uint8_t& major, uint8_t& minor, uint8_t& patch, uint8_t& pre) {
    unsigned maj = 0, min = 0, pat = 0, pre_num = 0;
    if (s) {
        std::sscanf(s, "%u.%u.%u", &maj, &min, &pat);
        const char* dash = std::strchr(s, '-');
        if (dash) {
            for (const char* p = dash + 1; *p; ++p) {
                if (*p >= '0' && *p <= '9') {
                    pre_num = static_cast<unsigned>(std::strtoul(p, nullptr, 10));
                    break;
                }
            }
        }
    }
    major = static_cast<uint8_t>(std::min(maj, 255u));
    minor = static_cast<uint8_t>(std::min(min, 255u));
    patch = static_cast<uint8_t>(std::min(pat, 255u));
    pre   = static_cast<uint8_t>(std::min(pre_num, 255u));
}

void IRAM_ATTR vbus_pgood_isr(void* arg) {
    auto* self = static_cast<UsbDock*>(arg);
    if (self) self->on_vbus_lost_isr();
}

void tinyusb_event_handler(tinyusb_event_t* event, void* arg) {
    auto* self = static_cast<UsbDock*>(arg);
    if (!self || !event) return;
    if (event->id == TINYUSB_EVENT_DETACHED) {
        self->on_usb_detached();
    }
}

} // namespace

UsbDock* UsbDock::instance() {
    return s_instance;
}

bool UsbDock::is_vbus_present() {
    // PIN_VBUS_PGOOD is active-low (0 = VBUS good)
    return gpio_get_level(PIN_VBUS_PGOOD) == 0;
}

bool UsbDock::is_battery_charging() {
    // PIN_BATT_CHG is active-high (1 = charging)
    return gpio_get_level(PIN_BATT_CHG) == 1;
}

esp_err_t UsbDock::init() {
    s_instance = this;
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) return ESP_ERR_NO_MEM;
    }

    // Read Game Bub factory eFuse fields (EFUSE_BLK_USER_DATA reg 0 = HW ver, reg 2 = Serial)
    efuse_hw_ver_ = esp_efuse_read_reg(EFUSE_BLK_USER_DATA, 0);
    efuse_serial_ = esp_efuse_read_reg(EFUSE_BLK_USER_DATA, 2);
    std::snprintf(serial_str_, sizeof(serial_str_), "%08lX", static_cast<unsigned long>(efuse_serial_));

    // Configure VBUS_PGOOD (active-low input w/ pull-up) & BATT_CHG. Any edge wakes the UI task so
    // poll_vbus_undock() can track transitions exactly like stock interrupt.rs (ANYEDGE + prev state).
    gpio_config_t vbus_cfg{};
    vbus_cfg.pin_bit_mask = (1ULL << PIN_VBUS_PGOOD);
    vbus_cfg.mode         = GPIO_MODE_INPUT;
    vbus_cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
    vbus_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    vbus_cfg.intr_type    = GPIO_INTR_ANYEDGE;
    ESP_ERROR_CHECK(gpio_config(&vbus_cfg));
    s_vbus_prev = is_vbus_present();

    gpio_config_t chg_cfg{};
    chg_cfg.pin_bit_mask = (1ULL << PIN_BATT_CHG);
    chg_cfg.mode         = GPIO_MODE_INPUT;
    chg_cfg.pull_up_en   = GPIO_PULLUP_DISABLE;
    chg_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    chg_cfg.intr_type    = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&chg_cfg));

    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err == ESP_OK || isr_err == ESP_ERR_INVALID_STATE) {
        gpio_isr_handler_add(PIN_VBUS_PGOOD, &vbus_pgood_isr, this);
    }

    // Boot directly into Dock + USB CDC Console mode (matches official Game Bub v1.1.0)
    return set_mode(UsbMode::DockAndConsole);
}

void UsbDock::set_notify_task(TaskHandle_t task) {
    notify_task_ = task;
}

void UsbDock::notify_ui() {
    if (notify_task_) {
        xTaskNotifyGive(notify_task_);
    }
}

void IRAM_ATTR UsbDock::on_vbus_lost_isr() {
    s_vbus_lost_flag = true;
    if (notify_task_) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(notify_task_, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

void UsbDock::build_descriptors(UsbMode target_mode) {
    s_desc_strings[0] = "\x09\x04";
    s_desc_strings[1] = "Second Bedroom";
    s_desc_strings[2] = "Game Bub Handheld";
    s_desc_strings[3] = serial_str_;
    s_desc_strings[4] = "CDC Device";
    s_desc_strings[5] = "MSC Device";
    s_desc_strings[6] = "Game Bub Control";

    const uint8_t hw_major = static_cast<uint8_t>((efuse_hw_ver_ >> 16) & 0xFFu);
    const uint8_t hw_minor = static_cast<uint8_t>((efuse_hw_ver_ >> 8) & 0xFFu);
    const uint16_t mode_id = 2u; // Matches stock ConsoleAndVendor & ConsoleAndMassStorage
    const uint16_t bcd_dev = static_cast<uint16_t>(
        (static_cast<uint16_t>(hw_major) << 8) |
        ((static_cast<uint16_t>(hw_minor) & 0x0Fu) << 4) |
        mode_id);

    s_desc_device = {};
    s_desc_device.bLength            = sizeof(tusb_desc_device_t);
    s_desc_device.bDescriptorType    = TUSB_DESC_DEVICE;
    s_desc_device.bcdUSB             = 0x0200;
    s_desc_device.bDeviceClass       = TUSB_CLASS_MISC;
    s_desc_device.bDeviceSubClass    = MISC_SUBCLASS_COMMON;
    s_desc_device.bDeviceProtocol    = MISC_PROTOCOL_IAD;
    s_desc_device.bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE;
    s_desc_device.idVendor           = USB_VID_GAMEBUB;
    s_desc_device.idProduct          = USB_PID_GAMEBUB;
    s_desc_device.bcdDevice          = bcd_dev;
    s_desc_device.iManufacturer      = 1;
    s_desc_device.iProduct           = 2;
    s_desc_device.iSerialNumber      = 3;
    s_desc_device.bNumConfigurations = 1;

    uint8_t* p = s_desc_config;
    size_t pos = 9; // Reserve 9 bytes for Configuration Descriptor header
    uint8_t itf_count = 0;
    uint8_t ep_num    = 0;

    auto append = [&](const uint8_t* bytes, size_t n) {
        std::memcpy(p + pos, bytes, n);
        pos += n;
    };

    // Interface 0: Game Bub Vendor Control (2 Bulk EPs in DockAndConsole, 0 EPs in MassStorage)
    if (target_mode == UsbMode::DockAndConsole) {
        const uint8_t itf = itf_count++;
        const uint8_t ep_out = ++ep_num;
        const uint8_t ep_in  = static_cast<uint8_t>(0x80u | ep_out);
        const uint8_t desc[] = {
            9, TUSB_DESC_INTERFACE, itf, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0x01, 0x00, 6,
            7, TUSB_DESC_ENDPOINT, ep_out, TUSB_XFER_BULK, 64, 0, 0,
            7, TUSB_DESC_ENDPOINT, ep_in,  TUSB_XFER_BULK, 64, 0, 0,
        };
        append(desc, sizeof(desc));
    } else {
        const uint8_t itf = itf_count++;
        const uint8_t desc[] = {
            9, TUSB_DESC_INTERFACE, itf, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0x01, 0x00, 6,
        };
        append(desc, sizeof(desc));
    }

    // Interfaces 1 & 2: CDC ACM serial console (relayed by dock & usable on PC)
    {
        const uint8_t itf = itf_count;
        itf_count = static_cast<uint8_t>(itf_count + 2);
        const uint8_t ep_notif = static_cast<uint8_t>(0x80u | (++ep_num));
        const uint8_t ep_out   = ++ep_num;
        const uint8_t ep_in    = static_cast<uint8_t>(0x80u | ep_out);
        const uint8_t desc[] = {
            // IAD
            8, TUSB_DESC_INTERFACE_ASSOCIATION, itf, 2, TUSB_CLASS_CDC,
            CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, CDC_COMM_PROTOCOL_NONE, 0,
            // CDC Control Interface
            9, TUSB_DESC_INTERFACE, itf, 0, 1, TUSB_CLASS_CDC,
            CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, CDC_COMM_PROTOCOL_NONE, 4,
            // CDC Header
            5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_HEADER, 0x20, 0x01,
            // CDC Call Management
            5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_CALL_MANAGEMENT, 0, static_cast<uint8_t>(itf + 1),
            // CDC ACM
            4, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_ABSTRACT_CONTROL_MANAGEMENT, 6,
            // CDC Union
            5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_UNION, itf, static_cast<uint8_t>(itf + 1),
            // Notification Endpoint (IN)
            7, TUSB_DESC_ENDPOINT, ep_notif, TUSB_XFER_INTERRUPT, 8, 0, 16,
            // CDC Data Interface
            9, TUSB_DESC_INTERFACE, static_cast<uint8_t>(itf + 1), 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0,
            // Data Endpoints (OUT / IN)
            7, TUSB_DESC_ENDPOINT, ep_out, TUSB_XFER_BULK, 64, 0, 0,
            7, TUSB_DESC_ENDPOINT, ep_in,  TUSB_XFER_BULK, 64, 0, 0,
        };
        append(desc, sizeof(desc));
    }

    // Interface 3: Mass Storage (only in MassStorage mode)
    if (target_mode == UsbMode::MassStorage) {
        const uint8_t itf = itf_count++;
        const uint8_t ep_out = ++ep_num;
        const uint8_t ep_in  = static_cast<uint8_t>(0x80u | ep_out);
        const uint8_t desc[] = {
            9, TUSB_DESC_INTERFACE, itf, 0, 2, TUSB_CLASS_MSC, 0x06, 0x50, 5,
            7, TUSB_DESC_ENDPOINT, ep_out, TUSB_XFER_BULK, 64, 0, 0,
            7, TUSB_DESC_ENDPOINT, ep_in,  TUSB_XFER_BULK, 64, 0, 0,
        };
        append(desc, sizeof(desc));
    }

    // Finalize 9-byte Configuration Descriptor header
    const uint16_t total_len = static_cast<uint16_t>(pos);
    p[0] = 9;
    p[1] = TUSB_DESC_CONFIGURATION;
    p[2] = static_cast<uint8_t>(total_len & 0xFFu);
    p[3] = static_cast<uint8_t>((total_len >> 8) & 0xFFu);
    p[4] = itf_count;
    p[5] = 1; // bConfigurationValue
    p[6] = 0; // iConfiguration
    p[7] = static_cast<uint8_t>(0x80u | TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP);
    p[8] = 50; // 100 mA
}

esp_err_t UsbDock::set_mode(UsbMode new_mode) {
    if (new_mode == mode_) return ESP_OK;

    // 1. Tear down previous TinyUSB or Serial/JTAG session cleanly
    if (mode_ == UsbMode::DockAndConsole || mode_ == UsbMode::MassStorage) {
        if (tud_inited()) {
            tud_disconnect();
        }
        vTaskDelay(pdMS_TO_TICKS(120));

        if (console_initialized_) {
            tinyusb_console_deinit(TINYUSB_CDC_ACM_0);
            console_initialized_ = false;
        }
        if (cdc_initialized_) {
            tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_0);
            cdc_initialized_ = false;
        }

        // Prevent DWC2 reset stall if the host suspended USB before detach/eject
        USB_WRAP.otg_conf.ahb_clk_force_on = 1;
        USB_WRAP.otg_conf.phy_clk_force_on = 1;
        USB_DWC.pcgcctl_reg.stoppclk       = 0;
        USB_DWC.pcgcctl_reg.gatehclk       = 0;
        USB_DWC.pcgcctl_reg.pwrclmp        = 0;
        USB_DWC.pcgcctl_reg.rstpdwnmodule  = 0;

        tinyusb_driver_uninstall();

        // Any previous dock session ends when TinyUSB tears down
        if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (s_snap.dock.docked) {
                handle_dock_end_locked();
            }
            xSemaphoreGive(s_mutex);
        }
    } else if (mode_ == UsbMode::SerialJtag &&
               (new_mode == UsbMode::DockAndConsole || new_mode == UsbMode::MassStorage)) {
        usb_serial_jtag_prepare_for_otg();
    } else if (mode_ == UsbMode::Off &&
               (new_mode == UsbMode::DockAndConsole || new_mode == UsbMode::MassStorage)) {
        // Ensure ROM/bootloader USB Serial/JTAG isn't holding the internal PHY
        usb_serial_jtag_prepare_for_otg();
    }

    mode_ = UsbMode::Off;

    if (new_mode == UsbMode::Off) {
        return ESP_OK;
    }

    if (new_mode == UsbMode::SerialJtag) {
        usb_serial_jtag_restore(/*only_if_needed=*/false);
        mode_ = UsbMode::SerialJtag;
        return ESP_OK;
    }

    // 2. Build custom Game Bub descriptors and install TinyUSB OTG stack on Core 0
    build_descriptors(new_mode);

    tinyusb_config_t cfg{};
    cfg.port = TINYUSB_PORT_FULL_SPEED_0;
    cfg.phy.skip_setup      = false;
    cfg.phy.self_powered    = false;
    cfg.phy.vbus_monitor_io = -1;
    cfg.task.size           = 4096;
    cfg.task.priority       = 6;
    cfg.task.xCoreID        = 0;
    cfg.descriptor.device            = &s_desc_device;
    cfg.descriptor.qualifier         = nullptr;
    cfg.descriptor.string            = s_desc_strings;
    cfg.descriptor.string_count      = static_cast<int>(sizeof(s_desc_strings) / sizeof(s_desc_strings[0]));
    cfg.descriptor.full_speed_config = s_desc_config;
    cfg.descriptor.high_speed_config = nullptr;
    cfg.pm_lock_enable = false;
    cfg.event_cb       = &tinyusb_event_handler;
    cfg.event_arg      = this;

    esp_err_t err = tinyusb_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }

    tinyusb_config_cdcacm_t acm_cfg{};
    acm_cfg.cdc_port = TINYUSB_CDC_ACM_0;
    if (tinyusb_cdcacm_init(&acm_cfg) == ESP_OK) {
        cdc_initialized_ = true;
        if (tinyusb_console_init(TINYUSB_CDC_ACM_0) == ESP_OK) {
            console_initialized_ = true;
        }
    }

    mode_ = new_mode;
    ESP_LOGI(TAG, "USB mode=%u ready (VID=1209 PID=B010 SN=%s)",
             static_cast<unsigned>(new_mode), serial_str_);
    return ESP_OK;
}

void UsbDock::handle_dock_end_locked() {
    s_snap.dock = DockInfo{};
    for (auto& gp : s_snap.gamepads) gp = DockGamepad{};
    s_snap.slot_ids.fill(0);
    s_snap.gamepad_count = 0;
    ++s_snap.input_seq;
    s_pending.dock_changed = true;
    s_pending.now_docked   = false;
}

void UsbDock::on_usb_detached() {
    // Stock firmware registers no TinyUSB event callback, so a USB "detach" never ends the dock
    // session there. On ESP32-S3 TINYUSB_EVENT_DETACHED is raised by SetConfiguration(0) or the DWC2
    // DMA SETUP recovery path (never by a physical unplug), so ending the session here caused
    // spurious "Undocked" events. Undock is driven by the VBUS edge / suspend fallback instead.
    ESP_LOGI(TAG, "USB detached (dock session kept; VBUS edge decides undock)");
    notify_ui();
}

void UsbDock::poll_vbus_undock() {
    s_vbus_lost_flag = false;
    const bool    vbus = is_vbus_present();
    const int64_t t    = esp_timer_get_time();

    if (!s_mutex || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return;

    // Edge semantics (stock interrupt.rs): only a good->lost transition counts. When hot-docking,
    // DOCK_BEGIN can arrive before the charger qualifies VBUS (PGOOD still high), so a plain level
    // check would immediately "undock" again (no HDMI + bogus "Undocked" toast).
    if (s_vbus_prev && !vbus) s_vbus_fall_us = t;
    if (vbus) s_vbus_fall_us = 0;
    s_vbus_prev = vbus;

    bool lost = false;
    if (s_vbus_fall_us != 0 && (t - s_vbus_fall_us) >= kVbusLostDebounceUs) {
        s_vbus_fall_us = 0;
        lost = true;
    }

    // Fallback: the dock's USB host keeps the bus active while docked; a suspended bus with no VBUS
    // for >1s means the handheld was pulled out even if the PGOOD edge was missed.
    const bool susp_no_vbus = !vbus && mode_ == UsbMode::DockAndConsole && tud_suspended();
    if (!susp_no_vbus) s_susp_since_us = 0;

    const bool active = s_snap.dock.docked || s_snap.gamepad_count > 0;
    if (active && !lost && susp_no_vbus) {
        if (s_susp_since_us == 0) s_susp_since_us = t;
        else if ((t - s_susp_since_us) >= kSuspendUndockUs) lost = true;
    }
    if (active && lost) {
        handle_dock_end_locked();
        s_susp_since_us = 0;
        ESP_LOGI(TAG, "VBUS lost: undocked");
    }
    xSemaphoreGive(s_mutex);
}

bool UsbDock::is_docked() const {
    bool d = false;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        d = s_snap.dock.docked;
        xSemaphoreGive(s_mutex);
    }
    return d;
}

void UsbDock::get_snapshot(DockSnapshot& out) const {
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        out = s_snap;
        xSemaphoreGive(s_mutex);
    } else {
        out = DockSnapshot{};
    }
}

PendingUsbActions UsbDock::consume_pending_actions() {
    PendingUsbActions out{};
    const int64_t now = esp_timer_get_time();
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        out = s_pending;
        s_pending = PendingUsbActions{};

        if (s_deferred_reboot_us > 0 && now >= s_deferred_reboot_us) {
            s_deferred_reboot_us = 0;
            if (s_deferred_reboot_dfu) out.request_reboot_dfu = true;
            else                       out.request_reboot     = true;
        }
        if (s_deferred_debug_us > 0 && now >= s_deferred_debug_us) {
            s_deferred_debug_us      = 0;
            out.request_enable_debug = true;
        }
        xSemaphoreGive(s_mutex);
    }
    return out;
}

bool UsbDock::handle_control_in(uint8_t req, uint8_t* buf, uint16_t max_len, uint16_t& out_len) {
    if (req == REQ_GET_INFO) {
        if (max_len < 24) return false;
        uint8_t maj = 1, min = 0, pat = 0, pre = 0;
        parse_semver(GEM_OS_VERSION, maj, min, pat, pre);

        write_le32(buf + 0, 0u);
        write_le32(buf + 4, efuse_serial_);
        write_le32(buf + 8, efuse_hw_ver_);
        buf[12] = pre; // pre
        buf[13] = pat; // patch
        buf[14] = min; // minor
        buf[15] = maj; // major
        static constexpr char kTag[8] = {'G','e','m','O','S',' ',' ',' '};
        std::memcpy(buf + 16, kTag, 8);
        out_len = 24;
        return true;
    }
    return false;
}

bool UsbDock::handle_control_out(uint8_t req, uint16_t wValue, const uint8_t* data, size_t len) {
    (void)wValue;
    switch (req) {
        case REQ_REBOOT:
        case REQ_ENABLE_DEBUG:
            return true; // Executed on CONTROL_STAGE_ACK after 100ms delay

        case REQ_SCREENSHOT:
            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                s_pending.request_screenshot = true;
                xSemaphoreGive(s_mutex);
            }
            notify_ui();
            return true;

        case REQ_LCD_DEBUG:
            if (len == 0) return false;
            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                s_pending.has_lcd_debug       = true;
                s_pending.lcd_debug_cmd       = data[0];
                s_pending.lcd_debug_param_len = static_cast<uint8_t>(std::min<size_t>(len - 1, sizeof(s_pending.lcd_debug_params)));
                if (s_pending.lcd_debug_param_len > 0) {
                    std::memcpy(s_pending.lcd_debug_params, data + 1, s_pending.lcd_debug_param_len);
                }
                xSemaphoreGive(s_mutex);
            }
            notify_ui();
            return true;

        case REQ_DOCK_BEGIN: {
            if (len < 16) return false;
            const uint32_t serial  = read_le32(data + 4);
            const uint32_t hw_ver  = read_le32(data + 8);
            const uint32_t fw_u32  = read_le32(data + 12);

            char fw_str[24]{};
            if (len >= 32) {
                size_t flen = 0;
                while (flen < 16 && data[16 + flen] != '\0') ++flen;
                std::memcpy(fw_str, data + 16, flen);
                fw_str[flen] = '\0';
            }
            if (fw_str[0] == '\0') {
                std::snprintf(fw_str, sizeof(fw_str), "%u.%u.%u",
                              static_cast<unsigned>((fw_u32 >> 24) & 0xFFu),
                              static_cast<unsigned>((fw_u32 >> 16) & 0xFFu),
                              static_cast<unsigned>((fw_u32 >> 8) & 0xFFu));
            }

            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                // Clear stale gamepads just like official worker/mod.rs on DockBegin
                for (auto& gp : s_snap.gamepads) gp = DockGamepad{};
                s_snap.slot_ids.fill(0);
                s_snap.gamepad_count = 0;
                ++s_snap.input_seq;

                s_snap.dock.docked           = true;
                s_snap.dock.serial           = serial;
                s_snap.dock.hardware_version = hw_ver;
                std::strncpy(s_snap.dock.firmware_version, fw_str, sizeof(s_snap.dock.firmware_version) - 1);
                s_snap.dock.firmware_version[sizeof(s_snap.dock.firmware_version) - 1] = '\0';

                s_pending.dock_changed = true;
                s_pending.now_docked   = true;
                s_vbus_fall_us         = 0;
                s_susp_since_us        = 0;
                xSemaphoreGive(s_mutex);
            }
            ESP_LOGI(TAG, "Dock connected: serial=%08lX hw=%08lX fw=%s",
                     static_cast<unsigned long>(serial), static_cast<unsigned long>(hw_ver), fw_str);
            notify_ui();
            return true;
        }

        case REQ_GAMEPAD_CONNECT: {
            if (len < 48) return false;
            const uint32_t id         = read_le32(data + 0);
            const uint32_t flags      = read_le32(data + 4);
            const bool     has_analog = (flags & 1u) != 0;
            if (id == 0) return false;

            char model[33]{};
            size_t mlen = 0;
            while (mlen < 32 && data[16 + mlen] != '\0') ++mlen;
            std::memcpy(model, data + 16, mlen);
            model[mlen] = '\0';

            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                bool exists = false;
                for (const auto& gp : s_snap.gamepads) {
                    if (gp.connected && gp.id == id) { exists = true; break; }
                }
                if (!exists) {
                    bool added = false;
                    for (auto& gp : s_snap.gamepads) {
                        if (!gp.connected) {
                            gp = DockGamepad{};
                            gp.id         = id;
                            gp.connected  = true;
                            gp.has_analog = has_analog;
                            std::strncpy(gp.model, model, sizeof(gp.model) - 1);
                            ++s_snap.gamepad_count;
                            added = true;
                            break;
                        }
                    }
                    if (added) {
                        for (auto& sid : s_snap.slot_ids) {
                            if (sid == 0) { sid = id; break; }
                        }
                        ++s_snap.input_seq;
                        s_pending.gamepad_toast_valid = true;
                        std::snprintf(s_pending.gamepad_toast, sizeof(s_pending.gamepad_toast),
                                      "Gamepad connected");
                    }
                }
                xSemaphoreGive(s_mutex);
            }
            ESP_LOGI(TAG, "Gamepad connected: id=%lu analog=%d model='%s'",
                     static_cast<unsigned long>(id), has_analog ? 1 : 0, model);
            notify_ui();
            return true;
        }

        case REQ_GAMEPAD_DISCONNECT: {
            if (len < 4) return false;
            const uint32_t id = read_le32(data + 0);
            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                bool removed = false;
                for (auto& gp : s_snap.gamepads) {
                    if (gp.connected && gp.id == id) {
                        gp = DockGamepad{};
                        if (s_snap.gamepad_count > 0) --s_snap.gamepad_count;
                        removed = true;
                        break;
                    }
                }
                for (auto& sid : s_snap.slot_ids) {
                    if (sid == id) sid = 0;
                }
                if (removed) {
                    ++s_snap.input_seq;
                    s_pending.gamepad_toast_valid = true;
                    std::snprintf(s_pending.gamepad_toast, sizeof(s_pending.gamepad_toast),
                                  "Gamepad disconnected");
                }
                xSemaphoreGive(s_mutex);
            }
            ESP_LOGI(TAG, "Gamepad disconnected: id=%lu", static_cast<unsigned long>(id));
            notify_ui();
            return true;
        }

        case REQ_GAMEPAD_DATA: {
            if (len < 20) return false;
            const uint32_t id = read_le32(data + 0);
            const uint8_t* d  = data + 4;

            GamepadInput in{};
            in.a       = (d[0] & 0x01u) != 0;
            in.b       = (d[0] & 0x02u) != 0;
            in.x       = (d[0] & 0x04u) != 0;
            in.y       = (d[0] & 0x08u) != 0;
            in.up      = (d[0] & 0x10u) != 0;
            in.down    = (d[0] & 0x20u) != 0;
            in.right   = (d[0] & 0x40u) != 0;
            in.left    = (d[0] & 0x80u) != 0;
            in.system  = (d[1] & 0x01u) != 0;
            in.select  = (d[1] & 0x02u) != 0;
            in.start   = (d[1] & 0x04u) != 0;
            in.capture = (d[1] & 0x08u) != 0;
            in.l1      = (d[1] & 0x10u) != 0;
            in.r1      = (d[1] & 0x20u) != 0;
            in.l2      = (d[1] & 0x40u) != 0;
            in.r2      = (d[1] & 0x80u) != 0;
            in.l3      = (d[2] & 0x01u) != 0;
            in.r3      = (d[2] & 0x02u) != 0;
            in.axis_lx = read_le16s(d + 4);
            in.axis_ly = read_le16s(d + 6);
            in.axis_lz = read_le16s(d + 8);
            in.axis_rx = read_le16s(d + 10);
            in.axis_ry = read_le16s(d + 12);
            in.axis_rz = read_le16s(d + 14);

            bool updated = false;
            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                for (auto& gp : s_snap.gamepads) {
                    if (gp.connected && gp.id == id) {
                        gp.state = in;
                        ++s_snap.input_seq;
                        updated = true;
                        break;
                    }
                }
                xSemaphoreGive(s_mutex);
            }
            if (updated) notify_ui();
            return true;
        }

        default:
            return false;
    }
}

void UsbDock::handle_control_ack(uint8_t req, uint16_t wValue) {
    const int64_t due = esp_timer_get_time() + 100'000; // Wait 100 ms so USB status stage finishes
    if (req == REQ_REBOOT && (wValue == 1 || wValue == 2)) {
        if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            s_deferred_reboot_us  = due;
            s_deferred_reboot_dfu = (wValue == 2);
            xSemaphoreGive(s_mutex);
        }
        notify_ui();
    } else if (req == REQ_ENABLE_DEBUG) {
        if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            s_deferred_debug_us = due;
            xSemaphoreGive(s_mutex);
        }
        notify_ui();
    }
}

bool UsbDock::on_vendor_control_xfer(uint8_t rhport, uint8_t stage, const void* raw_request) {
    const auto* req = static_cast<const tusb_control_request_t*>(raw_request);
    if (!req) return false;
    if (req->bmRequestType_bit.type != TUSB_REQ_TYPE_VENDOR ||
        req->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE ||
        req->wIndex != VENDOR_ITF_NUM) {
        return false;
    }

    const bool is_in = (req->bmRequestType_bit.direction == TUSB_DIR_IN);
    switch (stage) {
        case CONTROL_STAGE_SETUP:
            if (is_in) {
                uint16_t out_len = 0;
                if (!handle_control_in(req->bRequest, s_ctrl_buf, sizeof(s_ctrl_buf), out_len)) {
                    return false;
                }
                const uint16_t xfer_len = std::min<uint16_t>(out_len, req->wLength);
                return tud_control_xfer(rhport, req, s_ctrl_buf, xfer_len);
            } else {
                if (req->wLength > sizeof(s_ctrl_buf)) return false;
                if (req->wLength == 0) {
                    if (!handle_control_out(req->bRequest, req->wValue, nullptr, 0)) {
                        return false;
                    }
                    return tud_control_status(rhport, req);
                }
                return tud_control_xfer(rhport, req, s_ctrl_buf, req->wLength);
            }

        case CONTROL_STAGE_DATA:
            if (is_in) return true;
            return handle_control_out(req->bRequest, req->wValue, s_ctrl_buf, req->wLength);

        case CONTROL_STAGE_ACK:
            handle_control_ack(req->bRequest, req->wValue);
            return true;

        default:
            return false;
    }
}

void UsbDock::on_vendor_bulk_rx(uint8_t itf, const uint8_t* data, size_t len) {
    if (itf != VENDOR_ITF_NUM || !data || len < 4) return;
    const uint8_t req = data[0];
    if (req != REQ_GAMEPAD_CONNECT &&
        req != REQ_GAMEPAD_DISCONNECT &&
        req != REQ_GAMEPAD_DATA) {
        return;
    }
    handle_control_out(req, 0, data + 4, len - 4);
}

} // namespace gamebub::hal

extern "C" bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) {
    auto* dock = gamebub::hal::UsbDock::instance();
    if (!dock) return false;
    return dock->on_vendor_control_xfer(rhport, stage, request);
}

#if CFG_TUD_API_V0_19_COMPAT
extern "C" void tud_vendor_rx_cb(uint8_t itf, uint8_t const* buffer, uint16_t bufsize) {
    auto* dock = gamebub::hal::UsbDock::instance();
    if (dock) dock->on_vendor_bulk_rx(itf, buffer, bufsize);
}
#else
extern "C" void tud_vendor_rx_cb(uint8_t itf, uint8_t const* buffer, uint32_t bufsize) {
    auto* dock = gamebub::hal::UsbDock::instance();
    if (dock) dock->on_vendor_bulk_rx(itf, buffer, bufsize);
}
#endif
