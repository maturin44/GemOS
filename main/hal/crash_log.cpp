#include "hal/crash_log.hpp"
#include "version.hpp"

#include <cstdio>
#include <cstring>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_private/panic_internal.h>
#include <esp_system.h>

namespace {

constexpr const char* TAG = "crash_log";

constexpr uint32_t kCrashMagic    = 0x47454D43u; // "GEMC"
constexpr uint32_t kStageMagic    = 0x47454D53u; // "GEMS"
constexpr size_t   kCrashTextCap  = 2048;
constexpr size_t   kStageCap      = 32;

struct RtcCrashBuffer {
    uint32_t magic;
    uint32_t inv_magic;
    uint32_t core;
    uint32_t exception;
    uint32_t pc;
    uint32_t len;
    char     text[kCrashTextCap];
};

struct RtcStageBuffer {
    uint32_t magic;
    uint32_t inv_magic;
    char     stage[kStageCap];
};

RTC_NOINIT_ATTR RtcCrashBuffer s_rtc_crash;
RTC_NOINIT_ATTR RtcStageBuffer s_rtc_stage;

// Boot-time snapshot kept in DRAM until SD card mounts so we can flush it to disk
bool        s_has_pending_sd_report = false;
esp_reset_reason_t s_boot_rst_reason = ESP_RST_UNKNOWN;
char        s_prev_stage[kStageCap]{};
char        s_prev_crash_text[kCrashTextCap]{};
uint32_t    s_prev_crash_core = 0;
uint32_t    s_prev_crash_exc  = 0;
uint32_t    s_prev_crash_pc   = 0;

void IRAM_ATTR rtc_append_char(char c) {
    if (s_rtc_crash.magic != kCrashMagic || s_rtc_crash.inv_magic != ~kCrashMagic) {
        return;
    }
    uint32_t len = s_rtc_crash.len;
    if (len + 1u < kCrashTextCap) {
        s_rtc_crash.text[len]     = c;
        s_rtc_crash.text[len + 1] = '\0';
        s_rtc_crash.len           = len + 1u;
    }
}

void IRAM_ATTR rtc_append_str(const char* s, size_t max_chars = 512) {
    if (!s) return;
    for (size_t i = 0; i < max_chars && s[i] != '\0'; ++i) {
        rtc_append_char(s[i]);
    }
}

void IRAM_ATTR rtc_append_hex(uint32_t v) {
    for (int i = 0; i < 8; ++i) {
        const uint32_t nib = (v >> 28) & 0xFu;
        rtc_append_char(static_cast<char>(nib < 10u ? ('0' + nib) : ('a' + nib - 10u)));
        v <<= 4;
    }
}

void IRAM_ATTR rtc_append_dec(int d) {
    uint32_t u = 0;
    if (d < 0) {
        rtc_append_char('-');
        u = static_cast<uint32_t>(-(d + 1)) + 1u;
    } else {
        u = static_cast<uint32_t>(d);
    }
    char digits[12];
    int n = 0;
    do {
        digits[n++] = static_cast<char>('0' + (u % 10u));
        u /= 10u;
    } while (u != 0u && n < static_cast<int>(sizeof(digits)));
    while (n > 0) {
        rtc_append_char(digits[--n]);
    }
}

const char* reset_reason_name(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_UNKNOWN:   return "UNKNOWN";
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        case ESP_RST_USB:       return "USB";
        case ESP_RST_JTAG:      return "JTAG";
        case ESP_RST_EFUSE:     return "EFUSE";
        case ESP_RST_PWR_GLITCH:return "PWR_GLITCH";
        case ESP_RST_CPU_LOCKUP:return "CPU_LOCKUP";
        default:                return "OTHER";
    }
}

bool is_abnormal_reset(esp_reset_reason_t r) {
    return r == ESP_RST_PANIC ||
           r == ESP_RST_INT_WDT ||
           r == ESP_RST_TASK_WDT ||
           r == ESP_RST_WDT ||
           r == ESP_RST_BROWNOUT ||
           r == ESP_RST_PWR_GLITCH ||
           r == ESP_RST_CPU_LOCKUP;
}

} // namespace

