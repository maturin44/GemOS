#include "hal/usb_console.hpp"

#include <esp_private/periph_ctrl.h>
#include <esp_private/usb_phy.h>
#include <hal/usb_serial_jtag_ll.h>
#include <soc/rtc_cntl_struct.h>
#include <soc/usb_serial_jtag_reg.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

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

    // 1. Ensure USB Serial/JTAG bus clock is active. Only reset the USJ peripheral
    //    if its clock was previously disabled (matching ESP-IDF sleep_console.c),
    //    avoiding a register reset while Core 0's 1 kHz SOF monitor tick hook polls USJ.
    PERIPH_RCC_ATOMIC() {
        if (!usb_serial_jtag_ll_module_is_enabled()) {
            usb_serial_jtag_ll_enable_bus_clock(true);
            usb_serial_jtag_ll_reset_register();
        } else {
            usb_serial_jtag_ll_enable_bus_clock(true);
        }
    }

    // 2. Route internal FSLS PHY to USB Serial/JTAG (and configure 40 mA GPIO19/20 drive),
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

    // 3. Lock PHY mux to USJ and force an electrical SE0 disconnect/reconnect on D+/D-
    //    so the host OS tears down the old OTG device and re-enumerates the COM port.
    RTCCNTL.usb_conf.sw_hw_usb_phy_sel = 1;
    RTCCNTL.usb_conf.sw_usb_phy_sel    = 0;
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP | USB_SERIAL_JTAG_DM_PULLUP);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN | USB_SERIAL_JTAG_DM_PULLDOWN);
    vTaskDelay(pdMS_TO_TICKS(120));
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN | USB_SERIAL_JTAG_DM_PULLDOWN);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    return true;
}

void usb_serial_jtag_prepare_for_otg() {
    bool mod_enabled = false;
    PERIPH_RCC_ATOMIC() {
        mod_enabled = usb_serial_jtag_ll_module_is_enabled();
    }
    if (!mod_enabled) {
        return;
    }
    // Electrically detach USB Serial/JTAG so the host closes the COM port cleanly
    // before TinyUSB OTG enumerates as a Mass Storage device.
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP | USB_SERIAL_JTAG_DM_PULLUP);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN | USB_SERIAL_JTAG_DM_PULLDOWN);
    vTaskDelay(pdMS_TO_TICKS(60));
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG,
                USB_SERIAL_JTAG_USB_PAD_ENABLE |
                USB_SERIAL_JTAG_DP_PULLUP |
                USB_SERIAL_JTAG_DM_PULLUP |
                USB_SERIAL_JTAG_DP_PULLDOWN |
                USB_SERIAL_JTAG_DM_PULLDOWN |
                USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);
}

} // namespace gamebub::hal
