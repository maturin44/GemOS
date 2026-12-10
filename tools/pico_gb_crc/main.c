// Standalone PicoRV32 probe for GameBub boot.bit.hs (HandheldBoot.scala)
// Reads a physical GB/GBC cartridge's 0x0000..0x08FF region (for header + VBlank hook)
// and computes the full-ROM IEEE 802.3 CRC32 across all MBC ROM banks.
// Hardware pinout & timing verified against gamebub/flashgbx-firmware (LK_Game_Bub.h).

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

#define PIN_CS             (1u << 24)
#define PIN_RD             (1u << 25)
#define PIN_WR             (1u << 26)
#define PIN_CLK            (1u << 27)
#define PIN_CS2            (1u << 28) // nRST on GB/GBC

#define CRC_TABLE_ADDR     0x00001000u // 256 * 4 = 1024 bytes
#define CART_LOW_ADDR      0x00002000u // 2304 bytes (0x0000..0x08FF)
#define RESULT_ADDR        0x00003000u // Shared mailbox polled by ESP32 at 0x05003000

struct PicoCartResult {
    uint32_t magic;       // 0x5A5AA501 busy, 0x5A5AA5A5 ok, 0xDEAD0001 invalid header
    uint32_t crc32;       // Full-ROM IEEE 802.3 CRC32
    uint32_t rom_size;    // Total ROM bytes
    uint32_t banks_done;  // Progress: completed 16 KiB banks
    uint32_t banks_total; // Total 16 KiB banks
    uint32_t header_ok;   // 1 if valid header checksum
    uint32_t cart_type;   // Header 0x0147
    uint32_t cgb_flag;    // Header 0x0143
};

static void delay_us(uint32_t us) {
    for (uint32_t i = 0; i < us; ++i) {
        asm volatile("nop; nop; nop");
    }
}

static inline uint8_t dmg_read_byte(uint16_t addr, uint32_t ctrl_base) {
    GPIO_CART_OUT = ctrl_base | (uint32_t)addr;
    GPIO_CART_OUT_CLR = PIN_RD;
    asm volatile("nop; nop; nop");
    uint8_t b = (uint8_t)((GPIO_CART_IN >> 16) & 0xFFu);
    GPIO_CART_OUT_SET = PIN_RD;
    return b;
}

