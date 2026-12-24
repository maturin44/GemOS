#include "hal/fpga_bus.hpp"
#include "hal/board_rev4.hpp"
#include "core/heatshrink.hpp"
#include "core/raii.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "fpga_bus";

esp_err_t FpgaBus::init() {
    gpio_config_t out_cfg{};
    out_cfg.pin_bit_mask = (1ULL << PIN_FPGA_POWER) | (1ULL << PIN_FPGA_SPI_CS);
    out_cfg.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&out_cfg));
    gpio_set_level(PIN_FPGA_SPI_CS, 1);

    gpio_config_t od_cfg{};
    od_cfg.pin_bit_mask = (1ULL << PIN_FPGA_PROGRAM_B);
    od_cfg.mode = GPIO_MODE_OUTPUT_OD;
    ESP_ERROR_CHECK(gpio_config(&od_cfg));
    gpio_set_level(PIN_FPGA_PROGRAM_B, 1);

    gpio_config_t in_cfg{};
    in_cfg.pin_bit_mask = (1ULL << PIN_FPGA_INIT_B) | (1ULL << PIN_FPGA_DONE);
    in_cfg.mode = GPIO_MODE_INPUT;
    ESP_ERROR_CHECK(gpio_config(&in_cfg));

    // Force a clean cold power-cycle of the FPGA even after a warm DFU reboot
    gpio_set_level(PIN_FPGA_POWER, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(PIN_FPGA_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(20));

    spi_bus_config_t bus_cfg{};
    bus_cfg.mosi_io_num     = PIN_FPGA_SPI_D0;
    bus_cfg.miso_io_num     = PIN_FPGA_SPI_D1;
    bus_cfg.sclk_io_num     = PIN_FPGA_SPI_CLK;
    bus_cfg.quadwp_io_num   = PIN_FPGA_SPI_D2;
    bus_cfg.quadhd_io_num   = PIN_FPGA_SPI_D3;
    bus_cfg.data4_io_num    = -1;
    bus_cfg.data5_io_num    = -1;
    bus_cfg.data6_io_num    = -1;
    bus_cfg.data7_io_num    = -1;
    bus_cfg.max_transfer_sz = PROG_DMA_CHUNK;
    bus_cfg.flags           = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_QUAD;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t prog_cfg{};
    prog_cfg.clock_speed_hz = 80'000'000;
    prog_cfg.mode           = 0;
    prog_cfg.spics_io_num   = -1;
    prog_cfg.queue_size     = 1;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &prog_cfg, &spi_prog_));

    spi_device_interface_config_t data_cfg{};
    data_cfg.mode           = 0;
    data_cfg.spics_io_num   = -1;
    data_cfg.queue_size     = 1;
    data_cfg.flags          = SPI_DEVICE_HALFDUPLEX;
    data_cfg.command_bits   = 8;
    data_cfg.address_bits   = 32;

    data_cfg.clock_speed_hz = 20'000'000;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &data_cfg, &spi_20m_));

    data_cfg.clock_speed_hz = 16'000'000;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &data_cfg, &spi_16m_));

    data_cfg.clock_speed_hz = 10'000'000;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &data_cfg, &spi_10m_));

    data_cfg.clock_speed_hz = 4'000'000;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &data_cfg, &spi_4m_));

    data_cfg.clock_speed_hz = 2'000'000;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &data_cfg, &spi_2m_));

    return ESP_OK;
}

uint8_t FpgaBus::make_cmd(bool read, WordSize ws, bool swap, bool inc) {
    constexpr uint8_t QUAD_WIDTH_BITS = (2u << 5);
    return (read ? 1u : 0u)
         | (static_cast<uint8_t>(ws) << 1)
         | (swap ? (1u << 3) : 0u)
         | (inc  ? (1u << 4) : 0u)
         | QUAD_WIDTH_BITS;
}

uint32_t FpgaBus::quantize_clock_hz(uint32_t max_hz) {
    if (max_hz >= 20'000'000u) return 20'000'000u;
    if (max_hz >= 16'000'000u) return 16'000'000u;
    if (max_hz >= 10'000'000u) return 10'000'000u;
    if (max_hz >=  4'000'000u) return  4'000'000u;
    return 2'000'000u;
}

uint32_t FpgaBus::next_slower_hz(uint32_t cur_hz) {
    const uint32_t q = quantize_clock_hz(cur_hz);
    if (q >= 16'000'000u) return 10'000'000u;
    if (q >= 10'000'000u) return  4'000'000u;
    if (q >=  4'000'000u) return  2'000'000u;
    return 0u;
}

