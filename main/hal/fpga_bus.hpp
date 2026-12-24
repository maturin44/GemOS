#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <esp_err.h>
#include <driver/spi_master.h>

namespace gamebub::hal {

enum class WordSize : uint8_t {
    Bits8  = 0,
    Bits16 = 1,
    Bits32 = 2,
    Bits64 = 3,
};

class FpgaBus {
public:
    esp_err_t init();

    // Supports both uncompressed .bit and Heatshrink-compressed .bit.hs (W=9, L=6)
    esp_err_t program_from_file(const char* path);
    esp_err_t program_from_memory(const uint8_t* data, size_t size, bool is_hs, const char* label);

    esp_err_t write_u32(uint32_t addr, uint32_t value);
    esp_err_t read_u32(uint32_t addr, uint32_t& out_value);
    esp_err_t write_block(uint32_t max_hz, WordSize ws, uint32_t addr, std::span<const uint8_t> data);
    esp_err_t read_block(uint32_t max_hz, WordSize ws, uint32_t addr, std::span<uint8_t> out);
    esp_err_t write_overlay(uint32_t byte_offset, std::span<const uint16_t> pixels);
    esp_err_t set_dock_state(bool docked, bool use_internal_screen);
    esp_err_t set_internal_display_mode();
    esp_err_t write_input_slot(size_t slot_idx, const uint32_t words[3]);

    void set_system_clock_hz(uint32_t hz) { sysclk_hz_ = hz; }
    uint32_t system_clock_hz() const { return sysclk_hz_; }

    // Quantize a requested QSPI clock down to the actual SPI2 hardware tier (20/16/10/4/2 MHz),
    // and step strictly down one tier on overflow/rejection retry (returns 0 if already at 2 MHz).
    static uint32_t quantize_clock_hz(uint32_t max_hz);
    static uint32_t next_slower_hz(uint32_t cur_hz);

private:
    static constexpr uint32_t MAX_READ_HZ    = 10'000'000;
    static constexpr size_t   PROG_DMA_CHUNK = 32 * 1024;
    static constexpr size_t   QSPI_DMA_CHUNK = 16 * 1024;

    spi_device_handle_t spi_prog_{nullptr};
    spi_device_handle_t spi_20m_{nullptr};
    spi_device_handle_t spi_16m_{nullptr};
    spi_device_handle_t spi_10m_{nullptr};
    spi_device_handle_t spi_4m_{nullptr};
    spi_device_handle_t spi_2m_{nullptr};
    uint32_t sysclk_hz_{8 * 1024 * 1024};

    esp_err_t program_from_stream(FILE* f, bool is_hs, const char* label);
    static uint8_t make_cmd(bool read, WordSize ws, bool swap = true, bool inc = true);
    spi_device_handle_t select_device(uint32_t max_hz) const;
    esp_err_t qspi_write(uint32_t max_hz, uint8_t cmd, uint32_t addr, std::span<const uint8_t> data);
    esp_err_t qspi_read(uint32_t max_hz, uint8_t cmd, uint32_t addr, std::span<uint8_t> out);
};

} // namespace gamebub::hal
