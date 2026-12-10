#include "hal/flashgbx.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

static constexpr const char* TAG = "flashgbx";

FlashGbxBridge::~FlashGbxBridge() {
    if (dma_buf_) {
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
    }
}

esp_err_t FlashGbxBridge::begin(FpgaBus& fpga, UsbDock& usb, const std::string& fw_path) {
    if (active_) return ESP_OK;

    core::ScopedFile fp(std::fopen(fw_path.c_str(), "rb"));
    if (!fp) {
        ESP_LOGE(TAG, "FlashGBX firmware not found: %s", fw_path.c_str());
        return ESP_ERR_NOT_FOUND;
    }

    if (!dma_buf_) {
        dma_buf_ = static_cast<uint8_t*>(
            heap_caps_malloc(FIFO_CAP, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (!dma_buf_) {
            ESP_LOGE(TAG, "Failed to allocate 4 KiB DMA buffer for FlashGBX");
            return ESP_ERR_NO_MEM;
        }
    }

    prev_usb_mode_ = (usb.mode() == UsbMode::SerialJtag) ? UsbMode::SerialJtag : UsbMode::DockAndConsole;

    // 1. Hold PicoRV32 in reset and cut cartridge slot power before uploading firmware
    fpga.write_u32(REG_CPU_RESET_N, 0u);
    gpio_set_level(rev4::PIN_CART_POWER, 0);
    cart_powered_     = false;
    logged_trap_      = false;
    tx_bytes_         = 0;
    rx_bytes_         = 0;
    last_activity_us_ = 0;

    // Drain any stale bytes left in HandheldBoot txQueue before starting firmware
    uint32_t stale_tx = 0;
    if (fpga.read_u32(REG_TX_COUNT, stale_tx) == ESP_OK && stale_tx > 0) {
        const uint32_t n = std::min(stale_tx, FIFO_CAP);
        fpga.write_u32(REG_TX_READ_LIMIT, n);
        fpga.read_block(FIFO_SPI_HZ, WordSize::Bits8, FIFO_BASE, {dma_buf_, n});
    }

    // 2. Upload fw_cart_backup.bin to PicoRV32 BRAM (0x0500_0000) in 4 KiB 32-bit chunks
    uint32_t offset = 0;
    while (true) {
        std::memset(dma_buf_, 0, FIFO_CAP);
        const size_t n = std::fread(dma_buf_, 1, FIFO_CAP, fp.get());
        if (n == 0) break;
        const size_t aligned = (n + 3u) & ~3u;
        if (offset + aligned > MAX_FW_BYTES) {
            ESP_LOGE(TAG, "FlashGBX firmware exceeds 64 KiB PicoRV32 BRAM");
            heap_caps_free(dma_buf_);
            dma_buf_ = nullptr;
            return ESP_ERR_INVALID_SIZE;
        }
        esp_err_t err = fpga.write_block(8'000'000, WordSize::Bits32, MEM_BASE + offset, {dma_buf_, aligned});
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed writing FlashGBX firmware @ 0x%04lX: %s",
                     static_cast<unsigned long>(offset), esp_err_to_name(err));
            heap_caps_free(dma_buf_);
            dma_buf_ = nullptr;
            return err;
        }
        offset += static_cast<uint32_t>(aligned);
    }

    if (offset == 0) {
        ESP_LOGE(TAG, "FlashGBX firmware file is empty: %s", fw_path.c_str());
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
        return ESP_ERR_INVALID_SIZE;
    }

    // 2b. Zero the ENTIRE remaining 64 KiB PicoRV32 BRAM (.bss + stack)!
    // flashgbx-firmware/src/start.S has NO .bss clear loop, so any leftover data in
    // 0xB6FC..0xFFFF from CartProbe or a prior session would corrupt LK firmware globals.
    std::memset(dma_buf_, 0, FIFO_CAP);
    for (uint32_t zoff = offset; zoff < MAX_FW_BYTES; zoff += FIFO_CAP) {
        const size_t zchunk = std::min<size_t>(FIFO_CAP, MAX_FW_BYTES - zoff);
        esp_err_t zerr = fpga.write_block(8'000'000, WordSize::Bits32, MEM_BASE + zoff, {dma_buf_, zchunk});
        if (zerr != ESP_OK) {
            ESP_LOGE(TAG, "Failed zeroing PicoRV32 .bss @ 0x%04lX: %s",
                     static_cast<unsigned long>(zoff), esp_err_to_name(zerr));
            heap_caps_free(dma_buf_);
            dma_buf_ = nullptr;
            return zerr;
        }
    }

    // 3. Release PicoRV32 from reset and let it enter main()'s FIFO poll loop
    esp_err_t err = fpga.write_u32(REG_CPU_RESET_N, 1u);
    if (err != ESP_OK) {
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    // 4. Switch USB to stock ConsoleAndSerial (mode_id=3: CDC0 console + CDC1 FlashGBX)
    err = usb.set_mode(UsbMode::FlashGbx);
    if (err != ESP_OK) {
        fpga.write_u32(REG_CPU_RESET_N, 0u);
        gpio_set_level(rev4::PIN_CART_POWER, 0);
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
        usb.set_mode(prev_usb_mode_);
        return err;
    }

    usb.set_flashgbx_rx_task(xTaskGetCurrentTaskHandle());
    active_ = true;
    ESP_LOGI(TAG, "FlashGBX mode active (loaded %lu B, zeroed %lu B .bss from %s)",
             static_cast<unsigned long>(offset),
             static_cast<unsigned long>(MAX_FW_BYTES - offset),
             fw_path.c_str());
    return ESP_OK;
}

bool FlashGbxBridge::poll(FpgaBus& fpga, UsbDock& usb) {
    if (!active_ || !dma_buf_) return false;
    bool moved = false;

    // 1. USB CDC1 -> PicoRV32 FIRST so incoming commands (e.g. 0xA1 QUERY_FW_INFO) hit PicoRV32 immediately
    uint32_t rx_used = 0;
    if (fpga.read_u32(REG_RX_COUNT, rx_used) == ESP_OK && rx_used < FIFO_CAP) {
        const uint32_t rx_avail = FIFO_CAP - rx_used;
        const size_t got = usb.flashgbx_read(dma_buf_, rx_avail);
        if (got > 0) {
            if (fpga.write_block(FIFO_SPI_HZ, WordSize::Bits8, FIFO_BASE, {dma_buf_, got}) == ESP_OK) {
                rx_bytes_ += got;
                moved = true;
            }
        }
    }

    // 2. PicoRV32 -> USB CDC1 (4 MHz Quad = 2 MB/s with >4x timing margin over 16.78 MHz HandheldBoot)
    uint32_t tx_ready = 0;
    if (fpga.read_u32(REG_TX_COUNT, tx_ready) == ESP_OK && tx_ready > 0) {
        const uint32_t count = std::min(tx_ready, FIFO_CAP);
        fpga.write_u32(rev4::reg::CTRL_IRQ_PENDING, rev4::reg::irq::SPI_RESP_UNDERFLOW);
        if (fpga.write_u32(REG_TX_READ_LIMIT, count) == ESP_OK &&
            fpga.read_block(FIFO_SPI_HZ, WordSize::Bits8, FIFO_BASE, {dma_buf_, count}) == ESP_OK) {
            uint32_t irq_p = 0;
            if (fpga.read_u32(rev4::reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                (irq_p & rev4::reg::irq::SPI_RESP_UNDERFLOW)) {
                fpga.write_u32(rev4::reg::CTRL_IRQ_PENDING, rev4::reg::irq::SPI_RESP_UNDERFLOW);
                ESP_LOGW(TAG, "SPI response underflow reading %lu B from FlashGBX FIFO",
                         static_cast<unsigned long>(count));
            }
            const size_t sent = usb.flashgbx_write(dma_buf_, count, true);
            tx_bytes_ += sent;
            moved = true;
        }
    }

    if (moved) {
        last_activity_us_ = esp_timer_get_time();
    }

    // 3. Mirror PicoRV32 REG_CART_EN -> physical cartridge slot power switch
    uint32_t cart_en = 0;
    if (fpga.read_u32(REG_CART_EN, cart_en) == ESP_OK) {
        const bool want_power = (cart_en != 0);
        if (want_power != cart_powered_) {
            gpio_set_level(rev4::PIN_CART_POWER, want_power ? 1 : 0);
            cart_powered_ = want_power;
            last_activity_us_ = esp_timer_get_time();
            ESP_LOGI(TAG, "Cartridge power -> %s", want_power ? "ON" : "OFF");
        }
    }

    if (!logged_trap_) {
        uint32_t trap = 0;
        if (fpga.read_u32(REG_CPU_TRAP, trap) == ESP_OK && trap != 0) {
            logged_trap_ = true;
            ESP_LOGE(TAG, "PicoRV32 trapped during FlashGBX session!");
        }
    }

    return moved;
}

void FlashGbxBridge::end(FpgaBus& fpga, UsbDock& usb) {
    if (!active_) return;
    usb.set_flashgbx_rx_task(nullptr);

    // Halt PicoRV32 and power down the cartridge slot safely before tearing down USB
    fpga.write_u32(REG_CPU_RESET_N, 0u);
    gpio_set_level(rev4::PIN_CART_POWER, 0);
    cart_powered_ = false;
    active_       = false;

    if (dma_buf_) {
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
    }

    usb.set_mode(prev_usb_mode_);
    ESP_LOGI(TAG, "FlashGBX mode exited (TX=%llu B, RX=%llu B); restored USB mode=%u",
             static_cast<unsigned long long>(tx_bytes_),
             static_cast<unsigned long long>(rx_bytes_),
             static_cast<unsigned>(prev_usb_mode_));
}

} // namespace gamebub::hal
