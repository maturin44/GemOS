#pragma once

#include <cstdint>

namespace gamebub::hal {

// Record a short ASCII breadcrumb (max 31 chars) in RTC_NOINIT memory so any
// unexpected panic/WDT reset reports the exact last operation on the next boot.
void crash_log_set_stage(const char* stage) noexcept;
void crash_log_clear_stage() noexcept;

// Call once at boot after g_usb.init() (once the USB log ring hook is active).
// Always logs esp_reset_reason(); if a panic/WDT crash was captured from the
// previous boot, logs the last stage and the full Guru Meditation / backtrace.
void crash_log_boot_report();

// Call once at boot right after g_sd.mount("/sdcard"). If the previous boot
// captured a panic/crash, writes it to `path` (e.g. "/sdcard/gemos_last_crash.txt").
void crash_log_flush_to_sd(const char* path);

} // namespace gamebub::hal
