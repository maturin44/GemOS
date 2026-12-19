#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace gamebub::net {

// Streaming RFC 1951 (DEFLATE) / RFC 1950 (zlib) / RFC 1952 (gzip) decompressor whose
// 32 KiB LZ77 sliding window is split across four independent 8 KiB heap pages.
//
// Why this exists on ESP32-S3 without PSRAM:
//   ESP-IDF splits internal SRAM into multiple non-coalescing pools (DIRAM, recycled
//   ROM stack ~25.5 KiB, and Level-9 DRAM capped at 31,744 B max block). Standard zlib
//   allocates its 32,768-byte sliding window as a single contiguous malloc(), failing
//   with Z_MEM_ERROR (-4) whenever the primary DIRAM pool has < 33 KiB contiguous even
//   while 90+ KiB of total internal SRAM is free across the pools. Splitting the window
//   into 4 x 8 KiB pages drops the peak contiguous allocation to 8,192 bytes.
class PagedInflater {
public:
    enum class Mode : uint8_t {
        RawDeflate = 0,
        Zlib       = 1,
        Gzip       = 2,
    };

    enum class Status : uint8_t {
        Ok = 0,
        StreamEnd,
        OutOfMemory,
        DataError,
        Aborted,
    };

    static constexpr size_t PAGE_SHIFT = 13; // 8,192 B per page
    static constexpr size_t PAGE_SIZE  = 1u << PAGE_SHIFT;
    static constexpr size_t PAGE_MASK  = PAGE_SIZE - 1u;
    static constexpr size_t NUM_PAGES  = 4;  // 4 x 8 KiB = 32 KiB full RFC 1951 window
    static constexpr size_t WIN_SIZE   = PAGE_SIZE * NUM_PAGES;
    static constexpr size_t WIN_MASK   = WIN_SIZE - 1u;

    PagedInflater() = default;
    ~PagedInflater();

    PagedInflater(const PagedInflater&) = delete;
    PagedInflater& operator=(const PagedInflater&) = delete;

    // Allocates the four 8 KiB window pages and initializes state for the given wrapper.
    // Returns false (and sets oom() == true) on allocation failure.
    bool init(Mode mode);

    // Releases all window pages and resets state.
    void reset();

    // Feed a chunk of compressed input bytes. Calls on_out(ptr, len) with decompressed
    // batches (up to 512 bytes each). Returning false from on_out aborts immediately with
    // Status::Aborted.
    Status feed(const uint8_t* data, size_t len,
                const std::function<bool(const uint8_t*, size_t)>& on_out);

    bool finished() const { return state_ == State::Done; }
    bool oom() const { return oom_; }
    uint32_t total_out() const { return total_out_; }

private:
    static constexpr uint8_t  FAST_BITS = 8;
    static constexpr size_t   FAST_SIZE = 1u << FAST_BITS;
    static constexpr uint16_t MAX_BITS  = 15;

    struct HuffTable {
        uint16_t count[MAX_BITS + 1]{};
        uint16_t fast[FAST_SIZE]{}; // 0 = slow path, else (len << 10) | sym
        uint16_t* syms{nullptr};
        uint16_t max_syms{0};
    };

    enum class State : uint8_t {
        Uninitialized = 0,
        ZlibHdr0,
        ZlibHdr1,
        GzipHdr,
        GzipExtraLen0,
        GzipExtraLen1,
        GzipExtraSkip,
        GzipNameSkip,
        GzipCommentSkip,
        GzipHcrcSkip,
        BlockHdr,
        StoredLen,
        StoredCopy,
        DynCounts,
        DynCodeLens,
        DynTreeLens,
        DecodeLitLen,
        DecodeLenExtra,
        DecodeDist,
        DecodeDistExtra,
        CopyMatch,
        Trailer,
        Done,
        Error,
    };

    Mode    mode_{Mode::RawDeflate};
    State   state_{State::Uninitialized};
    bool    oom_{false};
    bool    bfinal_{false};

    uint8_t* pages_[NUM_PAGES]{};
    uint32_t win_pos_{0};
    uint32_t total_out_{0};
    uint32_t checksum_{0}; // CRC32 for gzip, Adler32 for zlib

    // Input bit accumulator (LSB-first for DEFLATE)
    uint64_t bitbuf_{0};
    int      bitcnt_{0};

    // Header / trailer scratch
    uint8_t  hdr_buf_[10]{};
    uint8_t  hdr_pos_{0};
    uint8_t  gzip_flg_{0};
    uint16_t gzip_extra_rem_{0};
    uint8_t  zlib_cmf_{0};
    uint16_t stored_rem_{0};

    // Dynamic Huffman build state
    uint16_t hlit_{0};
    uint16_t hdist_{0};
    uint8_t  hclen_{0};
    uint16_t code_idx_{0};
    uint8_t  code_lens_[288 + 32]{};
    uint8_t  cl_lens_[19]{};

    // Active Huffman tables (symbol arrays embedded directly to avoid tiny mallocs)
    uint16_t  litlen_syms_[288]{};
    uint16_t  dist_syms_[32]{};
    uint16_t  cl_syms_[19]{};
    HuffTable litlen_tbl_{};
    HuffTable dist_tbl_{};
    HuffTable cl_tbl_{};

    // Active LZ77 match copy state
    uint16_t match_len_{0};
    uint16_t match_dist_{0};
    uint8_t  pending_len_idx_{0};
    uint8_t  pending_dist_idx_{0};

    // Output batching buffer (reduces callback & fwrite overhead)
    static constexpr size_t OUT_BATCH_SIZE = 512;
    uint8_t out_batch_[OUT_BATCH_SIZE]{};
    size_t  out_batch_len_{0};

    bool build_huff(HuffTable& tbl, const uint8_t* lens, uint16_t num_syms);
    void build_fixed_tables();
    // Returns >= 0 decoded symbol, -1 if more input bits are needed, -2 on invalid code
    int  decode_huff(const HuffTable& tbl);
    bool emit_byte(uint8_t b, const std::function<bool(const uint8_t*, size_t)>& on_out);
    bool flush_out(const std::function<bool(const uint8_t*, size_t)>& on_out);
    void update_checksum(const uint8_t* buf, size_t len);
    inline void drop_bits(int n) {
        bitbuf_ >>= n;
        bitcnt_ -= n;
    }
    inline void align_to_byte() {
        const int rem = bitcnt_ & 7;
        if (rem) drop_bits(rem);
    }
    inline bool read_aligned_byte(const uint8_t* data, size_t len, size_t& pos, uint8_t& out) {
        if (bitcnt_ >= 8) {
            out = static_cast<uint8_t>(bitbuf_ & 0xFFu);
            drop_bits(8);
            return true;
        }
        if (pos < len) {
            out = data[pos++];
            return true;
        }
        return false;
    }
};

// Streaming non-interlaced PNG -> GBAR ARGB1555 decoder built on PagedInflater.
// Peak single contiguous allocation is <= 8,192 bytes for normal box-art PNGs (<= 16 KiB
// even for 4096px wide RGBA PNGs), completely eliminating libpng/zlib's 32 KiB contiguous
// malloc requirement.
bool decode_png_to_raw_paged(const char* src_png, const char* dst_tmp_raw,
                             uint16_t target_w, uint16_t target_h,
                             uint16_t& out_w, uint16_t& out_h, bool& out_oom);

} // namespace gamebub::net
