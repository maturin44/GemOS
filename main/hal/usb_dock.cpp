#include "hal/usb_dock.hpp"
#include "hal/board_rev4.hpp"
#include "hal/usb_console.hpp"
#include "ui/i18n.hpp"
#include "version.hpp"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_efuse.h>
#include <esp_log.h>
#include <esp_private/periph_ctrl.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <hal/usb_wrap_ll.h>
#include <soc/usb_dwc_struct.h>
#include <soc/usb_wrap_struct.h>
#include <tinyusb.h>
#include <tinyusb_cdc_acm.h>
#include <tusb.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "usb_dock";

namespace {

constexpr uint32_t kUsjStickyMagic   = 0x55534A31u; // "USJ1"
RTC_NOINIT_ATTR uint32_t s_usj_sticky_magic;

constexpr uint16_t USB_VID_GAMEBUB   = 0x1209;
constexpr uint16_t USB_PID_GAMEBUB   = 0xB010;
constexpr uint16_t USB_VID_ESPRESSIF = 0x303A;
constexpr uint16_t USB_PID_MSC       = 0x4002;
constexpr uint16_t VENDOR_ITF_NUM    = 0;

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
std::array<int32_t, DockSnapshot::MAX_GAMEPADS> s_mouse_dx{};
std::array<int32_t, DockSnapshot::MAX_GAMEPADS> s_mouse_dy{};
std::array<int32_t, DockSnapshot::MAX_GAMEPADS> s_mouse_wheel{};
int64_t           s_last_mouse_notify_us = 0;
int64_t           s_deferred_reboot_us   = 0;
bool              s_deferred_reboot_dfu  = false;
int64_t           s_deferred_debug_us    = 0;

void recount_and_assign_slots_locked() {
    s_snap.gamepad_count  = 0;
    s_snap.mouse_count    = 0;
    s_snap.keyboard_count = 0;
    s_snap.lightgun_count = 0;

    // Remove disconnected or non-gamepad devices from controller slots 0..3
    for (auto& sid : s_snap.slot_ids) {
        if (sid == 0) continue;
        bool valid_pad = false;
        for (const auto& gp : s_snap.gamepads) {
            if (gp.connected && gp.id == sid && gp.kind == DockDeviceKind::Gamepad) {
                valid_pad = true;
                break;
            }
        }
        if (!valid_pad) sid = 0;
    }

    // Remove disconnected or non-mouse devices from persistent mouse ports 0..1
    for (auto& msid : s_snap.mouse_slot_ids) {
        if (msid == 0) continue;
        bool valid_mouse = false;
        for (const auto& gp : s_snap.gamepads) {
            if (gp.connected && gp.id == msid && gp.kind == DockDeviceKind::Mouse) {
                valid_mouse = true;
                break;
            }
        }
        if (!valid_mouse) msid = 0;
    }

    for (const auto& gp : s_snap.gamepads) {
        if (!gp.connected) continue;
        if (gp.kind == DockDeviceKind::Mouse) {
            ++s_snap.mouse_count;
            bool assigned = false;
            for (const auto msid : s_snap.mouse_slot_ids) {
                if (msid == gp.id) { assigned = true; break; }
            }
            if (!assigned) {
                for (auto& msid : s_snap.mouse_slot_ids) {
                    if (msid == 0) { msid = gp.id; break; }
                }
            }
        } else if (gp.kind == DockDeviceKind::Keyboard) {
            ++s_snap.keyboard_count;
        } else if (gp.kind == DockDeviceKind::LightGun) {
            ++s_snap.lightgun_count;
        } else if (gp.kind == DockDeviceKind::Gamepad) {
            ++s_snap.gamepad_count;
            bool assigned = false;
            for (const auto sid : s_snap.slot_ids) {
                if (sid == gp.id) { assigned = true; break; }
            }
            if (!assigned) {
                for (auto& sid : s_snap.slot_ids) {
                    if (sid == 0) { sid = gp.id; break; }
                }
            }
        }
    }
}
// VBUS edge tracking (stock interrupt.rs: DockEnd only on a PGOOD good->lost transition)
bool              s_vbus_prev          = false;
int64_t           s_vbus_fall_us       = 0;  // time VBUS was seen going good->lost (0 = none pending)
int64_t           s_susp_since_us      = 0;  // fallback: USB suspended while docked without VBUS
constexpr int64_t kVbusLostDebounceUs  = 50'000;
constexpr int64_t kSuspendUndockUs     = 1'000'000;

// Static descriptor, config & control storage kept alive and 4-byte aligned for TinyUSB.
// Keeping s_tusb_cfg static guarantees task_ctx->desc_cfg inside esp_tinyusb can never dangle.
alignas(4) tusb_desc_device_t s_desc_device{};
alignas(4) uint8_t            s_desc_config[192]{};
char                          s_mode_serial_str[24]{"00000000-OS"};
const char*                   s_desc_strings[7]{};
tinyusb_config_t              s_tusb_cfg{};
alignas(4) uint8_t            s_ctrl_buf[256]{};

// Thread-safe circular log buffer + multi-mode USB serial console router
constexpr size_t  kLogRingSize          = 2048;
constexpr int64_t kCdcReplaySettleUs    = 400'000; // wait past esp-idf-monitor open/reset/PurgeComm
constexpr int64_t kCdcOpenGraceUs       = 1'500'000; // DTR=0 right after SET_LINE_CODING is monitor init, not close
char              s_log_ring[kLogRingSize]{};
size_t            s_ring_head           = 0;
size_t            s_ring_len            = 0;
uint64_t          s_ring_total          = 0;
bool              s_ring_wrapped        = false;
char              s_ring_last_char      = '\0';
portMUX_TYPE      s_ring_mux            = portMUX_INITIALIZER_UNLOCKED;
SemaphoreHandle_t s_tx_mutex            = nullptr;
std::atomic<bool>         s_log_hook_installed{false};
std::atomic<UsbMode>      s_active_mode{UsbMode::Off};
std::atomic<bool>         s_cdc_ready_for_tx{false};
std::atomic<bool>         s_cdc_dtr{false};
std::atomic<bool>         s_cdc_host_active{false};
std::atomic<bool>         s_dock_active{false};
std::atomic<bool>         s_cdc_replay_pending{false};
std::atomic<bool>         s_cdc_replaying{false};
std::atomic<int64_t>      s_cdc_dtr_settle_us{0};
std::atomic<int64_t>      s_cdc_last_line_coding_us{0};
std::atomic<int64_t>      s_cdc_tx_backoff_until_us{0};
std::atomic<TaskHandle_t> s_tx_owner{nullptr};
std::atomic<TaskHandle_t> s_flashgbx_rx_task{nullptr};

bool is_tinyusb_task_context() {
    const char* name = pcTaskGetName(nullptr);
    return name && std::strcmp(name, "TinyUSB") == 0;
}

void ring_append_crlf(const char* src, size_t len, char* out, size_t out_cap, size_t& out_len) {
    out_len = 0;
    portENTER_CRITICAL(&s_ring_mux);
    for (size_t i = 0; i < len; ++i) {
        const char c = src[i];
        if (c == '\n' && s_ring_last_char != '\r') {
            if (out_len < out_cap) out[out_len++] = '\r';
            s_log_ring[s_ring_head] = '\r';
            s_ring_head = (s_ring_head + 1) % kLogRingSize;
            ++s_ring_total;
            if (s_ring_len < kLogRingSize) ++s_ring_len;
            else s_ring_wrapped = true;
        }
        if (out_len < out_cap) out[out_len++] = c;
        s_log_ring[s_ring_head] = c;
        s_ring_head = (s_ring_head + 1) % kLogRingSize;
        ++s_ring_total;
        if (s_ring_len < kLogRingSize) ++s_ring_len;
        else s_ring_wrapped = true;
        s_ring_last_char = c;
    }
    portEXIT_CRITICAL(&s_ring_mux);
}

bool cdc_write_bytes(const char* data, size_t len, bool allow_wait,
                     bool is_replay = false, int64_t timeout_us = 25'000) {
    if (!data || len == 0 || !s_cdc_ready_for_tx.load(std::memory_order_acquire)) return false;

    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    if (s_tx_owner.load(std::memory_order_acquire) == me) return false;

    const bool locked = (s_tx_mutex != nullptr) &&
                        (xSemaphoreTake(s_tx_mutex, allow_wait ? pdMS_TO_TICKS(50) : 0) == pdTRUE);
    if (s_tx_mutex != nullptr && !locked) {
        return false;
    }
    if (locked) {
        s_tx_owner.store(me, std::memory_order_release);
    }

    // Re-check replay gating under s_tx_mutex so a live logger can never race between replay chunks
    bool ok = true;
    if (!is_replay &&
        (s_cdc_replaying.load(std::memory_order_acquire) ||
         s_cdc_replay_pending.load(std::memory_order_acquire))) {
        ok = false;
    }

    size_t off = 0;
    const int64_t deadline = allow_wait ? (esp_timer_get_time() + timeout_us) : 0;
    while (ok && off < len) {
        if (!s_cdc_ready_for_tx.load(std::memory_order_acquire) || !tud_cdc_n_ready(TINYUSB_CDC_ACM_0)) {
            ok = false;
            break;
        }
        // Always bound writes by tud_cdc_n_write_available() so TinyUSB's overwritable-when-DTR=0
        // FIFO mode never clobbers unread bytes while idf.py monitor (which runs with DTR=0) is reading.
        const uint32_t avail = tud_cdc_n_write_available(TINYUSB_CDC_ACM_0);
        if (avail == 0) {
            tud_cdc_n_write_flush(TINYUSB_CDC_ACM_0);
            if (!allow_wait || esp_timer_get_time() >= deadline) {
                if (allow_wait) {
                    s_cdc_tx_backoff_until_us.store(esp_timer_get_time() + 400'000, std::memory_order_release);
                }
                ok = false;
                break;
            }
            vTaskDelay(1);
            continue;
        }
        const uint32_t chunk = std::min<uint32_t>(avail, static_cast<uint32_t>(len - off));
        const uint32_t wrote = tud_cdc_n_write(TINYUSB_CDC_ACM_0, data + off, chunk);
        if (wrote > 0) {
            off += wrote;
            s_cdc_tx_backoff_until_us.store(0, std::memory_order_release);
            tud_cdc_n_write_flush(TINYUSB_CDC_ACM_0);
        } else {
            tud_cdc_n_write_flush(TINYUSB_CDC_ACM_0);
            if (!allow_wait || esp_timer_get_time() >= deadline) {
                if (allow_wait) {
                    s_cdc_tx_backoff_until_us.store(esp_timer_get_time() + 400'000, std::memory_order_release);
                }
                ok = false;
                break;
            }
            vTaskDelay(1);
        }
    }

    if (locked) {
        s_tx_owner.store(nullptr, std::memory_order_release);
        xSemaphoreGive(s_tx_mutex);
    }
    return ok && (off == len);
}

void usj_write_bytes(const char* data, size_t len) {
    if (!data || len == 0) return;
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    if (s_tx_owner.load(std::memory_order_acquire) == me) return;

    const bool locked = (s_tx_mutex != nullptr) &&
                        (xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(25)) == pdTRUE);
    if (s_tx_mutex != nullptr && !locked) {
        return;
    }
    if (locked) {
        s_tx_owner.store(me, std::memory_order_release);
    }
    usb_serial_jtag_write_raw(data, len);
    if (locked) {
        s_tx_owner.store(nullptr, std::memory_order_release);
        xSemaphoreGive(s_tx_mutex);
    }
}

int usb_log_vprintf(const char* fmt, va_list args) {
    if (xPortInIsrContext()) {
        return 0;
    }

    char raw[256];
    const int n = std::vsnprintf(raw, sizeof(raw), fmt, args);
    if (n <= 0) {
        return n;
    }
    const size_t raw_len = std::min<size_t>(static_cast<size_t>(n), sizeof(raw) - 1);

    char out[288];
    size_t out_len = 0;
    ring_append_crlf(raw, raw_len, out, sizeof(out), out_len);

    if (out_len == 0 ||
        s_cdc_replaying.load(std::memory_order_acquire) ||
        s_cdc_replay_pending.load(std::memory_order_acquire)) {
        return n;
    }

    const UsbMode cur = s_active_mode.load(std::memory_order_acquire);
    if (cur == UsbMode::DockAndConsole) {
        const bool host_or_dock = s_cdc_host_active.load(std::memory_order_acquire) ||
                                  s_dock_active.load(std::memory_order_acquire);
        if (host_or_dock && s_cdc_ready_for_tx.load(std::memory_order_acquire)) {
            const int64_t backoff = s_cdc_tx_backoff_until_us.load(std::memory_order_acquire);
            const bool backoff_clear = (backoff == 0) || (esp_timer_get_time() >= backoff);
            if (backoff_clear) {
                const bool allow_wait = s_cdc_host_active.load(std::memory_order_acquire) &&
                                        !is_tinyusb_task_context();
                cdc_write_bytes(out, out_len, allow_wait);
            }
        }
    } else if (cur == UsbMode::SerialJtag) {
        usj_write_bytes(out, out_len);
    }
    return n;
}

char s_boot_note[480]{};

void replay_log_ring(bool to_usj, const char* serial_str, bool docked) {
    auto* snap = static_cast<char*>(std::malloc(kLogRingSize));
    if (!snap) {
        s_cdc_replay_pending.store(false, std::memory_order_release);
        return;
    }

    struct ReplayGuard {
        ReplayGuard() {
            s_cdc_replaying.store(true, std::memory_order_release);
            s_cdc_replay_pending.store(false, std::memory_order_release);
        }
        ~ReplayGuard() { s_cdc_replaying.store(false, std::memory_order_release); }
    } replay_guard;

    // Let any in-flight live USB log write finish before snapshotting and replaying
    if (s_tx_mutex && xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        xSemaphoreGive(s_tx_mutex);
    }

    auto emit = [&](const char* buf, size_t n) -> bool {
        if (n == 0) return true;
        if (to_usj) {
            usj_write_bytes(buf, n);
            return true;
        }
        return cdc_write_bytes(buf, n, /*allow_wait=*/true, /*is_replay=*/true, /*timeout_us=*/250'000);
    };

    auto can_emit = [&]() -> bool {
        if (to_usj) return true;
        return s_cdc_ready_for_tx.load(std::memory_order_acquire) &&
               s_cdc_host_active.load(std::memory_order_acquire) &&
               s_cdc_tx_backoff_until_us.load(std::memory_order_acquire) == 0;
    };

    if (!to_usj) {
        s_cdc_tx_backoff_until_us.store(0, std::memory_order_release);
    }

    // Format and send the banner using `snap` first (zero 760 B stack buffer!), then reuse `snap`
    // to snapshot the ring buffer.
    size_t approx_ring_len = 0;
    char* note_copy = snap + (kLogRingSize - sizeof(s_boot_note));
    portENTER_CRITICAL(&s_ring_mux);
    approx_ring_len = s_ring_len;
    std::memcpy(note_copy, s_boot_note, sizeof(s_boot_note));
    portEXIT_CRITICAL(&s_ring_mux);
    note_copy[sizeof(s_boot_note) - 1] = '\0';

    const size_t hdr_cap = kLogRingSize - sizeof(s_boot_note);
    const int hlen = std::snprintf(
        snap, hdr_cap,
        "\r\n--- GemOS v%s %s Console (SN=%s, Docked=%s) ---\r\n"
        "--- Boot: %s ---\r\n"
        "--- Buffered boot/recent logs (%u B) ---\r\n",
        GEM_OS_VERSION,
        to_usj ? "USB Serial/JTAG" : "USB CDC (Dock+Serial)",
        serial_str ? serial_str : "00000000",
        docked ? "yes" : "no",
        note_copy[0] ? note_copy : "n/a",
        static_cast<unsigned>(approx_ring_len));
    if (hlen > 0) {
        if (!emit(snap, std::min<size_t>(static_cast<size_t>(hlen), hdr_cap - 1))) {
            std::free(snap);
            return;
        }
    }

    size_t   len        = 0;
    uint64_t snap_total = 0;
    bool     wrapped    = false;
    portENTER_CRITICAL(&s_ring_mux);
    len        = s_ring_len;
    snap_total = s_ring_total;
    wrapped    = s_ring_wrapped;
    if (len > 0) {
        const size_t start = (s_ring_head + kLogRingSize - len) % kLogRingSize;
        const size_t first = std::min(len, kLogRingSize - start);
        std::memcpy(snap, s_log_ring + start, first);
        if (len > first) {
            std::memcpy(snap + first, s_log_ring, len - first);
        }
    }
    portEXIT_CRITICAL(&s_ring_mux);

    size_t begin = 0;
    if (wrapped && len > 0) {
        // Start cleanly on the first complete log line after wrap
        for (size_t i = 0; i < len; ++i) {
            if (snap[i] == '\n') {
                begin = i + 1;
                break;
            }
        }
    }

    for (size_t off = begin; off < len; ) {
        if (!can_emit()) break;
        const size_t chunk = std::min<size_t>(128, len - off);
        if (!emit(snap + off, chunk)) break;
        off += chunk;
        vTaskDelay(2);
    }

    if (can_emit()) {
        static constexpr const char kTail[] = "--- Live logs ---\r\n";
        emit(kTail, sizeof(kTail) - 1);

        // Flush any log lines appended to the ring while replay was in progress
        size_t delta_len = 0;
        portENTER_CRITICAL(&s_ring_mux);
        if (s_ring_total > snap_total) {
            const uint64_t diff = s_ring_total - snap_total;
            delta_len = static_cast<size_t>(std::min<uint64_t>(diff, kLogRingSize));
            const size_t start = (s_ring_head + kLogRingSize - delta_len) % kLogRingSize;
            const size_t first = std::min(delta_len, kLogRingSize - start);
            std::memcpy(snap, s_log_ring + start, first);
            if (delta_len > first) {
                std::memcpy(snap + first, s_log_ring, delta_len - first);
            }
        }
        portEXIT_CRITICAL(&s_ring_mux);

        for (size_t off = 0; off < delta_len; ) {
            if (!can_emit()) break;
            const size_t chunk = std::min<size_t>(128, delta_len - off);
            if (!emit(snap + off, chunk)) break;
            off += chunk;
            vTaskDelay(2);
        }
    }
    std::free(snap);
}

void cdc_line_coding_cb(int itf, cdcacm_event_t* event) {
    if (itf != TINYUSB_CDC_ACM_0 || !event || event->type != CDC_EVENT_LINE_CODING_CHANGED) {
        return;
    }
    if (s_active_mode.load(std::memory_order_acquire) != UsbMode::DockAndConsole) {
        return;
    }
    // Host terminal (including idf.py monitor, which runs with DTR=0) just opened and
    // configured the COM port: mark host active and schedule boot log replay after settle.
    const int64_t now = esp_timer_get_time();
    s_cdc_last_line_coding_us.store(now, std::memory_order_release);
    s_cdc_host_active.store(true, std::memory_order_release);
    s_cdc_tx_backoff_until_us.store(0, std::memory_order_release);
    s_cdc_dtr_settle_us.store(now, std::memory_order_release);
    s_cdc_replay_pending.store(true, std::memory_order_release);
    if (s_instance) {
        s_instance->on_cdc_state_changed();
    }
}

void cdc_line_state_cb(int itf, cdcacm_event_t* event) {
    if (itf != TINYUSB_CDC_ACM_0 || !event || event->type != CDC_EVENT_LINE_STATE_CHANGED) {
        return;
    }
    if (s_active_mode.load(std::memory_order_acquire) != UsbMode::DockAndConsole) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    const bool dtr = event->line_state_changed_data.dtr;
    const bool rts = event->line_state_changed_data.rts;
    const bool prev_dtr = s_cdc_dtr.exchange(dtr, std::memory_order_acq_rel);
    if (dtr) {
        s_cdc_host_active.store(true, std::memory_order_release);
        s_cdc_tx_backoff_until_us.store(0, std::memory_order_release);
        // Trigger log replay on DTR rising edge, and push back the settle timer if the host
        // monitor is still toggling RTS during open_serial()/hard_reset().
        if (!prev_dtr || s_cdc_replay_pending.load(std::memory_order_acquire)) {
            s_cdc_dtr_settle_us.store(now, std::memory_order_release);
            s_cdc_replay_pending.store(true, std::memory_order_release);
            if (s_instance) {
                s_instance->on_cdc_state_changed();
            }
        }
    } else {
        const int64_t lc_us = s_cdc_last_line_coding_us.load(std::memory_order_acquire);
        const bool in_open_grace = (lc_us != 0) && ((now - lc_us) < kCdcOpenGraceUs);
        if (in_open_grace) {
            // idf.py monitor toggles RTS and drops DTR=0 immediately after SET_LINE_CODING.
            // Keep the session active and push back settle so replay lands after PurgeComm().
            s_cdc_host_active.store(true, std::memory_order_release);
            s_cdc_tx_backoff_until_us.store(0, std::memory_order_release);
            if (s_cdc_replay_pending.load(std::memory_order_acquire)) {
                s_cdc_dtr_settle_us.store(now, std::memory_order_release);
            }
        } else if (!rts) {
            // Host closed the COM port (DTR=0, RTS=0 outside open grace window)
            s_cdc_host_active.store(false, std::memory_order_release);
            s_cdc_replay_pending.store(false, std::memory_order_release);
        }
    }
}

void cdc1_rx_cb(int itf, cdcacm_event_t* event) {
    if (itf != TINYUSB_CDC_ACM_1 || !event || event->type != CDC_EVENT_RX) {
        return;
    }
    TaskHandle_t t = s_flashgbx_rx_task.load(std::memory_order_acquire);
    if (t) {
        xTaskNotifyGive(t);
    }
}

void cdc1_line_state_cb(int itf, cdcacm_event_t* event) {
    if (itf != TINYUSB_CDC_ACM_1 || !event || event->type != CDC_EVENT_LINE_STATE_CHANGED) {
        return;
    }
    TaskHandle_t t = s_flashgbx_rx_task.load(std::memory_order_acquire);
    if (t) {
        xTaskNotifyGive(t);
    }
}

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
    } else if (event->id == TINYUSB_EVENT_ATTACHED) {
        self->on_usb_attached();
    }
}

struct TusbOpReq {
    const tinyusb_config_t* cfg{nullptr}; // non-null => install, null => uninstall
    SemaphoreHandle_t       done{nullptr};
    esp_err_t               err{ESP_FAIL};
};

void tusb_core0_worker(void* arg) {
    auto* req = static_cast<TusbOpReq*>(arg);
    if (req->cfg) {
        req->err = tinyusb_driver_install(req->cfg);
    } else {
        req->err = tinyusb_driver_uninstall();
    }
    xSemaphoreGive(req->done);
    vTaskDelete(nullptr);
}

esp_err_t run_tusb_op_core0(const tinyusb_config_t* cfg) {
    // Run tinyusb_driver_install() and tinyusb_driver_uninstall() on a private short-lived
    // task pinned to Core 0 (same core as the TinyUSB task and DWC2 IRQ) at priority 7
    // (above TinyUSB's priority 6) with a 6 KB stack:
    // - Install: isolates tinyusb_task_start()'s ulTaskNotifyTake() from unrelated ui_task
    //   notifications (FPGA/VBUS/USB ISRs) and gives ample stack headroom for esp_log_vprintf().
    // - Uninstall: guarantees Core 0 TinyUSB (prio 6) cannot be mid-execution on either core
    //   when tinyusb_task_stop() calls vTaskDelete(), and frees the Core 0 DWC2 IRQ locally
    //   without cross-core IPC or task-teardown races.
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (done) {
        TusbOpReq req{cfg, done, ESP_FAIL};
        TaskHandle_t helper = nullptr;
        const BaseType_t ok = xTaskCreatePinnedToCore(
            &tusb_core0_worker, cfg ? "tusb_init" : "tusb_deinit", 6144, &req,
            7, &helper, 0);
        if (ok == pdPASS) {
            xSemaphoreTake(done, portMAX_DELAY);
            vSemaphoreDelete(done);
            // Allow Core 0 IDLE task to reclaim the short-lived helper (and deleted TinyUSB) stack
            vTaskDelay(pdMS_TO_TICKS(25));
            return req.err;
        }
        vSemaphoreDelete(done);
    }

    // Fallback under extreme heap pressure
    if (cfg) {
        (void)ulTaskNotifyTake(pdTRUE, 0);
        esp_err_t err = tinyusb_driver_install(cfg);
        if (err == ESP_OK) {
            const int64_t deadline = esp_timer_get_time() + 3'000'000;
            while (!tud_inited() && esp_timer_get_time() < deadline) {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            if (!tud_inited()) {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        return err;
    }
    return tinyusb_driver_uninstall();
}

} // namespace

void UsbDock::set_boot_note(const char* note) {
    portENTER_CRITICAL(&s_ring_mux);
    if (note && note[0]) {
        std::strncpy(s_boot_note, note, sizeof(s_boot_note) - 1);
        s_boot_note[sizeof(s_boot_note) - 1] = '\0';
    } else {
        s_boot_note[0] = '\0';
    }
    portEXIT_CRITICAL(&s_ring_mux);
}

void UsbDock::install_log_hook() {
    if (s_log_hook_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!s_tx_mutex) {
        s_tx_mutex = xSemaphoreCreateMutex();
    }
    esp_log_set_vprintf(&usb_log_vprintf);
}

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

    // Suppress esp_tinyusb's 900-byte UTF-8 descriptor summary box (truncates mid-UTF-8 in 256 B log lines)
    esp_log_level_set("tusb_desc", ESP_LOG_WARN);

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

    ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_VBUS_PGOOD, &vbus_pgood_isr, this));

