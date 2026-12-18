// Standalone ARM7TDMI (ARMv4T) BIOS probe for GameBub gba.bit.hs (HandheldGba.scala)
// Runs from GBA BIOS BRAM (0x00000000) before real gba.bios.bin is loaded:
// 1) Copies 192-byte cartridge header to EWRAM 0x02000000 (FPGA 0x40040000)
// 2) Validates GBA header fixed byte (0x96) & complement checksum (0xBD)
// 3) Detects exact ROM size (1..32 MiB) via open-bus & mirror checks
// 4) Computes full-ROM IEEE 802.3 CRC32 (cmd=1) and/or RFC 1321 MD5 (cmd=1,2)
//    plus trimmed power-of-2 fallback CRC32 & MD5 for padded flashcarts
// 5) Reports live progress & results via EWRAM mailbox 0x020000C0..0x020000FB

#include <stdint.h>

#define EWRAM_HDR_ADDR   0x02000000u
#define EWRAM_MBOX_ADDR  0x020000C0u
#define IWRAM_TBL_ADDR   0x03000000u
#define CART_ROM_ADDR    0x08000000u

struct GbaCartMailbox {
    uint32_t magic;          // 0x5A5AA501 busy, 0x5A5AA5A5 done ok, 0xDEAD0001 invalid header
    uint32_t rom_size;       // Detected ROM size in bytes (1..32 MiB; 0 in header-only mode)
    uint32_t bytes_done;     // Progress in bytes (updated every 256 KiB)
    uint32_t crc32_primary;  // IEEE 802.3 CRC32 over [0 .. rom_size) (cmd == 1)
    uint32_t crc32_trimmed;  // Optional fallback CRC32 if upper region is all-0xFF/all-0x00
    uint32_t trimmed_size;   // Byte size of trimmed fallback (0 if unused)
    uint32_t cmd;            // 0 = fast header+contact check, 1 = CRC32+MD5, 2 = fast MD5-only
    uint32_t md5_primary[4]; // Little-endian MD5 digest words over [0 .. rom_size) (cmd == 1 or 2)
    uint32_t md5_trimmed[4]; // Optional fallback MD5 over [0 .. trimmed_size) if padded flashcart
};

#ifndef GBA_PROBE_HOST_TEST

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

#endif // !GBA_PROBE_HOST_TEST

static inline uint32_t rotl32(uint32_t x, uint32_t s) {
    return (x << s) | (x >> (32u - s));
}

#define MD5_F(x, y, z) (((x) & (y)) | (~(x) & (z)))
#define MD5_G(x, y, z) (((x) & (z)) | ((y) & ~(z)))
#define MD5_H(x, y, z) ((x) ^ (y) ^ (z))
#define MD5_I(x, y, z) ((y) ^ ((x) | ~(z)))

#define MD5_STEP(fn, a, b, c, d, m, k, s) do { \
    (a) += fn((b), (c), (d)) + (m) + (k); \
    (a)  = (b) + rotl32((a), (s)); \
} while (0)

