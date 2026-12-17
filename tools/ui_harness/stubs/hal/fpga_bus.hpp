#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <esp_err.h>

namespace gamebub::hal {

enum class WordSize : uint8_t {
    Bits8  = 0,
    Bits16 = 1,
    Bits32 = 2,
    Bits64 = 3,
};

// Host-side FpgaBus shadow capturing 360x240 ARGB1555 overlay strip writes.
class FpgaBus {
public:
    static constexpr uint16_t FB_WIDTH  = 360;
    static constexpr uint16_t FB_HEIGHT = 240;
    static constexpr size_t   FB_PIXELS = static_cast<size_t>(FB_WIDTH) * FB_HEIGHT;

    FpgaBus() { clear(); }

    void clear(uint16_t argb1555 = 0x0000u) {
        fb_.fill(argb1555);
    }

    const uint16_t* framebuffer() const { return fb_.data(); }
    uint16_t*       framebuffer()       { return fb_.data(); }

    esp_err_t init() { return ESP_OK; }
    esp_err_t program_from_file(const char*) { return ESP_OK; }
    esp_err_t program_from_memory(const uint8_t*, size_t, bool, const char*) { return ESP_OK; }

    esp_err_t write_u32(uint32_t, uint32_t) { return ESP_OK; }
    esp_err_t read_u32(uint32_t, uint32_t& out_value) { out_value = 0; return ESP_OK; }
    esp_err_t write_block(uint32_t, WordSize, uint32_t, std::span<const uint8_t>) { return ESP_OK; }
    esp_err_t read_block(uint32_t, WordSize, uint32_t, std::span<uint8_t>) { return ESP_OK; }

    esp_err_t write_overlay(uint32_t byte_offset, std::span<const uint16_t> pixels) {
        const size_t start = static_cast<size_t>(byte_offset) / sizeof(uint16_t);
        if (start >= FB_PIXELS) return ESP_OK;
        const size_t n = std::min(pixels.size(), FB_PIXELS - start);
        if (n > 0) {
            std::memcpy(fb_.data() + start, pixels.data(), n * sizeof(uint16_t));
        }
        return ESP_OK;
    }

    esp_err_t set_dock_state(bool, bool) { return ESP_OK; }
    esp_err_t set_internal_display_mode() { return ESP_OK; }
    esp_err_t write_input_slot(size_t, const uint32_t[3]) { return ESP_OK; }

    void     set_system_clock_hz(uint32_t hz) { sysclk_hz_ = hz; }
    uint32_t system_clock_hz() const { return sysclk_hz_; }

private:
    std::array<uint16_t, FB_PIXELS> fb_{};
    uint32_t sysclk_hz_{8 * 1024 * 1024};
};

} // namespace gamebub::hal
