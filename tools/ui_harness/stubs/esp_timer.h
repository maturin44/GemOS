#pragma once

#include <cstdint>
#include <ctime>

typedef struct esp_timer* esp_timer_handle_t;

// Deterministic mock clock for reproducible marquee/CRT rendering in host harness
static inline int64_t esp_timer_get_time() {
    return 100'000'000LL; // 100s uptime
}