// Pure-.text unrolled RFC 1321 MD5 block compression (zero .rodata relocations!)
__attribute__((noinline))
static void md5_compress(uint32_t st[4], const uint32_t m[16]) {
    uint32_t a = st[0];
    uint32_t b = st[1];
    uint32_t c = st[2];
    uint32_t d = st[3];

    // Round 1
    MD5_STEP(MD5_F, a, b, c, d, m[ 0], 0xd76aa478u,  7);
    MD5_STEP(MD5_F, d, a, b, c, m[ 1], 0xe8c7b756u, 12);
    MD5_STEP(MD5_F, c, d, a, b, m[ 2], 0x242070dbu, 17);
    MD5_STEP(MD5_F, b, c, d, a, m[ 3], 0xc1bdceeeu, 22);
    MD5_STEP(MD5_F, a, b, c, d, m[ 4], 0xf57c0fafu,  7);
    MD5_STEP(MD5_F, d, a, b, c, m[ 5], 0x4787c62au, 12);
    MD5_STEP(MD5_F, c, d, a, b, m[ 6], 0xa8304613u, 17);
    MD5_STEP(MD5_F, b, c, d, a, m[ 7], 0xfd469501u, 22);
    MD5_STEP(MD5_F, a, b, c, d, m[ 8], 0x698098d8u,  7);
    MD5_STEP(MD5_F, d, a, b, c, m[ 9], 0x8b44f7afu, 12);
    MD5_STEP(MD5_F, c, d, a, b, m[10], 0xffff5bb1u, 17);
    MD5_STEP(MD5_F, b, c, d, a, m[11], 0x895cd7beu, 22);
    MD5_STEP(MD5_F, a, b, c, d, m[12], 0x6b901122u,  7);
    MD5_STEP(MD5_F, d, a, b, c, m[13], 0xfd987193u, 12);
    MD5_STEP(MD5_F, c, d, a, b, m[14], 0xa679438eu, 17);
    MD5_STEP(MD5_F, b, c, d, a, m[15], 0x49b40821u, 22);

    // Round 2
    MD5_STEP(MD5_G, a, b, c, d, m[ 1], 0xf61e2562u,  5);
    MD5_STEP(MD5_G, d, a, b, c, m[ 6], 0xc040b340u,  9);
    MD5_STEP(MD5_G, c, d, a, b, m[11], 0x265e5a51u, 14);
    MD5_STEP(MD5_G, b, c, d, a, m[ 0], 0xe9b6c7aau, 20);
    MD5_STEP(MD5_G, a, b, c, d, m[ 5], 0xd62f105du,  5);
    MD5_STEP(MD5_G, d, a, b, c, m[10], 0x02441453u,  9);
    MD5_STEP(MD5_G, c, d, a, b, m[15], 0xd8a1e681u, 14);
    MD5_STEP(MD5_G, b, c, d, a, m[ 4], 0xe7d3fbc8u, 20);
    MD5_STEP(MD5_G, a, b, c, d, m[ 9], 0x21e1cde6u,  5);
    MD5_STEP(MD5_G, d, a, b, c, m[14], 0xc33707d6u,  9);
    MD5_STEP(MD5_G, c, d, a, b, m[ 3], 0xf4d50d87u, 14);
    MD5_STEP(MD5_G, b, c, d, a, m[ 8], 0x455a14edu, 20);
    MD5_STEP(MD5_G, a, b, c, d, m[13], 0xa9e3e905u,  5);
    MD5_STEP(MD5_G, d, a, b, c, m[ 2], 0xfcefa3f8u,  9);
    MD5_STEP(MD5_G, c, d, a, b, m[ 7], 0x676f02d9u, 14);
    MD5_STEP(MD5_G, b, c, d, a, m[12], 0x8d2a4c8au, 20);

    // Round 3
    MD5_STEP(MD5_H, a, b, c, d, m[ 5], 0xfffa3942u,  4);
    MD5_STEP(MD5_H, d, a, b, c, m[ 8], 0x8771f681u, 11);
    MD5_STEP(MD5_H, c, d, a, b, m[11], 0x6d9d6122u, 16);
    MD5_STEP(MD5_H, b, c, d, a, m[14], 0xfde5380cu, 23);
    MD5_STEP(MD5_H, a, b, c, d, m[ 1], 0xa4beea44u,  4);
    MD5_STEP(MD5_H, d, a, b, c, m[ 4], 0x4bdecfa9u, 11);
    MD5_STEP(MD5_H, c, d, a, b, m[ 7], 0xf6bb4b60u, 16);
    MD5_STEP(MD5_H, b, c, d, a, m[10], 0xbebfbc70u, 23);
    MD5_STEP(MD5_H, a, b, c, d, m[13], 0x289b7ec6u,  4);
    MD5_STEP(MD5_H, d, a, b, c, m[ 0], 0xeaa127fau, 11);
    MD5_STEP(MD5_H, c, d, a, b, m[ 3], 0xd4ef3085u, 16);
    MD5_STEP(MD5_H, b, c, d, a, m[ 6], 0x04881d05u, 23);
    MD5_STEP(MD5_H, a, b, c, d, m[ 9], 0xd9d4d039u,  4);
    MD5_STEP(MD5_H, d, a, b, c, m[12], 0xe6db99e5u, 11);
    MD5_STEP(MD5_H, c, d, a, b, m[15], 0x1fa27cf8u, 16);
    MD5_STEP(MD5_H, b, c, d, a, m[ 2], 0xc4ac5665u, 23);

    // Round 4
    MD5_STEP(MD5_I, a, b, c, d, m[ 0], 0xf4292244u,  6);
    MD5_STEP(MD5_I, d, a, b, c, m[ 7], 0x432aff97u, 10);
    MD5_STEP(MD5_I, c, d, a, b, m[14], 0xab9423a7u, 15);
    MD5_STEP(MD5_I, b, c, d, a, m[ 5], 0xfc93a039u, 21);
    MD5_STEP(MD5_I, a, b, c, d, m[12], 0x655b59c3u,  6);
    MD5_STEP(MD5_I, d, a, b, c, m[ 3], 0x8f0ccc92u, 10);
    MD5_STEP(MD5_I, c, d, a, b, m[10], 0xffeff47du, 15);
    MD5_STEP(MD5_I, b, c, d, a, m[ 1], 0x85845dd1u, 21);
    MD5_STEP(MD5_I, a, b, c, d, m[ 8], 0x6fa87e4fu,  6);
    MD5_STEP(MD5_I, d, a, b, c, m[15], 0xfe2ce6e0u, 10);
    MD5_STEP(MD5_I, c, d, a, b, m[ 6], 0xa3014314u, 15);
    MD5_STEP(MD5_I, b, c, d, a, m[13], 0x4e0811a1u, 21);
    MD5_STEP(MD5_I, a, b, c, d, m[ 4], 0xf7537e82u,  6);
    MD5_STEP(MD5_I, d, a, b, c, m[11], 0xbd3af235u, 10);
    MD5_STEP(MD5_I, c, d, a, b, m[ 2], 0x2ad7d2bbu, 15);
    MD5_STEP(MD5_I, b, c, d, a, m[ 9], 0xeb86d391u, 21);

    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

// Finalize MD5 for a message whose byte length is an exact multiple of 64 bytes
// (true for all GBA ROM sizes: 1, 2, 4, 8, 16, 32 MiB).
static void md5_finalize_aligned64(const uint32_t in_st[4], uint32_t total_bytes, uint32_t out_st[4]) {
    uint32_t st[4];
    uint32_t pad[16];
    st[0] = in_st[0];
    st[1] = in_st[1];
    st[2] = in_st[2];
    st[3] = in_st[3];
    pad[0] = 0x00000080u;
    for (uint32_t i = 1; i < 14u; ++i) pad[i] = 0u;
    pad[14] = total_bytes << 3;
    pad[15] = total_bytes >> 29;
    md5_compress(st, pad);
    out_st[0] = st[0];
    out_st[1] = st[1];
    out_st[2] = st[2];
    out_st[3] = st[3];
}

#ifndef GBA_PROBE_HOST_TEST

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
    for (uint32_t i = 0; i < 4u; ++i) {
        mb->md5_primary[i] = 0;
        mb->md5_trimmed[i] = 0;
    }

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

    const uint32_t do_crc = (cmd == 1u) ? 1u : 0u;

    // 4. Build 256-entry IEEE 802.3 CRC32 table in 0-waitstate IWRAM (only if cmd == 1)
    if (do_crc) {
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            tbl[i] = c;
        }
    }

    // 5. Hash [0 .. rom_size) in 256 KiB steps (64-byte MD5 blocks), tracking power-of-2 checkpoints
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t md5_st[4];
    md5_st[0] = 0x67452301u;
    md5_st[1] = 0xEFCDAB89u;
    md5_st[2] = 0x98BADCFEu;
    md5_st[3] = 0x10325476u;

    uint32_t bnd_crc[5];          // CRC32 checkpoints at 1, 2, 4, 8, 16 MiB
    uint32_t bnd_md5[5][4];       // Unfinalized MD5 state checkpoints at 1, 2, 4, 8, 16 MiB
    uint32_t bnd_all_ff[5];       // 1 if every word after boundary is 0xFFFFFFFF
    uint32_t bnd_all_00[5];       // 1 if every word after boundary is 0x00000000
    uint32_t bnd_valid = 0;       // Number of checkpoints reached
    for (int i = 0; i < 5; ++i) {
        bnd_crc[i]    = 0;
        bnd_all_ff[i] = 1u;
        bnd_all_00[i] = 1u;
        for (int j = 0; j < 4; ++j) bnd_md5[i][j] = 0;
    }

    const uint32_t *cur = (const uint32_t *)CART_ROM_ADDR;
    uint32_t done = 0;
    const uint32_t kStep = 0x00040000u; // 256 KiB = 4096 * 64-byte MD5 blocks

    while (done < rom_size) {
        uint32_t blk_ff = 0xFFFFFFFFu;
        uint32_t blk_00 = 0x00000000u;
        const uint32_t *end = cur + (kStep >> 2);
        while (cur < end) {
            uint32_t m[16];
            if (do_crc) {
                for (uint32_t j = 0; j < 16u; ++j) {
                    uint32_t w = *cur++;
                    m[j] = w;
                    blk_ff &= w;
                    blk_00 |= w;
                    crc = (crc >> 8) ^ tbl[(crc ^ (w & 0xFFu)) & 0xFFu];
                    crc = (crc >> 8) ^ tbl[(crc ^ ((w >> 8) & 0xFFu)) & 0xFFu];
                    crc = (crc >> 8) ^ tbl[(crc ^ ((w >> 16) & 0xFFu)) & 0xFFu];
                    crc = (crc >> 8) ^ tbl[(crc ^ (w >> 24)) & 0xFFu];
                }
            } else {
                for (uint32_t j = 0; j < 16u; ++j) {
                    uint32_t w = *cur++;
                    m[j] = w;
                    blk_ff &= w;
                    blk_00 |= w;
                }
            }
            md5_compress(md5_st, m);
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
                for (uint32_t j = 0; j < 4u; ++j) {
                    bnd_md5[bnd_valid][j] = md5_st[j];
                }
                ++bnd_valid;
            }
        }
    }

    // If a smaller power-of-2 prefix has only 0xFF or 0x00 padding after it, expose fallback hashes
    for (uint32_t k = 0; k < bnd_valid; ++k) {
        if (bnd_all_ff[k] || bnd_all_00[k]) {
            uint32_t trim_sz = 0x00100000u << k;
            uint32_t trim_digest[4];
            md5_finalize_aligned64(bnd_md5[k], trim_sz, trim_digest);
            if (do_crc) {
                mb->crc32_trimmed = bnd_crc[k];
            }
            mb->trimmed_size = trim_sz;
            for (uint32_t j = 0; j < 4u; ++j) {
                mb->md5_trimmed[j] = trim_digest[j];
            }
            break;
        }
    }

    uint32_t final_digest[4];
    md5_finalize_aligned64(md5_st, rom_size, final_digest);
    for (uint32_t j = 0; j < 4u; ++j) {
        mb->md5_primary[j] = final_digest[j];
    }
    if (do_crc) {
        mb->crc32_primary = ~crc;
    }
    mb->magic = 0x5A5AA5A5u;
}

#endif // !GBA_PROBE_HOST_TEST
