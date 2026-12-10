#include "hal/usb_console.hpp"

#include <cstdio>
#include <driver/usb_serial_jtag.h>
#include <esp_log.h>
#include <esp_private/periph_ctrl.h>
#include <esp_private/usb_phy.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/usb_serial_jtag_ll.h>
#include <soc/rtc_cntl_struct.h>
#include <soc/usb_serial_jtag_reg.h>

namespace gamebub::hal {

static constexpr const char* TAG = "usb_console";

static bool    s_reconnect_log_pending = false;
static int64_t s_restore_us            = 0;
static int64_t s_ep1_seen_us           = 0;
static int64_t s_tx_backoff_until_us   = 0;

bool usb_serial_jtag_needs_restore() {
    bool mod_enabled = false;
    PERIPH_RCC_ATOMIC() {
        mod_enabled = usb_serial_jtag_ll_module_is_enabled();
    }
    if (!mod_enabled) {
        return true;
    }
    const bool otg_owns_phy = (RTCCNTL.usb_conf.sw_hw_usb_phy_sel != 0) &&
                              (RTCCNTL.usb_conf.sw_usb_phy_sel != 0);
    const bool usj_ext_phy  = (REG_GET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL) != 0);
    const bool usj_pad_off  = (REG_GET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE) == 0);
    return otg_owns_phy || usj_ext_phy || usj_pad_off;
}

bool usb_serial_jtag_restore(bool only_if_needed) {
    if (only_if_needed && !usb_serial_jtag_needs_restore()) {
        return false;
    }

    // 1. Keep internal PHY muxed away from USJ while performing a clean peripheral reset
    //    so the USJ SIE, device address, DATA0/DATA1 toggles, and EP1 TX/RX FIFOs start
    //    fresh after an OTG session without glitching D+ high.
    RTCCNTL.usb_conf.sw_hw_usb_phy_sel = 1;
    RTCCNTL.usb_conf.sw_usb_phy_sel    = 1;

    PERIPH_RCC_ATOMIC() {
        usb_serial_jtag_ll_enable_bus_clock(true);
        usb_serial_jtag_ll_reset_register();
    }

    // 2. Pre-arm SE0 (D+ and D- pulled low) in USJ CONF0 BEFORE calling usb_new_phy(),
    //    so handing the internal PHY mux to USJ never produces a spurious D+ high glitch.
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP | USB_SERIAL_JTAG_DM_PULLUP);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN | USB_SERIAL_JTAG_DM_PULLDOWN);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);

    // 3. Route internal FSLS PHY to USB Serial/JTAG (and configure 40 mA GPIO19/20 drive),
    //    then release the usb_phy handle so TinyUSB MSC can acquire the PHY cleanly later.
    {
        usb_phy_config_t phy_conf = {};
        phy_conf.controller = USB_PHY_CTRL_SERIAL_JTAG;
        phy_conf.target     = USB_PHY_TARGET_INT;
        usb_phy_handle_t jtag_phy = nullptr;
        if (usb_new_phy(&phy_conf, &jtag_phy) == ESP_OK && jtag_phy) {
            usb_del_phy(jtag_phy);
        }
    }

    // 4. Lock PHY mux to USJ and hold a clean 200 ms SE0 disconnect so the host OS
    //    finishes tearing down the previous OTG device, then assert D+ pullup to
    //    trigger fresh USB Serial/JTAG enumeration.
    RTCCNTL.usb_conf.sw_hw_usb_phy_sel = 1;
    RTCCNTL.usb_conf.sw_usb_phy_sel    = 0;
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
    vTaskDelay(pdMS_TO_TICKS(200));

    // Clear stale raw interrupt flags right before re-attaching so we can detect when
    // the host finishes enumerating and opens the CDC COM port.
    usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_SOF |
                                       USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1 |
                                       USB_SERIAL_JTAG_INTR_BUS_RESET);

    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN | USB_SERIAL_JTAG_DM_PULLDOWN);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);

    s_tx_backoff_until_us = 0;
    if (!only_if_needed) {
        s_reconnect_log_pending = true;
        s_restore_us            = esp_timer_get_time();
        s_ep1_seen_us           = 0;
    }
    return true;
}