    // When the user explicitly enabled USB Serial/JTAG in Diagnostics and then connects
    // idf.py monitor (or OpenOCD/esptool), the host's RTS/JTAG reset triggers ESP_RST_USB.
    // Preserve Serial/JTAG across ESP_RST_USB without bouncing the PHY so the monitor stays
    // attached cleanly; any cold boot, GemOS reboot, or power-off restores Dock+Serial.
    const bool keep_usj = (esp_reset_reason() == ESP_RST_USB) &&
                          (s_usj_sticky_magic == kUsjStickyMagic);
    if (keep_usj) {
        if (!usb_serial_jtag_needs_restore()) {
            install_log_hook();
            mode_ = UsbMode::SerialJtag;
            s_active_mode.store(UsbMode::SerialJtag, std::memory_order_release);
            ESP_LOGI(TAG, "USB mode=Serial/JTAG preserved across USB reset (Dock disabled until reboot or switch)");
            return ESP_OK;
        }
        return set_mode(UsbMode::SerialJtag);
    }
    s_usj_sticky_magic = 0;

    if (usb_serial_jtag_needs_restore()) {
        // Software reboot from the Game Bub DFU bootloader (or a prior OTG session) does not
        // reset the ESP32-S3 USB OTG peripheral and can leave D+ pulled high. Force a crisp
        // 250 ms SE0 disconnect and hard-reset USB Wrap/OTG so the host tears down the prior
        // DFU device cleanly before GemOS enumerates.
        PERIPH_RCC_ATOMIC() {
            usb_wrap_ll_enable_bus_clock(true);
        }
        USB_WRAP.otg_conf.ahb_clk_force_on = 1;
        USB_WRAP.otg_conf.phy_clk_force_on = 1;
        USB_DWC.pcgcctl_reg.stoppclk       = 0;
        USB_DWC.pcgcctl_reg.gatehclk       = 0;
        USB_DWC.pcgcctl_reg.pwrclmp        = 0;
        USB_DWC.pcgcctl_reg.rstpdwnmodule  = 0;

        const usb_wrap_pull_override_vals_t se0 = {
            .dp_pu = false,
            .dm_pu = false,
            .dp_pd = true,
            .dm_pd = true,
        };
        usb_wrap_ll_phy_enable_pull_override(&USB_WRAP, &se0);
        USB_DWC.dctl_reg.sftdiscon = 1;
        vTaskDelay(pdMS_TO_TICKS(250));

        PERIPH_RCC_ATOMIC() {
            usb_wrap_ll_reset_register();
        }
    }

