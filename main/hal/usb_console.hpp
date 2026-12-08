#pragma once

namespace gamebub::hal {

// Returns true if the ESP32-S3 internal FSLS USB PHY is currently routed away from
// USB Serial/JTAG (e.g. left on USB OTG after TinyUF2/handheld-dfu or TinyUSB MSC).
bool usb_serial_jtag_needs_restore();

// Routes the internal FSLS USB PHY back to USB Serial/JTAG and pulses D+ disconnect/reconnect
// so the host OS enumerates the CDC/JTAG COM port. When only_if_needed is true, leaves an
// already-connected COM port untouched (avoiding spurious monitor disconnects on normal boot).
// Returns true if a PHY restore + re-enumeration was performed.
bool usb_serial_jtag_restore(bool only_if_needed);

// Cleanly disconnects USB Serial/JTAG D+ and detaches the internal PHY before installing
// TinyUSB OTG (e.g. USB Mass Storage mode).
void usb_serial_jtag_prepare_for_otg();

// Non-blocking poll called from the main loop after usb_serial_jtag_restore(false).
// Once the host has re-enumerated and opened the CDC COM port (polling Bulk IN EP1),
// emits a one-shot confirmation log line so serial monitors visibly show reconnect.
void usb_serial_jtag_poll_reconnect_log();

} // namespace gamebub::hal
