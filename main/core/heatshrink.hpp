#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace gamebub::core {

// Fast streaming Heatshrink decoder for Game Bub bitstreams (W=9, L=6, 512-byte window).
// Uses a 4 KB read buffer and 32-bit shift-register bit accumulator for fast FPGA loading.
class HeatshrinkStream {
public:
    static constexpr int WINDOW_BITS    = 9;
    static constexpr int LOOKAHEAD_BITS = 6;
    static constexpr size_t WINDOW_SIZE = 1u << WINDOW_BITS; // 512
    static constexpr size_t WINDOW_MASK = WINDOW_SIZE - 1u;

    explicit HeatshrinkStream(FILE* f);

    // Reads up to len decompressed bytes; returns bytes read (0 on EOF).
    size_t read(uint8_t* dst, size_t len);
    bool read_exact(uint8_t* dst, size_t len);

private:
    FILE*   file_{nullptr};
    uint8_t in_buf_[4096]{};
    size_t  in_pos_{0};
    size_t  in_len_{0};
    bool    in_eof_{false};

    uint32_t bit_buf_{0};
    int      bit_cnt_{0};

    uint8_t  window_[WINDOW_SIZE]{};
    uint16_t head_{0};

    // Pending back-reference copy state
    uint16_t copy_dist_{0};
    uint16_t copy_rem_{0};

    bool refill_bits(int needed);
    int  read_bits(int count);
};

} // namespace gamebub::core
