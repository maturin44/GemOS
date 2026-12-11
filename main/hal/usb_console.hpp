#pragma once

#include <cstddef>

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

// Writes raw bytes to the USB Serial/JTAG TX FIFO with a short bounded timeout so logging
// never stalls when no PC monitor is listening. Only call while USB Serial/JTAG owns the PHY.
void usb_serial_jtag_write_raw(const char* data, size_t len);

// Non-blocking poll called from the main loop after usb_serial_jtag_restore(false).
// Once the host has re-enumerated and opened the CDC COM port (polling Bulk IN EP1),
// returns true once so the caller can replay buffered logs and emit a reconnect banner.
bool usb_serial_jtag_poll_reconnect_log();

} // namespace gamebub::hal