    // Boot directly into Dock + USB CDC Console mode (matches official Game Bub v1.1.0)
    return set_mode(UsbMode::DockAndConsole);
}

void UsbDock::set_notify_task(TaskHandle_t task) {
    notify_task_.store(task, std::memory_order_release);
}

void UsbDock::notify_ui() {
    TaskHandle_t t = notify_task_.load(std::memory_order_acquire);
    if (t) {
        xTaskNotifyGive(t);
    }
}

void IRAM_ATTR UsbDock::on_vbus_lost_isr() {
    TaskHandle_t t = notify_task_.load(std::memory_order_acquire);
    if (t) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(t, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

void UsbDock::build_descriptors(UsbMode target_mode) {
    const bool pure_msc = (target_mode == UsbMode::MassStorage);
    // Windows keys Enum\USB device instances by VID+PID+iSerialNumber (ignoring bcdDevice).
    // Giving each USB mode a distinct iSerialNumber (and pure MSC its own Espressif
    // VID/PID 303A:4002) isolates every mode from the DFU bootloader (bare <serial> on
    // 1209:B010) and avoids stale driver/COM bindings across mode switches.
    // USB Mass Storage BOT 1.0 Section 4.1.1 strictly requires >= 12 uppercase hex chars
    // ('0'-'9', 'A'-'F') for iSerialNumber; Windows USBSTOR.SYS validates this string.
    if (pure_msc) {
        std::snprintf(s_mode_serial_str, sizeof(s_mode_serial_str), "5D00%s", serial_str_);
    } else if (target_mode == UsbMode::FlashGbx) {
        std::snprintf(s_mode_serial_str, sizeof(s_mode_serial_str), "%s-GBX", serial_str_);
    } else {
        std::snprintf(s_mode_serial_str, sizeof(s_mode_serial_str), "%s-OS", serial_str_);
    }

    s_desc_strings[0] = "\x09\x04";
    s_desc_strings[1] = "Second Bedroom";
    s_desc_strings[2] = pure_msc ? "Game Bub SD Card" : "Game Bub Handheld";
    s_desc_strings[3] = s_mode_serial_str;
    s_desc_strings[4] = "CDC Device";
    s_desc_strings[5] = "MSC Device";
    s_desc_strings[6] = "Game Bub Control";

    const uint8_t hw_major = static_cast<uint8_t>((efuse_hw_ver_ >> 16) & 0xFFu);
    const uint8_t hw_minor = static_cast<uint8_t>((efuse_hw_ver_ >> 8) & 0xFFu);
    const uint16_t mode_id = (target_mode == UsbMode::FlashGbx)    ? 3u
                           : (target_mode == UsbMode::MassStorage) ? 4u
                                                                   : 5u;
    const uint16_t bcd_dev = static_cast<uint16_t>(
        (static_cast<uint16_t>(hw_major) << 8) |
        ((static_cast<uint16_t>(hw_minor) & 0x0Fu) << 4) |
        mode_id);

    s_desc_device = {};
    s_desc_device.bLength            = sizeof(tusb_desc_device_t);
    s_desc_device.bDescriptorType    = TUSB_DESC_DEVICE;
    s_desc_device.bcdUSB             = 0x0200;
    s_desc_device.bDeviceClass       = static_cast<uint8_t>(pure_msc ? TUSB_CLASS_UNSPECIFIED : TUSB_CLASS_MISC);
    s_desc_device.bDeviceSubClass    = pure_msc ? uint8_t{0} : static_cast<uint8_t>(MISC_SUBCLASS_COMMON);
    s_desc_device.bDeviceProtocol    = pure_msc ? uint8_t{0} : static_cast<uint8_t>(MISC_PROTOCOL_IAD);
    s_desc_device.bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE;
    s_desc_device.idVendor           = pure_msc ? USB_VID_ESPRESSIF : USB_VID_GAMEBUB;
    s_desc_device.idProduct          = pure_msc ? USB_PID_MSC       : USB_PID_GAMEBUB;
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

    auto append_cdc = [&]() {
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
    };

    if (pure_msc) {
        // Pure single-interface USB Mass Storage device (bypasses Windows usbccgp.sys composite
        // driver completely so USBSTOR.SYS binds reliably every time).
        const uint8_t itf = itf_count++;
        const uint8_t ep_out = ++ep_num;
        const uint8_t ep_in  = static_cast<uint8_t>(0x80u | ep_out);
        const uint8_t desc[] = {
            9, TUSB_DESC_INTERFACE, itf, 0, 2, TUSB_CLASS_MSC, 0x06, 0x50, 5,
            7, TUSB_DESC_ENDPOINT, ep_out, TUSB_XFER_BULK, 64, 0, 0,
            7, TUSB_DESC_ENDPOINT, ep_in,  TUSB_XFER_BULK, 64, 0, 0,
        };
        append(desc, sizeof(desc));
    } else {
        // Interface 0: Game Bub Vendor Control (2 Bulk EPs in DockAndConsole, 0 EPs in FlashGbx)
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

        // Interfaces 1 & 2: CDC ACM 0 serial console (relayed by dock & usable on PC)
        append_cdc();

        if (target_mode == UsbMode::FlashGbx) {
            // Interfaces 3 & 4: CDC ACM 1 serial data bridge for FlashGBX (matches stock ConsoleAndSerial)
            append_cdc();
        }
    }

    // Finalize 9-byte Configuration Descriptor header
    // Note: Do not advertise REMOTE_WAKEUP unless CONFIG_TINYUSB_SUSPEND_CALLBACK is enabled,
    // so Windows usbser.sys does not attempt selective-suspend transitions on idle COM ports.
    const uint16_t total_len = static_cast<uint16_t>(pos);
    p[0] = 9;
    p[1] = TUSB_DESC_CONFIGURATION;
    p[2] = static_cast<uint8_t>(total_len & 0xFFu);
    p[3] = static_cast<uint8_t>((total_len >> 8) & 0xFFu);
    p[4] = itf_count;
    p[5] = 1;    // bConfigurationValue
    p[6] = 0;    // iConfiguration
    p[7] = 0x80; // Bus-powered (USB 2.0 reserved bit 7 = 1)
    p[8] = 50;   // 100 mA
}

esp_err_t UsbDock::set_mode(UsbMode new_mode) {
    if (new_mode == mode_) return ESP_OK;

    install_log_hook();

    // Suppress UI task notifications while tearing down / reinstalling TinyUSB so detach/VBUS
    // callbacks cannot race or leave stale notifications pending on ui_task.
    struct NotifySuppressGuard {
        std::atomic<TaskHandle_t>& slot;
        TaskHandle_t               saved;
        explicit NotifySuppressGuard(std::atomic<TaskHandle_t>& s)
            : slot(s), saved(s.exchange(nullptr, std::memory_order_acq_rel)) {}
        ~NotifySuppressGuard() {
            slot.store(saved, std::memory_order_release);
        }
    } notify_guard(notify_task_);

    auto is_tusb_mode = [](UsbMode m) {
        return m == UsbMode::DockAndConsole || m == UsbMode::MassStorage || m == UsbMode::FlashGbx;
    };

    // Stop live USB log emission before switching PHYs/drivers (logs stay buffered in ring)
    s_active_mode.store(UsbMode::Off, std::memory_order_release);
    s_cdc_ready_for_tx.store(false, std::memory_order_release);
    s_cdc_replay_pending.store(false, std::memory_order_release);
    s_cdc_dtr.store(false, std::memory_order_release);
    s_cdc_host_active.store(false, std::memory_order_release);
    s_dock_active.store(false, std::memory_order_release);
    s_cdc_last_line_coding_us.store(0, std::memory_order_release);
    s_cdc_tx_backoff_until_us.store(0, std::memory_order_release);
    if (new_mode != UsbMode::FlashGbx) {
        s_flashgbx_rx_task.store(nullptr, std::memory_order_release);
    }
    // Wait for any in-flight cross-core CDC/USJ log write to exit before tearing down TinyUSB
    if (s_tx_mutex && xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        xSemaphoreGive(s_tx_mutex);
    }

    // 1. Tear down previous TinyUSB or Serial/JTAG session cleanly
    if (is_tusb_mode(mode_)) {
        // Ensure USB Wrap / DWC2 clocks are enabled FIRST in case the host suspended USB
        PERIPH_RCC_ATOMIC() {
            usb_wrap_ll_enable_bus_clock(true);
        }
        USB_WRAP.otg_conf.ahb_clk_force_on = 1;
        USB_WRAP.otg_conf.phy_clk_force_on = 1;
        USB_DWC.pcgcctl_reg.stoppclk       = 0;
        USB_DWC.pcgcctl_reg.gatehclk       = 0;
        USB_DWC.pcgcctl_reg.pwrclmp        = 0;
        USB_DWC.pcgcctl_reg.rstpdwnmodule  = 0;

        if (tud_inited()) {
            tud_disconnect();
        }
        // Actively pull D+/D- low (SE0) for 400 ms so Windows tears down any open COM port
        // (e.g. idf.py monitor on COM9) cleanly before a different USB mode enumerates.
        const usb_wrap_pull_override_vals_t se0 = {
            .dp_pu = false,
            .dm_pu = false,
            .dp_pd = true,
            .dm_pd = true,
        };
        usb_wrap_ll_phy_enable_pull_override(&USB_WRAP, &se0);
        vTaskDelay(pdMS_TO_TICKS(50));

        // Mask DWC2 global interrupts while holding the remainder of SE0 so no new USB IRQs
        // can push events into _usbd_q, allowing Core 0's TinyUSB task (prio 6) to finish
        // draining any pending events and park cleanly in xQueueReceive before vTaskDelete().
        USB_DWC.gahbcfg_reg.glbllntrmsk = 0;
        vTaskDelay(pdMS_TO_TICKS(350));

        run_tusb_op_core0(nullptr);

        // Deinit CDC-ACM ports AFTER TinyUSB task has stopped so callbacks can never race
        if (cdc1_initialized_) {
            tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_1);
            cdc1_initialized_ = false;
        }
        if (cdc_initialized_) {
            tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_0);
            cdc_initialized_ = false;
        }

        // Any previous dock session ends when TinyUSB tears down
        if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (s_snap.dock.docked) {
                handle_dock_end_locked();
            }
            xSemaphoreGive(s_mutex);
        }
    } else if (mode_ == UsbMode::SerialJtag) {
        // Electrically detach native USB Serial/JTAG (200 ms SE0) whenever leaving SerialJtag
        usb_serial_jtag_prepare_for_otg();
    } else if (mode_ == UsbMode::Off && is_tusb_mode(new_mode) && !usb_serial_jtag_needs_restore()) {
        // Cold-boot transition: ROM/bootloader USB Serial/JTAG still owns the internal PHY
        usb_serial_jtag_prepare_for_otg();
    }

    mode_ = UsbMode::Off;

    if (new_mode == UsbMode::Off) {
        s_usj_sticky_magic = 0;
        return ESP_OK;
    }

    if (new_mode == UsbMode::SerialJtag) {
        s_usj_sticky_magic = kUsjStickyMagic;
        usb_serial_jtag_restore(/*only_if_needed=*/false);
        mode_ = UsbMode::SerialJtag;
        s_active_mode.store(UsbMode::SerialJtag, std::memory_order_release);
        ESP_LOGI(TAG, "USB mode=Serial/JTAG active (native COM / JTAG; Dock disabled until reboot or switch)");
        return ESP_OK;
    }

    s_usj_sticky_magic = 0;

    // 2. Build custom Game Bub descriptors and pre-register CDC-ACM callbacks BEFORE
    //    tinyusb_driver_install() so fast hosts never miss initial SET_LINE_CODING /
    //    SET_CONTROL_LINE_STATE control transfers during enumeration.
    build_descriptors(new_mode);

    auto cleanup_cdc = [&]() {
        if (cdc1_initialized_) {
            tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_1);
            cdc1_initialized_ = false;
        }
        if (cdc_initialized_) {
            tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_0);
            cdc_initialized_ = false;
        }
    };

    if (new_mode == UsbMode::DockAndConsole || new_mode == UsbMode::FlashGbx) {
        tinyusb_config_cdcacm_t acm_cfg{};
        acm_cfg.cdc_port = TINYUSB_CDC_ACM_0;
        if (new_mode == UsbMode::DockAndConsole) {
            acm_cfg.callback_line_state_changed  = &cdc_line_state_cb;
            acm_cfg.callback_line_coding_changed = &cdc_line_coding_cb;
        }
        if (tinyusb_cdcacm_init(&acm_cfg) == ESP_OK) {
            cdc_initialized_ = true;
        } else {
            ESP_LOGW(TAG, "tinyusb_cdcacm_init(0) failed");
        }
    }

    if (new_mode == UsbMode::FlashGbx) {
        tinyusb_config_cdcacm_t acm1_cfg{};
        acm1_cfg.cdc_port                    = TINYUSB_CDC_ACM_1;
        acm1_cfg.callback_rx                 = &cdc1_rx_cb;
        acm1_cfg.callback_line_state_changed = &cdc1_line_state_cb;
        if (tinyusb_cdcacm_init(&acm1_cfg) == ESP_OK) {
            cdc1_initialized_ = true;
        } else {
            ESP_LOGE(TAG, "tinyusb_cdcacm_init(1) failed");
            cleanup_cdc();
            return ESP_FAIL;
        }
    }

    s_tusb_cfg = {};
    s_tusb_cfg.port = TINYUSB_PORT_FULL_SPEED_0;
    s_tusb_cfg.phy.skip_setup      = false;
    s_tusb_cfg.phy.self_powered    = false;
    s_tusb_cfg.phy.vbus_monitor_io = -1;
    s_tusb_cfg.task.size           = 6144;
    s_tusb_cfg.task.priority       = 6;
    s_tusb_cfg.task.xCoreID        = 0;
    s_tusb_cfg.descriptor.device            = &s_desc_device;
    s_tusb_cfg.descriptor.qualifier         = nullptr;
    s_tusb_cfg.descriptor.string            = s_desc_strings;
    s_tusb_cfg.descriptor.string_count      = static_cast<int>(sizeof(s_desc_strings) / sizeof(s_desc_strings[0]));
    s_tusb_cfg.descriptor.full_speed_config = s_desc_config;
    s_tusb_cfg.descriptor.high_speed_config = nullptr;
    s_tusb_cfg.pm_lock_enable = false;
    s_tusb_cfg.event_cb       = &tinyusb_event_handler;
    s_tusb_cfg.event_arg      = this;

    esp_err_t err = run_tusb_op_core0(&s_tusb_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(err));
        cleanup_cdc();
        return err;
    }

    if (new_mode == UsbMode::DockAndConsole && cdc_initialized_) {
        s_cdc_ready_for_tx.store(true, std::memory_order_release);
    }

    mode_ = new_mode;
    s_active_mode.store(new_mode, std::memory_order_release);
    const char* mode_desc = (new_mode == UsbMode::FlashGbx)    ? "CDC0+FlashGBX CDC1"
                          : (new_mode == UsbMode::MassStorage) ? "Pure MSC"
                                                               : "Dock+CDC0";
    ESP_LOGI(TAG, "USB mode=%u ready (VID=%04X PID=%04X REV=%04X SN=%s, %s)",
             static_cast<unsigned>(new_mode),
             static_cast<unsigned>(s_desc_device.idVendor),
             static_cast<unsigned>(s_desc_device.idProduct),
             static_cast<unsigned>(s_desc_device.bcdDevice),
             s_mode_serial_str, mode_desc);
    return ESP_OK;
}