void usb_serial_jtag_prepare_for_otg() {
    s_reconnect_log_pending = false;
    s_ep1_seen_us           = 0;
    s_tx_backoff_until_us   = 0;

    bool mod_enabled = false;
    PERIPH_RCC_ATOMIC() {
        mod_enabled = usb_serial_jtag_ll_module_is_enabled();
    }
    if (!mod_enabled) {
        return;
    }

    // Give the final pre-detach log line a brief window to be read by the host before SE0.
    std::fflush(stdout);
    const int64_t flush_deadline = esp_timer_get_time() + 25'000;
    while (!usb_serial_jtag_ll_txfifo_writable() && esp_timer_get_time() < flush_deadline) {
        vTaskDelay(1);
    }
    vTaskDelay(pdMS_TO_TICKS(15));

    // Electrically detach USB Serial/JTAG (pull values configured before enabling override)
    // so the host closes the COM port cleanly before TinyUSB OTG enumerates as MSC.
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP | USB_SERIAL_JTAG_DM_PULLUP);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN | USB_SERIAL_JTAG_DM_PULLDOWN);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    vTaskDelay(pdMS_TO_TICKS(100));
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG,
                USB_SERIAL_JTAG_USB_PAD_ENABLE |
                USB_SERIAL_JTAG_DP_PULLUP |
                USB_SERIAL_JTAG_DM_PULLUP |
                USB_SERIAL_JTAG_DP_PULLDOWN |
                USB_SERIAL_JTAG_DM_PULLDOWN |
                USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);
}

void usb_serial_jtag_write_raw(const char* data, size_t len) {
    if (!data || len == 0) {
        return;
    }
    if (usb_serial_jtag_needs_restore() || !usb_serial_jtag_is_connected()) {
        return;
    }

    const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
    size_t rem = len;
    while (rem > 0) {
        if (!usb_serial_jtag_ll_txfifo_writable()) {
            const int64_t now = esp_timer_get_time();
            if (now < s_tx_backoff_until_us) {
                return;
            }
            const int64_t deadline = now + 25'000;
            while (!usb_serial_jtag_ll_txfifo_writable()) {
                if (esp_timer_get_time() >= deadline) {
                    s_tx_backoff_until_us = esp_timer_get_time() + 500'000;
                    return;
                }
                vTaskDelay(1);
            }
        }
        s_tx_backoff_until_us = 0;
        const uint32_t wrote = usb_serial_jtag_ll_write_txfifo(p, static_cast<uint32_t>(rem));
        if (wrote == 0) {
            break;
        }
        p   += wrote;
        rem -= wrote;
    }
    usb_serial_jtag_ll_txfifo_flush();
}

bool usb_serial_jtag_poll_reconnect_log() {
    if (!s_reconnect_log_pending) {
        return false;
    }
    const int64_t now_us = esp_timer_get_time();
    if (now_us - s_restore_us > 15'000'000) {
        s_reconnect_log_pending = false;
        s_ep1_seen_us           = 0;
        return false;
    }
    if (!usb_serial_jtag_is_connected()) {
        s_ep1_seen_us = 0;
        return false;
    }
    const uint32_t raw = usb_serial_jtag_ll_get_intraw_mask();
    if ((raw & USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1) == 0) {
        return false;
    }
    if (s_ep1_seen_us == 0) {
        // Clear the first EP1 IN token latch and wait 800 ms so esp-idf-monitor's
        // 500 ms reconnect poll + pyserial PurgeComm() has finished before logging.
        usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1);
        s_ep1_seen_us = now_us;
        return false;
    }
    if (now_us - s_ep1_seen_us < 800'000) {
        return false;
    }
    if (!usb_serial_jtag_ll_txfifo_writable()) {
        return false;
    }
    s_reconnect_log_pending = false;
    s_ep1_seen_us           = 0;
    return true;
}

} // namespace gamebub::hal
