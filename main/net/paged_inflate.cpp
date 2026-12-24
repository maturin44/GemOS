#include "net/paged_inflate.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <unistd.h>

#if defined(ESP_PLATFORM)
#include "hal/board_rev4.hpp"
#include <esp_heap_caps.h>
#include <esp_log.h>
#endif

namespace gamebub::net {

namespace {

struct LocalScopedFile {
    FILE* fp{nullptr};
    explicit LocalScopedFile(FILE* f = nullptr) : fp(f) {}
    ~LocalScopedFile() { reset(); }
    LocalScopedFile(const LocalScopedFile&) = delete;
    LocalScopedFile& operator=(const LocalScopedFile&) = delete;
    LocalScopedFile(LocalScopedFile&& o) noexcept : fp(o.fp) { o.fp = nullptr; }
    LocalScopedFile& operator=(LocalScopedFile&& o) noexcept {
        if (this != &o) { reset(); fp = o.fp; o.fp = nullptr; }
        return *this;
    }
    void reset(FILE* f = nullptr) { if (fp) std::fclose(fp); fp = f; }
    FILE* get() const { return fp; }
    explicit operator bool() const { return fp != nullptr; }
};

static inline uint16_t pack_argb1555(uint8_t r, uint8_t g, uint8_t b) {
#if defined(ESP_PLATFORM)
    return rev4::rgb888_to_argb1555(r, g, b, true);
#else
    return static_cast<uint16_t>(0x8000u |
                                 (static_cast<uint16_t>(r >> 3) << 10) |
                                 (static_cast<uint16_t>(g >> 3) << 5)  |
                                 static_cast<uint16_t>(b >> 3));
#endif
}

// Compact nibble-table IEEE 802.3 CRC32 (only 64 bytes of rodata, zero heap/zlib dependency)
uint32_t update_crc32_ieee(uint32_t crc, const uint8_t* data, size_t len) {
    static constexpr uint32_t kTbl[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        c = (c >> 4) ^ kTbl[c & 0x0Fu];
        c = (c >> 4) ^ kTbl[c & 0x0Fu];
    }
    return ~c;
}

uint32_t update_adler32(uint32_t adler, const uint8_t* data, size_t len) {
    static constexpr uint32_t MOD_ADLER = 65521u;
    uint32_t s1 = adler & 0xFFFFu;
    uint32_t s2 = (adler >> 16) & 0xFFFFu;
    size_t i = 0;
    while (i < len) {
        size_t chunk = std::min<size_t>(len - i, 2048u);
        for (size_t k = 0; k < chunk; ++k) {
            s1 += data[i + k];
            s2 += s1;
        }
        s1 %= MOD_ADLER;
        s2 %= MOD_ADLER;
        i += chunk;
    }
    return (s2 << 16) | s1;
}

static constexpr uint8_t kClOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static constexpr uint16_t kLenBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static constexpr uint8_t kLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static constexpr uint16_t kDistBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577
};

static constexpr uint8_t kDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

static inline uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

static inline uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline uint8_t paeth_predictor(int a, int b, int c) {
    const int p  = a + b - c;
    const int pa = (p >= a) ? (p - a) : (a - p);
    const int pb = (p >= b) ? (p - b) : (b - p);
    const int pc = (p >= c) ? (p - c) : (c - p);
    if (pa <= pb && pa <= pc) return static_cast<uint8_t>(a);
    if (pb <= pc)             return static_cast<uint8_t>(b);
    return static_cast<uint8_t>(c);
}

static inline uint16_t reverse_bits_u16(uint16_t code, int bits) {
    uint16_t r = 0;
    for (int i = 0; i < bits; ++i) {
        r = static_cast<uint16_t>((r << 1) | (code & 1u));
        code >>= 1;
    }
    return r;
}

} // namespace

PagedInflater::~PagedInflater() {
    reset();
}

void PagedInflater::reset() {
    for (size_t i = 0; i < NUM_PAGES; ++i) {
        if (pages_[i]) {
            std::free(pages_[i]);
            pages_[i] = nullptr;
        }
    }
    state_         = State::Uninitialized;
    oom_           = false;
    bfinal_        = false;
    win_pos_       = 0;
    total_out_     = 0;
    checksum_      = 0;
    bitbuf_        = 0;
    bitcnt_        = 0;
    hdr_pos_       = 0;
    gzip_flg_      = 0;
    gzip_extra_rem_ = 0;
    zlib_cmf_      = 0;
    stored_rem_    = 0;
    out_batch_len_ = 0;
}

bool PagedInflater::init(Mode mode) {
    reset();
    mode_ = mode;
    litlen_tbl_.syms     = litlen_syms_;
    litlen_tbl_.max_syms = 288;
    dist_tbl_.syms       = dist_syms_;
    dist_tbl_.max_syms   = 32;
    cl_tbl_.syms         = cl_syms_;
    cl_tbl_.max_syms     = 19;

    for (size_t i = 0; i < NUM_PAGES; ++i) {
        pages_[i] = static_cast<uint8_t*>(std::malloc(PAGE_SIZE));
        if (!pages_[i]) {
            reset();
            oom_ = true;
            return false;
        }
    }

    if (mode_ == Mode::Zlib) {
        state_    = State::ZlibHdr0;
        checksum_ = 1u; // Adler-32 initial value
    } else if (mode_ == Mode::Gzip) {
        state_    = State::GzipHdr;
        checksum_ = 0u; // IEEE CRC-32 initial value
    } else {
        state_    = State::BlockHdr;
        checksum_ = 0u;
    }
    return true;
}

