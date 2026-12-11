// Standalone ARM7TDMI (ARMv4T) BIOS probe for GameBub gba.bit.hs (HandheldGba.scala)
// Runs from GBA BIOS BRAM (0x00000000) before real gba.bios.bin is loaded:
// 1) Copies 192-byte cartridge header to EWRAM 0x02000000 (FPGA 0x40040000)
// 2) Validates GBA header fixed byte (0x96) & complement checksum (0xBD)
// 3) Detects exact ROM size (1..32 MiB) via open-bus & mirror checks
// 4) Computes full-ROM IEEE 802.3 CRC32 (plus trimmed power-of-2 fallback CRC for padded flashcarts)
// 5) Reports live progress & results via EWRAM mailbox 0x020000C0..0x020000DF

#include <stdint.h>

#define EWRAM_HDR_ADDR   0x02000000u
#define EWRAM_MBOX_ADDR  0x020000C0u
#define IWRAM_TBL_ADDR   0x03000000u
#define CART_ROM_ADDR    0x08000000u

struct GbaCartMailbox {
    uint32_t magic;          // 0x5A5AA501 busy, 0x5A5AA5A5 done ok, 0xDEAD0001 invalid header
    uint32_t rom_size;       // Detected ROM size in bytes (1..32 MiB; 0 in header-only mode)
    uint32_t bytes_done;     // Progress in bytes (updated every 256 KiB)
    uint32_t crc32_primary;  // IEEE 802.3 CRC32 over [0 .. rom_size)
    uint32_t crc32_trimmed;  // Optional fallback CRC32 if upper region is all-0xFF/all-0x00
    uint32_t trimmed_size;   // Byte size of crc32_trimmed (0 if unused)
    uint32_t cmd;            // 0 = fast header+contact check only, 1 = full ROM CRC32 scan
};

__attribute__((used, noinline)) static void probe_main(void);

// Entry point MUST sit at offset 0x00000000 of .text
__attribute__((naked)) void _start(void) {
    asm volatile(
        "mov sp, #0x03000000\n"
        "add sp, sp, #0x7F00\n"
        "bl  probe_main\n"
        "1: b 1b\n"
    );
}

static inline int is_open_bus_at(uint32_t off) {
    volatile const uint16_t *p0 = (volatile const uint16_t *)(CART_ROM_ADDR + off);
    volatile const uint16_t *p1 = (volatile const uint16_t *)(CART_ROM_ADDR + off + 0x1000u);
    uint16_t exp0 = (uint16_t)((off >> 1) & 0xFFFFu);
    uint16_t exp1 = (uint16_t)(((off + 0x1000u) >> 1) & 0xFFFFu);
    for (uint32_t i = 0; i < 16u; ++i) {
        if (p0[i] != (uint16_t)(exp0 + i)) return 0;
        if (p1[i] != (uint16_t)(exp1 + i)) return 0;
    }
    return 1;
}

static inline int is_mirror_at(uint32_t off, const uint32_t *hdr_words) {
    volatile const uint32_t *p = (volatile const uint32_t *)(CART_ROM_ADDR + off);
    for (uint32_t i = 0; i < 48u; ++i) {
        if (p[i] != hdr_words[i]) return 0;
    }
    return 1;
}

