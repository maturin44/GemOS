#include "hal/lk_cart_client.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"
#include "ui/i18n.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_rom_md5.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

static constexpr const char* TAG = "lk_cart";

namespace lk {
static constexpr uint8_t STATUS_OK             = 0x01;
static constexpr uint8_t CMD_SET_MODE_DMG      = 0xA3;
static constexpr uint8_t CMD_SET_VOLTAGE_5V    = 0xA5;
static constexpr uint8_t CMD_SET_VARIABLE      = 0xA6;
static constexpr uint8_t CMD_SET_ADDR_INPUTS   = 0xA8;
static constexpr uint8_t CMD_DMG_CART_READ     = 0xB1;
static constexpr uint8_t CMD_DMG_CART_WRITE    = 0xB2;
static constexpr uint8_t CMD_DMG_WRITE_SRAM    = 0xB3;
static constexpr uint8_t CMD_DMG_MBC_RESET     = 0xB4;
static constexpr uint8_t CMD_CART_PWR_ON       = 0xF2;
static constexpr uint8_t CMD_CART_PWR_OFF      = 0xF3;
static constexpr uint8_t CMD_GET_SWITCH_STATE  = 0xF6;
static constexpr uint8_t CMD_PING              = 0xFE;

static constexpr uint32_t VAR32_ADDRESS        = 0x00;
static constexpr uint32_t VAR16_TRANSFER_SIZE  = 0x00;
static constexpr uint32_t VAR8_DMG_ACCESS_MODE = 0x01;
static constexpr uint32_t VAR8_DMG_RD_CS_PULSE = 0x08;
static constexpr uint32_t VAR8_DMG_WR_CS_PULSE = 0x09;
static constexpr uint32_t VAR8_DMG_READ_METHOD = 0x0B;
static constexpr uint32_t VAR8_AUTO_POWEROFF   = 0x0F;

static constexpr uint32_t MODE_ROM_READ        = 1;
static constexpr uint32_t MODE_ROM_WRITE       = 2;
static constexpr uint32_t MODE_RAM_READ        = 3;
static constexpr uint32_t MODE_RAM_WRITE       = 4;
} // namespace lk

static constexpr uint8_t kNintendoLogo[48] = {
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B,
    0x03, 0x73, 0x00, 0x83, 0x00, 0x0C, 0x00, 0x0D,
    0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E,
    0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99,
    0xBB, 0xBB, 0x67, 0x63, 0x6E, 0x0E, 0xEC, 0xCC,
    0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E,
};

LkCartClient::LkCartClient(FpgaBus& fpga) : fpga_(fpga) {}

LkCartClient::~LkCartClient() {
    end_session();
}

