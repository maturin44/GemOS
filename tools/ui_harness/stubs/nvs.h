#pragma once

#include <cstdint>
#include "esp_err.h"

typedef uint32_t nvs_handle_t;
typedef enum {
    NVS_READONLY  = 0,
    NVS_READWRITE = 1,
} nvs_open_mode_t;

static inline esp_err_t nvs_open(const char* /*ns*/, nvs_open_mode_t /*mode*/, nvs_handle_t* out) {
    if (out) *out = 0;
    return ESP_FAIL;
}
static inline void nvs_close(nvs_handle_t /*handle*/) {}