bool PagedInflater::build_huff(HuffTable& tbl, const uint8_t* lens, uint16_t num_syms) {
    std::memset(tbl.count, 0, sizeof(tbl.count));
    std::memset(tbl.fast, 0, sizeof(tbl.fast));
    if (num_syms > tbl.max_syms) return false;

    for (uint16_t i = 0; i < num_syms; ++i) {
        if (lens[i] > MAX_BITS) return false;
        tbl.count[lens[i]]++;
    }
    if (tbl.count[0] == num_syms) {
        // All-zero distance tree is allowed in DEFLATE when no back-references occur
        return true;
    }

    // Validate canonical Huffman code space (check over-subscribed; incomplete single-symbol
    // distance trees are permitted per RFC 1951 / zlib).
    int left = 1;
    for (int len = 1; len <= MAX_BITS; ++len) {
        left <<= 1;
        left -= tbl.count[len];
        if (left < 0) return false;
    }

    uint16_t offs[MAX_BITS + 1]{};
    offs[1] = 0;
    for (int len = 1; len < MAX_BITS; ++len) {
        offs[len + 1] = static_cast<uint16_t>(offs[len] + tbl.count[len]);
    }
    for (uint16_t sym = 0; sym < num_syms; ++sym) {
        if (lens[sym] != 0) {
            tbl.syms[offs[lens[sym]]++] = sym;
        }
    }

    // Populate 8-bit fast LSB-first lookup table
    uint16_t code = 0;
    uint16_t idx  = 0;
    for (int len = 1; len <= FAST_BITS; ++len) {
        const uint16_t cnt = tbl.count[len];
        for (uint16_t i = 0; i < cnt; ++i) {
            const uint16_t sym  = tbl.syms[idx++];
            const uint16_t rev  = reverse_bits_u16(code, len);
            const uint16_t entry = static_cast<uint16_t>((static_cast<uint16_t>(len) << 10) | sym);
            const uint16_t step = static_cast<uint16_t>(1u << len);
            for (uint16_t fill = rev; fill < FAST_SIZE; fill = static_cast<uint16_t>(fill + step)) {
                tbl.fast[fill] = entry;
            }
            ++code;
        }
        code <<= 1;
    }
    return true;
}

void PagedInflater::build_fixed_tables() {
    uint8_t ll[288];
    uint16_t i = 0;
    for (; i < 144; ++i) ll[i] = 8;
    for (; i < 256; ++i) ll[i] = 9;
    for (; i < 280; ++i) ll[i] = 7;
    for (; i < 288; ++i) ll[i] = 8;
    build_huff(litlen_tbl_, ll, 288);

    uint8_t dl[32];
    for (uint16_t j = 0; j < 32; ++j) dl[j] = 5;
    build_huff(dist_tbl_, dl, 32);
}

int PagedInflater::decode_huff(const HuffTable& tbl) {
    // Fast path: 1-table lookup when we have at least FAST_BITS buffered
    if (bitcnt_ >= FAST_BITS) {
        const uint16_t entry = tbl.fast[bitbuf_ & (FAST_SIZE - 1u)];
        if (entry != 0) {
            const int len = static_cast<int>(entry >> 10);
            drop_bits(len);
            return static_cast<int>(entry & 0x3FFu);
        }
    }

    // Exact bit-by-bit canonical lookup (non-destructive if input chunk runs dry mid-code)
    int code  = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= MAX_BITS; ++len) {
        if (len > bitcnt_) {
            return -1; // Need more bits
        }
        code |= static_cast<int>((bitbuf_ >> (len - 1)) & 1u);
        const int count = tbl.count[len];
        if (code - count < first) {
            drop_bits(len);
            return static_cast<int>(tbl.syms[index + (code - first)]);
        }
        index += count;
        first += count;
        first <<= 1;
        code  <<= 1;
    }
    return -2; // Invalid Huffman code
}

void PagedInflater::update_checksum(const uint8_t* buf, size_t len) {
    if (len == 0) return;
    if (mode_ == Mode::Gzip) {
        checksum_ = update_crc32_ieee(checksum_, buf, len);
    } else if (mode_ == Mode::Zlib) {
        checksum_ = update_adler32(checksum_, buf, len);
    }
}

bool PagedInflater::flush_out(const std::function<bool(const uint8_t*, size_t)>& on_out) {
    if (out_batch_len_ == 0) return true;
    const size_t n = out_batch_len_;
    out_batch_len_ = 0;
    update_checksum(out_batch_, n);
    if (on_out && !on_out(out_batch_, n)) {
        return false;
    }
    return true;
}

