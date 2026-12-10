// Standalone PicoRV32 cartridge probe, ROM dumper, and verified SRAM syncer
// for GameBub boot.bit.hs (HandheldBoot.scala).
// Hardware pinout & timing verified against gamebub/flashgbx-firmware (LK_Game_Bub.h / LK.c).

#include <stdint.h>

#define MMIO_BASE          0x02000000u
#define GPIO_CART_DIR      (*(volatile uint32_t *)(MMIO_BASE + 0x0300u))
#define GPIO_CART_DIR_SET  (*(volatile uint32_t *)(MMIO_BASE + 0x0304u))
#define GPIO_CART_DIR_CLR  (*(volatile uint32_t *)(MMIO_BASE + 0x0308u))
#define GPIO_CART_OUT      (*(volatile uint32_t *)(MMIO_BASE + 0x0310u))
#define GPIO_CART_OUT_SET  (*(volatile uint32_t *)(MMIO_BASE + 0x0314u))
#define GPIO_CART_OUT_CLR  (*(volatile uint32_t *)(MMIO_BASE + 0x0318u))
#define GPIO_CART_IN       (*(volatile uint32_t *)(MMIO_BASE + 0x0320u))
#define GPIO_CART_EN       (*(volatile uint32_t *)(MMIO_BASE + 0x0380u))
#define GPIO_CART_SWITCH   (*(volatile uint32_t *)(MMIO_BASE + 0x0384u))

#define PIN_CS             (1u << 24)
#define PIN_RD             (1u << 25)
#define PIN_WR             (1u << 26)
#define PIN_CLK            (1u << 27)
#define PIN_CS2            (1u << 28) // nRST on GB/GBC

#define CRC_TABLE_ADDR     0x00001C00u // 256 * 4 = 1024 bytes (0x1C00..0x1FFF)
#define CART_LOW_ADDR      0x00002000u // 2304 bytes (0x0000..0x08FF)
#define RESULT_ADDR        0x00003000u // Shared mailbox polled by ESP32 at 0x05003000
#define BANK_BUF_ADDR      0x00004000u // 16 KiB ROM/SRAM transfer buffer (0x4000..0x7FFF)

#define CMD_PROBE_CRC      0u
#define CMD_DUMP_ROM       1u
#define CMD_READ_SRAM      2u
#define CMD_WRITE_SRAM     3u

struct PicoCartResult {
    uint32_t magic;            // 0x5A5AA501 busy, 0x5A5AA5A5 ok, 0xDEAD0001 bad hdr, 0xDEAD0002 verify err, 0xDEAD0003 switch err
    uint32_t crc32;            // Full-ROM IEEE 802.3 CRC32 (cmd 0/1) or SRAM CRC32 (cmd 2/3)
    uint32_t rom_size;         // Total ROM bytes
    uint32_t banks_done;       // Progress: completed banks/chunks
    uint32_t banks_total;      // Total ROM banks (cmd 0/1) or SRAM chunks (cmd 2/3)
    uint32_t header_ok;        // 1 if valid header checksum
    uint32_t cart_type;        // Header 0x0147
    uint32_t cgb_flag;         // Header 0x0143
    // Extended command/transfer handshake (zero-initialized -> default CMD_PROBE_CRC)
    uint32_t cmd;              // Command ID (0..3)
    uint32_t xfer_ready;       // Pico -> ESP32: 1-based sequence # of chunk ready in BANK_BUF_ADDR
    uint32_t xfer_ack;         // ESP32 -> Pico: 1-based sequence # acknowledged / provided
    uint32_t xfer_len;         // Byte length of current chunk in BANK_BUF_ADDR
    uint32_t expected_hdr_crc; // For CMD_WRITE_SRAM: CRC32 of cart[0x0104..0x014F] verified before write
    uint32_t sram_size;        // Battery/cartridge SRAM byte size (512 for MBC2, 8K..128K, or 0)
};

static void delay_us(uint32_t us) {
    for (uint32_t i = 0; i < us; ++i) {
        asm volatile("nop; nop; nop");
    }
}

