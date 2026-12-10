#include "hal/flashgbx.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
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

    // 1. Hold PicoRV32 in reset and cut cartridge slot power before uploading firmware
    fpga.write_u32(REG_CPU_RESET_N, 0u);
    gpio_set_level(rev4::PIN_CART_POWER, 0);
    cart_powered_ = false;
    tx_bytes_     = 0;
    rx_bytes_     = 0;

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

    // 3. Release PicoRV32 from reset
    esp_err_t err = fpga.write_u32(REG_CPU_RESET_N, 1u);
    if (err != ESP_OK) {
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
        return err;
    }

    // 4. Switch USB to stock ConsoleAndSerial (mode_id=3: CDC0 console + CDC1 FlashGBX)
    err = usb.set_mode(UsbMode::FlashGbx);
    if (err != ESP_OK) {
        fpga.write_u32(REG_CPU_RESET_N, 0u);
        gpio_set_level(rev4::PIN_CART_POWER, 0);
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
        usb.set_mode(UsbMode::DockAndConsole);
        return err;
    }

    usb.set_flashgbx_rx_task(xTaskGetCurrentTaskHandle());
    active_ = true;
    ESP_LOGI(TAG, "FlashGBX mode active (loaded %lu B from %s)",
             static_cast<unsigned long>(offset), fw_path.c_str());
    return ESP_OK;
}

bool FlashGbxBridge::poll(FpgaBus& fpga, UsbDock& usb) {
    if (!active_ || !dma_buf_) return false;
    bool moved = false;

    // 1. PicoRV32 -> USB CDC1
    uint32_t tx_ready = 0;
    if (fpga.read_u32(REG_TX_COUNT, tx_ready) == ESP_OK && tx_ready > 0) {
        const uint32_t count = std::min(tx_ready, FIFO_CAP);
        if (fpga.write_u32(REG_TX_READ_LIMIT, count) == ESP_OK &&
            fpga.read_block(10'000'000, WordSize::Bits8, FIFO_BASE, {dma_buf_, count}) == ESP_OK) {
            const size_t sent = usb.flashgbx_write(dma_buf_, count, true);
            tx_bytes_ += sent;
            moved = true;
        }
    }

    // 2. USB CDC1 -> PicoRV32
    uint32_t rx_used = 0;
    if (fpga.read_u32(REG_RX_COUNT, rx_used) == ESP_OK && rx_used < FIFO_CAP) {
        const uint32_t rx_avail = FIFO_CAP - rx_used;
        const size_t got = usb.flashgbx_read(dma_buf_, rx_avail);
        if (got > 0) {
            if (fpga.write_block(10'000'000, WordSize::Bits8, FIFO_BASE, {dma_buf_, got}) == ESP_OK) {
                rx_bytes_ += got;
                moved = true;
            }
        }
    }

    // 3. Mirror PicoRV32 REG_CART_EN -> physical cartridge slot power switch
    uint32_t cart_en = 0;
    if (fpga.read_u32(REG_CART_EN, cart_en) == ESP_OK) {
        const bool want_power = (cart_en != 0);
        if (want_power != cart_powered_) {
            gpio_set_level(rev4::PIN_CART_POWER, want_power ? 1 : 0);
            cart_powered_ = want_power;
            ESP_LOGI(TAG, "Cartridge power -> %s", want_power ? "ON" : "OFF");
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

    usb.set_mode(UsbMode::DockAndConsole);
    ESP_LOGI(TAG, "FlashGBX mode exited (TX=%llu B, RX=%llu B); restored Dock+Serial USB",
             static_cast<unsigned long long>(tx_bytes_),
             static_cast<unsigned long long>(rx_bytes_));
}

} // namespace gamebub::hal