extern "C" {

void __real_esp_panic_handler(panic_info_t* info);
void __real_panic_print_char(char c);
void __real_panic_print_str(const char* str);
void __real_panic_print_hex(int h);
void __real_panic_print_dec(int d);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t* info) {
    // Capture the first panic entry cleanly; avoid clobbering if panic handler re-enters.
    // All literals use DRAM_STR() so this remains safe even if SPI flash cache is disabled.
    if (s_rtc_crash.magic != kCrashMagic || s_rtc_crash.inv_magic != ~kCrashMagic || s_rtc_crash.len == 0) {
        s_rtc_crash.magic     = kCrashMagic;
        s_rtc_crash.inv_magic = ~kCrashMagic;
        s_rtc_crash.core      = info ? static_cast<uint32_t>(info->core) : 0u;
        s_rtc_crash.exception = info ? static_cast<uint32_t>(info->exception) : 0u;
        s_rtc_crash.pc        = (info && info->addr)
                                    ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(info->addr))
                                    : 0u;
        s_rtc_crash.len       = 0;
        s_rtc_crash.text[0]   = '\0';

        if (g_panic_abort && g_panic_abort_details) {
            rtc_append_str(DRAM_STR("ABORT: "), 16);
            rtc_append_str(g_panic_abort_details, 256);
            rtc_append_char('\n');
        } else if (info && info->reason) {
            rtc_append_str(DRAM_STR("Guru Meditation Error: Core "), 32);
            rtc_append_dec(info->core);
            rtc_append_str(DRAM_STR(" panic'ed ("), 16);
            rtc_append_str(info->reason, 96);
            rtc_append_str(DRAM_STR("). "), 4);
            if (info->description) {
                rtc_append_str(info->description, 128);
            }
            rtc_append_char('\n');
        }
        if (info && info->addr) {
            rtc_append_str(DRAM_STR("FaultAddr: 0x"), 16);
            rtc_append_hex(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(info->addr)));
            rtc_append_char('\n');
        }
    }
    __real_esp_panic_handler(info);
}

void IRAM_ATTR __wrap_panic_print_char(char c) {
    rtc_append_char(c);
    __real_panic_print_char(c);
}

void IRAM_ATTR __wrap_panic_print_str(const char* str) {
    rtc_append_str(str, 512);
    __real_panic_print_str(str);
}

void IRAM_ATTR __wrap_panic_print_hex(int h) {
    rtc_append_hex(static_cast<uint32_t>(h));
    __real_panic_print_hex(h);
}

void IRAM_ATTR __wrap_panic_print_dec(int d) {
    rtc_append_dec(d);
    __real_panic_print_dec(d);
}

} // extern "C"