bool PagedInflater::emit_byte(uint8_t b, const std::function<bool(const uint8_t*, size_t)>& on_out) {
    pages_[(win_pos_ >> PAGE_SHIFT) & (NUM_PAGES - 1u)][win_pos_ & PAGE_MASK] = b;
    win_pos_ = (win_pos_ + 1u) & WIN_MASK;
    ++total_out_;
    out_batch_[out_batch_len_++] = b;
    if (out_batch_len_ == OUT_BATCH_SIZE) {
        return flush_out(on_out);
    }
    return true;
}

PagedInflater::Status PagedInflater::feed(const uint8_t* data, size_t len,
                                          const std::function<bool(const uint8_t*, size_t)>& on_out) {
    if (state_ == State::Done) return Status::StreamEnd;
    if (state_ == State::Uninitialized || state_ == State::Error) {
        return oom_ ? Status::OutOfMemory : Status::DataError;
    }

    size_t pos = 0;
    auto refill = [&]() {
        while (bitcnt_ <= 56 && pos < len) {
            bitbuf_ |= static_cast<uint64_t>(data[pos++]) << bitcnt_;
            bitcnt_ += 8;
        }
    };

    while (true) {
        switch (state_) {
            case State::ZlibHdr0: {
                if (pos >= len) return Status::Ok;
                zlib_cmf_ = data[pos++];
                if ((zlib_cmf_ & 0x0Fu) != 8u || (zlib_cmf_ >> 4) > 7u) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                state_ = State::ZlibHdr1;
                break;
            }
            case State::ZlibHdr1: {
                if (pos >= len) return Status::Ok;
                const uint8_t flg = data[pos++];
                const uint16_t check = static_cast<uint16_t>((static_cast<uint16_t>(zlib_cmf_) << 8) | flg);
                if ((check % 31u) != 0u || (flg & 0x20u) != 0u) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                state_ = State::BlockHdr;
                break;
            }
            case State::GzipHdr: {
                while (hdr_pos_ < 10 && pos < len) {
                    hdr_buf_[hdr_pos_++] = data[pos++];
                }
                if (hdr_pos_ < 10) return Status::Ok;
                if (hdr_buf_[0] != 0x1Fu || hdr_buf_[1] != 0x8Bu || hdr_buf_[2] != 8u ||
                    (hdr_buf_[3] & 0xE0u) != 0u) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                gzip_flg_ = hdr_buf_[3];
                if (gzip_flg_ & 0x04u)      state_ = State::GzipExtraLen0;
                else if (gzip_flg_ & 0x08u) state_ = State::GzipNameSkip;
                else if (gzip_flg_ & 0x10u) state_ = State::GzipCommentSkip;
                else if (gzip_flg_ & 0x02u) { hdr_pos_ = 0; state_ = State::GzipHcrcSkip; }
                else                        state_ = State::BlockHdr;
                break;
            }
            case State::GzipExtraLen0: {
                if (pos >= len) return Status::Ok;
                gzip_extra_rem_ = data[pos++];
                state_ = State::GzipExtraLen1;
                break;
            }
            case State::GzipExtraLen1: {
                if (pos >= len) return Status::Ok;
                gzip_extra_rem_ |= static_cast<uint16_t>(static_cast<uint16_t>(data[pos++]) << 8);
                state_ = State::GzipExtraSkip;
                break;
            }
            case State::GzipExtraSkip: {
                const size_t avail = len - pos;
                const size_t skip  = std::min<size_t>(avail, gzip_extra_rem_);
                pos += skip;
                gzip_extra_rem_ = static_cast<uint16_t>(gzip_extra_rem_ - skip);
                if (gzip_extra_rem_ > 0) return Status::Ok;
                if (gzip_flg_ & 0x08u)      state_ = State::GzipNameSkip;
                else if (gzip_flg_ & 0x10u) state_ = State::GzipCommentSkip;
                else if (gzip_flg_ & 0x02u) { hdr_pos_ = 0; state_ = State::GzipHcrcSkip; }
                else                        state_ = State::BlockHdr;
                break;
            }
            case State::GzipNameSkip: {
                while (pos < len) {
                    if (data[pos++] == 0u) {
                        if (gzip_flg_ & 0x10u)      state_ = State::GzipCommentSkip;
                        else if (gzip_flg_ & 0x02u) { hdr_pos_ = 0; state_ = State::GzipHcrcSkip; }
                        else                        state_ = State::BlockHdr;
                        break;
                    }
                }
                if (state_ == State::GzipNameSkip) return Status::Ok;
                break;
            }
            case State::GzipCommentSkip: {
                while (pos < len) {
                    if (data[pos++] == 0u) {
                        if (gzip_flg_ & 0x02u) { hdr_pos_ = 0; state_ = State::GzipHcrcSkip; }
                        else                   state_ = State::BlockHdr;
                        break;
                    }
                }
                if (state_ == State::GzipCommentSkip) return Status::Ok;
                break;
            }
            case State::GzipHcrcSkip: {
                while (hdr_pos_ < 2 && pos < len) {
                    ++pos;
                    ++hdr_pos_;
                }
                if (hdr_pos_ < 2) return Status::Ok;
                state_ = State::BlockHdr;
                break;
            }

            case State::BlockHdr: {
                refill();
                if (bitcnt_ < 3) return Status::Ok;
                bfinal_ = (bitbuf_ & 1u) != 0u;
                const uint8_t btype = static_cast<uint8_t>((bitbuf_ >> 1) & 3u);
                drop_bits(3);
                if (btype == 0u) {
                    align_to_byte();
                    hdr_pos_ = 0;
                    state_   = State::StoredLen;
                } else if (btype == 1u) {
                    build_fixed_tables();
                    state_ = State::DecodeLitLen;
                } else if (btype == 2u) {
                    state_ = State::DynCounts;
                } else {
                    state_ = State::Error;
                    return Status::DataError;
                }
                break;
            }

            case State::StoredLen: {
                while (hdr_pos_ < 4) {
                    uint8_t b = 0;
                    if (!read_aligned_byte(data, len, pos, b)) return Status::Ok;
                    hdr_buf_[hdr_pos_++] = b;
                }
                const uint16_t slen  = static_cast<uint16_t>(hdr_buf_[0] | (static_cast<uint16_t>(hdr_buf_[1]) << 8));
                const uint16_t nlen  = static_cast<uint16_t>(hdr_buf_[2] | (static_cast<uint16_t>(hdr_buf_[3]) << 8));
                if (slen != static_cast<uint16_t>(~nlen)) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                stored_rem_ = slen;
                state_ = (stored_rem_ > 0) ? State::StoredCopy
                                           : (bfinal_ ? (hdr_pos_ = 0, State::Trailer) : State::BlockHdr);
                break;
            }

            case State::StoredCopy: {
                while (stored_rem_ > 0) {
                    uint8_t b = 0;
                    if (!read_aligned_byte(data, len, pos, b)) return Status::Ok;
                    if (!emit_byte(b, on_out)) {
                        state_ = State::Error;
                        return Status::Aborted;
                    }
                    --stored_rem_;
                }
                if (bfinal_) {
                    hdr_pos_ = 0;
                    state_   = State::Trailer;
                } else {
                    state_ = State::BlockHdr;
                }
                break;
            }

            case State::DynCounts: {
                refill();
                if (bitcnt_ < 14) return Status::Ok;
                hlit_  = static_cast<uint16_t>((bitbuf_ & 0x1Fu) + 257u);
                drop_bits(5);
                hdist_ = static_cast<uint16_t>((bitbuf_ & 0x1Fu) + 1u);
                drop_bits(5);
                hclen_ = static_cast<uint8_t>((bitbuf_ & 0x0Fu) + 4u);
                drop_bits(4);
                if (hlit_ > 286u || hdist_ > 30u) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                std::memset(cl_lens_, 0, sizeof(cl_lens_));
                code_idx_ = 0;
                state_    = State::DynCodeLens;
                break;
            }

            case State::DynCodeLens: {
                while (code_idx_ < hclen_) {
                    refill();
                    if (bitcnt_ < 3) return Status::Ok;
                    cl_lens_[kClOrder[code_idx_++]] = static_cast<uint8_t>(bitbuf_ & 7u);
                    drop_bits(3);
                }
                if (!build_huff(cl_tbl_, cl_lens_, 19)) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                std::memset(code_lens_, 0, sizeof(code_lens_));
                code_idx_ = 0;
                state_    = State::DynTreeLens;
                break;
            }

            case State::DynTreeLens: {
                const uint16_t total = static_cast<uint16_t>(hlit_ + hdist_);
                while (code_idx_ < total) {
                    refill();
                    // Save bit state so we can roll back cleanly if a repeat code's extra bits
                    // straddle the input chunk boundary.
                    const uint64_t saved_buf = bitbuf_;
                    const int      saved_cnt = bitcnt_;
                    const int sym = decode_huff(cl_tbl_);
                    if (sym == -1) return Status::Ok;
                    if (sym < 0) {
                        state_ = State::Error;
                        return Status::DataError;
                    }
                    if (sym < 16) {
                        code_lens_[code_idx_++] = static_cast<uint8_t>(sym);
                    } else {
                        int extra_bits = 0;
                        int base_rep   = 0;
                        uint8_t val    = 0;
                        if (sym == 16) {
                            if (code_idx_ == 0) {
                                state_ = State::Error;
                                return Status::DataError;
                            }
                            extra_bits = 2;
                            base_rep   = 3;
                            val        = code_lens_[code_idx_ - 1];
                        } else if (sym == 17) {
                            extra_bits = 3;
                            base_rep   = 3;
                            val        = 0;
                        } else {
                            extra_bits = 7;
                            base_rep   = 11;
                            val        = 0;
                        }
                        refill();
                        if (bitcnt_ < extra_bits) {
                            bitbuf_ = saved_buf;
                            bitcnt_ = saved_cnt;
                            return Status::Ok;
                        }
                        const uint16_t rep = static_cast<uint16_t>(base_rep + (bitbuf_ & ((1u << extra_bits) - 1u)));
                        drop_bits(extra_bits);
                        if (code_idx_ + rep > total) {
                            state_ = State::Error;
                            return Status::DataError;
                        }
                        for (uint16_t r = 0; r < rep; ++r) {
                            code_lens_[code_idx_++] = val;
                        }
                    }
                }
                // End-of-block symbol 256 must have non-zero code length
                if (code_lens_[256] == 0 ||
                    !build_huff(litlen_tbl_, code_lens_, hlit_) ||
                    !build_huff(dist_tbl_, code_lens_ + hlit_, hdist_)) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                state_ = State::DecodeLitLen;
                break;
            }

            case State::DecodeLitLen: {
                refill();
                const int sym = decode_huff(litlen_tbl_);
                if (sym == -1) return Status::Ok;
                if (sym < 0 || sym > 285) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                if (sym < 256) {
                    if (!emit_byte(static_cast<uint8_t>(sym), on_out)) {
                        state_ = State::Error;
                        return Status::Aborted;
                    }
                } else if (sym == 256) {
                    if (bfinal_) {
                        align_to_byte();
                        hdr_pos_ = 0;
                        state_   = State::Trailer;
                    } else {
                        state_ = State::BlockHdr;
                    }
                } else {
                    pending_len_idx_ = static_cast<uint8_t>(sym - 257);
                    const uint8_t eb = kLenExtra[pending_len_idx_];
                    if (eb == 0) {
                        match_len_ = kLenBase[pending_len_idx_];
                        state_     = State::DecodeDist;
                    } else {
                        state_ = State::DecodeLenExtra;
                    }
                }
                break;
            }

            case State::DecodeLenExtra: {
                const uint8_t eb = kLenExtra[pending_len_idx_];
                refill();
                if (bitcnt_ < eb) return Status::Ok;
                match_len_ = static_cast<uint16_t>(
                    kLenBase[pending_len_idx_] + (bitbuf_ & ((1u << eb) - 1u)));
                drop_bits(eb);
                state_ = State::DecodeDist;
                break;
            }

            case State::DecodeDist: {
                refill();
                const int dsym = decode_huff(dist_tbl_);
                if (dsym == -1) return Status::Ok;
                if (dsym < 0 || dsym >= 30) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                pending_dist_idx_ = static_cast<uint8_t>(dsym);
                const uint8_t eb  = kDistExtra[pending_dist_idx_];
                if (eb == 0) {
                    match_dist_ = kDistBase[pending_dist_idx_];
                    state_      = State::CopyMatch;
                } else {
                    state_ = State::DecodeDistExtra;
                }
                break;
            }

            case State::DecodeDistExtra: {
                const uint8_t eb = kDistExtra[pending_dist_idx_];
                refill();
                if (bitcnt_ < eb) return Status::Ok;
                match_dist_ = static_cast<uint16_t>(
                    kDistBase[pending_dist_idx_] + (bitbuf_ & ((1u << eb) - 1u)));
                drop_bits(eb);
                state_ = State::CopyMatch;
                break;
            }

            case State::CopyMatch: {
                if (match_dist_ == 0 || match_dist_ > WIN_SIZE ||
                    (total_out_ < WIN_SIZE && match_dist_ > total_out_)) {
                    state_ = State::Error;
                    return Status::DataError;
                }
                while (match_len_ > 0) {
                    const uint32_t src_idx = (win_pos_ - match_dist_) & WIN_MASK;
                    const uint8_t b = pages_[(src_idx >> PAGE_SHIFT) & (NUM_PAGES - 1u)][src_idx & PAGE_MASK];
                    if (!emit_byte(b, on_out)) {
                        state_ = State::Error;
                        return Status::Aborted;
                    }
                    --match_len_;
                }
                state_ = State::DecodeLitLen;
                break;
            }

            case State::Trailer: {
                if (!flush_out(on_out)) {
                    state_ = State::Error;
                    return Status::Aborted;
                }
                if (mode_ == Mode::RawDeflate) {
                    state_ = State::Done;
                    return Status::StreamEnd;
                }
                const uint8_t need = (mode_ == Mode::Gzip) ? 8u : 4u;
                while (hdr_pos_ < need) {
                    uint8_t b = 0;
                    if (!read_aligned_byte(data, len, pos, b)) return Status::Ok;
                    hdr_buf_[hdr_pos_++] = b;
                }
                if (mode_ == Mode::Gzip) {
                    const uint32_t expect_crc  = read_le32(hdr_buf_);
                    const uint32_t expect_size = read_le32(hdr_buf_ + 4);
                    if (expect_crc != checksum_ || expect_size != total_out_) {
                        state_ = State::Error;
                        return Status::DataError;
                    }
                } else {
                    const uint32_t expect_adler = read_be32(hdr_buf_);
                    if (expect_adler != checksum_) {
                        state_ = State::Error;
                        return Status::DataError;
                    }
                }
                state_ = State::Done;
                return Status::StreamEnd;
            }

            case State::Done:
                return Status::StreamEnd;

            case State::Uninitialized:
            case State::Error:
                return Status::DataError;
        }
    }
}