spi_device_handle_t FpgaBus::select_device(uint32_t max_hz) const {
    // Cap QSPI data clock at 20 MHz (80 MHz APB / 4 = clean 50% duty cycle).
    // Rev 4 routes SPI2 through the ESP32-S3 GPIO matrix into SpiReceiverFifo's
    // 188 MHz 2-FF synchronizers; 40 MHz leaves razor-thin setup/hold margin on
    // large GBA SDRAM writes while SD card reads already saturate around 10 MB/s.
    if (max_hz >= 20'000'000) return spi_20m_;
    if (max_hz >= 16'000'000) return spi_16m_;
    if (max_hz >= 10'000'000) return spi_10m_;
    if (max_hz >=  4'000'000) return spi_4m_;
    return spi_2m_;
}

esp_err_t FpgaBus::qspi_write(uint32_t max_hz, uint8_t cmd, uint32_t addr, std::span<const uint8_t> data) {
    if (data.empty()) return ESP_OK;
    spi_device_handle_t dev = select_device(max_hz);
    spi_transaction_ext_t t{};
    t.base.flags     = SPI_TRANS_MODE_QIO | SPI_TRANS_MULTILINE_ADDR;
    t.base.cmd       = cmd;
    t.base.addr      = addr;
    t.base.length    = data.size() * 8;
    t.base.tx_buffer = data.data();

    gpio_set_level(PIN_FPGA_SPI_CS, 0);
    esp_err_t err = spi_device_polling_transmit(dev, reinterpret_cast<spi_transaction_t*>(&t));
    gpio_set_level(PIN_FPGA_SPI_CS, 1);

    // FPGA SpiReceiverFifo only resets regLineWidth back to 1-bit command mode after
    // nCS goes HIGH, fifoRequest finishes draining in clockSystemHz, and XpmCdcSingle
    // clears keepAlive -> spiReset. For block writes (up to 16 KiB), this idle window
    // also lets BurstSdramController pay down deferred SDRAM refreshes cleanly.
    if (data.size() <= 64) {
        esp_rom_delay_us(10);
    } else {
        esp_rom_delay_us(sysclk_hz_ <= 10'000'000u ? 100 : 60);
    }
    return err;
}

esp_err_t FpgaBus::qspi_read(uint32_t max_hz, uint8_t cmd, uint32_t addr, std::span<uint8_t> out) {
    if (out.empty()) return ESP_OK;
    spi_device_handle_t dev = select_device(max_hz);
    spi_transaction_ext_t t{};
    t.base.flags     = SPI_TRANS_MODE_QIO | SPI_TRANS_MULTILINE_ADDR | SPI_TRANS_VARIABLE_DUMMY;
    t.base.cmd       = cmd;
    t.base.addr      = addr;
    t.dummy_bits     = 16;
    t.base.rxlength  = out.size() * 8;
    t.base.rx_buffer = out.data();

    gpio_set_level(PIN_FPGA_SPI_CS, 0);
    esp_err_t err = spi_device_polling_transmit(dev, reinterpret_cast<spi_transaction_t*>(&t));
    gpio_set_level(PIN_FPGA_SPI_CS, 1);

    // Ensure SpiReceiverFifo clears keepAlive and resets regLineWidth to 1-bit mode
    esp_rom_delay_us(10);
    return err;
}

esp_err_t FpgaBus::write_u32(uint32_t addr, uint32_t value) {
    alignas(4) uint8_t buf[4];
    std::memcpy(buf, &value, 4);
    return qspi_write(10'000'000, make_cmd(false, WordSize::Bits32), addr, buf);
}

esp_err_t FpgaBus::read_u32(uint32_t addr, uint32_t& out_value) {
    alignas(4) uint8_t buf[4]{};
    esp_err_t err = qspi_read(10'000'000, make_cmd(true, WordSize::Bits32), addr, buf);
    if (err == ESP_OK) std::memcpy(&out_value, buf, 4);
    return err;
}

esp_err_t FpgaBus::write_block(uint32_t max_hz, WordSize ws, uint32_t addr, std::span<const uint8_t> data) {
    const uint8_t* ptr = data.data();
    size_t rem = data.size();
    uint8_t cmd = make_cmd(false, ws);
    while (rem > 0) {
        size_t chunk = std::min(rem, QSPI_DMA_CHUNK);
        esp_err_t err = qspi_write(max_hz, cmd, addr, {ptr, chunk});
        if (err != ESP_OK) return err;
        ptr  += chunk;
        addr += static_cast<uint32_t>(chunk);
        rem  -= chunk;
    }
    return ESP_OK;
}