bool LkCartClient::verify_gb_switch_stable() {
    for (int i = 0; i < 3; ++i) {
        if (gpio_get_level(rev4::PIN_CART_SWITCH) != 1) {
            return false;
        }
        if (i < 2) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    return true;
}

bool LkCartClient::sync_cart_power(std::string* out_err) {
    uint32_t cart_en = 0;
    if (fpga_.read_u32(REG_CART_EN, cart_en) != ESP_OK) return true;
    const bool want = (cart_en != 0);
    if (want == cart_powered_) return true;

    if (want) {
        // Hardware safety interlock: NEVER apply 5V unless mechanical switch is stably in GB position
        if (!verify_gb_switch_stable()) {
            gpio_set_level(rev4::PIN_CART_POWER, 0);
            cart_powered_ = false;
            if (out_err) *out_err = TRW("5V GB switch not stably seated", 39);
            ESP_LOGW(TAG, "Refused cart power-on: PIN_CART_SWITCH not stably in GB (5V) position");
            return false;
        }
        gpio_set_level(rev4::PIN_CART_POWER, 1);
        cart_powered_     = true;
        cart_power_on_us_ = esp_timer_get_time();
    } else {
        gpio_set_level(rev4::PIN_CART_POWER, 0);
        cart_powered_ = false;
    }
    return true;
}

bool LkCartClient::fifo_write(const uint8_t* data, size_t len, uint32_t timeout_ms, std::string* out_err) {
    if (!dma_buf_ || (len > 0 && !data)) return false;
    size_t sent = 0;
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;

    while (sent < len) {
        if (!sync_cart_power(out_err)) return false;
        uint32_t rx_used = 0;
        if (fpga_.read_u32(REG_RX_COUNT, rx_used) == ESP_OK && rx_used < FIFO_CAP) {
            const size_t avail = static_cast<size_t>(FIFO_CAP - rx_used);
            const size_t chunk = std::min({len - sent, avail, static_cast<size_t>(FIFO_CAP)});
            std::memcpy(dma_buf_, data + sent, chunk);
            if (fpga_.write_block(FIFO_SPI_HZ, WordSize::Bits8, FIFO_BASE, {dma_buf_, chunk}) != ESP_OK) {
                if (out_err) *out_err = TRW("FPGA FIFO write error", 39);
                return false;
            }
            sent += chunk;
            continue;
        }
        if (esp_timer_get_time() >= deadline) {
            uint32_t trap = 0;
            fpga_.read_u32(REG_CPU_TRAP, trap);
            ESP_LOGE(TAG, "LK FIFO write timeout (%u/%u B, trap=%lu)",
                     static_cast<unsigned>(sent), static_cast<unsigned>(len),
                     static_cast<unsigned long>(trap));
            if (out_err) *out_err = TRW("Cartridge controller timeout", 39);
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

bool LkCartClient::fifo_read(uint8_t* out, size_t len, uint32_t timeout_ms, std::string* out_err) {
    if (!dma_buf_ || (len > 0 && !out)) return false;
    size_t got = 0;
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;

    while (got < len) {
        if (!sync_cart_power(out_err)) return false;
        uint32_t tx_ready = 0;
        if (fpga_.read_u32(REG_TX_COUNT, tx_ready) == ESP_OK && tx_ready > 0) {
            const uint32_t count = static_cast<uint32_t>(
                std::min<size_t>({static_cast<size_t>(tx_ready), len - got, static_cast<size_t>(FIFO_CAP)}));
            fpga_.write_u32(rev4::reg::CTRL_IRQ_PENDING, rev4::reg::irq::SPI_RESP_UNDERFLOW);
            if (fpga_.write_u32(REG_TX_READ_LIMIT, count) != ESP_OK ||
                fpga_.read_block(FIFO_SPI_HZ, WordSize::Bits8, FIFO_BASE, {dma_buf_, count}) != ESP_OK) {
                if (out_err) *out_err = TRW("FPGA FIFO read error", 39);
                return false;
            }
            uint32_t irq_p = 0;
            if (fpga_.read_u32(rev4::reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
                (irq_p & rev4::reg::irq::SPI_RESP_UNDERFLOW)) {
                fpga_.write_u32(rev4::reg::CTRL_IRQ_PENDING, rev4::reg::irq::SPI_RESP_UNDERFLOW);
                ESP_LOGE(TAG, "SPI response underflow reading %lu B from LK FIFO",
                         static_cast<unsigned long>(count));
                if (out_err) *out_err = TRW("SPI transfer underflow", 39);
                return false;
            }
            std::memcpy(out + got, dma_buf_, count);
            got += count;
            continue;
        }
        if (esp_timer_get_time() >= deadline) {
            uint32_t trap = 0;
            fpga_.read_u32(REG_CPU_TRAP, trap);
            ESP_LOGE(TAG, "LK FIFO read timeout (%u/%u B, trap=%lu)",
                     static_cast<unsigned>(got), static_cast<unsigned>(len),
                     static_cast<unsigned long>(trap));
            if (out_err) *out_err = TRW("Cartridge controller timeout", 39);
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

bool LkCartClient::send_cmd_expect_ok(uint8_t cmd, uint32_t timeout_ms, std::string* out_err) {
    if (!fifo_write(&cmd, 1, timeout_ms, out_err)) return false;
    uint8_t st = 0;
    if (!fifo_read(&st, 1, timeout_ms, out_err)) return false;
    if (st != lk::STATUS_OK) {
        if (out_err && out_err->empty()) *out_err = TRW("Cartridge command error", 39);
        return false;
    }
    return true;
}

bool LkCartClient::set_var(uint8_t size_bytes, uint32_t key, uint32_t val, std::string* out_err) {
    uint8_t pkt[10] = {
        lk::CMD_SET_VARIABLE,
        size_bytes,
        static_cast<uint8_t>((key >> 24) & 0xFFu),
        static_cast<uint8_t>((key >> 16) & 0xFFu),
        static_cast<uint8_t>((key >> 8) & 0xFFu),
        static_cast<uint8_t>(key & 0xFFu),
        static_cast<uint8_t>((val >> 24) & 0xFFu),
        static_cast<uint8_t>((val >> 16) & 0xFFu),
        static_cast<uint8_t>((val >> 8) & 0xFFu),
        static_cast<uint8_t>(val & 0xFFu),
    };
    if (!fifo_write(pkt, sizeof(pkt), 1000, out_err)) return false;
    uint8_t st = 0;
    if (!fifo_read(&st, 1, 1000, out_err)) return false;
    return st == lk::STATUS_OK;
}

bool LkCartClient::dmg_write_reg(uint32_t addr, uint8_t val, std::string* out_err) {
    if (!set_var(1, lk::VAR8_DMG_ACCESS_MODE, lk::MODE_ROM_WRITE, out_err)) return false;
    uint8_t pkt[6] = {
        lk::CMD_DMG_CART_WRITE,
        static_cast<uint8_t>((addr >> 24) & 0xFFu),
        static_cast<uint8_t>((addr >> 16) & 0xFFu),
        static_cast<uint8_t>((addr >> 8) & 0xFFu),
        static_cast<uint8_t>(addr & 0xFFu),
        val,
    };
    if (!fifo_write(pkt, sizeof(pkt), 1000, out_err)) return false;
    uint8_t st = 0;
    if (!fifo_read(&st, 1, 1000, out_err)) return false;
    return st == lk::STATUS_OK;
}

bool LkCartClient::dmg_read_bytes(uint32_t addr, uint8_t* out, size_t len, bool sram_cs_pulse, std::string* out_err) {
    if (len == 0) return true;
    if (!set_var(1, lk::VAR8_DMG_ACCESS_MODE, sram_cs_pulse ? lk::MODE_RAM_READ : lk::MODE_ROM_READ, out_err)) {
        return false;
    }
    if (!set_var(1, lk::VAR8_DMG_RD_CS_PULSE, sram_cs_pulse ? 1u : 0u, out_err)) {
        return false;
    }

    bool ok = true;
    size_t pos = 0;
    while (pos < len) {
        const size_t chunk = std::min<size_t>(len - pos, FIFO_CAP);
        if (!set_var(4, lk::VAR32_ADDRESS, addr + static_cast<uint32_t>(pos), out_err) ||
            !set_var(2, lk::VAR16_TRANSFER_SIZE, static_cast<uint32_t>(chunk), out_err)) {
            ok = false;
            break;
        }
        const uint8_t cmd = lk::CMD_DMG_CART_READ;
        if (!fifo_write(&cmd, 1, 1000, out_err) ||
            !fifo_read(out + pos, chunk, 4000, out_err)) {
            ok = false;
            break;
        }
        pos += chunk;
    }
    if (sram_cs_pulse) {
        set_var(1, lk::VAR8_DMG_RD_CS_PULSE, 0u);
    }
    return ok;
}

bool LkCartClient::dmg_write_sram_bytes(uint32_t addr, const uint8_t* data, size_t len, std::string* out_err) {
    if (len == 0) return true;
    if (!set_var(1, lk::VAR8_DMG_ACCESS_MODE, lk::MODE_RAM_WRITE, out_err) ||
        !set_var(1, lk::VAR8_DMG_WR_CS_PULSE, 1u, out_err)) {
        return false;
    }

    bool ok = true;
    size_t pos = 0;
    // Keep chunks <= 512 B so command + payload fits comfortably in both 4 KiB rxQueue and LK data_buffer
    constexpr size_t kWriteChunk = 512u;
    while (pos < len) {
        if (gpio_get_level(rev4::PIN_CART_SWITCH) != 1) {
            if (out_err) *out_err = TRW("Cartridge switch moved during write", 39);
            ok = false;
            break;
        }
        const size_t chunk = std::min<size_t>(len - pos, kWriteChunk);
        if (!set_var(4, lk::VAR32_ADDRESS, addr + static_cast<uint32_t>(pos), out_err) ||
            !set_var(2, lk::VAR16_TRANSFER_SIZE, static_cast<uint32_t>(chunk), out_err)) {
            ok = false;
            break;
        }
        const uint8_t cmd = lk::CMD_DMG_WRITE_SRAM;
        if (!fifo_write(&cmd, 1, 1000, out_err) ||
            !fifo_write(data + pos, chunk, 2000, out_err)) {
            ok = false;
            break;
        }
        uint8_t st = 0;
        if (!fifo_read(&st, 1, 3000, out_err) || st != lk::STATUS_OK) {
            if (out_err && out_err->empty()) *out_err = TRW("Cartridge SRAM write failed", 39);
            ok = false;
            break;
        }
        pos += chunk;
    }

    // ALWAYS restore WR_CS_PULSE = 0 before any subsequent MBC register writes
    set_var(1, lk::VAR8_DMG_WR_CS_PULSE, 0u);
    return ok;
}

bool LkCartClient::dmg_enable_sram(const GbCartHeaderInfo& hdr, bool enable, std::string* out_err) {
    set_var(1, lk::VAR8_DMG_WR_CS_PULSE, 0u);
    if (hdr.mbc_family == 0) return true; // ROM+RAM needs no MBC unlock

    if (enable) {
        if (hdr.mbc_family == 1) {
            if (!dmg_write_reg(0x6000u, 0x01u, out_err)) return false;
        }
        if (!dmg_write_reg(0x0000u, 0x0Au, out_err)) return false;
        vTaskDelay(pdMS_TO_TICKS(2));
    } else {
        bool ok = dmg_write_reg(0x0000u, 0x00u, out_err);
        if (hdr.mbc_family == 1) {
            ok = dmg_write_reg(0x6000u, 0x00u, out_err) && ok;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
        return ok;
    }
    return true;
}

bool LkCartClient::dmg_select_sram_bank(const GbCartHeaderInfo& hdr, uint8_t bank, std::string* out_err) {
    if (hdr.mbc_family == 1) {
        if (!dmg_write_reg(0x4000u, bank & 0x03u, out_err)) return false;
    } else if (hdr.mbc_family == 3) {
        // Only SRAM banks 0..7 (never touch RTC registers 0x08..0x0C)
        if (!dmg_write_reg(0x4000u, bank & 0x07u, out_err)) return false;
    } else if (hdr.mbc_family == 5) {
        if (!dmg_write_reg(0x4000u, bank & 0x0Fu, out_err)) return false;
    }
    vTaskDelay(pdMS_TO_TICKS(1));
    return true;
}

void LkCartClient::restore_default_mbc(const GbCartHeaderInfo& hdr) {
    set_var(1, lk::VAR8_DMG_WR_CS_PULSE, 0u);
    set_var(1, lk::VAR8_DMG_RD_CS_PULSE, 0u);
    if (hdr.mbc_family == 1) {
        dmg_write_reg(0x0000u, 0x00u);
        dmg_write_reg(0x6000u, 0x00u);
        dmg_write_reg(0x4000u, 0x00u);
        dmg_write_reg(0x2000u, 0x01u);
    } else if (hdr.mbc_family == 2) {
        dmg_write_reg(0x0000u, 0x00u);
        dmg_write_reg(0x2100u, 0x01u);
    } else if (hdr.mbc_family == 3) {
        dmg_write_reg(0x0000u, 0x00u);
        dmg_write_reg(0x4000u, 0x00u);
        dmg_write_reg(0x2000u, 0x01u);
    } else if (hdr.mbc_family == 5) {
        dmg_write_reg(0x0000u, 0x00u);
        dmg_write_reg(0x4000u, 0x00u);
        dmg_write_reg(0x3000u, 0x00u);
        dmg_write_reg(0x2000u, 0x01u);
    }
}

bool LkCartClient::begin_dmg_session(const std::string& fw_path, std::string& out_err) {
    end_session();
    out_err.clear();

    if (!verify_gb_switch_stable()) {
        out_err = TRW("Switch not in GB/GBC (5V) position", 39);
        return false;
    }

    core::ScopedFile fp(std::fopen(fw_path.c_str(), "rb"));
    if (!fp) {
        out_err = TRW("Missing fw_cart_backup.bin in /system", 39);
        ESP_LOGE(TAG, "Cannot open %s", fw_path.c_str());
        return false;
    }

    dma_buf_ = static_cast<uint8_t*>(
        heap_caps_malloc(FIFO_CAP, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma_buf_) {
        out_err = TRW("Out of DMA memory", 39);
        return false;
    }

    // 1. Hold PicoRV32 in reset and cut cartridge slot power before uploading LK firmware
    fpga_.write_u32(REG_CPU_RESET_N, 0u);
    gpio_set_level(rev4::PIN_CART_POWER, 0);
    cart_powered_ = false;

    // Drain any stale bytes from boot.bit.hs txQueue
    uint32_t stale_tx = 0;
    if (fpga_.read_u32(REG_TX_COUNT, stale_tx) == ESP_OK && stale_tx > 0) {
        const uint32_t n = std::min(stale_tx, FIFO_CAP);
        fpga_.write_u32(REG_TX_READ_LIMIT, n);
        fpga_.read_block(FIFO_SPI_HZ, WordSize::Bits8, FIFO_BASE, {dma_buf_, n});
    }

    // 2. Upload fw_cart_backup.bin into PicoRV32 64 KiB BRAM (0x0500_0000)
    uint32_t offset = 0;
    while (true) {
        std::memset(dma_buf_, 0, FIFO_CAP);
        const size_t n = std::fread(dma_buf_, 1, FIFO_CAP, fp.get());
        if (n == 0) break;
        const size_t aligned = (n + 3u) & ~3u;
        if (offset + aligned > MAX_FW_BYTES) {
            out_err = TRW("fw_cart_backup.bin exceeds 64 KiB BRAM", 39);
            end_session();
            return false;
        }
        if (fpga_.write_block(8'000'000, WordSize::Bits32, MEM_BASE + offset, {dma_buf_, aligned}) != ESP_OK) {
            out_err = TRW("FPGA BRAM upload failed", 39);
            end_session();
            return false;
        }
        offset += static_cast<uint32_t>(aligned);
    }
    if (offset == 0) {
        out_err = TRW("fw_cart_backup.bin is empty", 39);
        end_session();
        return false;
    }

    // Zero ALL remaining BRAM (.bss + stack) because flashgbx-firmware start.S has no .bss zero loop
    std::memset(dma_buf_, 0, FIFO_CAP);
    for (uint32_t zoff = offset; zoff < MAX_FW_BYTES; zoff += FIFO_CAP) {
        const size_t zchunk = std::min<size_t>(FIFO_CAP, MAX_FW_BYTES - zoff);
        if (fpga_.write_block(8'000'000, WordSize::Bits32, MEM_BASE + zoff, {dma_buf_, zchunk}) != ESP_OK) {
            out_err = TRW("FPGA BRAM .bss clear failed", 39);
            end_session();
            return false;
        }
    }

    // 3. Release PicoRV32 from reset and handshake via LK_CMD_PING
    if (fpga_.write_u32(REG_CPU_RESET_N, 1u) != ESP_OK) {
        out_err = TRW("Failed to start PicoRV32", 39);
        end_session();
        return false;
    }
    session_active_ = true;
    vTaskDelay(pdMS_TO_TICKS(5));

    const uint8_t ping_pkt[2] = {lk::CMD_PING, 0xA5u};
    uint8_t pong = 0;
    if (!fifo_write(ping_pkt, sizeof(ping_pkt), 500, &out_err) ||
        !fifo_read(&pong, 1, 500, &out_err) || pong != 0x5Au) {
        if (out_err.empty()) out_err = TRW("LK firmware handshake failed", 39);
        end_session();
        return false;
    }

    // Double-check FPGA's own view of the mechanical GB/GBA switch (bit 1 = 1 for DMG 5V)
    const uint8_t sw_cmd = lk::CMD_GET_SWITCH_STATE;
    uint8_t sw_state = 0;
    if (!fifo_write(&sw_cmd, 1, 500, &out_err) || !fifo_read(&sw_state, 1, 500, &out_err) ||
        (sw_state & 0x02u) == 0u) {
        out_err = TRW("FPGA switch not in GB/GBC (5V) mode", 39);
        end_session();
        return false;
    }

    // 4. Configure DMG 5V mode, disable auto-poweroff timer during active transfer, and power on slot
    if (!send_cmd_expect_ok(lk::CMD_SET_MODE_DMG, 1000, &out_err) ||
        !send_cmd_expect_ok(lk::CMD_SET_VOLTAGE_5V, 1000, &out_err) ||
        !set_var(1, lk::VAR8_AUTO_POWEROFF, 0u, &out_err) ||
        !set_var(1, lk::VAR8_DMG_READ_METHOD, 0u, &out_err) ||
        !set_var(1, lk::VAR8_DMG_RD_CS_PULSE, 0u, &out_err) ||
        !set_var(1, lk::VAR8_DMG_WR_CS_PULSE, 0u, &out_err)) {
        if (out_err.empty()) out_err = TRW("DMG mode setup failed", 39);
        end_session();
        return false;
    }

    if (!send_cmd_expect_ok(lk::CMD_CART_PWR_ON, 2000, &out_err) || !cart_powered_) {
        if (out_err.empty()) out_err = TRW("Cartridge power-on aborted", 39);
        end_session();
        return false;
    }

    // Guarantee >= 200 ms of real rail settle time after PIN_CART_POWER went high (EverDrive & insideGadgets flashcarts)
    const int64_t elapsed_ms = (esp_timer_get_time() - cart_power_on_us_) / 1000LL;
    if (elapsed_ms < 200) {
        vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>(200 - elapsed_ms)));
    }

    send_cmd_expect_ok(lk::CMD_DMG_MBC_RESET, 1000);
    vTaskDelay(pdMS_TO_TICKS(5));
    return true;
}

void LkCartClient::end_session() {
    if (session_active_ && dma_buf_) {
        set_var(1, lk::VAR8_DMG_WR_CS_PULSE, 0u);
        set_var(1, lk::VAR8_DMG_RD_CS_PULSE, 0u);
        send_cmd_expect_ok(lk::CMD_DMG_MBC_RESET, 300);
        send_cmd_expect_ok(lk::CMD_SET_ADDR_INPUTS, 300);
        send_cmd_expect_ok(lk::CMD_CART_PWR_OFF, 1000);
    }

    const bool need_discharge = session_active_ || cart_powered_;
    fpga_.write_u32(REG_CPU_RESET_N, 0u);
    gpio_set_level(rev4::PIN_CART_POWER, 0);
    cart_powered_   = false;
    session_active_ = false;

    if (dma_buf_) {
        heap_caps_free(dma_buf_);
        dma_buf_ = nullptr;
    }
    if (need_discharge) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool LkCartClient::read_dmg_header(GbCartHeaderInfo& out_hdr, std::string& out_err) {
    out_hdr = {};
    if (!session_active_) {
        out_err = TRW("Cartridge session not active", 39);
        return false;
    }

    uint8_t hdr1[0x50u]{};
    uint8_t hdr2[0x50u]{};
    if (!dmg_read_bytes(0x0100u, hdr1, sizeof(hdr1), false, &out_err) ||
        !dmg_read_bytes(0x0100u, hdr2, sizeof(hdr2), false, &out_err)) {
        return false;
    }
    if (std::memcmp(hdr1, hdr2, sizeof(hdr1)) != 0) {
        out_err = TRW("Unstable cart contacts - clean pins", 39);
        return false;
    }
    if (std::memcmp(hdr1 + 0x04u, kNintendoLogo, sizeof(kNintendoLogo)) != 0) {
        out_err = TRW("No valid GB/GBC cartridge detected", 39);
        return false;
    }

    uint8_t sum = 0;
    for (size_t i = 0x34u; i <= 0x4Cu; ++i) {
        sum = static_cast<uint8_t>(sum - hdr1[i] - 1u);
    }
    if (sum != hdr1[0x4Du]) {
        out_err = TRW("Cartridge header checksum mismatch", 39);
        return false;
    }

    out_hdr.valid     = true;
    out_hdr.cgb_flag  = hdr1[0x43u];
    out_hdr.cart_type = hdr1[0x47u];
    out_hdr.mask_rev  = hdr1[0x4Cu];
    out_hdr.hdr_crc32 = esp_rom_crc32_le(0u, hdr1 + 0x04u, 0x4Cu);

    // Decode ROM size (standard power-of-2 sizes 32 KiB .. 8 MiB supported by gameboy.bit.hs SDRAM mask)
    const uint8_t rom_code = hdr1[0x48u];
    if (rom_code <= 0x08u) {
        out_hdr.rom_size = (32u * 1024u) << rom_code;
    } else {
        out_hdr.rom_size = 0;
    }

    // Classify mapper strictly: ONLY standard ROM / MBC1 / MBC2 / MBC3 / MBC5 are supported for Cheat Mode
    switch (out_hdr.cart_type) {
        case 0x00: out_hdr.mbc_family = 0; out_hdr.mapper_supported = true; break;
        case 0x08: out_hdr.mbc_family = 0; out_hdr.has_ram = true; out_hdr.mapper_supported = true; break;
        case 0x09: out_hdr.mbc_family = 0; out_hdr.has_ram = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        case 0x01: out_hdr.mbc_family = 1; out_hdr.mapper_supported = true; break;
        case 0x02: out_hdr.mbc_family = 1; out_hdr.has_ram = true; out_hdr.mapper_supported = true; break;
        case 0x03: out_hdr.mbc_family = 1; out_hdr.has_ram = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        case 0x05: out_hdr.mbc_family = 2; out_hdr.has_ram = true; out_hdr.mapper_supported = true; break;
        case 0x06: out_hdr.mbc_family = 2; out_hdr.has_ram = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        case 0x0F: out_hdr.mbc_family = 3; out_hdr.has_rtc = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        case 0x10: out_hdr.mbc_family = 3; out_hdr.has_rtc = true; out_hdr.has_ram = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        case 0x11: out_hdr.mbc_family = 3; out_hdr.mapper_supported = true; break;
        case 0x12: out_hdr.mbc_family = 3; out_hdr.has_ram = true; out_hdr.mapper_supported = true; break;
        case 0x13: out_hdr.mbc_family = 3; out_hdr.has_ram = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        case 0x19: out_hdr.mbc_family = 5; out_hdr.mapper_supported = true; break;
        case 0x1A: out_hdr.mbc_family = 5; out_hdr.has_ram = true; out_hdr.mapper_supported = true; break;
        case 0x1B: out_hdr.mbc_family = 5; out_hdr.has_ram = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        case 0x1C: out_hdr.mbc_family = 5; out_hdr.has_rumble = true; out_hdr.mapper_supported = true; break;
        case 0x1D: out_hdr.mbc_family = 5; out_hdr.has_rumble = true; out_hdr.has_ram = true; out_hdr.mapper_supported = true; break;
        case 0x1E: out_hdr.mbc_family = 5; out_hdr.has_rumble = true; out_hdr.has_ram = true; out_hdr.has_battery = true; out_hdr.mapper_supported = true; break;
        default:
            out_hdr.mapper_supported = false;
            out_hdr.unsupported_reason = TRW("Special mapper - use Direct Hardware", 39);
            break;
    }

    if (out_hdr.mapper_supported && out_hdr.rom_size == 0) {
        out_hdr.mapper_supported   = false;
        out_hdr.unsupported_reason = TRW("Unusual ROM size - use Direct Hardware", 39);
    }

    // Decode SRAM size
    if (out_hdr.mbc_family == 2) {
        out_hdr.sram_size = 512u;
    } else if (out_hdr.has_ram) {
        switch (hdr1[0x49u]) {
            case 0x01: out_hdr.sram_size = 2u * 1024u; break;
            case 0x02: out_hdr.sram_size = 8u * 1024u; break;
            case 0x03: out_hdr.sram_size = 32u * 1024u; break;
            case 0x04: out_hdr.sram_size = 128u * 1024u; break;
            case 0x05: out_hdr.sram_size = 64u * 1024u; break;
            default:   out_hdr.sram_size = 0u; break;
        }
    }

    const bool is_cgb = (out_hdr.cgb_flag == 0x80u || out_hdr.cgb_flag == 0xC0u);
    const size_t title_end = is_cgb ? 0x43u : 0x44u;
    std::string title;
    for (size_t i = 0x34u; i < title_end; ++i) {
        const uint8_t ch = hdr1[i];
        if (ch == 0) break;
        if (ch >= 0x20u && ch <= 0x7Eu) title.push_back(static_cast<char>(ch));
    }
    while (!title.empty() && title.back() == ' ') title.pop_back();
    out_hdr.title = std::move(title);

    ESP_LOGI(TAG, "DMG header OK: title='%s' type=0x%02X mbc=%u rom=%luKB sram=%luB batt=%d hdr_crc=%08lX",
             out_hdr.title.c_str(),
             static_cast<unsigned>(out_hdr.cart_type),
             static_cast<unsigned>(out_hdr.mbc_family),
             static_cast<unsigned long>(out_hdr.rom_size / 1024u),
             static_cast<unsigned long>(out_hdr.sram_size),
             out_hdr.has_battery ? 1 : 0,
             static_cast<unsigned long>(out_hdr.hdr_crc32));
    return true;
}

namespace {

struct ScopedHeapBuf {
    uint8_t* ptr{nullptr};
    explicit ScopedHeapBuf(size_t n) {
        if (n > 0) {
            ptr = static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_INTERNAL));
        }
    }
    ~ScopedHeapBuf() {
        if (ptr) heap_caps_free(ptr);
    }
    ScopedHeapBuf(const ScopedHeapBuf&)            = delete;
    ScopedHeapBuf& operator=(const ScopedHeapBuf&) = delete;
    explicit operator bool() const { return ptr != nullptr; }
};

} // namespace

bool LkCartClient::stream_dmg_rom(const GbCartHeaderInfo& hdr,
                                  const std::string* dst_path,
                                  uint32_t& out_rom_crc32,
                                  std::string& out_err,
                                  const std::function<void(uint8_t pct, bool bar_only)>& progress_cb,
                                  std::string* out_rom_md5) {
    out_rom_crc32 = 0;
    if (out_rom_md5) out_rom_md5->clear();
    if (!session_active_ || !hdr.valid || !hdr.mapper_supported || hdr.rom_size < 0x8000u) {
        out_err = hdr.unsupported_reason.empty() ? TRW("Unsupported cartridge", 39) : hdr.unsupported_reason;
        return false;
    }

    core::ScopedFile out_f;
    if (dst_path) {
        out_f = core::ScopedFile(std::fopen(dst_path->c_str(), "wb"));
        if (!out_f) {
            out_err = TRW("Cannot create temp ROM on SD", 39);
            return false;
        }
    }

    // Stream 4 KiB at a time (exact FIFO_CAP) so even fragmented internal SRAM never OOMs
    constexpr size_t kBankBytes  = 16384u;
    constexpr size_t kChunkBytes = FIFO_CAP; // 4096 B
    ScopedHeapBuf chunk_buf(kChunkBytes);
    if (!chunk_buf) {
        out_err = TRW("Out of internal RAM", 39);
        if (dst_path) {
            out_f.reset();
            std::remove(dst_path->c_str());
        }
        return false;
    }

    const uint32_t num_banks = hdr.rom_size / kBankBytes;

    // Ensure standard ROM read mode and ROM-banking mode for MBC1
    set_var(1, lk::VAR8_DMG_WR_CS_PULSE, 0u);
    set_var(1, lk::VAR8_DMG_RD_CS_PULSE, 0u);
    if (hdr.mbc_family == 1) {
        dmg_write_reg(0x0000u, 0x00u);
        dmg_write_reg(0x6000u, 0x00u);
    }

    auto abort_stream = [&]() {
        restore_default_mbc(hdr);
        if (dst_path) {
            out_f.reset();
            std::remove(dst_path->c_str());
        }
        return false;
    };

    uint32_t crc = 0;
    md5_context_t md5_ctx{};
    if (out_rom_md5) {
        esp_rom_md5_init(&md5_ctx);
    }
    int      last_pct = -1;
    int64_t  last_prog_us = 0;

    for (uint32_t b = 0; b < num_banks; ++b) {
        if (gpio_get_level(rev4::PIN_CART_SWITCH) != 1) {
            out_err = dst_path ? TRW("Cartridge removed during dump", 39) : TRW("Cartridge removed during scan", 39);
            return abort_stream();
        }

        uint32_t read_addr = 0x4000u;
        if (b == 0) {
            read_addr = 0x0000u;
        } else if (hdr.mbc_family == 1) {
            if ((b & 0x1Fu) == 0u) {
                // Physical banks 0x20 / 0x40 / 0x60 on 1-2 MiB MBC1 carts map at 0x0000..0x3FFF in mode 1
                if (!dmg_write_reg(0x6000u, 0x01u, &out_err) ||
                    !dmg_write_reg(0x4000u, static_cast<uint8_t>((b >> 5) & 0x03u), &out_err)) {
                    return abort_stream();
                }
                read_addr = 0x0000u;
            } else {
                if (!dmg_write_reg(0x6000u, 0x00u, &out_err) ||
                    !dmg_write_reg(0x4000u, static_cast<uint8_t>((b >> 5) & 0x03u), &out_err) ||
                    !dmg_write_reg(0x2000u, static_cast<uint8_t>(b & 0x1Fu), &out_err)) {
                    return abort_stream();
                }
            }
        } else if (hdr.mbc_family == 2) {
            if (!dmg_write_reg(0x2100u, static_cast<uint8_t>(b & 0x0Fu), &out_err)) {
                return abort_stream();
            }
        } else if (hdr.mbc_family == 3) {
            if (!dmg_write_reg(0x2000u, static_cast<uint8_t>(b & 0xFFu), &out_err)) {
                return abort_stream();
            }
        } else if (hdr.mbc_family == 5) {
            if (!dmg_write_reg(0x2000u, static_cast<uint8_t>(b & 0xFFu), &out_err) ||
                !dmg_write_reg(0x3000u, static_cast<uint8_t>((b >> 8) & 0x01u), &out_err)) {
                return abort_stream();
            }
        }

        for (size_t off = 0; off < kBankBytes; off += kChunkBytes) {
            if (!dmg_read_bytes(read_addr + static_cast<uint32_t>(off),
                                chunk_buf.ptr, kChunkBytes, false, &out_err)) {
                return abort_stream();
            }
            if (out_f && std::fwrite(chunk_buf.ptr, 1, kChunkBytes, out_f.get()) != kChunkBytes) {
                out_err = TRW("SD card write failed", 34);
                return abort_stream();
            }
            crc = esp_rom_crc32_le(crc, chunk_buf.ptr, kChunkBytes);
            if (out_rom_md5) {
                esp_rom_md5_update(&md5_ctx, chunk_buf.ptr, kChunkBytes);
            }
        }

        if (progress_cb && num_banks > 0) {
            const uint8_t pct = static_cast<uint8_t>(
                std::min<uint32_t>(100u, ((b + 1u) * 100u) / num_banks));
            const int64_t now = esp_timer_get_time();
            if (last_pct < 0) {
                progress_cb(pct, false);
                last_pct = pct;
                last_prog_us = now;
            } else if (pct != last_pct && (pct == 100u || (now - last_prog_us) >= 80'000)) {
                progress_cb(pct, true);
                last_pct = pct;
                last_prog_us = now;
            }
        }
    }

    restore_default_mbc(hdr);

    if (out_f && std::fflush(out_f.get()) != 0) {
        out_err = TRW("SD card flush failed", 39);
        out_f.reset();
        std::remove(dst_path->c_str());
        return false;
    }

    out_rom_crc32 = crc;
    if (out_rom_md5) {
        uint8_t digest[16]{};
        esp_rom_md5_final(digest, &md5_ctx);
        char hex[33]{};
        for (int i = 0; i < 16; ++i) {
            std::snprintf(hex + i * 2, 3, "%02x", static_cast<unsigned>(digest[i]));
        }
        *out_rom_md5 = hex;
    }
    if (dst_path) {
        ESP_LOGI(TAG, "Dumped %lu KB ROM to %s (CRC32=%08lX MD5=%s)",
                 static_cast<unsigned long>(hdr.rom_size / 1024u),
                 dst_path->c_str(),
                 static_cast<unsigned long>(out_rom_crc32),
                 out_rom_md5 ? out_rom_md5->c_str() : "-");
    } else {
        ESP_LOGI(TAG, "Scanned %lu KB ROM CRC32=%08lX MD5=%s (in-memory)",
                 static_cast<unsigned long>(hdr.rom_size / 1024u),
                 static_cast<unsigned long>(out_rom_crc32),
                 out_rom_md5 ? out_rom_md5->c_str() : "-");
    }
    return true;
}

bool LkCartClient::compute_dmg_rom_crc32(const GbCartHeaderInfo& hdr,
                                         uint32_t& out_rom_crc32,
                                         std::string& out_err,
                                         const std::function<void(uint8_t pct, bool bar_only)>& progress_cb,
                                         std::string* out_rom_md5) {
    return stream_dmg_rom(hdr, nullptr, out_rom_crc32, out_err, progress_cb, out_rom_md5);
}

bool LkCartClient::dump_dmg_rom(const GbCartHeaderInfo& hdr,
                                const std::string& dst_path,
                                uint32_t& out_rom_crc32,
                                std::string& out_err,
                                const std::function<void(uint8_t pct, bool bar_only)>& progress_cb,
                                std::string* out_rom_md5) {
    return stream_dmg_rom(hdr, &dst_path, out_rom_crc32, out_err, progress_cb, out_rom_md5);
}

bool LkCartClient::read_dmg_sram(const GbCartHeaderInfo& hdr,
                                 const std::string& dst_path,
                                 uint32_t& out_sram_crc32,
                                 std::string& out_err) {
    out_sram_crc32 = 0;
    if (!session_active_ || !hdr.valid || !hdr.mapper_supported) {
        out_err = TRW("Cartridge session invalid", 39);
        return false;
    }
    if (!hdr.has_battery || hdr.sram_size == 0) {
        return true;
    }

    const size_t bank_len = (hdr.mbc_family == 2) ? 512u
                          : (hdr.sram_size < 8192u ? hdr.sram_size : 8192u);
    const uint32_t num_banks = hdr.sram_size / static_cast<uint32_t>(bank_len);
    ScopedHeapBuf bank_buf(bank_len);
    if (!bank_buf) {
        out_err = TRW("Out of internal RAM", 39);
        return false;
    }

    core::ScopedFile out_f(std::fopen(dst_path.c_str(), "wb"));
    if (!out_f) {
        out_err = TRW("Cannot create SRAM file on SD", 39);
        return false;
    }

    if (!dmg_enable_sram(hdr, true, &out_err)) {
        out_f.reset();
        std::remove(dst_path.c_str());
        return false;
    }

    uint32_t crc = 0;
    bool ok = true;
    for (uint32_t rb = 0; rb < num_banks; ++rb) {
        if (!dmg_select_sram_bank(hdr, static_cast<uint8_t>(rb), &out_err) ||
            !dmg_read_bytes(0xA000u, bank_buf.ptr, bank_len, /*sram_cs_pulse=*/true, &out_err)) {
            ok = false;
            break;
        }
        if (hdr.mbc_family == 2) {
            for (size_t i = 0; i < bank_len; ++i) {
                bank_buf.ptr[i] = static_cast<uint8_t>((bank_buf.ptr[i] & 0x0Fu) | 0xF0u);
            }
        }
        if (std::fwrite(bank_buf.ptr, 1, bank_len, out_f.get()) != bank_len) {
            out_err = TRW("SD card write failed", 34);
            ok = false;
            break;
        }
        crc = esp_rom_crc32_le(crc, bank_buf.ptr, bank_len);
    }

    dmg_enable_sram(hdr, false);
    restore_default_mbc(hdr);

    if (!ok || std::fflush(out_f.get()) != 0) {
        out_f.reset();
        std::remove(dst_path.c_str());
        if (out_err.empty()) out_err = TRW("SRAM read failed", 39);
        return false;
    }

    out_sram_crc32 = crc;
    ESP_LOGI(TAG, "Read %lu B cart SRAM to %s (CRC32=%08lX)",
             static_cast<unsigned long>(hdr.sram_size),
             dst_path.c_str(),
             static_cast<unsigned long>(out_sram_crc32));
    return true;
}

bool LkCartClient::write_and_verify_dmg_sram(const GbCartHeaderInfo& expected_hdr,
                                             const std::string& src_path,
                                             uint32_t expected_sram_crc32,
                                             std::string& out_err) {
    if (!session_active_ || !expected_hdr.valid || !expected_hdr.mapper_supported ||
        !expected_hdr.has_battery || expected_hdr.sram_size == 0) {
        out_err = TRW("Invalid cartridge SRAM configuration", 39);
        return false;
    }

    // 1. Re-verify exact cartridge identity BEFORE writing a single byte to physical SRAM
    GbCartHeaderInfo cur_hdr{};
    if (!read_dmg_header(cur_hdr, out_err)) {
        return false;
    }
    if (cur_hdr.hdr_crc32 != expected_hdr.hdr_crc32 ||
        cur_hdr.cart_type != expected_hdr.cart_type ||
        cur_hdr.sram_size != expected_hdr.sram_size) {
        out_err = TRW("Different cartridge detected", 39);
        ESP_LOGE(TAG, "Cart mismatch before SRAM write! exp=%08lX got=%08lX",
                 static_cast<unsigned long>(expected_hdr.hdr_crc32),
                 static_cast<unsigned long>(cur_hdr.hdr_crc32));
        return false;
    }

    // 2. Verify SD save integrity in streaming 4 KiB pass before unlocking cart SRAM
    uint32_t src_crc = 0;
    if (!compute_sram_file_crc32(src_path, expected_hdr.sram_size, expected_hdr.mbc_family == 2, src_crc)) {
        out_err = TRW("Cannot read SD save file", 39);
        return false;
    }
    if (expected_sram_crc32 != 0 && src_crc != expected_sram_crc32) {
        out_err = TRW("SD save CRC mismatch", 39);
        return false;
    }

    // Stream 1 bank at a time (<= 8 KiB each) so 32-128 KiB SRAM carts never risk OOM aborts
    const size_t bank_len = (expected_hdr.mbc_family == 2) ? 512u
                          : (expected_hdr.sram_size < 8192u ? expected_hdr.sram_size : 8192u);
    const uint32_t num_banks = expected_hdr.sram_size / static_cast<uint32_t>(bank_len);
    ScopedHeapBuf bank_src(bank_len);
    ScopedHeapBuf verify_buf(bank_len);
    if (!bank_src || !verify_buf) {
        out_err = TRW("Out of internal RAM", 39);
        return false;
    }

    core::ScopedFile in_f(std::fopen(src_path.c_str(), "rb"));
    if (!in_f) {
        out_err = TRW("Cannot open SD save file", 39);
        return false;
    }

    if (!dmg_enable_sram(expected_hdr, true, &out_err)) {
        return false;
    }

    // 3. Write each SRAM bank with immediate per-bank read-back check (up to 3 attempts per bank)
    bool write_ok = true;
    for (uint32_t rb = 0; rb < num_banks; ++rb) {
        if (std::fread(bank_src.ptr, 1, bank_len, in_f.get()) != bank_len) {
            out_err = TRW("SD save read truncated", 39);
            write_ok = false;
            break;
        }
        if (expected_hdr.mbc_family == 2) {
            for (size_t i = 0; i < bank_len; ++i) {
                bank_src.ptr[i] = static_cast<uint8_t>((bank_src.ptr[i] & 0x0Fu) | 0xF0u);
            }
        }

        bool bank_ok = false;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (!dmg_select_sram_bank(expected_hdr, static_cast<uint8_t>(rb), &out_err)) {
                break;
            }
            if (!dmg_write_sram_bytes(0xA000u, bank_src.ptr, bank_len, &out_err)) {
                break;
            }
            if (!dmg_read_bytes(0xA000u, verify_buf.ptr, bank_len, /*sram_cs_pulse=*/true, &out_err)) {
                break;
            }
            if (expected_hdr.mbc_family == 2) {
                for (size_t i = 0; i < bank_len; ++i) {
                    verify_buf.ptr[i] = static_cast<uint8_t>((verify_buf.ptr[i] & 0x0Fu) | 0xF0u);
                }
            }
            if (std::memcmp(bank_src.ptr, verify_buf.ptr, bank_len) == 0) {
                bank_ok = true;
                break;
            }
            ESP_LOGW(TAG, "SRAM bank %lu verify mismatch (attempt %d/3)",
                     static_cast<unsigned long>(rb), attempt + 1);
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        if (!bank_ok) {
            if (out_err.empty()) out_err = TRW("SRAM verify failed - check pins", 39);
            write_ok = false;
            break;
        }
    }
    in_f.reset();

    // 4. Full end-to-end read-back pass across all banks (catches bank-aliasing or dead save retention)
    if (write_ok) {
        dmg_enable_sram(expected_hdr, false);
        vTaskDelay(pdMS_TO_TICKS(10));
        if (!dmg_enable_sram(expected_hdr, true, &out_err)) {
            write_ok = false;
        } else {
            uint32_t rb_crc = 0;
            for (uint32_t rb = 0; rb < num_banks; ++rb) {
                if (!dmg_select_sram_bank(expected_hdr, static_cast<uint8_t>(rb), &out_err) ||
                    !dmg_read_bytes(0xA000u, verify_buf.ptr, bank_len, /*sram_cs_pulse=*/true, &out_err)) {
                    write_ok = false;
                    break;
                }
                if (expected_hdr.mbc_family == 2) {
                    for (size_t i = 0; i < bank_len; ++i) {
                        verify_buf.ptr[i] = static_cast<uint8_t>((verify_buf.ptr[i] & 0x0Fu) | 0xF0u);
                    }
                }
                rb_crc = esp_rom_crc32_le(rb_crc, verify_buf.ptr, bank_len);
            }
            if (write_ok && rb_crc != src_crc) {
                out_err = TRW("Full SRAM read-back CRC mismatch", 39);
                ESP_LOGE(TAG, "Full SRAM read-back mismatch: want=%08lX got=%08lX",
                         static_cast<unsigned long>(src_crc),
                         static_cast<unsigned long>(rb_crc));
                write_ok = false;
            }
        }
    }

    dmg_enable_sram(expected_hdr, false);
    restore_default_mbc(expected_hdr);

    if (write_ok) {
        ESP_LOGI(TAG, "Verified write-back of %lu B SRAM to cart '%s' (CRC32=%08lX)",
                 static_cast<unsigned long>(expected_hdr.sram_size),
                 expected_hdr.title.c_str(),
                 static_cast<unsigned long>(src_crc));
    }
    return write_ok;
}

bool LkCartClient::compute_sram_file_crc32(const std::string& path,
                                           uint32_t sram_size,
                                           bool is_mbc2,
                                           uint32_t& out_crc32) {
    out_crc32 = 0;
    if (sram_size == 0) return true;
    core::ScopedFile fp(std::fopen(path.c_str(), "rb"));
    if (!fp) return false;

    const size_t chunk_sz = std::min<size_t>(sram_size, 4096u);
    ScopedHeapBuf buf(chunk_sz);
    if (!buf) return false;

    uint32_t rem = sram_size;
    uint32_t crc = 0;
    while (rem > 0) {
        const size_t want = std::min<size_t>(rem, chunk_sz);
        if (std::fread(buf.ptr, 1, want, fp.get()) != want) return false;
        if (is_mbc2) {
            for (size_t i = 0; i < want; ++i) buf.ptr[i] = static_cast<uint8_t>((buf.ptr[i] & 0x0Fu) | 0xF0u);
        }
        crc = esp_rom_crc32_le(crc, buf.ptr, want);
        rem -= static_cast<uint32_t>(want);
    }
    out_crc32 = crc;
    return true;
}

} // namespace gamebub::hal