bool UsbDock::is_usb_connected() const {
    return tud_inited() && tud_connected();
}

bool UsbDock::is_usb_mounted() const {
    return tud_inited() && tud_mounted();
}

void UsbDock::set_flashgbx_rx_task(TaskHandle_t task) {
    s_flashgbx_rx_task.store(task, std::memory_order_release);
}

bool UsbDock::is_flashgbx_usb_ready() const {
    return mode_ == UsbMode::FlashGbx && cdc1_initialized_ && tud_cdc_n_ready(TINYUSB_CDC_ACM_1);
}

bool UsbDock::is_flashgbx_connected() const {
    return mode_ == UsbMode::FlashGbx && cdc1_initialized_ && tud_cdc_n_connected(TINYUSB_CDC_ACM_1);
}

size_t UsbDock::flashgbx_read(uint8_t* dst, size_t max_len) {
    if (mode_ != UsbMode::FlashGbx || !cdc1_initialized_ || !dst || max_len == 0) return 0;
    size_t got = 0;
    if (tinyusb_cdcacm_read(TINYUSB_CDC_ACM_1, dst, max_len, &got) != ESP_OK) {
        return 0;
    }
    return got;
}

size_t UsbDock::flashgbx_write(const uint8_t* src, size_t len, bool flush) {
    if (mode_ != UsbMode::FlashGbx || !cdc1_initialized_ || !src || len == 0) return 0;
    size_t off = 0;
    const int64_t deadline = esp_timer_get_time() + 1'500'000;
    while (off < len && mode_ == UsbMode::FlashGbx) {
        const size_t queued = tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_1, src + off, len - off);
        if (queued > 0) {
            off += queued;
            // Immediately kick the IN endpoint without sleeping (critical for 75 ms QUERY_FW_INFO timeout)
            tud_cdc_n_write_flush(TINYUSB_CDC_ACM_1);
        } else {
            tud_cdc_n_write_flush(TINYUSB_CDC_ACM_1);
            if (!tud_cdc_n_ready(TINYUSB_CDC_ACM_1) || esp_timer_get_time() >= deadline) {
                break;
            }
            vTaskDelay(1);
        }
    }
    if (flush && off > 0) {
        tud_cdc_n_write_flush(TINYUSB_CDC_ACM_1);
    }
    return off;
}