esp_err_t FpgaBus::read_block(uint32_t max_hz, WordSize ws, uint32_t addr, std::span<uint8_t> out) {
    uint8_t* ptr = out.data();
    size_t rem = out.size();
    uint8_t cmd = make_cmd(true, ws);
    uint32_t clk = std::min(max_hz, MAX_READ_HZ);
    while (rem > 0) {
        size_t chunk = std::min(rem, QSPI_DMA_CHUNK);
        esp_err_t err = qspi_read(clk, cmd, addr, {ptr, chunk});
        if (err != ESP_OK) return err;
        ptr  += chunk;
        addr += static_cast<uint32_t>(chunk);
        rem  -= chunk;
    }
    return ESP_OK;
}

esp_err_t FpgaBus::set_dock_state(bool docked, bool use_internal_screen) {
    uint32_t val = (docked ? reg::dock::DOCKED : 0u)
                 | (use_internal_screen ? reg::dock::USE_INTERNAL_SCREEN : 0u);
    return write_u32(reg::CTRL_DOCK, val);
}

esp_err_t FpgaBus::set_internal_display_mode() {
    return set_dock_state(false, false);
}

esp_err_t FpgaBus::write_input_slot(size_t slot_idx, const uint32_t words[3]) {
    if (slot_idx >= 4 || !words) return ESP_ERR_INVALID_ARG;
    alignas(4) uint8_t buf[12];
    std::memcpy(buf, words, sizeof(buf));
    const uint32_t addr = reg::CTRL_INPUT_SLOT_BASE + static_cast<uint32_t>(slot_idx * 0x10u);
    return qspi_write(10'000'000, make_cmd(false, WordSize::Bits32), addr, buf);
}

esp_err_t FpgaBus::write_overlay(uint32_t byte_offset, std::span<const uint16_t> pixels) {
    // 16 bits/transfer (4 QSPI clocks), 2 sysclk cycles/transfer -> keep >= 1.5x margin below sysclk/2.
    // At 16.78 MHz (boot/boot_crt/GBA), 20 MHz QSPI = 5.0 M px/s vs 8.39 M px/s drain (1.68x margin).
    const uint32_t max_hz = (sysclk_hz_ >= 16'000'000u) ? 20'000'000u
                          : (sysclk_hz_ >= 12'000'000u ? 16'000'000u
                          : (sysclk_hz_ >=  8'000'000u ? 10'000'000u : 4'000'000u));
    const auto* bytes = reinterpret_cast<const uint8_t*>(pixels.data());
    return write_block(max_hz, WordSize::Bits16, reg::OVERLAY_BASE | byte_offset, {bytes, pixels.size_bytes()});
}

esp_err_t FpgaBus::program_from_file(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "Bitstream not found: %s", path);
        return ESP_ERR_NOT_FOUND;
    }
    size_t plen = std::strlen(path);
    bool is_hs = (plen >= 3 && std::strcmp(path + plen - 3, ".hs") == 0);
    return program_from_stream(f, is_hs, path);
}

esp_err_t FpgaBus::program_from_memory(const uint8_t* data, size_t size, bool is_hs, const char* label) {
    if (!data || size == 0) return ESP_ERR_INVALID_ARG;
    FILE* f = fmemopen(const_cast<uint8_t*>(data), size, "rb");
    if (!f) {
        ESP_LOGE(TAG, "fmemopen failed for %s", label ? label : "embedded");
        return ESP_ERR_NO_MEM;
    }
    return program_from_stream(f, is_hs, label ? label : "embedded");
}

