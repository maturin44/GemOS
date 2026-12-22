#pragma once
#include <cstdint>

// Crash-site capture that survives a panic reset (RTC_NOINIT). The IDF panic handler prints to UART0, which is
// not reachable from the USB CDC console, so without this a PANIC reset gives no clue where it happened.
struct PanicCapture {
    uint32_t magic;
    int32_t  exception;   // panic_exception_t
    uint32_t pc;
    uint32_t exccause;
    uint32_t excvaddr;
    uint32_t depth;
    uint32_t bt[12];
    char     reason[40];
    char     task[16];
};

// Returns the capture from the previous boot (nullptr if none) and invalidates it.
const PanicCapture* panic_capture_take();