static void safe_cart_bus_off(void) {
    // Match FlashGBX LK.c lk_cart_power_off: quiet clock first, then tri-state level shifters
    GPIO_CART_OUT_CLR = PIN_CLK;
    delay_us(2000);
    GPIO_CART_EN  = 0;
    GPIO_CART_DIR = 0;
    delay_us(2000);
}

static inline uint8_t dmg_read_byte(uint16_t addr, uint32_t ctrl_base) {
    GPIO_CART_OUT = ctrl_base | (uint32_t)addr;
    GPIO_CART_OUT_CLR = PIN_RD;
    asm volatile("nop; nop; nop");
    uint8_t b = (uint8_t)((GPIO_CART_IN >> 16) & 0xFFu);
    GPIO_CART_OUT_SET = PIN_RD;
    return b;
}

static inline uint8_t dmg_read_sram_byte(uint16_t addr, uint32_t ctrl_base) {
    // Match FlashGBX LK.c lk_dmg_cart_read_sram (handles both SRAM and FRAM carts)
    GPIO_CART_OUT = ctrl_base | PIN_CLK | (uint32_t)addr;
    GPIO_CART_OUT_CLR = PIN_CS | PIN_RD | PIN_CLK;
    asm volatile("nop; nop; nop; nop; nop; nop; nop; nop");
    uint8_t b = (uint8_t)((GPIO_CART_IN >> 16) & 0xFFu);
    GPIO_CART_OUT_SET = PIN_CLK | PIN_RD | PIN_CS;
    asm volatile("nop; nop");
    GPIO_CART_OUT_CLR = PIN_CLK;
    return b;
}

static void dmg_write_reg(uint16_t addr, uint8_t val, uint32_t ctrl_base) {
    // Match FlashGBX LK.c lk_dmg_cart_write_byte (non-CS-pulse path) for MBC register writes
    GPIO_CART_OUT = ctrl_base | PIN_CLK;
    asm volatile("nop; nop; nop; nop");
    GPIO_CART_OUT = ctrl_base | PIN_CLK | ((uint32_t)val << 16) | (uint32_t)addr;
    GPIO_CART_DIR_SET = 0x07u; // A0..A15 + D0..D7 out
    asm volatile("nop; nop; nop");
    GPIO_CART_OUT_CLR = PIN_WR | PIN_CLK;
    asm volatile("nop; nop; nop; nop; nop; nop");
    GPIO_CART_OUT_SET = PIN_CLK | PIN_WR;
    asm volatile("nop; nop");
    GPIO_CART_OUT = ctrl_base;
    GPIO_CART_DIR_CLR = 0x04u; // D0..D7 back to input
}

static void dmg_write_sram_byte(uint16_t addr, uint8_t val, uint32_t ctrl_base) {
    // Match FlashGBX LK.c lk_dmg_cart_write_byte with CS + CLK pulse
    GPIO_CART_OUT = ctrl_base | PIN_CLK;
    asm volatile("nop; nop; nop; nop");
    GPIO_CART_OUT = ctrl_base | PIN_CLK | ((uint32_t)val << 16) | (uint32_t)addr;
    GPIO_CART_DIR_SET = 0x07u; // A0..A15 + D0..D7 out
    asm volatile("nop; nop; nop");
    GPIO_CART_OUT_CLR = PIN_CS | PIN_WR | PIN_CLK;
    asm volatile("nop; nop; nop; nop; nop; nop; nop; nop");
    GPIO_CART_OUT_SET = PIN_CLK | PIN_WR | PIN_CS;
    asm volatile("nop; nop");
    GPIO_CART_OUT = ctrl_base;
    GPIO_CART_DIR_CLR = 0x04u; // D0..D7 back to input
}

static uint32_t hash_range(uint32_t crc, const uint32_t *tbl, uint32_t start, uint32_t end, uint32_t ctrl_base) {
    for (uint32_t a = start; a < end; ++a) {
        uint8_t b = dmg_read_byte((uint16_t)a, ctrl_base);
        crc = (crc >> 8) ^ tbl[(crc ^ b) & 0xFFu];
    }
    return crc;
}

