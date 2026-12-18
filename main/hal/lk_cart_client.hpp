#pragma once

#include "hal/fpga_bus.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace gamebub::hal {

struct GbCartHeaderInfo {
    bool        valid{false};
    bool        mapper_supported{false};
    uint8_t     cart_type{0};
    uint8_t     mbc_family{0}; // 0=ROM-only, 1=MBC1, 2=MBC2, 3=MBC3, 5=MBC5
    bool        has_ram{false};
    bool        has_battery{false};
    bool        has_rtc{false};
    bool        has_rumble{false};
    uint8_t     cgb_flag{0};
    uint8_t     mask_rev{0};
    uint32_t    rom_size{0};
    uint32_t    sram_size{0};
    uint32_t    hdr_crc32{0}; // IEEE CRC32 of 0x0104..0x014F (exact cart identity check)
    std::string title;
    std::string unsupported_reason;

    const char* mapper_label() const {
        if (mapper_supported) {
            switch (mbc_family) {
                case 0: return "ROM";
                case 1: return "MBC1";
                case 2: return "MBC2";
                case 3: return has_rtc ? "MBC3+RTC" : "MBC3";
                case 5: return has_rumble ? "MBC5+RBL" : "MBC5";
                default: break;
            }
        }
        switch (cart_type) {
            case 0x0B: case 0x0C: case 0x0D: return "MMM01";
            case 0x20: return "MBC6";
            case 0x22: return "MBC7";
            case 0xFC: return "Camera";
            case 0xFD: return "TAMA5";
            case 0xFE: return "HuC3";
            case 0xFF: return "HuC1";
            default:   return "Special";
        }
    }
};

// Direct ESP32 host client for the official bundled Lesserkuma FlashGBX firmware
// (/system/fw_cart_backup.bin) running on boot.bit.hs's PicoRV32 over the FPGA FIFO.
// Reuses Lesserkuma's Saleae-verified Game Bub Rev 4 DMG bus timings and power sequencing
// for safe physical GB/GBC ROM dumping and verified SRAM save synchronization.
class LkCartClient {
public:
    explicit LkCartClient(FpgaBus& fpga);
    ~LkCartClient();

    LkCartClient(const LkCartClient&)            = delete;
    LkCartClient& operator=(const LkCartClient&) = delete;

    // Uploads fw_cart_backup.bin to boot.bit.hs PicoRV32, verifies PING + 5V GB switch,
    // and powers on the DMG cartridge slot with full settle time and MBC reset.
    bool begin_dmg_session(const std::string& fw_path, std::string& out_err);

    // Puts cartridge pins into high-Z inputs, powers off the slot, halts PicoRV32,
    // and waits 60 ms for cartridge supply capacitor discharge.
    void end_session();

    // Reads 0x0100..0x014F twice to verify contact stability, checks Nintendo logo and
    // header checksum, and classifies mapper/ROM/SRAM geometry.
    bool read_dmg_header(GbCartHeaderInfo& out_hdr, std::string& out_err);

    // Computes full-ROM IEEE CRC32 (and optional RFC 1321 MD5 for RA) in memory (zero SD writes).
    bool compute_dmg_rom_crc32(const GbCartHeaderInfo& hdr,
                               uint32_t& out_rom_crc32,
                               std::string& out_err,
                               const std::function<void(uint8_t pct, bool bar_only)>& progress_cb = {},
                               std::string* out_rom_md5 = nullptr);

    // Dumps full ROM directly to dst_path while computing IEEE CRC32 (and optional MD5) in one pass.
    bool dump_dmg_rom(const GbCartHeaderInfo& hdr,
                      const std::string& dst_path,
                      uint32_t& out_rom_crc32,
                      std::string& out_err,
                      const std::function<void(uint8_t pct, bool bar_only)>& progress_cb = {},
                      std::string* out_rom_md5 = nullptr);

