#pragma once

#include "hal/fpga_bus.hpp"
#include "hal/usb_dock.hpp"

#include <cstdint>
#include <string>
#include <esp_err.h>

namespace gamebub::hal {

// Stock-compatible FlashGBX (v5.0+) cartridge dumper/flasher bridge.
// Runs official fw_cart_backup.bin on boot.bit.hs PicoRV32 and bridges its
// 4 KiB QSPI FIFO <-> TinyUSB CDC ACM 1 while honoring REG_CART_EN power control.
class FlashGbxBridge {
public:
    ~FlashGbxBridge();

    esp_err_t begin(FpgaBus& fpga, UsbDock& usb, const std::string& fw_path);
    // Pump FIFO <-> USB CDC1 once and sync REG_CART_EN -> PIN_CART_POWER.
    // Returns true if any bytes moved (caller should keep polling without sleeping).
    bool      poll(FpgaBus& fpga, UsbDock& usb);
    void      end(FpgaBus& fpga, UsbDock& usb);

    bool     is_active() const { return active_; }
    bool     is_cart_powered() const { return cart_powered_; }
    uint64_t tx_bytes() const { return tx_bytes_; }
    uint64_t rx_bytes() const { return rx_bytes_; }
    int64_t  last_activity_us() const { return last_activity_us_; }

private:
    static constexpr uint32_t REG_CPU_RESET_N   = 0x0400'0000u;
    static constexpr uint32_t REG_CPU_TRAP      = 0x0400'0004u;
    static constexpr uint32_t REG_TX_COUNT      = 0x0400'0100u;
    static constexpr uint32_t REG_TX_READ_LIMIT = 0x0400'0104u;
    static constexpr uint32_t REG_RX_COUNT      = 0x0400'0110u;
    static constexpr uint32_t REG_CART_EN       = 0x0400'0120u;
    static constexpr uint32_t MEM_BASE          = 0x0500'0000u;
    static constexpr uint32_t FIFO_BASE         = 0x0600'0000u;
    static constexpr uint32_t FIFO_CAP          = 4096u;
    static constexpr size_t   MAX_FW_BYTES      = 64u * 1024u;
    static constexpr uint32_t FIFO_SPI_HZ       = 4'000'000u; // 2 MB/s Quad, >4x margin over 16.78 MHz HandheldBoot

    bool     active_{false};
    bool     cart_powered_{false};
    bool     logged_trap_{false};
    UsbMode  prev_usb_mode_{UsbMode::DockAndConsole};
    uint8_t* dma_buf_{nullptr};
    uint64_t tx_bytes_{0};
    uint64_t rx_bytes_{0};
    int64_t  last_activity_us_{0};
};

} // namespace gamebub::hal
