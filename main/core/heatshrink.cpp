#include "core/heatshrink.hpp"

namespace gamebub::core {

HeatshrinkStream::HeatshrinkStream(FILE* f) : file_(f) {}

bool HeatshrinkStream::refill_bits(int needed) {
    while (bit_cnt_ < needed) {
        if (in_pos_ >= in_len_) {
            if (in_eof_ || !file_) return false;
            in_len_ = std::fread(in_buf_, 1, sizeof(in_buf_), file_);
            in_pos_ = 0;
            if (in_len_ == 0) {
                in_eof_ = true;
                return false;
            }
        }
        bit_buf_ = (bit_buf_ << 8) | in_buf_[in_pos_++];
        bit_cnt_ += 8;
    }
    return true;
}

int HeatshrinkStream::read_bits(int count) {
    if (bit_cnt_ < count && !refill_bits(count)) return -1;
    bit_cnt_ -= count;
    return static_cast<int>((bit_buf_ >> bit_cnt_) & ((1u << count) - 1u));
}

size_t HeatshrinkStream::read(uint8_t* dst, size_t len) {
    size_t written = 0;
    uint16_t head = head_;

    while (written < len) {
        if (copy_rem_ > 0) {
            uint16_t dist = copy_dist_;
            uint16_t rem  = copy_rem_;
            while (rem > 0 && written < len) {
                uint8_t b = window_[(head - dist) & WINDOW_MASK];
                window_[head] = b;
                head = static_cast<uint16_t>((head + 1u) & WINDOW_MASK);
                dst[written++] = b;
                --rem;
            }
            copy_rem_ = rem;
            continue;
        }

        int tag = read_bits(1);
        if (tag < 0) break;

        if (tag == 1) {
            int lit = read_bits(8);
            if (lit < 0) break;
            uint8_t b = static_cast<uint8_t>(lit);
            window_[head] = b;
            head = static_cast<uint16_t>((head + 1u) & WINDOW_MASK);
            dst[written++] = b;
        } else {
            int packed = read_bits(WINDOW_BITS + LOOKAHEAD_BITS);
            if (packed < 0) break;
            copy_dist_ = static_cast<uint16_t>((packed >> LOOKAHEAD_BITS) + 1);
            copy_rem_  = static_cast<uint16_t>((packed & ((1 << LOOKAHEAD_BITS) - 1)) + 1);
        }
    }

    head_ = head;
    return written;
}

bool HeatshrinkStream::read_exact(uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        size_t n = read(dst + got, len - got);
        if (n == 0) return false;
        got += n;
    }
    return true;
}

} // namespace gamebub::core