__attribute__((used, noinline)) static void probe_main(void) {
    volatile uint32_t *hdr_w = (volatile uint32_t *)EWRAM_HDR_ADDR;
    volatile uint8_t  *hdr_b = (volatile uint8_t  *)EWRAM_HDR_ADDR;
    volatile struct GbaCartMailbox *mb = (volatile struct GbaCartMailbox *)EWRAM_MBOX_ADDR;
    volatile const uint32_t *rom0 = (volatile const uint32_t *)CART_ROM_ADDR;
    uint32_t *tbl = (uint32_t *)IWRAM_TBL_ADDR;

    const uint32_t cmd = mb->cmd;

    // 1. Copy 192-byte cartridge header to EWRAM 0x02000000 and verify contact stability via double-read
    uint32_t local_hdr[48];
    for (uint32_t i = 0; i < 48u; ++i) {
        uint32_t w = rom0[i];
        hdr_w[i] = w;
        local_hdr[i] = w;
    }
    uint32_t hdr_stable = 1u;
    for (uint32_t i = 0; i < 48u; ++i) {
        if (rom0[i] != local_hdr[i]) {
            hdr_stable = 0u;
            break;
        }
    }

    mb->rom_size      = 0;
    mb->bytes_done    = 0;
    mb->crc32_primary = 0;
    mb->crc32_trimmed = 0;
    mb->trimmed_size  = 0;

    // 2. Validate GBA fixed byte (0x96 at 0xB2) & header complement checksum (0xBD)
    uint8_t chk = 0;
    for (uint32_t i = 0xA0u; i <= 0xBCu; ++i) {
        chk = (uint8_t)(chk - hdr_b[i]);
    }
    chk = (uint8_t)(chk - 0x19u);
    if (!hdr_stable || hdr_b[0xB2u] != 0x96u || chk != hdr_b[0xBDu]) {
        mb->magic = 0xDEAD0001u;
        return;
    }

    // Fast header-only mode (cmd == 0): instant stock-speed direct boot after seating verification
    if (cmd == 0u) {
        mb->magic = 0x5A5AA5A5u;
        return;
    }

    // 3. Detect physical ROM size (1, 2, 4, 8, 16, or 32 MiB) via open-bus & mirror probes
    uint32_t rom_size = 0x02000000u; // Default 32 MiB
    for (uint32_t sz = 0x00100000u; sz < 0x02000000u; sz <<= 1) {
        if (is_open_bus_at(sz) || is_mirror_at(sz, local_hdr)) {
            rom_size = sz;
            break;
        }
    }

    mb->rom_size = rom_size;
    mb->magic    = 0x5A5AA501u;

    // 4. Build 256-entry IEEE 802.3 CRC32 table in 0-waitstate IWRAM
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        tbl[i] = c;
    }

    // 5. Hash [0 .. rom_size) in 256 KiB blocks, tracking power-of-2 checkpoints & all-FF/00 tails
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t bnd_crc[5];       // Checkpoints at 1, 2, 4, 8, 16 MiB
    uint32_t bnd_all_ff[5];    // 1 if every word after boundary is 0xFFFFFFFF
    uint32_t bnd_all_00[5];    // 1 if every word after boundary is 0x00000000
    uint32_t bnd_valid = 0;    // Number of checkpoints reached
    for (int i = 0; i < 5; ++i) {
        bnd_crc[i]    = 0;
        bnd_all_ff[i] = 1u;
        bnd_all_00[i] = 1u;
    }

    const uint32_t *cur = (const uint32_t *)CART_ROM_ADDR;
    uint32_t done = 0;
    const uint32_t kStep = 0x00040000u; // 256 KiB

    while (done < rom_size) {
        uint32_t blk_ff = 0xFFFFFFFFu;
        uint32_t blk_00 = 0x00000000u;
        const uint32_t *end = cur + (kStep >> 2);
        while (cur < end) {
            uint32_t w = *cur++;
            blk_ff &= w;
            blk_00 |= w;
            crc = (crc >> 8) ^ tbl[(crc ^ (w & 0xFFu)) & 0xFFu];
            crc = (crc >> 8) ^ tbl[(crc ^ ((w >> 8) & 0xFFu)) & 0xFFu];
            crc = (crc >> 8) ^ tbl[(crc ^ ((w >> 16) & 0xFFu)) & 0xFFu];
            crc = (crc >> 8) ^ tbl[(crc ^ (w >> 24)) & 0xFFu];
        }
        done += kStep;
        mb->bytes_done = done;

        // Update tail-padding flags for all already-passed power-of-2 checkpoints
        uint32_t is_ff = (blk_ff == 0xFFFFFFFFu) ? 1u : 0u;
        uint32_t is_00 = (blk_00 == 0x00000000u) ? 1u : 0u;
        for (uint32_t k = 0; k < bnd_valid; ++k) {
            bnd_all_ff[k] &= is_ff;
            bnd_all_00[k] &= is_00;
        }

        // Record checkpoint if we just hit 1, 2, 4, 8, or 16 MiB (strictly < rom_size)
        if (done < rom_size && bnd_valid < 5u) {
            uint32_t next_sz = 0x00100000u << bnd_valid;
            if (done == next_sz) {
                bnd_crc[bnd_valid] = ~crc;
                ++bnd_valid;
            }
        }
    }

    // If a smaller power-of-2 prefix has only 0xFF or 0x00 padding after it, expose as fallback CRC
    for (uint32_t k = 0; k < bnd_valid; ++k) {
        if (bnd_all_ff[k] || bnd_all_00[k]) {
            mb->crc32_trimmed = bnd_crc[k];
            mb->trimmed_size  = 0x00100000u << k;
            break;
        }
    }

    mb->crc32_primary = ~crc;
    mb->magic         = 0x5A5AA5A5u;
}
