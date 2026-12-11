// Read-only PicoRV32 GB/GBC cartridge seating & header verifier
// for GameBub boot.bit.hs (HandheldBoot.scala).
// Hardware pinout & power-on sequencing verified against gamebub/flashgbx-firmware (LK_Game_Bub.h / LK.c).
// Strictly read-only: NEVER writes to MBC registers, NEVER enables cartridge SRAM, NEVER dumps ROM.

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

#define CART_HDR_ADDR      0x00002000u // 80 bytes copied from cartridge 0x0100..0x014F
#define RESULT_ADDR        0x00003000u // Shared mailbox polled by ESP32 at 0x05003000

struct PicoCartResult {
    uint32_t magic;      // 0x5A5AA501 busy, 0x5A5AA5A5 ok, 0xDEAD0001 bad hdr/contacts, 0xDEAD0003 switch err
    uint32_t header_ok;  // 1 if double-read header matched and checksum passed
    uint32_t rom_size;   // Declared ROM size in bytes from 0x0148
    uint32_t cart_type;  // Header 0x0147
    uint32_t cgb_flag;   // Header 0x0143
    uint32_t mask_rev;   // Header 0x014C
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

void main(void) {
    volatile struct PicoCartResult *res = (volatile struct PicoCartResult *)RESULT_ADDR;
    uint8_t *hdr = (uint8_t *)CART_HDR_ADDR;

    res->magic     = 0x5A5AA501u;
    res->header_ok = 0;
    res->rom_size  = 0;
    res->cart_type = 0;
    res->cgb_flag  = 0;
    res->mask_rev  = 0;

    // Hardware safety interlock: NEVER enable GB/GBC 5V bus drivers unless mechanical switch reports GB/GBC seated
    if ((GPIO_CART_SWITCH & 1u) == 0u) {
        GPIO_CART_EN  = 0;
        GPIO_CART_DIR = 0;
        res->magic    = 0xDEAD0003u;
        return;
    }

    // Power-on level-shifter & control pin sequencing (matching FlashGBX LK_Game_Bub.h)
    GPIO_CART_DIR = 0x1Fu;  // A0..A7, A8..A15, D0..D7, ctrl, nRST output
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
        res->magic = 0xDEAD0003u;
        return;
    }

    // Read-only DMG mode: A0..A15 out, D0..D7 in, idle ctrl = nCS|nRD|nWR|nRST HIGH
    const uint32_t ctrl_base = PIN_CS | PIN_RD | PIN_WR | PIN_CS2;
    GPIO_CART_OUT = ctrl_base;
    GPIO_CART_DIR_CLR = 0x04u; // D0..D7 input
    GPIO_CART_DIR_SET = 0x03u; // A0..A15 output

    // Read 0x0100..0x014F (80 bytes)
    for (uint32_t i = 0; i < 0x50u; ++i) {
        hdr[i] = dmg_read_byte((uint16_t)(0x0100u + i), ctrl_base);
    }

    // Re-read 0x0104..0x014F a second time byte-for-byte to catch dirty/intermittent cart contacts
    uint32_t hdr_stable = 1u;
    for (uint32_t i = 0x04u; i < 0x50u; ++i) {
        if (dmg_read_byte((uint16_t)(0x0100u + i), ctrl_base) != hdr[i]) {
            hdr_stable = 0u;
            break;
        }
    }

    // Immediately tri-state bus now that read-only header capture is complete
    safe_cart_bus_off();

    // Validate GB/GBC header complement checksum at 0x014D + non-constant Nintendo logo (0x0104..0x0133)
    uint8_t chk = 0;
    for (uint32_t i = 0x34u; i <= 0x4Cu; ++i) {
        chk = (uint8_t)(chk - hdr[i] - 1u);
    }
    uint8_t logo_diff = 0;
    for (uint32_t i = 0x05u; i < 0x34u; ++i) {
        logo_diff |= (uint8_t)(hdr[i] ^ hdr[0x04u]);
    }

    const uint8_t rom_code  = hdr[0x48u];
    const uint8_t cart_type = hdr[0x47u];
    const uint8_t cgb_flag  = hdr[0x43u];
    const uint8_t mask_rev  = hdr[0x4Cu];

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

    if (!hdr_stable || chk != hdr[0x4Du] || logo_diff == 0 || banks < 2u || banks > 512u) {
        res->header_ok = 0;
        res->magic     = 0xDEAD0001u;
        return;
    }

    res->header_ok = 1;
    res->rom_size  = banks * 16384u;
    res->cart_type = cart_type;
    res->cgb_flag  = cgb_flag;
    res->mask_rev  = mask_rev;
    res->magic     = 0x5A5AA5A5u;
}