static uint32_t dump_range(uint32_t crc, const uint32_t *tbl, uint8_t *dst,
                           uint32_t start, uint32_t end, uint32_t ctrl_base) {
    for (uint32_t a = start; a < end; ++a) {
        uint8_t b = dmg_read_byte((uint16_t)a, ctrl_base);
        *dst++ = b;
        crc = (crc >> 8) ^ tbl[(crc ^ b) & 0xFFu];
    }
    return crc;
}

static uint32_t classify_mbc(uint8_t cart_type) {
    // 0 = ROM-only, 1 = MBC1, 2 = MBC2, 3 = MBC3/MBC30, 5 = MBC5/MBC7, 9 = generic 0x2000
    if (cart_type == 0x00u || cart_type == 0x08u || cart_type == 0x09u) return 0u;
    if (cart_type >= 0x01u && cart_type <= 0x03u) return 1u;
    if (cart_type == 0x05u || cart_type == 0x06u) return 2u;
    if (cart_type >= 0x0Fu && cart_type <= 0x13u) return 3u;
    if ((cart_type >= 0x19u && cart_type <= 0x1Eu) || cart_type == 0x22u) return 5u;
    return 9u;
}

static uint32_t compute_sram_size(uint32_t mbc, uint8_t cart_type, uint8_t ram_code) {
    if (mbc == 2u) return 512u;
    // Check if cart_type actually includes RAM
    uint32_t has_ram = 0u;
    if (cart_type == 0x02u || cart_type == 0x03u ||
        cart_type == 0x08u || cart_type == 0x09u ||
        cart_type == 0x10u || cart_type == 0x12u || cart_type == 0x13u ||
        cart_type == 0x1Au || cart_type == 0x1Bu ||
        cart_type == 0x1Du || cart_type == 0x1Eu) {
        has_ram = 1u;
    }
    if (!has_ram) return 0u;
    switch (ram_code) {
        case 2u: return 8192u;
        case 3u: return 32768u;
        case 4u: return 131072u;
        case 5u: return 65536u;
        default: return 0u;
    }
}

static void restore_default_mbc(uint32_t mbc, uint32_t ctrl_base) {
    if (mbc == 1u) {
        dmg_write_reg(0x0000u, 0x00u, ctrl_base);
        dmg_write_reg(0x6000u, 0x00u, ctrl_base);
        dmg_write_reg(0x4000u, 0x00u, ctrl_base);
        dmg_write_reg(0x2000u, 0x01u, ctrl_base);
    } else if (mbc == 2u) {
        dmg_write_reg(0x0000u, 0x00u, ctrl_base);
        dmg_write_reg(0x2100u, 0x01u, ctrl_base);
    } else if (mbc == 5u) {
        dmg_write_reg(0x0000u, 0x00u, ctrl_base);
        dmg_write_reg(0x4000u, 0x00u, ctrl_base);
        dmg_write_reg(0x3000u, 0x00u, ctrl_base);
        dmg_write_reg(0x2000u, 0x01u, ctrl_base);
    } else if (mbc != 0u) {
        dmg_write_reg(0x0000u, 0x00u, ctrl_base);
        dmg_write_reg(0x4000u, 0x00u, ctrl_base);
        dmg_write_reg(0x2000u, 0x01u, ctrl_base);
    }
}

