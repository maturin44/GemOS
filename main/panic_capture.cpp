#include "panic_capture.hpp"

#include <cstring>

#include <esp_attr.h>
#include <esp_debug_helpers.h>
#include <esp_private/panic_internal.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <xtensa_context.h>

namespace {
constexpr uint32_t kPanicMagic = 0x50414E31u; // "PAN1"
RTC_NOINIT_ATTR PanicCapture g_panic_cap;
} // namespace

// Xtensa call0/windowed return addresses carry the window increment in the top two bits; restore a real code address.
static inline uint32_t fix_pc(uint32_t pc) {
    return (pc & 0x80000000u) ? ((pc & 0x3FFFFFFFu) | 0x40000000u) : pc;
}

const PanicCapture* panic_capture_take() {
    if (g_panic_cap.magic != kPanicMagic) return nullptr;
    g_panic_cap.magic = 0;
    g_panic_cap.reason[sizeof(g_panic_cap.reason) - 1] = '\0';
    g_panic_cap.task[sizeof(g_panic_cap.task) - 1] = '\0';
    if (g_panic_cap.depth > 12) g_panic_cap.depth = 12;
    return &g_panic_cap;
}

// Linked with -Wl,--wrap=esp_panic_handler (see main/CMakeLists.txt). Runs in panic context: no allocation, no
// logging, only plain stores into RTC memory, then the normal panic handler continues unchanged.
extern "C" void __real_esp_panic_handler(panic_info_t* info);
extern "C" void __wrap_esp_panic_handler(panic_info_t* info) {
    std::memset(&g_panic_cap, 0, sizeof(g_panic_cap));
    if (info) {
        g_panic_cap.exception = static_cast<int32_t>(info->exception);
        g_panic_cap.pc        = reinterpret_cast<uint32_t>(info->addr);
        if (info->reason) {
            std::strncpy(g_panic_cap.reason, info->reason, sizeof(g_panic_cap.reason) - 1);
        }
        const auto* xf = static_cast<const XtExcFrame*>(info->frame);
        if (xf) {
            g_panic_cap.pc       = xf->pc;
            g_panic_cap.exccause = xf->exccause;
            g_panic_cap.excvaddr = xf->excvaddr;
            esp_backtrace_frame_t f{};
            f.pc        = xf->pc;
            f.sp        = xf->a1;
            f.next_pc   = xf->a0;
            f.exc_frame = xf;
            g_panic_cap.bt[0] = fix_pc(f.pc);
            uint32_t n = 1;
            while (n < 12 && f.next_pc != 0 && esp_backtrace_get_next_frame(&f)) {
                g_panic_cap.bt[n++] = fix_pc(f.pc);
            }
            g_panic_cap.depth = n;
        }
    }
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED && xTaskGetCurrentTaskHandle() != nullptr) {
        const char* tn = pcTaskGetName(nullptr);
        if (tn) std::strncpy(g_panic_cap.task, tn, sizeof(g_panic_cap.task) - 1);
    }
    g_panic_cap.magic = kPanicMagic;
    __real_esp_panic_handler(info);
}