namespace gamebub::hal {

void IRAM_ATTR crash_log_set_stage(const char* stage) noexcept {
    s_rtc_stage.magic     = kStageMagic;
    s_rtc_stage.inv_magic = ~kStageMagic;
    size_t i = 0;
    if (stage) {
        for (; i + 1 < kStageCap && stage[i] != '\0'; ++i) {
            s_rtc_stage.stage[i] = stage[i];
        }
    }
    s_rtc_stage.stage[i] = '\0';
}

void IRAM_ATTR crash_log_clear_stage() noexcept {
    s_rtc_stage.stage[0]  = '\0';
    s_rtc_stage.magic     = kStageMagic;
    s_rtc_stage.inv_magic = ~kStageMagic;
}

void crash_log_boot_report() {
    s_boot_rst_reason = esp_reset_reason();

    const bool stage_valid = (s_boot_rst_reason != ESP_RST_POWERON && s_boot_rst_reason != ESP_RST_EXT) &&
                             (s_rtc_stage.magic == kStageMagic && s_rtc_stage.inv_magic == ~kStageMagic);
    if (stage_valid) {
        std::memcpy(s_prev_stage, s_rtc_stage.stage, kStageCap);
        s_prev_stage[kStageCap - 1] = '\0';
    } else {
        s_prev_stage[0] = '\0';
    }

    const bool crash_valid = (s_boot_rst_reason != ESP_RST_POWERON && s_boot_rst_reason != ESP_RST_EXT) &&
                             (s_rtc_crash.magic == kCrashMagic && s_rtc_crash.inv_magic == ~kCrashMagic) &&
                             (s_rtc_crash.len > 0 && s_rtc_crash.len < kCrashTextCap);
    if (crash_valid) {
        s_prev_crash_core = s_rtc_crash.core;
        s_prev_crash_exc  = s_rtc_crash.exception;
        s_prev_crash_pc   = s_rtc_crash.pc;
        std::memcpy(s_prev_crash_text, s_rtc_crash.text, s_rtc_crash.len);
        s_prev_crash_text[s_rtc_crash.len] = '\0';
    } else {
        s_prev_crash_text[0] = '\0';
    }

    // Clear RTC buffers immediately so future clean reboots never re-report this crash
    s_rtc_crash.magic     = 0;
    s_rtc_crash.inv_magic = 0;
    s_rtc_crash.len       = 0;
    crash_log_clear_stage();

    ESP_LOGI(TAG, "Reset reason: %s (%d)%s%s",
             reset_reason_name(s_boot_rst_reason),
             static_cast<int>(s_boot_rst_reason),
             (s_prev_stage[0] && is_abnormal_reset(s_boot_rst_reason)) ? ", last_stage=" : "",
             (s_prev_stage[0] && is_abnormal_reset(s_boot_rst_reason)) ? s_prev_stage : "");

    if (crash_valid || is_abnormal_reset(s_boot_rst_reason)) {
        s_has_pending_sd_report = true;
        ESP_LOGE(TAG, "=== PREVIOUS CRASH DETECTED (reason=%s, stage='%s', core=%lu, exc=%lu, pc=0x%08lX) ===",
                 reset_reason_name(s_boot_rst_reason),
                 s_prev_stage[0] ? s_prev_stage : "(none)",
                 static_cast<unsigned long>(s_prev_crash_core),
                 static_cast<unsigned long>(s_prev_crash_exc),
                 static_cast<unsigned long>(s_prev_crash_pc));

        if (crash_valid) {
            // Emit line-by-line so no line exceeds usb_log_vprintf's 256-byte buffer
            const char* p = s_prev_crash_text;
            while (*p) {
                const char* nl = std::strchr(p, '\n');
                size_t n = nl ? static_cast<size_t>(nl - p) : std::strlen(p);
                while (n > 0 && p[n - 1] == '\r') --n;
                if (n > 0) {
                    char line[192];
                    size_t off = 0;
                    while (off < n) {
                        const size_t chunk = (n - off) < (sizeof(line) - 1) ? (n - off) : (sizeof(line) - 1);
                        std::memcpy(line, p + off, chunk);
                        line[chunk] = '\0';
                        ESP_LOGE(TAG, "  %s", line);
                        off += chunk;
                    }
                }
                if (!nl) break;
                p = nl + 1;
            }
        }
        ESP_LOGE(TAG, "=== END PREVIOUS CRASH ===");
    }
}

void crash_log_flush_to_sd(const char* path) {
    if (!s_has_pending_sd_report || !path || !path[0]) return;
    s_has_pending_sd_report = false;

    FILE* fp = std::fopen(path, "wb");
    if (!fp) return;
    std::fprintf(fp,
                 "GemOS v%s Crash Report\n"
                 "Reset reason: %s (%d)\n"
                 "Last stage: %s\n"
                 "Core: %lu  Exc: %lu  PC: 0x%08lX\n"
                 "----------------------------------------\n"
                 "%s\n",
                 GEM_OS_VERSION,
                 reset_reason_name(s_boot_rst_reason),
                 static_cast<int>(s_boot_rst_reason),
                 s_prev_stage[0] ? s_prev_stage : "(none)",
                 static_cast<unsigned long>(s_prev_crash_core),
                 static_cast<unsigned long>(s_prev_crash_exc),
                 static_cast<unsigned long>(s_prev_crash_pc),
                 s_prev_crash_text[0] ? s_prev_crash_text : "(no panic handler text captured)");
    std::fclose(fp);
    ESP_LOGW(TAG, "Saved previous crash report to %s", path);
}

} // namespace gamebub::hal