void UsbDock::handle_dock_end_locked() {
    s_snap.dock = DockInfo{};
    s_dock_active.store(false, std::memory_order_release);
    for (auto& gp : s_snap.gamepads) gp = DockGamepad{};
    s_snap.slot_ids.fill(0);
    s_snap.mouse_slot_ids.fill(0);
    s_snap.gamepad_count  = 0;
    s_snap.mouse_count    = 0;
    s_snap.keyboard_count = 0;
    s_snap.lightgun_count = 0;
    s_mouse_dx.fill(0);
    s_mouse_dy.fill(0);
    s_mouse_wheel.fill(0);
    ++s_snap.input_seq;
    s_pending.dock_changed = true;
    s_pending.now_docked   = false;
}

void UsbDock::on_usb_attached() {
    notify_ui();
}

void UsbDock::on_usb_detached() {
    // Stock firmware registers no TinyUSB event callback, so a USB "detach" never ends the dock
    // session there. Undock is driven by the VBUS edge / suspend fallback instead.
    s_cdc_dtr.store(false, std::memory_order_release);
    s_cdc_host_active.store(false, std::memory_order_release);
    s_cdc_replay_pending.store(false, std::memory_order_release);
    s_cdc_tx_backoff_until_us.store(0, std::memory_order_release);
    ESP_LOGD(TAG, "USB detached (dock session kept; VBUS edge decides undock)");
    notify_ui();
}