esp_err_t FpgaBus::program_from_stream(FILE* raw_f, bool is_hs, const char* path) {
    core::ScopedFile file_guard(raw_f);
    FILE* f = file_guard.get();
    std::unique_ptr<core::HeatshrinkStream> hs;
    if (is_hs) {
        hs.reset(new (std::nothrow) core::HeatshrinkStream(f));
        if (!hs) return ESP_ERR_NO_MEM;
    }

    size_t buf_sz = PROG_DMA_CHUNK;
    uint8_t* dma_buf = nullptr;
    for (size_t try_sz : {size_t{PROG_DMA_CHUNK}, size_t{16 * 1024}, size_t{8 * 1024}}) {
        dma_buf = static_cast<uint8_t*>(heap_caps_malloc(try_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (dma_buf) {
            buf_sz = try_sz;
            break;
        }
    }
    if (!dma_buf) return ESP_ERR_NO_MEM;

    // For uncompressed .bit files, read a full 512-byte aligned first block into dma_buf
    // and parse the Xilinx header out of it so all subsequent SDMMC reads stay sector-aligned.
    size_t pre_pos = 0;
    size_t pre_len = 0;
    if (!hs) {
        pre_len = std::fread(dma_buf, 1, 512, f);
    }

    auto read_exact = [&](uint8_t* dst, size_t n) -> bool {
        if (hs) return hs->read_exact(dst, n);
        size_t got = 0;
        if (pre_pos < pre_len) {
            size_t avail = std::min(n, pre_len - pre_pos);
            std::memcpy(dst, dma_buf + pre_pos, avail);
            pre_pos += avail;
            got += avail;
        }
        if (got < n) {
            got += std::fread(dst + got, 1, n - got, f);
        }
        return got == n;
    };
    auto read_be16 = [&](uint16_t& v) {
        uint8_t b[2];
        if (!read_exact(b, 2)) return false;
        v = static_cast<uint16_t>((b[0] << 8) | b[1]);
        return true;
    };
    auto read_be32 = [&](uint32_t& v) {
        uint8_t b[4];
        if (!read_exact(b, 4)) return false;
        v = (static_cast<uint32_t>(b[0]) << 24) | (static_cast<uint32_t>(b[1]) << 16)
          | (static_cast<uint32_t>(b[2]) << 8)  | b[3];
        return true;
    };

    auto fail_free = [&](esp_err_t e) {
        heap_caps_free(dma_buf);
        return e;
    };

    static constexpr uint8_t kXilinxMagic[9] = {
        0x0F, 0xF0, 0x0F, 0xF0, 0x0F, 0xF0, 0x0F, 0xF0, 0x00
    };
    uint16_t hdr_len = 0, ver = 0;
    uint8_t hdr_magic[9]{};
    if (!read_be16(hdr_len) || hdr_len != 9 || !read_exact(hdr_magic, 9) ||
        std::memcmp(hdr_magic, kXilinxMagic, sizeof(kXilinxMagic)) != 0) {
        ESP_LOGE(TAG, "Invalid Xilinx .bit header in %s", path);
        return fail_free(ESP_ERR_INVALID_ARG);
    }
    if (!read_be16(ver) || ver != 1) {
        return fail_free(ESP_ERR_INVALID_ARG);
    }

    uint32_t payload_len = 0;
    bool has_user_id = false;
    uint32_t user_id = 0;
    uint8_t tag_buf[128];
    while (true) {
        uint8_t tag = 0;
        if (!read_exact(&tag, 1)) return fail_free(ESP_ERR_INVALID_ARG);
        if (tag == 0x65) {
            if (!read_be32(payload_len)) return fail_free(ESP_ERR_INVALID_ARG);
            break;
        }
        uint16_t tlen = 0;
        if (!read_be16(tlen)) return fail_free(ESP_ERR_INVALID_ARG);

        if (tag == 0x61) {
            // Stream-match "UserID=[0x|0X]XXXXXXXX" across arbitrarily long TAG_DESIGN headers
            // using a sliding overlap window so >128 B Vivado headers and 0X prefixes never bypass Rev 4 checks.
            static constexpr const char kPrefix[] = "UserID=";
            static constexpr size_t kOverlap = 16; // >= strlen("UserID=0x") + 8 - 1
            uint8_t win[sizeof(tag_buf) + kOverlap];
            size_t carry = 0;
            while (tlen > 0) {
                const size_t n = std::min<size_t>(tlen, sizeof(tag_buf));
                if (!read_exact(win + carry, n)) return fail_free(ESP_ERR_INVALID_ARG);
                tlen -= static_cast<uint16_t>(n);
                const size_t avail = carry + n;
                if (!has_user_id && avail >= 15) {
                    for (size_t i = 0; i + 15 <= avail; ++i) {
                        if (std::memcmp(win + i, kPrefix, 7) != 0) continue;
                        size_t pos = i + 7;
                        if (pos + 2 <= avail && win[pos] == '0' &&
                            (win[pos + 1] == 'x' || win[pos + 1] == 'X')) {
                            pos += 2;
                        }
                        if (pos + 8 > avail) continue;
                        char hex[9]{};
                        bool all_hex = true;
                        for (size_t j = 0; j < 8; ++j) {
                            const char ch = static_cast<char>(win[pos + j]);
                            const bool is_h = (ch >= '0' && ch <= '9') ||
                                              (ch >= 'a' && ch <= 'f') ||
                                              (ch >= 'A' && ch <= 'F');
                            if (!is_h) { all_hex = false; break; }
                            hex[j] = ch;
                        }
                        if (all_hex) {
                            user_id = static_cast<uint32_t>(std::strtoul(hex, nullptr, 16));
                            has_user_id = true;
                            break;
                        }
                    }
                }
                carry = std::min<size_t>(avail, kOverlap);
                if (carry > 0) {
                    std::memmove(win, win + (avail - carry), carry);
                }
            }
        } else {
            while (tlen > 0) {
                const size_t n = std::min<size_t>(tlen, sizeof(tag_buf));
                if (!read_exact(tag_buf, n)) return fail_free(ESP_ERR_INVALID_ARG);
                tlen -= static_cast<uint16_t>(n);
            }
        }
    }

    // Hardware safety check (stock fpga/mod.rs): reject bitstreams built for other Game Bub revisions
    // (e.g. Rev 2 = 0xB0100002), while allowing bitstreams with no UserID or 0xFFFFFFFF.
    static constexpr uint32_t kExpectedRev4UserId = 0xB010'0004u;
    if (has_user_id && user_id != 0xFFFF'FFFFu && user_id != kExpectedRev4UserId) {
        ESP_LOGE(TAG, "Incompatible bitstream %s: UserID=0x%08lX (expected 0x%08lX for Rev 4)",
                 path, static_cast<unsigned long>(user_id), static_cast<unsigned long>(kExpectedRev4UserId));
        return fail_free(ESP_ERR_NOT_SUPPORTED);
    }

    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(PIN_FPGA_INIT_B) == 0) {
        if (esp_timer_get_time() - t0 > 35'000) return fail_free(ESP_ERR_TIMEOUT);
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    gpio_set_level(PIN_FPGA_PROGRAM_B, 0);
    vTaskDelay(pdMS_TO_TICKS(1));
    gpio_set_level(PIN_FPGA_PROGRAM_B, 1);
    vTaskDelay(pdMS_TO_TICKS(5));
    if (gpio_get_level(PIN_FPGA_INIT_B) == 0) {
        return fail_free(ESP_ERR_TIMEOUT);
    }

    int64_t prog_start = esp_timer_get_time();
    uint32_t sent = 0;
    esp_err_t tx_err = ESP_OK;

    // Flush the unconsumed tail of the initial 512-byte sector first so the next fread
    // starts at exact byte offset 512 (full sector alignment for the rest of the bitstream).
    if (!hs && pre_pos < pre_len && payload_len > 0) {
        const size_t tail = std::min<size_t>(pre_len - pre_pos, payload_len);
        std::memmove(dma_buf, dma_buf + pre_pos, tail);
        pre_pos = pre_len;

        spi_transaction_t t{};
        t.length    = tail * 8;
        t.tx_buffer = dma_buf;
        tx_err = spi_device_polling_transmit(spi_prog_, &t);
        if (tx_err == ESP_OK) sent += static_cast<uint32_t>(tail);
    }

    while (tx_err == ESP_OK && sent < payload_len) {
        size_t n = std::min<size_t>(buf_sz, payload_len - sent);
        if (hs) {
            if (!hs->read_exact(dma_buf, n)) {
                tx_err = ESP_ERR_INVALID_SIZE;
                break;
            }
        } else {
            if (std::fread(dma_buf, 1, n, f) != n) {
                tx_err = ESP_ERR_INVALID_SIZE;
                break;
            }
        }

        spi_transaction_t t{};
        t.length    = n * 8;
        t.tx_buffer = dma_buf;
        tx_err = spi_device_polling_transmit(spi_prog_, &t);
        if (tx_err != ESP_OK) break;
        sent += static_cast<uint32_t>(n);
    }

    heap_caps_free(dma_buf);

    bool done = (tx_err == ESP_OK) && (sent == payload_len) && (gpio_get_level(PIN_FPGA_DONE) == 1);
    int64_t ms = (esp_timer_get_time() - prog_start) / 1000;
    ESP_LOGI(TAG, "Programmed %lu/%lu bytes from %s in %lld ms, DONE=%d",
             static_cast<unsigned long>(sent), static_cast<unsigned long>(payload_len),
             path, static_cast<long long>(ms), done);
    return done ? ESP_OK : (tx_err != ESP_OK ? tx_err : ESP_FAIL);
}

} // namespace gamebub::hal