void main(void) {
    volatile struct PicoCartResult *res = (volatile struct PicoCartResult *)RESULT_ADDR;
    uint32_t *tbl      = (uint32_t *)CRC_TABLE_ADDR;
    uint8_t  *cart_low = (uint8_t *)CART_LOW_ADDR;
    uint8_t  *bank_buf = (uint8_t *)BANK_BUF_ADDR;

    const uint32_t cmd              = res->cmd;
    const uint32_t expected_hdr_crc = res->expected_hdr_crc;

    res->magic       = 0x5A5AA501u;
    res->crc32       = 0;
    res->rom_size    = 0;
    res->banks_done  = 0;
    res->banks_total = 0;
    res->header_ok   = 0;
    res->cart_type   = 0;
    res->cgb_flag    = 0;
    res->xfer_ready  = 0;
    res->xfer_ack    = 0;
    res->xfer_len    = 0;
    res->sram_size   = 0;

    // Build 256-entry IEEE 802.3 CRC32 table in BRAM
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        tbl[i] = c;
    }

    // Hardware safety interlock: NEVER enable GB/GBC 5V bus drivers unless mechanical switch reports GB/GBC seated
    if ((GPIO_CART_SWITCH & 1u) == 0u) {
        GPIO_CART_EN  = 0;
        GPIO_CART_DIR = 0;
        res->header_ok = 0;
        res->magic     = 0xDEAD0003u;
        return;
    }

    // Power-on level-shifter & control pin sequencing (matching FlashGBX LK_Game_Bub.h)
    GPIO_CART_DIR = 0x1Fu; // A0..A7, A8..A15, D0..D7, ctrl, nRST output
    GPIO_CART_OUT = PIN_WR; // WR=H, RD=L, CS=L, CS2=L, CLK=L
    delay_us(10);
    GPIO_CART_EN = 1;
    GPIO_CART_OUT_SET = PIN_CS2 | PIN_CS; // nRST=H, nCS=H
    delay_us(200);
    GPIO_CART_OUT_SET = PIN_RD;           // nRD=H
    GPIO_CART_OUT_CLR = PIN_CLK;          // PHI=L
    delay_us(60000);                      // 60 ms settle for mask ROM / flash carts

    // Re-check mechanical switch after settle
    if ((GPIO_CART_SWITCH & 1u) == 0u) {
        safe_cart_bus_off();
        res->header_ok = 0;
        res->magic     = 0xDEAD0003u;
        return;
    }

    // Switch to DMG read mode: A0..A15 out, D0..D7 in, idle ctrl = nCS|nRD|nWR|nRST HIGH
    const uint32_t ctrl_base = PIN_CS | PIN_RD | PIN_WR | PIN_CS2;
    GPIO_CART_OUT = ctrl_base;
    GPIO_CART_DIR_CLR = 0x04u; // D0..D7 input
    GPIO_CART_DIR_SET = 0x03u; // A0..A15 output

    // 1. Read Bank 0 low (0x0000..0x08FF = 2304 bytes) for header + metadata
    for (uint32_t a = 0; a < 0x0900u; ++a) {
        cart_low[a] = dmg_read_byte((uint16_t)a, ctrl_base);
    }

    // Re-read header (0x0104..0x014F) a second time to detect dirty/intermittent cart contacts
    uint32_t hdr_stable = 1u;
    for (uint32_t a = 0x0104u; a <= 0x014Fu; ++a) {
        if (dmg_read_byte((uint16_t)a, ctrl_base) != cart_low[a]) {
            hdr_stable = 0u;
            break;
        }
    }

    // Validate GB/GBC header complement checksum at 0x014D + non-constant logo region
    uint8_t chk = 0;
    for (uint32_t i = 0x0134u; i <= 0x014Cu; ++i) {
        chk = (uint8_t)(chk - cart_low[i] - 1u);
    }
    uint8_t logo_diff = 0;
    for (uint32_t i = 0x0105u; i < 0x0134u; ++i) {
        logo_diff |= (uint8_t)(cart_low[i] ^ cart_low[0x0104u]);
    }

    uint8_t rom_code  = cart_low[0x0148u];
    uint8_t cart_type = cart_low[0x0147u];
    uint8_t ram_code  = cart_low[0x0149u];
    uint8_t cgb_flag  = cart_low[0x0143u];

    uint32_t banks = 0;
    if (rom_code <= 8u) {
        banks = 2u << rom_code; // 32 KiB .. 8 MiB
    } else if (rom_code == 0x52u) {
        banks = 72u;
    } else if (rom_code == 0x53u) {
        banks = 80u;
    } else if (rom_code == 0x54u) {
        banks = 96u;
    }

    if (!hdr_stable || chk != cart_low[0x014Du] || logo_diff == 0 || banks < 2u || banks > 512u) {
        safe_cart_bus_off();
        res->header_ok = 0;
        res->magic     = 0xDEAD0001u;
        return;
    }

    const uint32_t mbc       = classify_mbc(cart_type);
    const uint32_t sram_size = compute_sram_size(mbc, cart_type, ram_code);

    res->header_ok   = 1;
    res->cart_type   = cart_type;
    res->cgb_flag    = cgb_flag;
    res->rom_size    = banks * 16384u;
    res->sram_size   = sram_size;

    // Keep cartridge SRAM strictly write-protected until an SRAM command explicitly enables it
    if (mbc != 0u && mbc != 2u) {
        dmg_write_reg(0x0000u, 0x00u, ctrl_base);
    }

    if (cmd == CMD_PROBE_CRC) {
        res->banks_total = banks;
        uint32_t crc = 0xFFFFFFFFu;
        for (uint32_t a = 0; a < 0x0900u; ++a) {
            crc = (crc >> 8) ^ tbl[(crc ^ cart_low[a]) & 0xFFu];
        }
        crc = hash_range(crc, tbl, 0x0900u, 0x4000u, ctrl_base);
        res->banks_done = 1u;

        for (uint32_t b = 1u; b < banks; ++b) {
            if ((GPIO_CART_SWITCH & 1u) == 0u) {
                safe_cart_bus_off();
                res->header_ok = 0;
                res->magic     = 0xDEAD0003u;
                return;
            }
            if (mbc == 0u) {
                crc = hash_range(crc, tbl, 0x4000u, 0x8000u, ctrl_base);
            } else if (mbc == 1u) {
                if ((b & 0x1Fu) == 0u) {
                    dmg_write_reg(0x6000u, 0x01u, ctrl_base);
                    dmg_write_reg(0x4000u, (uint8_t)((b >> 5) & 0x03u), ctrl_base);
                    crc = hash_range(crc, tbl, 0x0000u, 0x4000u, ctrl_base);
                    dmg_write_reg(0x6000u, 0x00u, ctrl_base);
                } else {
                    dmg_write_reg(0x6000u, 0x00u, ctrl_base);
                    dmg_write_reg(0x4000u, (uint8_t)((b >> 5) & 0x03u), ctrl_base);
                    dmg_write_reg(0x2000u, (uint8_t)(b & 0x1Fu), ctrl_base);
                    crc = hash_range(crc, tbl, 0x4000u, 0x8000u, ctrl_base);
                }
            } else if (mbc == 2u) {
                dmg_write_reg(0x2100u, (uint8_t)(b & 0x0Fu), ctrl_base);
                crc = hash_range(crc, tbl, 0x4000u, 0x8000u, ctrl_base);
            } else if (mbc == 3u) {
                dmg_write_reg(0x2000u, (uint8_t)(b & 0xFFu), ctrl_base);
                crc = hash_range(crc, tbl, 0x4000u, 0x8000u, ctrl_base);
            } else if (mbc == 5u) {
                dmg_write_reg(0x2000u, (uint8_t)(b & 0xFFu), ctrl_base);
                dmg_write_reg(0x3000u, (uint8_t)((b >> 8) & 0x01u), ctrl_base);
                crc = hash_range(crc, tbl, 0x4000u, 0x8000u, ctrl_base);
            } else {
                dmg_write_reg(0x2000u, (uint8_t)(b & 0xFFu), ctrl_base);
                crc = hash_range(crc, tbl, 0x4000u, 0x8000u, ctrl_base);
            }
            res->banks_done = b + 1u;
        }

        restore_default_mbc(mbc, ctrl_base);
        safe_cart_bus_off();
        res->crc32 = ~crc;
        res->magic = 0x5A5AA5A5u;
        return;
    }

    if (cmd == CMD_DUMP_ROM) {
        res->banks_total = banks;
        uint32_t crc = 0xFFFFFFFFu;

        // Bank 0: copy already-read 0x0000..0x08FF then read 0x0900..0x3FFF
        for (uint32_t a = 0; a < 0x0900u; ++a) {
            uint8_t v = cart_low[a];
            bank_buf[a] = v;
            crc = (crc >> 8) ^ tbl[(crc ^ v) & 0xFFu];
        }
        crc = dump_range(crc, tbl, bank_buf + 0x0900u, 0x0900u, 0x4000u, ctrl_base);
        res->xfer_len   = 16384u;
        res->banks_done = 1u;
        res->xfer_ready = 1u;
        while (res->xfer_ack != 1u) {
            asm volatile("nop");
        }

        // Banks 1 .. banks-1
        for (uint32_t b = 1u; b < banks; ++b) {
            if ((GPIO_CART_SWITCH & 1u) == 0u) {
                safe_cart_bus_off();
                res->magic = 0xDEAD0003u;
                return;
            }
            if (mbc == 0u) {
                crc = dump_range(crc, tbl, bank_buf, 0x4000u, 0x8000u, ctrl_base);
            } else if (mbc == 1u) {
                if ((b & 0x1Fu) == 0u) {
                    dmg_write_reg(0x6000u, 0x01u, ctrl_base);
                    dmg_write_reg(0x4000u, (uint8_t)((b >> 5) & 0x03u), ctrl_base);
                    crc = dump_range(crc, tbl, bank_buf, 0x0000u, 0x4000u, ctrl_base);
                    dmg_write_reg(0x6000u, 0x00u, ctrl_base);
                } else {
                    dmg_write_reg(0x6000u, 0x00u, ctrl_base);
                    dmg_write_reg(0x4000u, (uint8_t)((b >> 5) & 0x03u), ctrl_base);
                    dmg_write_reg(0x2000u, (uint8_t)(b & 0x1Fu), ctrl_base);
                    crc = dump_range(crc, tbl, bank_buf, 0x4000u, 0x8000u, ctrl_base);
                }
            } else if (mbc == 2u) {
                dmg_write_reg(0x2100u, (uint8_t)(b & 0x0Fu), ctrl_base);
                crc = dump_range(crc, tbl, bank_buf, 0x4000u, 0x8000u, ctrl_base);
            } else if (mbc == 3u) {
                dmg_write_reg(0x2000u, (uint8_t)(b & 0xFFu), ctrl_base);
                crc = dump_range(crc, tbl, bank_buf, 0x4000u, 0x8000u, ctrl_base);
            } else if (mbc == 5u) {
                dmg_write_reg(0x2000u, (uint8_t)(b & 0xFFu), ctrl_base);
                dmg_write_reg(0x3000u, (uint8_t)((b >> 8) & 0x01u), ctrl_base);
                crc = dump_range(crc, tbl, bank_buf, 0x4000u, 0x8000u, ctrl_base);
            } else {
                dmg_write_reg(0x2000u, (uint8_t)(b & 0xFFu), ctrl_base);
                crc = dump_range(crc, tbl, bank_buf, 0x4000u, 0x8000u, ctrl_base);
            }
            const uint32_t seq = b + 1u;
            res->xfer_len   = 16384u;
            res->banks_done = seq;
            res->xfer_ready = seq;
            while (res->xfer_ack != seq) {
                asm volatile("nop");
            }
        }

        restore_default_mbc(mbc, ctrl_base);
        safe_cart_bus_off();
        res->crc32 = ~crc;
        res->magic = 0x5A5AA5A5u;
        return;
    }

    if (cmd == CMD_READ_SRAM || cmd == CMD_WRITE_SRAM) {
        if (sram_size == 0u) {
            restore_default_mbc(mbc, ctrl_base);
            safe_cart_bus_off();
            res->magic = 0x5A5AA5A5u;
            return;
        }

        // Before touching physical cart SRAM on write, verify the exact same cart is seated!
        if (cmd == CMD_WRITE_SRAM) {
            uint32_t hcrc = 0xFFFFFFFFu;
            for (uint32_t a = 0x0104u; a <= 0x014Fu; ++a) {
                hcrc = (hcrc >> 8) ^ tbl[(hcrc ^ cart_low[a]) & 0xFFu];
            }
            if ((~hcrc) != expected_hdr_crc || (GPIO_CART_SWITCH & 1u) == 0u) {
                restore_default_mbc(mbc, ctrl_base);
                safe_cart_bus_off();
                res->magic = 0xDEAD0002u;
                return;
            }
        }

        const uint32_t chunk_len  = (mbc == 2u) ? 512u : 8192u;
        const uint32_t num_chunks = (mbc == 2u) ? 1u : (sram_size / 8192u);
        res->banks_total = num_chunks;

        // Enable SRAM access on the cartridge MBC
        if (mbc == 1u) {
            dmg_write_reg(0x6000u, 0x01u, ctrl_base);
            dmg_write_reg(0x0000u, 0x0Au, ctrl_base);
        } else if (mbc == 2u) {
            dmg_write_reg(0x0000u, 0x0Au, ctrl_base);
        } else if (mbc == 3u || mbc == 5u) {
            dmg_write_reg(0x0000u, 0x0Au, ctrl_base);
        }
        delay_us(100);

        uint32_t crc = 0xFFFFFFFFu;
        uint32_t verify_ok = 1u;

        for (uint32_t rb = 0; rb < num_chunks; ++rb) {
            if ((GPIO_CART_SWITCH & 1u) == 0u) {
                verify_ok = 0u;
                break;
            }
            if (mbc == 1u || mbc == 3u || mbc == 5u) {
                dmg_write_reg(0x4000u, (uint8_t)rb, ctrl_base);
                delay_us(20);
            }
            const uint32_t seq = rb + 1u;

            if (cmd == CMD_READ_SRAM) {
                for (uint32_t i = 0; i < chunk_len; ++i) {
                    uint8_t b = dmg_read_sram_byte((uint16_t)(0xA000u + i), ctrl_base);
                    if (mbc == 2u) b = (uint8_t)((b & 0x0Fu) | 0xF0u);
                    bank_buf[i] = b;
                    crc = (crc >> 8) ^ tbl[(crc ^ b) & 0xFFu];
                }
                res->xfer_len   = chunk_len;
                res->banks_done = seq;
                res->xfer_ready = seq;
                while (res->xfer_ack != seq) {
                    asm volatile("nop");
                }
            } else {
                // Request ESP32 to load SRAM bank `rb` into BANK_BUF_ADDR
                res->xfer_len   = chunk_len;
                res->xfer_ready = seq;
                while (res->xfer_ack != seq) {
                    asm volatile("nop");
                }
                // Re-check mechanical switch after ESP32 handoff before writing
                if ((GPIO_CART_SWITCH & 1u) == 0u) {
                    verify_ok = 0u;
                    break;
                }
                // Write and verify every byte (with up to 3 retries per byte)
                for (uint32_t i = 0; i < chunk_len; ++i) {
                    const uint16_t addr = (uint16_t)(0xA000u + i);
                    const uint8_t  want = (mbc == 2u) ? (uint8_t)(bank_buf[i] & 0x0Fu) : bank_buf[i];
                    uint32_t ok_byte = 0u;
                    for (uint32_t tries = 0; tries < 3u; ++tries) {
                        dmg_write_sram_byte(addr, want, ctrl_base);
                        uint8_t got = dmg_read_sram_byte(addr, ctrl_base);
                        if (mbc == 2u) got &= 0x0Fu;
                        if (got == want) {
                            ok_byte = 1u;
                            break;
                        }
                    }
                    if (!ok_byte) {
                        verify_ok = 0u;
                        break;
                    }
                    const uint8_t norm = (mbc == 2u) ? (uint8_t)(want | 0xF0u) : want;
                    crc = (crc >> 8) ^ tbl[(crc ^ norm) & 0xFFu];
                }
                res->banks_done = seq;
                if (!verify_ok) break;
            }
        }

        restore_default_mbc(mbc, ctrl_base);
        delay_us(100);
        safe_cart_bus_off();
        res->crc32 = ~crc;
        res->magic = verify_ok ? 0x5A5AA5A5u : 0xDEAD0002u;
        return;
    }

    restore_default_mbc(mbc, ctrl_base);
    safe_cart_bus_off();
    res->magic = 0xDEAD0001u;
}