void UsbDock::on_cdc_state_changed() {
    notify_ui();
}

void UsbDock::poll_vbus_undock() {
    const bool    vbus = is_vbus_present();
    const int64_t t    = esp_timer_get_time();

    bool docked_now = false;
    bool logged_undock = false;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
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

        const bool active = s_snap.dock.docked || s_snap.gamepad_count > 0 ||
                            s_snap.mouse_count > 0 || s_snap.keyboard_count > 0 ||
                            s_snap.lightgun_count > 0;
        if (active && !lost && susp_no_vbus) {
            if (s_susp_since_us == 0) s_susp_since_us = t;
            else if ((t - s_susp_since_us) >= kSuspendUndockUs) lost = true;
        }
        if (active && lost) {
            handle_dock_end_locked();
            s_susp_since_us = 0;
            logged_undock   = true;
        }
        docked_now = s_snap.dock.docked;
        xSemaphoreGive(s_mutex);
    }
    if (logged_undock) {
        ESP_LOGI(TAG, "VBUS lost: undocked");
    }

    // Replay buffered boot/recent logs once a host serial monitor connects and settles
    // (works for both DTR=1 terminals like PuTTY and DTR=0 monitors like idf.py monitor).
    if (mode_ == UsbMode::DockAndConsole &&
        s_cdc_replay_pending.load(std::memory_order_acquire)) {
        const int64_t settle = s_cdc_dtr_settle_us.load(std::memory_order_acquire);
        if ((t - settle) >= kCdcReplaySettleUs) {
            if (s_cdc_ready_for_tx.load(std::memory_order_acquire) &&
                tud_cdc_n_ready(TINYUSB_CDC_ACM_0) &&
                s_cdc_host_active.load(std::memory_order_acquire)) {
                replay_log_ring(/*to_usj=*/false, serial_str_, docked_now);
            } else {
                s_cdc_replay_pending.store(false, std::memory_order_release);
            }
        }
    } else if (mode_ == UsbMode::SerialJtag && usb_serial_jtag_poll_reconnect_log()) {
        replay_log_ring(/*to_usj=*/true, serial_str_, false);
    }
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
    }
}