static void dmg_write_reg(uint16_t addr, uint8_t val, uint32_t ctrl_base) {
    GPIO_CART_OUT = ctrl_base | ((uint32_t)val << 16) | (uint32_t)addr;
    GPIO_CART_DIR_SET = 0x07u; // A0..A15 + D0..D7 out
    asm volatile("nop; nop");
    GPIO_CART_OUT_CLR = PIN_WR;
    asm volatile("nop; nop; nop");
    GPIO_CART_OUT_SET = PIN_WR;
    GPIO_CART_OUT_SET = PIN_CLK;
    asm volatile("nop; nop");
    GPIO_CART_OUT_CLR = PIN_CLK;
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

void main(void) {
    volatile struct PicoCartResult *res = (volatile struct PicoCartResult *)RESULT_ADDR;
    uint32_t *tbl      = (uint32_t *)CRC_TABLE_ADDR;
    uint8_t  *cart_low = (uint8_t *)CART_LOW_ADDR;

    res->magic       = 0x5A5AA501u;
    res->crc32       = 0;
    res->rom_size    = 0;
    res->banks_done  = 0;
    res->banks_total = 0;
    res->header_ok   = 0;
    res->cart_type   = 0;
    res->cgb_flag    = 0;

    // Build 256-entry IEEE 802.3 CRC32 table in BRAM
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        tbl[i] = c;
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

    // Switch to DMG read mode: A0..A15 out, D0..D7 in, idle ctrl = nCS|nRD|nWR|nRST HIGH
    const uint32_t ctrl_base = PIN_CS | PIN_RD | PIN_WR | PIN_CS2;
    GPIO_CART_OUT = ctrl_base;
    GPIO_CART_DIR_CLR = 0x04u; // D0..D7 input
    GPIO_CART_DIR_SET = 0x03u; // A0..A15 output

    // 1. Read Bank 0 low (0x0000..0x08FF = 2304 bytes) for header + VBlank shadow hook
    for (uint32_t a = 0; a < 0x0900u; ++a) {
        cart_low[a] = dmg_read_byte((uint16_t)a, ctrl_base);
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

    if (chk != cart_low[0x014Du] || logo_diff == 0 || banks < 2u || banks > 512u) {
        GPIO_CART_EN  = 0;
        GPIO_CART_DIR = 0;
        res->header_ok = 0;
        res->magic     = 0xDEAD0001u;
        return;
    }

    res->header_ok   = 1;
    res->cart_type   = cart_type;
    res->cgb_flag    = cgb_flag;
    res->banks_total = banks;
    res->rom_size    = banks * 16384u;

    // Classify MBC family
    // 0 = ROM-only, 1 = MBC1, 2 = MBC2, 3 = MBC3/MBC30, 5 = MBC5/MBC7, 9 = generic 0x2000
    uint32_t mbc = 9u;
    if (cart_type == 0x00u || cart_type == 0x08u || cart_type == 0x09u) {
        mbc = 0u;
    } else if (cart_type >= 0x01u && cart_type <= 0x03u) {
        mbc = 1u;
    } else if (cart_type == 0x05u || cart_type == 0x06u) {
        mbc = 2u;
    } else if (cart_type >= 0x0Fu && cart_type <= 0x13u) {
        mbc = 3u;
    } else if ((cart_type >= 0x19u && cart_type <= 0x1Eu) || cart_type == 0x22u) {
        mbc = 5u;
    }

    // Keep cartridge SRAM strictly write-protected (RAM disable = 0x00)
    if (mbc != 0u && mbc != 2u) {
        dmg_write_reg(0x0000u, 0x00u, ctrl_base);
    }

    // 2. Hash Bank 0 (first 0x0900 bytes from BRAM + remaining 0x0900..0x3FFF from cart)
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t a = 0; a < 0x0900u; ++a) {
        crc = (crc >> 8) ^ tbl[(crc ^ cart_low[a]) & 0xFFu];
    }
    crc = hash_range(crc, tbl, 0x0900u, 0x4000u, ctrl_base);
    res->banks_done = 1u;

    // 3. Hash ROM banks 1 .. banks-1
    for (uint32_t b = 1u; b < banks; ++b) {
        if (mbc == 0u) {
            // ROM-only (32 KiB, 2 banks)
            crc = hash_range(crc, tbl, 0x4000u, 0x8000u, ctrl_base);
        } else if (mbc == 1u) {
            if ((b & 0x1Fu) == 0u) {
                // MBC1 banks 0x20, 0x40, 0x60 are only readable via 0x0000..0x3FFF in mode 1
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

    // Restore default bank 1 and safely disable level shifters
    if (mbc == 1u) {
        dmg_write_reg(0x6000u, 0x00u, ctrl_base);
        dmg_write_reg(0x4000u, 0x00u, ctrl_base);
        dmg_write_reg(0x2000u, 0x01u, ctrl_base);
    } else if (mbc == 2u) {
        dmg_write_reg(0x2100u, 0x01u, ctrl_base);
    } else if (mbc == 5u) {
        dmg_write_reg(0x3000u, 0x00u, ctrl_base);
        dmg_write_reg(0x2000u, 0x01u, ctrl_base);
    } else if (mbc != 0u) {
        dmg_write_reg(0x2000u, 0x01u, ctrl_base);
    }

    GPIO_CART_EN  = 0;
    GPIO_CART_DIR = 0;

    res->crc32 = ~crc;
    res->magic = 0x5A5AA5A5u;
}