bool decode_png_to_raw_paged(const char* src_png, const char* dst_tmp_raw,
                             uint16_t target_w, uint16_t target_h,
                             uint16_t& out_w, uint16_t& out_h, bool& out_oom) {
    out_oom = false;
    if (!src_png || !dst_tmp_raw || target_w == 0 || target_h == 0) return false;

    LocalScopedFile in_fp(std::fopen(src_png, "rb"));
    if (!in_fp) return false;
    std::setvbuf(in_fp.get(), nullptr, _IONBF, 0);

    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    uint8_t sig[8]{};
    if (std::fread(sig, 1, 8, in_fp.get()) != 8 || std::memcmp(sig, kPngSig, 8) != 0) {
        return false;
    }

    uint32_t src_w = 0, src_h = 0;
    uint8_t  bit_depth = 0, color_type = 0;
    uint8_t  channels = 0;
    uint32_t bpp_filter = 1; // bytes per complete pixel for PNG filter predictors (min 1)
    size_t   raw_rowbytes = 0;
    bool     have_ihdr = false;
    bool     have_plte = false;
    uint16_t plte_entries = 0;
    std::unique_ptr<uint8_t[]> plte; // allocated lazily only for palette PNGs (768 B)

    uint16_t dst_w = 0, dst_h = 0;
    std::unique_ptr<uint8_t[]>  cur_row;
    std::unique_ptr<uint8_t[]>  prev_row;
    std::unique_ptr<uint16_t[]> out_row;
    std::unique_ptr<PagedInflater> inflater;
    std::unique_ptr<uint8_t[]>  io_buf(new (std::nothrow) uint8_t[1024]);
    if (!io_buf) {
        out_oom = true;
        return false;
    }

    LocalScopedFile out_fp;
    bool     idats_started = false;
    bool     stream_done   = false;
    bool     write_ok      = true;
    bool     decode_err    = false;
    uint32_t cur_sy        = 0;
    uint16_t next_dst_y    = 0;
    uint8_t  cur_filter    = 0;
    bool     have_filter   = false;
    size_t   row_filled    = 0;

    auto sample_rgb = [&](uint32_t sx, uint8_t& r, uint8_t& g, uint8_t& b) {
        const uint8_t* row = cur_row.get();
        switch (color_type) {
            case 2: { // Truecolor RGB (8 or 16 bit)
                if (bit_depth == 8) {
                    const uint8_t* p = row + sx * 3u;
                    r = p[0]; g = p[1]; b = p[2];
                } else {
                    const uint8_t* p = row + sx * 6u;
                    r = p[0]; g = p[2]; b = p[4];
                }
                break;
            }
            case 6: { // Truecolor RGBA (8 or 16 bit; strip alpha)
                if (bit_depth == 8) {
                    const uint8_t* p = row + sx * 4u;
                    r = p[0]; g = p[1]; b = p[2];
                } else {
                    const uint8_t* p = row + sx * 8u;
                    r = p[0]; g = p[2]; b = p[4];
                }
                break;
            }
            case 3: { // Indexed palette (1, 2, 4, or 8 bit)
                uint8_t idx = 0;
                if (bit_depth == 8) {
                    idx = row[sx];
                } else if (bit_depth == 4) {
                    const uint8_t byte = row[sx >> 1];
                    idx = (sx & 1u) ? (byte & 0x0Fu) : (byte >> 4);
                } else if (bit_depth == 2) {
                    const uint8_t byte = row[sx >> 2];
                    const uint8_t shift = static_cast<uint8_t>(6u - 2u * (sx & 3u));
                    idx = static_cast<uint8_t>((byte >> shift) & 0x03u);
                } else { // 1-bit
                    const uint8_t byte = row[sx >> 3];
                    const uint8_t shift = static_cast<uint8_t>(7u - (sx & 7u));
                    idx = static_cast<uint8_t>((byte >> shift) & 0x01u);
                }
                if (plte && idx < plte_entries) {
                    r = plte[idx * 3u + 0];
                    g = plte[idx * 3u + 1];
                    b = plte[idx * 3u + 2];
                } else {
                    r = g = b = 0;
                }
                break;
            }
            case 0: { // Grayscale (1, 2, 4, 8, or 16 bit)
                uint8_t v = 0;
                if (bit_depth == 8) {
                    v = row[sx];
                } else if (bit_depth == 16) {
                    v = row[sx * 2u];
                } else if (bit_depth == 4) {
                    const uint8_t byte = row[sx >> 1];
                    const uint8_t nib = (sx & 1u) ? (byte & 0x0Fu) : (byte >> 4);
                    v = static_cast<uint8_t>(nib * 17u);
                } else if (bit_depth == 2) {
                    const uint8_t byte = row[sx >> 2];
                    const uint8_t shift = static_cast<uint8_t>(6u - 2u * (sx & 3u));
                    const uint8_t tw = static_cast<uint8_t>((byte >> shift) & 0x03u);
                    v = static_cast<uint8_t>(tw * 85u);
                } else { // 1-bit
                    const uint8_t byte = row[sx >> 3];
                    const uint8_t shift = static_cast<uint8_t>(7u - (sx & 7u));
                    v = ((byte >> shift) & 0x01u) ? 255u : 0u;
                }
                r = g = b = v;
                break;
            }
            case 4: { // Grayscale + Alpha (8 or 16 bit; strip alpha)
                const uint8_t v = (bit_depth == 8) ? row[sx * 2u] : row[sx * 4u];
                r = g = b = v;
                break;
            }
            default:
                r = g = b = 0;
                break;
        }
    };

    auto finish_scanline = [&]() -> bool {
        if (cur_sy >= src_h) return true;
        uint8_t*       cur  = cur_row.get();
        const uint8_t* prev = prev_row.get();

        switch (cur_filter) {
            case 0: // None
                break;
            case 1: // Sub
                for (size_t i = bpp_filter; i < raw_rowbytes; ++i) {
                    cur[i] = static_cast<uint8_t>(cur[i] + cur[i - bpp_filter]);
                }
                break;
            case 2: // Up
                for (size_t i = 0; i < raw_rowbytes; ++i) {
                    cur[i] = static_cast<uint8_t>(cur[i] + prev[i]);
                }
                break;
            case 3: // Average
                for (size_t i = 0; i < raw_rowbytes; ++i) {
                    const int a = (i >= bpp_filter) ? cur[i - bpp_filter] : 0;
                    const int b = prev[i];
                    cur[i] = static_cast<uint8_t>(cur[i] + ((a + b) >> 1));
                }
                break;
            case 4: // Paeth
                for (size_t i = 0; i < raw_rowbytes; ++i) {
                    const int a = (i >= bpp_filter) ? cur[i - bpp_filter] : 0;
                    const int b = prev[i];
                    const int c = (i >= bpp_filter) ? prev[i - bpp_filter] : 0;
                    cur[i] = static_cast<uint8_t>(cur[i] + paeth_predictor(a, b, c));
                }
                break;
            default:
                decode_err = true;
                return false;
        }

        while (next_dst_y < dst_h &&
               ((static_cast<uint32_t>(next_dst_y) * src_h) / dst_h) == cur_sy) {
            for (uint16_t dx = 0; dx < dst_w; ++dx) {
                const uint32_t sx = (static_cast<uint32_t>(dx) * src_w) / dst_w;
                uint8_t r = 0, g = 0, b = 0;
                sample_rgb(sx, r, g, b);
                out_row[dx] = pack_argb1555(r, g, b);
            }
            if (std::fwrite(out_row.get(), sizeof(uint16_t), dst_w, out_fp.get()) != dst_w) {
                write_ok = false;
                return false;
            }
            ++next_dst_y;
        }

        std::swap(cur_row, prev_row);
        ++cur_sy;
        return true;
    };

    auto on_inflated = [&](const uint8_t* ptr, size_t n) -> bool {
        size_t off = 0;
        while (off < n && cur_sy < src_h) {
            if (!have_filter) {
                cur_filter  = ptr[off++];
                have_filter = true;
                row_filled  = 0;
                continue;
            }
            const size_t take = std::min<size_t>(n - off, raw_rowbytes - row_filled);
            std::memcpy(cur_row.get() + row_filled, ptr + off, take);
            row_filled += take;
            off        += take;
            if (row_filled == raw_rowbytes) {
                have_filter = false;
                row_filled  = 0;
                if (!finish_scanline()) return false;
            }
        }
        return true;
    };

    auto skip_bytes = [&](uint32_t n) -> bool {
        if (n == 0) return true;
        return std::fseek(in_fp.get(), static_cast<long>(n), SEEK_CUR) == 0;
    };

    bool saw_iend = false;
    while (!saw_iend && !decode_err && !out_oom && write_ok) {
        uint8_t chdr[8]{};
        if (std::fread(chdr, 1, 8, in_fp.get()) != 8) {
            decode_err = true;
            break;
        }
        const uint32_t clen = read_be32(chdr);
        if (clen > 0x7FFFFFF0u) {
            decode_err = true;
            break;
        }
        const bool is_ihdr = (std::memcmp(chdr + 4, "IHDR", 4) == 0);
        const bool is_plte = (std::memcmp(chdr + 4, "PLTE", 4) == 0);
        const bool is_idat = (std::memcmp(chdr + 4, "IDAT", 4) == 0);
        const bool is_iend = (std::memcmp(chdr + 4, "IEND", 4) == 0);

        if (is_ihdr) {
            if (have_ihdr || clen != 13) { decode_err = true; break; }
            uint8_t ihdr[13]{};
            if (std::fread(ihdr, 1, 13, in_fp.get()) != 13 || !skip_bytes(4)) {
                decode_err = true;
                break;
            }
            src_w      = read_be32(ihdr + 0);
            src_h      = read_be32(ihdr + 4);
            bit_depth  = ihdr[8];
            color_type = ihdr[9];
            const uint8_t comp      = ihdr[10];
            const uint8_t filter    = ihdr[11];
            const uint8_t interlace = ihdr[12];

            if (src_w == 0 || src_h == 0 || src_w > 4096 || src_h > 4096 ||
                comp != 0 || filter != 0 || interlace != 0) {
                decode_err = true;
                break;
            }

            bool valid_fmt = false;
            switch (color_type) {
                case 0: channels = 1; valid_fmt = (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8 || bit_depth == 16); break;
                case 2: channels = 3; valid_fmt = (bit_depth == 8 || bit_depth == 16); break;
                case 3: channels = 1; valid_fmt = (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8); break;
                case 4: channels = 2; valid_fmt = (bit_depth == 8 || bit_depth == 16); break;
                case 6: channels = 4; valid_fmt = (bit_depth == 8 || bit_depth == 16); break;
                default: valid_fmt = false; break;
            }
            if (!valid_fmt) { decode_err = true; break; }

            const uint64_t bits_per_pixel = static_cast<uint64_t>(channels) * bit_depth;
            raw_rowbytes = static_cast<size_t>((static_cast<uint64_t>(src_w) * bits_per_pixel + 7u) / 8u);
            bpp_filter   = static_cast<uint32_t>(std::max<uint64_t>(1u, bits_per_pixel / 8u));
            if (raw_rowbytes == 0 || raw_rowbytes > 16384u) {
                decode_err = true;
                break;
            }

            const float scale = std::min(static_cast<float>(target_w) / src_w,
                                         static_cast<float>(target_h) / src_h);
            dst_w = std::clamp<uint16_t>(static_cast<uint16_t>(src_w * scale), 1, target_w);
            dst_h = std::clamp<uint16_t>(static_cast<uint16_t>(src_h * scale), 1, target_h);
            have_ihdr = true;
        } else if (is_plte) {
            if (!have_ihdr || clen == 0 || clen > 768 || (clen % 3u) != 0u) {
                decode_err = true;
                break;
            }
            if (color_type == 3) {
                plte.reset(new (std::nothrow) uint8_t[768]());
                if (!plte) { out_oom = true; break; }
                if (std::fread(plte.get(), 1, clen, in_fp.get()) != clen || !skip_bytes(4)) {
                    decode_err = true;
                    break;
                }
                plte_entries = static_cast<uint16_t>(clen / 3u);
                have_plte    = true;
            } else {
                if (!skip_bytes(clen + 4u)) { decode_err = true; break; }
            }
        } else if (is_idat) {
            if (!have_ihdr || (color_type == 3 && !have_plte)) {
                decode_err = true;
                break;
            }
            if (!idats_started) {
                cur_row.reset(new (std::nothrow) uint8_t[raw_rowbytes]());
                prev_row.reset(new (std::nothrow) uint8_t[raw_rowbytes]());
                out_row.reset(new (std::nothrow) uint16_t[dst_w]());
                inflater.reset(new (std::nothrow) PagedInflater());
                if (!cur_row || !prev_row || !out_row || !inflater ||
                    !inflater->init(PagedInflater::Mode::Zlib)) {
                    out_oom = true;
                    break;
                }
                out_fp = LocalScopedFile(std::fopen(dst_tmp_raw, "wb"));
                if (!out_fp) {
                    write_ok = false;
                    break;
                }
                std::setvbuf(out_fp.get(), nullptr, _IONBF, 0);
                struct { char magic[4]; uint16_t w; uint16_t h; } hdr{ {'G','B','A','R'}, dst_w, dst_h };
                if (std::fwrite(&hdr, sizeof(hdr), 1, out_fp.get()) != 1) {
                    write_ok = false;
                    break;
                }
                idats_started = true;
            }

            uint32_t rem = clen;
            while (rem > 0 && !decode_err && write_ok) {
                const size_t want = std::min<size_t>(rem, 1024u);
                if (std::fread(io_buf.get(), 1, want, in_fp.get()) != want) {
                    decode_err = true;
                    break;
                }
                rem -= static_cast<uint32_t>(want);
                if (!stream_done) {
                    const auto st = inflater->feed(io_buf.get(), want, on_inflated);
                    if (st == PagedInflater::Status::StreamEnd) {
                        stream_done = true;
                    } else if (st == PagedInflater::Status::OutOfMemory) {
                        out_oom = true;
                        break;
                    } else if (st == PagedInflater::Status::Aborted) {
                        if (!decode_err) write_ok = false;
                        break;
                    } else if (st != PagedInflater::Status::Ok) {
                        decode_err = true;
                        break;
                    }
                }
            }
            if (!decode_err && write_ok && !out_oom && !skip_bytes(4)) {
                decode_err = true;
                break;
            }
        } else if (is_iend) {
            if (!skip_bytes(clen + 4u)) { decode_err = true; break; }
            saw_iend = true;
        } else {
            if (!skip_bytes(clen + 4u)) { decode_err = true; break; }
        }
    }

    if (out_fp && !out_oom && !decode_err && write_ok && idats_started &&
        cur_sy == src_h && next_dst_y == dst_h) {
        std::fflush(out_fp.get());
        fsync(fileno(out_fp.get()));
    }
    out_fp = LocalScopedFile();
    inflater.reset();

    if (out_oom || decode_err || !write_ok || !idats_started || cur_sy != src_h || next_dst_y != dst_h) {
        std::remove(dst_tmp_raw);
        return false;
    }

    out_w = dst_w;
    out_h = dst_h;
    return true;
}

} // namespace gamebub::net