void UsbDock::consume_mouse_deltas(std::array<DockMouseDelta, 2>& out) {
    out[0] = DockMouseDelta{};
    out[1] = DockMouseDelta{};
    if (!s_mutex || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
    for (size_t m = 0; m < 2; ++m) {
        const uint32_t msid = s_snap.mouse_slot_ids[m];
        if (msid == 0) continue;
        for (size_t i = 0; i < s_snap.gamepads.size(); ++i) {
            const auto& gp = s_snap.gamepads[i];
            if (!gp.connected || gp.kind != DockDeviceKind::Mouse || gp.id != msid) continue;
            const int32_t step_dx = std::clamp<int32_t>(s_mouse_dx[i], -255, 255);
            const int32_t step_dy = std::clamp<int32_t>(s_mouse_dy[i], -255, 255);
            const int32_t step_w  = std::clamp<int32_t>(s_mouse_wheel[i], -127, 127);
            out[m].connected = true;
            out[m].dx        = step_dx;
            out[m].dy        = step_dy;
            out[m].wheel     = step_w;
            out[m].buttons   = static_cast<uint8_t>(gp.state.raw_buttons & 0x07u);
            s_mouse_dx[i]    -= step_dx;
            s_mouse_dy[i]    -= step_dy;
            s_mouse_wheel[i] -= step_w;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
}

void UsbDock::clear_mouse_deltas() {
    if (!s_mutex || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
    s_mouse_dx.fill(0);
    s_mouse_dy.fill(0);
    s_mouse_wheel.fill(0);
    xSemaphoreGive(s_mutex);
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
                // Clear stale devices just like official worker/mod.rs on DockBegin
                for (auto& gp : s_snap.gamepads) gp = DockGamepad{};
                s_snap.slot_ids.fill(0);
                s_snap.mouse_slot_ids.fill(0);
                s_snap.gamepad_count  = 0;
                s_snap.mouse_count    = 0;
                s_snap.keyboard_count = 0;
                s_snap.lightgun_count = 0;
                s_mouse_dx.fill(0);
                s_mouse_dy.fill(0);
                s_mouse_wheel.fill(0);
                ++s_snap.input_seq;

                s_snap.dock.docked           = true;
                s_dock_active.store(true, std::memory_order_release);
                s_snap.dock.serial           = serial;
                s_snap.dock.hardware_version = hw_ver;
                std::memcpy(s_snap.dock.firmware_version, fw_str, sizeof(s_snap.dock.firmware_version));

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
                    for (size_t i = 0; i < s_snap.gamepads.size(); ++i) {
                        auto& gp = s_snap.gamepads[i];
                        if (!gp.connected) {
                            gp = DockGamepad{};
                            gp.id         = id;
                            gp.connected  = true;
                            gp.has_analog = has_analog;
                            gp.kind       = DockDeviceKind::Gamepad;
                            std::memcpy(gp.model, model, mlen + 1);
                            s_mouse_dx[i] = s_mouse_dy[i] = s_mouse_wheel[i] = 0;
                            added = true;
                            break;
                        }
                    }
                    if (added) {
                        recount_and_assign_slots_locked();
                        ++s_snap.input_seq;
                        s_pending.gamepad_toast_valid = true;
                        std::snprintf(s_pending.gamepad_toast, sizeof(s_pending.gamepad_toast),
                                      "%s", TRW("USB device connected", 38));
                    }
                }
                xSemaphoreGive(s_mutex);
            }
            ESP_LOGI(TAG, "Dock device connected: id=%lu analog=%d model='%s'",
                     static_cast<unsigned long>(id), has_analog ? 1 : 0, model);
            notify_ui();
            return true;
        }

        case REQ_GAMEPAD_DISCONNECT: {
            if (len < 4) return false;
            const uint32_t id = read_le32(data + 0);
            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                bool removed = false;
                DockDeviceKind old_kind = DockDeviceKind::Gamepad;
                for (size_t i = 0; i < s_snap.gamepads.size(); ++i) {
                    auto& gp = s_snap.gamepads[i];
                    if (gp.connected && gp.id == id) {
                        old_kind = gp.kind;
                        gp = DockGamepad{};
                        s_mouse_dx[i] = s_mouse_dy[i] = s_mouse_wheel[i] = 0;
                        removed = true;
                        break;
                    }
                }
                if (removed) {
                    recount_and_assign_slots_locked();
                    ++s_snap.input_seq;
                    s_pending.gamepad_toast_valid = true;
                    const char* lbl = (old_kind == DockDeviceKind::Mouse)    ? TRW("USB mouse disconnected", 38)
                                    : (old_kind == DockDeviceKind::Keyboard) ? TRW("USB keyboard disconnected", 38)
                                    : (old_kind == DockDeviceKind::LightGun) ? TRW("Light gun disconnected", 38)
                                                                             : TRW("Gamepad disconnected", 38);
                    std::snprintf(s_pending.gamepad_toast, sizeof(s_pending.gamepad_toast), "%s", lbl);
                }
                xSemaphoreGive(s_mutex);
            }
            ESP_LOGI(TAG, "Dock device disconnected: id=%lu", static_cast<unsigned long>(id));
            notify_ui();
            return true;
        }

        case REQ_GAMEPAD_DATA: {
            if (len < 20) return false;
            const uint32_t id = read_le32(data + 0);
            const uint8_t* d  = data + 4;
            const uint32_t raw_buttons = read_le32(d + 0);

            GamepadInput in{};
            in.raw_buttons = raw_buttons;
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

            DockDeviceKind pkt_kind = DockDeviceKind::Gamepad;
            if ((raw_buttons & DOCK_BTN_MOUSE) != 0)         pkt_kind = DockDeviceKind::Mouse;
            else if ((raw_buttons & DOCK_BTN_KEYBOARD) != 0) pkt_kind = DockDeviceKind::Keyboard;
            else if ((raw_buttons & DOCK_BTN_LIGHTGUN) != 0) pkt_kind = DockDeviceKind::LightGun;

            bool updated = false;
            bool kind_changed = false;
            bool urgent_notify = true;
            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                for (size_t i = 0; i < s_snap.gamepads.size(); ++i) {
                    auto& gp = s_snap.gamepads[i];
                    if (gp.connected && gp.id == id) {
                        if (gp.kind != pkt_kind) {
                            gp.kind = pkt_kind;
                            recount_and_assign_slots_locked();
                            kind_changed = true;
                        }
                        const uint32_t prev_raw_btn = gp.state.raw_buttons;
                        gp.state = in;
                        if (pkt_kind == DockDeviceKind::Mouse) {
                            s_mouse_dx[i]    = std::clamp<int32_t>(s_mouse_dx[i] + in.axis_lx, -32767, 32767);
                            s_mouse_dy[i]    = std::clamp<int32_t>(s_mouse_dy[i] + in.axis_ly, -32767, 32767);
                            s_mouse_wheel[i] = std::clamp<int32_t>(s_mouse_wheel[i] + in.axis_lz, -127, 127);
                            urgent_notify = kind_changed || ((prev_raw_btn & 0x07u) != (raw_buttons & 0x07u));
                        }
                        ++s_snap.input_seq;
                        updated = true;
                        break;
                    }
                }
                xSemaphoreGive(s_mutex);
            }
            if (kind_changed) {
                ESP_LOGI(TAG, "Dock device id=%lu active as %s",
                         static_cast<unsigned long>(id),
                         pkt_kind == DockDeviceKind::Mouse    ? "USB Mouse"
                         : pkt_kind == DockDeviceKind::Keyboard ? "USB Keyboard"
                         : pkt_kind == DockDeviceKind::LightGun ? "Light Gun" : "Gamepad");
            }
            if (updated) {
                if (urgent_notify) {
                    notify_ui();
                } else {
                    const int64_t now = esp_timer_get_time();
                    if ((now - s_last_mouse_notify_us) >= 8'000) {
                        s_last_mouse_notify_us = now;
                        notify_ui();
                    }
                }
            }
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
    if (s_active_mode.load(std::memory_order_acquire) == UsbMode::MassStorage) {
        return false;
    }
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