    // Reads cartridge battery SRAM to dst_path and returns IEEE CRC32 of raw SRAM bytes.
    bool read_dmg_sram(const GbCartHeaderInfo& hdr,
                       const std::string& dst_path,
                       uint32_t& out_sram_crc32,
                       std::string& out_err);

    // Re-verifies 5V switch + exact header CRC32 match, writes src_path SRAM bytes to the
    // cartridge bank-by-bank with per-bank retry, then performs a full read-back CRC32 check.
    bool write_and_verify_dmg_sram(const GbCartHeaderInfo& expected_hdr,
                                   const std::string& src_path,
                                   uint32_t expected_sram_crc32,
                                   std::string& out_err);

    // Computes IEEE CRC32 of the first sram_size bytes of a .sav file (normalizing MBC2 upper nibble).
    static bool compute_sram_file_crc32(const std::string& path,
                                        uint32_t sram_size,
                                        bool is_mbc2,
                                        uint32_t& out_crc32);

    // 3x debounced hardware check that PIN_CART_SWITCH is stably in GB/GBC (5V) position.
    static bool verify_gb_switch_stable();

private:
    static constexpr uint32_t REG_CPU_RESET_N   = 0x0400'0000u;
    static constexpr uint32_t REG_CPU_TRAP      = 0x0400'0004u;
    static constexpr uint32_t REG_TX_COUNT      = 0x0400'0100u;
    static constexpr uint32_t REG_TX_READ_LIMIT = 0x0400'0104u;
    static constexpr uint32_t REG_RX_COUNT      = 0x0400'0110u;
    static constexpr uint32_t REG_CART_EN       = 0x0400'0120u;
    static constexpr uint32_t MEM_BASE          = 0x0500'0000u;
    static constexpr uint32_t FIFO_BASE         = 0x0600'0000u;
    static constexpr uint32_t MAX_FW_BYTES      = 64u * 1024u;
    static constexpr uint32_t FIFO_CAP          = 4096u;
    static constexpr uint32_t FIFO_SPI_HZ       = 4'000'000u;

    FpgaBus& fpga_;
    uint8_t* dma_buf_{nullptr};
    bool     session_active_{false};
    bool     cart_powered_{false};
    int64_t  cart_power_on_us_{0};

    bool sync_cart_power(std::string* out_err = nullptr);
    bool fifo_write(const uint8_t* data, size_t len, uint32_t timeout_ms, std::string* out_err = nullptr);
    bool fifo_read(uint8_t* out, size_t len, uint32_t timeout_ms, std::string* out_err = nullptr);
    bool send_cmd_expect_ok(uint8_t cmd, uint32_t timeout_ms = 1000, std::string* out_err = nullptr);
    bool set_var(uint8_t size_bytes, uint32_t key, uint32_t val, std::string* out_err = nullptr);
    bool dmg_write_reg(uint32_t addr, uint8_t val, std::string* out_err = nullptr);
    bool dmg_read_bytes(uint32_t addr, uint8_t* out, size_t len, bool sram_cs_pulse, std::string* out_err = nullptr);
    bool dmg_write_sram_bytes(uint32_t addr, const uint8_t* data, size_t len, std::string* out_err = nullptr);
    bool dmg_enable_sram(const GbCartHeaderInfo& hdr, bool enable, std::string* out_err = nullptr);
    bool dmg_select_sram_bank(const GbCartHeaderInfo& hdr, uint8_t bank, std::string* out_err = nullptr);
    bool stream_dmg_rom(const GbCartHeaderInfo& hdr,
                        const std::string* dst_path,
                        uint32_t& out_rom_crc32,
                        std::string& out_err,
                        const std::function<void(uint8_t pct, bool bar_only)>& progress_cb,
                        std::string* out_rom_md5 = nullptr);
    void restore_default_mbc(const GbCartHeaderInfo& hdr);
};

} // namespace gamebub::hal
