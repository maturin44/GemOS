#include "net/scraper.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"
#include "version.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include <sys/stat.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/task.h>
#include <png.h>
#include <zlib.h>

namespace gamebub::net {

static constexpr const char* TAG = "scraper";
static constexpr const char* TMP_PNG_PATH = "/sdcard/art/.tmp.png";

namespace {

using ScopedLock = core::ScopedMutex;

bool contains_ci_raw(const char* haystack, size_t hlen, const char* needle) {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || hlen < nlen) return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        bool ok = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

bool contains_ci(const std::string& haystack, const char* needle) {
    return contains_ci_raw(haystack.data(), haystack.size(), needle);
}

// Raw streaming download context used while TLS is open (zero zlib / JSON memory overhead)
struct RawFileDownloadCtx {
    FILE*                    fp{nullptr};
    bool                     write_ok{true};
    size_t                   rx_bytes{0};
    const std::atomic<bool>* abort_flag{nullptr};
};

esp_err_t raw_file_http_event_handler(esp_http_client_event_t* evt) {
    auto* ctx = static_cast<RawFileDownloadCtx*>(evt->user_data);
    if (!ctx) return ESP_OK;
    if (ctx->abort_flag && ctx->abort_flag->load(std::memory_order_relaxed)) {
        ctx->write_ok = false;
        return ESP_FAIL;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if (esp_http_client_get_status_code(evt->client) == 200 && ctx->fp && ctx->write_ok) {
            size_t n = static_cast<size_t>(evt->data_len);
            if (std::fwrite(evt->data, 1, n, ctx->fp) != n) {
                ctx->write_ok = false;
            } else {
                ctx->rx_bytes += n;
            }
        }
    }
    return ESP_OK;
}

// Offline streaming parser for GitHub git/trees/master:Named_Boxarts JSON with
// gzip decompression (runs AFTER TLS session is closed, avoiding ~100 KiB peak SRAM).
struct TreeIndexCtx {
    FILE*  fp{nullptr};
    bool   write_ok{true};
    size_t count{0};

    bool     is_gzip{false};
    bool     checked_magic{false};
    bool     z_init{false};
    bool     z_done{false};
    bool     z_err{false};
    z_stream zs{};
    uint8_t  in_buf[1024]{};
    uint8_t  inflate_buf[1024]{};
    char     out_buf[2048]{};
    size_t   out_pos{0};

    enum class State {
        ScanKey, MatchPathKey, SkipStr, SkipStrEscape,
        ScanColon, ScanQuote, CollectVal, Escape
    } state{State::ScanKey};
    char   key_buf[8]{};
    size_t key_pos{0};
    char   val_buf[240]{};
    size_t val_len{0};

    ~TreeIndexCtx() {
        if (z_init) {
            inflateEnd(&zs);
            z_init = false;
        }
    }

    void flush_out() {
        if (!fp || !write_ok || out_pos == 0) return;
        if (std::fwrite(out_buf, 1, out_pos, fp) != out_pos) {
            write_ok = false;
        }
        out_pos = 0;
    }

    void write_out(const char* p, size_t n) {
        if (!write_ok || n == 0) return;
        if (out_pos + n > sizeof(out_buf)) {
            flush_out();
            if (!write_ok) return;
        }
        if (n >= sizeof(out_buf)) {
            if (std::fwrite(p, 1, n, fp) != n) write_ok = false;
        } else {
            std::memcpy(out_buf + out_pos, p, n);
            out_pos += n;
        }
    }

    void feed_raw(const uint8_t* data, size_t len) {
        if (len == 0 || !write_ok || z_err || z_done) return;

        if (!checked_magic) {
            checked_magic = true;
            if (len >= 2 && data[0] == 0x1F && data[1] == 0x8B) {
                is_gzip = true;
            }
        }

        if (!is_gzip) {
            feed_json(reinterpret_cast<const char*>(data), len);
            return;
        }

        if (!z_init) {
            std::memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
                ESP_LOGW(TAG, "zlib inflateInit2 failed (free=%u, largest=%u)",
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                z_err = true;
                return;
            }
            z_init = true;
        }

        zs.next_in  = const_cast<Bytef*>(data);
        zs.avail_in = static_cast<uInt>(len);
        while (zs.avail_in > 0 && write_ok && !z_err && !z_done) {
            uInt prev_in = zs.avail_in;
            zs.next_out  = inflate_buf;
            zs.avail_out = sizeof(inflate_buf);
            int ret = inflate(&zs, Z_NO_FLUSH);
            size_t produced = sizeof(inflate_buf) - zs.avail_out;
            if (produced > 0) {
                feed_json(reinterpret_cast<const char*>(inflate_buf), produced);
            }
            if (ret == Z_STREAM_END) {
                z_done = true;
                break;
            }
            if (ret == Z_BUF_ERROR) {
                if (produced == 0 && zs.avail_in == prev_in) {
                    break;
                }
                continue;
            }
            if (ret != Z_OK) {
                ESP_LOGW(TAG, "zlib inflate error %d", ret);
                z_err = true;
                break;
            }
        }
    }

    void feed_json(const char* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            char c = data[i];
            switch (state) {
                case State::ScanKey:
                    if (c == '"') {
                        key_pos = 0;
                        state = State::MatchPathKey;
                    }
                    break;
                case State::MatchPathKey:
                    if (c == '"') {
                        if (key_pos == 4 && std::memcmp(key_buf, "path", 4) == 0) {
                            state = State::ScanColon;
                        } else {
                            state = State::ScanKey;
                        }
                    } else if (c == '\\') {
                        state = State::SkipStrEscape;
                    } else if (key_pos < sizeof(key_buf)) {
                        key_buf[key_pos++] = c;
                    } else {
                        state = State::SkipStr;
                    }
                    break;
                case State::SkipStr:
                    if (c == '\\') {
                        state = State::SkipStrEscape;
                    } else if (c == '"') {
                        state = State::ScanKey;
                    }
                    break;
                case State::SkipStrEscape:
                    state = State::SkipStr;
                    break;
                case State::ScanColon:
                    if (c == ':') {
                        state = State::ScanQuote;
                    } else if (c == '"') {
                        key_pos = 0;
                        state = State::MatchPathKey;
                    } else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
                        state = State::ScanKey;
                    }
                    break;
                case State::ScanQuote:
                    if (c == '"') {
                        val_len = 0;
                        state = State::CollectVal;
                    } else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
                        state = State::ScanKey;
                    }
                    break;
                case State::CollectVal:
                    if (c == '\\') {
                        state = State::Escape;
                    } else if (c == '"') {
                        emit_path();
                        state = State::ScanKey;
                    } else if (val_len + 1 < sizeof(val_buf)) {
                        val_buf[val_len++] = c;
                    }
                    break;
                case State::Escape:
                    if (val_len + 1 < sizeof(val_buf)) {
                        val_buf[val_len++] = c;
                    }
                    state = State::CollectVal;
                    break;
            }
        }
    }

    void emit_path() {
        if (!fp || !write_ok || val_len < 5) return;
        val_buf[val_len] = '\0';
        if (std::strcmp(val_buf + val_len - 4, ".png") != 0) return;

        const char* name_start = val_buf;
        if (std::strncmp(val_buf, "Named_Boxarts/", 14) == 0) {
            name_start = val_buf + 14;
        }
        size_t name_len = static_cast<size_t>((val_buf + val_len - 4) - name_start);
        if (name_len == 0 ||
            std::memchr(name_start, '/', name_len) != nullptr ||
            std::memchr(name_start, '\n', name_len) != nullptr) {
            return;
        }
        write_out(name_start, name_len);
        const char nl = '\n';
        write_out(&nl, 1);
        if (write_ok) {
            ++count;
        }
    }
};

// Plain POD state for setjmp/longjmp-safe libpng decoding (zero C++ destructors in setjmp frame)
struct PngDecodeCtx {
    FILE*       fp{nullptr};
    FILE*       out{nullptr};
    png_structp png{nullptr};
    png_infop   info{nullptr};
    uint8_t*    row_buf{nullptr};
    uint16_t*   out_row{nullptr};
};

void png_decode_cleanup(PngDecodeCtx* ctx) {
    if (ctx->row_buf) { std::free(ctx->row_buf); ctx->row_buf = nullptr; }
    if (ctx->out_row) { std::free(ctx->out_row); ctx->out_row = nullptr; }
    if (ctx->out)     { std::fclose(ctx->out);   ctx->out     = nullptr; }
    if (ctx->png)     { png_destroy_read_struct(&ctx->png, ctx->info ? &ctx->info : nullptr, nullptr); }
    if (ctx->fp)      { std::fclose(ctx->fp);    ctx->fp      = nullptr; }
}

bool decode_png_to_raw_c(const char* src_png, const char* dst_tmp_raw,
                         uint16_t target_w, uint16_t target_h,
                         uint16_t& out_w, uint16_t& out_h) {
    PngDecodeCtx state{};
    PngDecodeCtx* volatile ctx = &state;

    ctx->fp = std::fopen(src_png, "rb");
    if (!ctx->fp) return false;

    ctx->png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!ctx->png) { png_decode_cleanup(ctx); return false; }

    ctx->info = png_create_info_struct(ctx->png);
    if (!ctx->info) { png_decode_cleanup(ctx); return false; }

    if (setjmp(png_jmpbuf(ctx->png))) {
        ESP_LOGW(TAG, "libpng decode error (free=%u, largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        png_decode_cleanup(ctx);
        std::remove(dst_tmp_raw);
        return false;
    }

    png_init_io(ctx->png, ctx->fp);
    png_read_info(ctx->png, ctx->info);

    uint32_t src_w = png_get_image_width(ctx->png, ctx->info);
    uint32_t src_h = png_get_image_height(ctx->png, ctx->info);
    int color_type = png_get_color_type(ctx->png, ctx->info);
    int bit_depth  = png_get_bit_depth(ctx->png, ctx->info);
    if (src_w == 0 || src_h == 0 || src_w > 2048 || src_h > 2048 ||
        png_get_interlace_type(ctx->png, ctx->info) != PNG_INTERLACE_NONE) {
        ESP_LOGW(TAG, "Unsupported PNG (%lux%lu, interlace=%d)",
                 static_cast<unsigned long>(src_w), static_cast<unsigned long>(src_h),
                 png_get_interlace_type(ctx->png, ctx->info));
        png_decode_cleanup(ctx);
        return false;
    }

    if (bit_depth == 16) png_set_strip_16(ctx->png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(ctx->png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(ctx->png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(ctx->png);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(ctx->png);
    png_read_update_info(ctx->png, ctx->info);

    size_t rowbytes = png_get_rowbytes(ctx->png, ctx->info);
    if (png_get_channels(ctx->png, ctx->info) != 3 || rowbytes == 0 || rowbytes > 8192) {
        png_decode_cleanup(ctx);
        return false;
    }

    float scale = std::min(static_cast<float>(target_w) / src_w, static_cast<float>(target_h) / src_h);
    uint16_t dst_w = std::max<uint16_t>(1, static_cast<uint16_t>(src_w * scale));
    uint16_t dst_h = std::max<uint16_t>(1, static_cast<uint16_t>(src_h * scale));

    ctx->row_buf = static_cast<uint8_t*>(std::malloc(rowbytes));
    ctx->out_row = static_cast<uint16_t*>(std::malloc(static_cast<size_t>(dst_w) * sizeof(uint16_t)));
    if (!ctx->row_buf || !ctx->out_row) {
        ESP_LOGW(TAG, "PNG row alloc failed (free=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        png_decode_cleanup(ctx);
        return false;
    }

    ctx->out = std::fopen(dst_tmp_raw, "wb");
    if (!ctx->out) {
        png_decode_cleanup(ctx);
        return false;
    }

    ArtHeader hdr{ {'G','B','A','R'}, dst_w, dst_h };
    bool write_ok = (std::fwrite(&hdr, sizeof(hdr), 1, ctx->out) == 1);

    uint16_t next_dst_y = 0;
    for (uint32_t sy = 0; sy < src_h && write_ok; ++sy) {
        png_read_row(ctx->png, ctx->row_buf, nullptr);
        while (next_dst_y < dst_h && ((static_cast<uint32_t>(next_dst_y) * src_h) / dst_h) == sy) {
            for (uint16_t dx = 0; dx < dst_w; ++dx) {
                uint32_t sx = (static_cast<uint32_t>(dx) * src_w) / dst_w;
                const uint8_t* p = ctx->row_buf + sx * 3;
                ctx->out_row[dx] = rev4::rgb888_to_argb1555(p[0], p[1], p[2], true);
            }
            if (std::fwrite(ctx->out_row, sizeof(uint16_t), dst_w, ctx->out) != dst_w) {
                write_ok = false;
                break;
            }
            ++next_dst_y;
        }
    }

    png_decode_cleanup(ctx);
    if (!write_ok) {
        std::remove(dst_tmp_raw);
        return false;
    }
    out_w = dst_w;
    out_h = dst_h;
    return true;
}

struct TokSlice {
    const char* ptr;
    uint8_t     len;
};

constexpr size_t MAX_TOKENS = 24;

struct StackTokens {
    char     buf[200];
    char     compact[200];
    TokSlice toks[MAX_TOKENS];
    size_t   count{0};
    size_t   compact_len{0};
};

// Map lowercase Roman numeral tokens ("ii".."x") to digits so e.g. "II" matches "2".
const char* map_roman_literal(const char* p, size_t len, uint8_t& out_len) {
    if (len == 1 && p[0] == 'v') { out_len = 1; return "5"; }
    if (len == 1 && p[0] == 'x') { out_len = 2; return "10"; }
    if (len == 2) {
        if (std::memcmp(p, "ii", 2) == 0) { out_len = 1; return "2"; }
        if (std::memcmp(p, "iv", 2) == 0) { out_len = 1; return "4"; }
        if (std::memcmp(p, "vi", 2) == 0) { out_len = 1; return "6"; }
        if (std::memcmp(p, "ix", 2) == 0) { out_len = 1; return "9"; }
    } else if (len == 3) {
        if (std::memcmp(p, "iii", 3) == 0) { out_len = 1; return "3"; }
        if (std::memcmp(p, "vii", 3) == 0) { out_len = 1; return "7"; }
    } else if (len == 4 && std::memcmp(p, "viii", 4) == 0) {
        out_len = 1;
        return "8";
    }
    return nullptr;
}

// Zero-allocation single-pass tokenizer: strips (...) / [...], lowercases, joins apostrophes,
// drops English articles, normalizes Roman numerals, and builds compact joined form.
void tokenize_title_stack(const char* src, size_t len, StackTokens& out) {
    out.count = 0;
    out.compact_len = 0;

    size_t buf_pos = 0;
    size_t tok_start = 0;
    int depth_p = 0;
    int depth_b = 0;

    auto append_tok = [&](const char* p, uint8_t tlen) {
        if (tlen == 0 || out.count >= MAX_TOKENS) return;
        out.toks[out.count++] = { p, tlen };
        size_t copy_n = std::min<size_t>(tlen, sizeof(out.compact) - 1 - out.compact_len);
        if (copy_n > 0) {
            std::memcpy(out.compact + out.compact_len, p, copy_n);
            out.compact_len += copy_n;
        }
    };

    auto flush = [&]() {
        size_t tlen = buf_pos - tok_start;
        if (tlen == 0) return;
        const char* p = out.buf + tok_start;
        if ((tlen == 3 && (std::memcmp(p, "the", 3) == 0 || std::memcmp(p, "and", 3) == 0)) ||
            (tlen == 1 && p[0] == 'a') ||
            (tlen == 2 && std::memcmp(p, "an", 2) == 0)) {
            buf_pos = tok_start;
            return;
        }
        uint8_t rlen = 0;
        if (const char* r = map_roman_literal(p, tlen, rlen)) {
            append_tok(r, rlen);
            buf_pos = tok_start;
            return;
        }
        append_tok(p, static_cast<uint8_t>(std::min<size_t>(tlen, 255)));
        tok_start = buf_pos;
    };

    for (size_t i = 0; i < len; ++i) {
        unsigned char uc = static_cast<unsigned char>(src[i]);
        if (uc == '(') { ++depth_p; flush(); continue; }
        if (uc == ')') { if (depth_p > 0) --depth_p; continue; }
        if (uc == '[') { ++depth_b; flush(); continue; }
        if (uc == ']') { if (depth_b > 0) --depth_b; continue; }
        if (depth_p > 0 || depth_b > 0) continue;

        if (std::isalnum(uc)) {
            if (buf_pos < sizeof(out.buf)) {
                out.buf[buf_pos++] = static_cast<char>(std::tolower(uc));
            }
        } else if (uc == '\'') {
            // Join apostrophes ("Link's" -> "links")
            continue;
        } else if (uc == 0xE2 && i + 2 < len &&
                   static_cast<unsigned char>(src[i + 1]) == 0x80 &&
                   (static_cast<unsigned char>(src[i + 2]) == 0x99 ||
                    static_cast<unsigned char>(src[i + 2]) == 0x98)) {
            // Join UTF-8 curly apostrophes
            i += 2;
            continue;
        } else {
            flush();
        }
    }
    flush();

    // If stripping articles removed everything (e.g. a title that is literally "A"), keep raw alnum
    if (out.count == 0) {
        buf_pos = 0;
        depth_p = depth_b = 0;
        for (size_t i = 0; i < len; ++i) {
            unsigned char uc = static_cast<unsigned char>(src[i]);
            if (uc == '(') { ++depth_p; continue; }
            if (uc == ')') { if (depth_p > 0) --depth_p; continue; }
            if (uc == '[') { ++depth_b; continue; }
            if (uc == ']') { if (depth_b > 0) --depth_b; continue; }
            if (depth_p == 0 && depth_b == 0 && std::isalnum(uc) && buf_pos < sizeof(out.buf)) {
                out.buf[buf_pos++] = static_cast<char>(std::tolower(uc));
            }
        }
        if (buf_pos > 0) {
            append_tok(out.buf, static_cast<uint8_t>(std::min<size_t>(buf_pos, 255)));
        }
    }
    out.compact[out.compact_len] = '\0';
}

bool tok_equal(const TokSlice& a, const TokSlice& b) {
    return a.len == b.len && std::memcmp(a.ptr, b.ptr, a.len) == 0;
}

bool mem_contains(const char* hay, size_t hlen, const char* needle, size_t nlen) {
    if (nlen == 0 || hlen < nlen) return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        if (hay[i] == needle[0] && std::memcmp(hay + i, needle, nlen) == 0) return true;
    }
    return false;
}

} // namespace

const char* BoxArtScraper::libretro_system_dir(core::SystemType sys) {
    switch (sys) {
        case core::SystemType::GB:   return "Nintendo - Game Boy";
        case core::SystemType::GBC:  return "Nintendo - Game Boy Color";
        case core::SystemType::GBA:  return "Nintendo - Game Boy Advance";
        case core::SystemType::NES:  return "Nintendo - Nintendo Entertainment System";
        case core::SystemType::SNES: return "Nintendo - Super Nintendo Entertainment System";
        case core::SystemType::N64:  return "Nintendo - Nintendo 64";
        default: return nullptr;
    }
}

const char* BoxArtScraper::short_system_dir(core::SystemType sys) {
    switch (sys) {
        case core::SystemType::GB:   return "gb";
        case core::SystemType::GBC:  return "gbc";
        case core::SystemType::GBA:  return "gba";
        case core::SystemType::NES:  return "nes";
        case core::SystemType::SNES: return "snes";
        case core::SystemType::N64:  return "n64";
        default: return "other";
    }
}

std::string BoxArtScraper::strip_extension(const char* filename) {
    std::string s(filename ? filename : "");
    size_t dot = s.find_last_of('.');
    if (dot != std::string::npos) s.resize(dot);
    return s;
}

std::string BoxArtScraper::art_path_for(core::SystemType sys, const char* rom_stem) {
    return std::string("/sdcard/art/") + short_system_dir(sys) + "/" + rom_stem + ".raw";
}

std::string BoxArtScraper::index_path_for(core::SystemType sys) {
    return std::string("/sdcard/art/") + short_system_dir(sys) + "/.index_v2.txt";
}

std::string BoxArtScraper::sanitize_libretro_name(const std::string& name) {
    std::string out = name;
    const char* bad = "&*/:`<>?\\|\"";
    for (char& c : out) if (std::strchr(bad, c)) c = '_';
    return out;
}

std::string BoxArtScraper::strip_tags(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    int depth_p = 0, depth_b = 0;
    for (char c : name) {
        if (c == '(') { ++depth_p; continue; }
        if (c == ')') { if (depth_p > 0) --depth_p; continue; }
        if (c == '[') { ++depth_b; continue; }
        if (c == ']') { if (depth_b > 0) --depth_b; continue; }
        if (depth_p == 0 && depth_b == 0) out.push_back(c);
    }
    std::string collapsed;
    collapsed.reserve(out.size());
    bool prev_space = true;
    for (char c : out) {
        if (c == '_' || std::isspace(static_cast<unsigned char>(c))) {
            if (!prev_space) {
                collapsed.push_back(' ');
                prev_space = true;
            }
        } else {
            collapsed.push_back(c);
            prev_space = false;
        }
    }
    while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
    return collapsed;
}

std::string BoxArtScraper::shift_leading_article(const std::string& name) {
    static constexpr const char* kArticles[] = { "The ", "A ", "An " };
    for (const char* art : kArticles) {
        const size_t alen = std::strlen(art);
        if (name.size() <= alen) continue;
        bool match = true;
        for (size_t i = 0; i < alen; ++i) {
            if (std::tolower(static_cast<unsigned char>(name[i])) !=
                std::tolower(static_cast<unsigned char>(art[i]))) {
                match = false;
                break;
            }
        }
        if (!match) continue;
        std::string rest = name.substr(alen);
        std::string art_word(art, alen - 1);
        size_t sep = rest.find(" - ");
        if (sep != std::string::npos) {
            return rest.substr(0, sep) + ", " + art_word + rest.substr(sep);
        }
        return rest + ", " + art_word;
    }
    return {};
}

std::string BoxArtScraper::url_encode(const std::string& s) {
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' ||
            c == '(' || c == ')' || c == ',') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(HEX[c >> 4]);
            out.push_back(HEX[c & 0x0F]);
        }
    }
    return out;
}

esp_err_t BoxArtScraper::start(DoneCallback on_done, BusyCallback on_busy) {
    on_done_ = std::move(on_done);
    on_busy_ = std::move(on_busy);
    esp_log_level_set("esp-x509-crt-bundle", ESP_LOG_WARN);
    if (!state_mtx_)  state_mtx_  = xSemaphoreCreateMutex();
    if (!scrape_mtx_) scrape_mtx_ = xSemaphoreCreateMutex();
    if (!work_sem_)   work_sem_   = xSemaphoreCreateBinary();
    if (!state_mtx_ || !scrape_mtx_ || !work_sem_) return ESP_ERR_NO_MEM;
    BaseType_t ok = xTaskCreatePinnedToCore(&worker_task, "art_scraper", 12 * 1024, this, 3, nullptr, 0);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

bool BoxArtScraper::enqueue(core::SystemType sys, const char* rom_stem, bool high_priority) {
    if (!work_sem_ || !libretro_system_dir(sys) || !rom_stem || !rom_stem[0]) return false;
    std::string path = art_path_for(sys, rom_stem);
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) return false;

    ScrapeJob job{};
    job.system = sys;
    std::strncpy(job.rom_stem, rom_stem, sizeof(job.rom_stem) - 1);

    auto same_job = [](const ScrapeJob& a, const ScrapeJob& b) {
        return a.system == b.system && std::strcmp(a.rom_stem, b.rom_stem) == 0;
    };

    bool signaled = false;
    {
        ScopedLock lock(state_mtx_);
        if (attempted_.count(path)) return false;
        if (active_path_ == path) return false;

        if (high_priority) {
            // Always replace any unstarted cursor selection so rapid scrolling never stalls or drops
            priority_job_     = job;
            has_priority_job_ = true;
            for (auto it = prefetch_queue_.begin(); it != prefetch_queue_.end(); ) {
                if (same_job(*it, job)) it = prefetch_queue_.erase(it);
                else ++it;
            }
            signaled = true;
        } else {
            if (has_priority_job_ && same_job(priority_job_, job)) return false;
            for (const auto& queued : prefetch_queue_) {
                if (same_job(queued, job)) return false;
            }
            if (prefetch_queue_.size() >= MAX_PREFETCH_QUEUE) {
                prefetch_queue_.pop_front();
            }
            prefetch_queue_.push_back(job);
            signaled = true;
        }
    }

    if (signaled) {
        xSemaphoreGive(work_sem_);
    }
    return signaled;
}

bool BoxArtScraper::is_cached(core::SystemType sys, const char* rom_stem) const {
    if (!libretro_system_dir(sys)) return true;
    struct stat st{};
    return stat(art_path_for(sys, rom_stem).c_str(), &st) == 0;
}

bool BoxArtScraper::scrape_sync(core::SystemType sys, const char* rom_stem) {
    if (!libretro_system_dir(sys) || !rom_stem || !rom_stem[0]) return false;
    if (is_cached(sys, rom_stem)) return true;
    ScrapeJob job{};
    job.system = sys;
    std::strncpy(job.rom_stem, rom_stem, sizeof(job.rom_stem) - 1);

    ScrapeOutcome outcome = ScrapeOutcome::NotFound;
    {
        ScopedLock lock(scrape_mtx_);
        outcome = process_job(job);
    }
    if (outcome == ScrapeOutcome::NotFound) {
        ScopedLock lock(state_mtx_);
        if (attempted_.size() >= MAX_ATTEMPTED_CACHE) attempted_.clear();
        attempted_.insert(art_path_for(sys, rom_stem));
    }
    return outcome == ScrapeOutcome::Found;
}

void BoxArtScraper::disconnect_now() {
    if (!work_sem_) return;
    {
        ScopedLock lock(state_mtx_);
        disconnect_req_   = true;
        has_priority_job_ = false;
        prefetch_queue_.clear();
    }
    xSemaphoreGive(work_sem_);
}

void BoxArtScraper::disconnect_and_wait(uint32_t timeout_ms) {
    if (!work_sem_ || !scrape_mtx_) return;
    abort_active_.store(true, std::memory_order_release);
    disconnect_now();
    if (xSemaphoreTake(scrape_mtx_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        reset_http_client();
        xSemaphoreGive(scrape_mtx_);
    } else {
        ESP_LOGW(TAG, "Timed out waiting for scraper idle before SD unmount");
    }
    abort_active_.store(false, std::memory_order_release);
}

void BoxArtScraper::clear_attempted_cache() {
    if (!state_mtx_) return;
    ScopedLock lock(state_mtx_);
    attempted_.clear();
    index_retry_after_us_.clear();
}

void BoxArtScraper::worker_task(void* arg) {
    auto* self = static_cast<BoxArtScraper*>(arg);
    bool wifi_boosted = false;
    int64_t last_work_us = 0;

    auto set_boost = [&](bool active) {
        if (wifi_boosted != active) {
            wifi_boosted = active;
            if (self->on_busy_) self->on_busy_(active);
        }
    };

    while (true) {
        ScrapeJob job{};
        bool has_job = false;
        bool do_disconnect = false;

        {
            ScopedLock lock(self->state_mtx_);
            if (self->disconnect_req_) {
                self->disconnect_req_ = false;
                do_disconnect = true;
            } else if (self->has_priority_job_) {
                job = self->priority_job_;
                self->has_priority_job_ = false;
                self->active_path_ = art_path_for(job.system, job.rom_stem);
                has_job = true;
            } else if (!self->prefetch_queue_.empty()) {
                job = self->prefetch_queue_.front();
                self->prefetch_queue_.pop_front();
                self->active_path_ = art_path_for(job.system, job.rom_stem);
                has_job = true;
            }
        }

        if (do_disconnect) {
            ScopedLock lock(self->scrape_mtx_);
            if (self->http_client_) {
                ESP_LOGI(TAG, "Closing TLS keep-alive on sleep/launch");
                self->reset_http_client();
            }
            set_boost(false);
            continue;
        }

        if (has_job) {
            set_boost(true);
            ScrapeOutcome outcome = ScrapeOutcome::NotFound;
            {
                ScopedLock lock(self->scrape_mtx_);
                outcome = self->process_job(job);
            }
            std::string path = art_path_for(job.system, job.rom_stem);
            {
                ScopedLock lock(self->state_mtx_);
                self->active_path_.clear();
                if (outcome == ScrapeOutcome::NotFound) {
                    if (self->attempted_.size() >= MAX_ATTEMPTED_CACHE) self->attempted_.clear();
                    self->attempted_.insert(path);
                }
            }
            last_work_us = esp_timer_get_time();
            if (self->on_done_) self->on_done_(path, outcome == ScrapeOutcome::Found);
            continue;
        }

        // Queue is currently empty: restore Wi-Fi power save after 3s idle, close TLS after 15s idle
        TickType_t wait_ticks = portMAX_DELAY;
        if (wifi_boosted) {
            wait_ticks = pdMS_TO_TICKS(3000);
        } else if (self->http_client_) {
            int64_t elapsed_ms = (esp_timer_get_time() - last_work_us) / 1000;
            int64_t rem_ms = 15000 - elapsed_ms;
            wait_ticks = pdMS_TO_TICKS(rem_ms > 200 ? static_cast<uint32_t>(rem_ms) : 200u);
        }

        if (xSemaphoreTake(self->work_sem_, wait_ticks) == pdFALSE) {
            int64_t idle_ms = (esp_timer_get_time() - last_work_us) / 1000;
            if (wifi_boosted && idle_ms >= 2900) {
                set_boost(false);
            }
            if (self->http_client_ && idle_ms >= 14800) {
                ScopedLock lock(self->scrape_mtx_);
                if (self->http_client_) {
                    ESP_LOGI(TAG, "Scraper idle 15s, closing TLS keep-alive");
                    self->reset_http_client();
                }
            }
        }
    }
}

esp_err_t BoxArtScraper::http_event_handler(esp_http_client_event_t* evt) {
    auto* self = static_cast<BoxArtScraper*>(evt->user_data);
    if (!self) return ESP_OK;
    if (self->abort_active_.load(std::memory_order_relaxed)) {
        self->dl_ctx_.write_ok = false;
        return ESP_FAIL;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        int status = esp_http_client_get_status_code(evt->client);
        if (status == 200 && self->dl_ctx_.fp) {
            size_t w = std::fwrite(evt->data, 1, static_cast<size_t>(evt->data_len), self->dl_ctx_.fp);
            self->dl_ctx_.total += w;
            if (w != static_cast<size_t>(evt->data_len)) self->dl_ctx_.write_ok = false;
        }
    }
    return ESP_OK;
}

bool BoxArtScraper::ensure_http_client(const std::string& url) {
    if (http_client_) {
        return esp_http_client_set_url(http_client_, url.c_str()) == ESP_OK;
    }
    esp_http_client_config_t cfg{};
    cfg.url                   = url.c_str();
    cfg.event_handler         = &BoxArtScraper::http_event_handler;
    cfg.user_data             = this;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.timeout_ms            = 6000;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 3;
    cfg.keep_alive_enable     = true;
    cfg.keep_alive_idle       = 30;
    cfg.keep_alive_interval   = 5;
    cfg.keep_alive_count      = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    http_client_ = esp_http_client_init(&cfg);
    return http_client_ != nullptr;
}

void BoxArtScraper::reset_http_client() {
    if (http_client_) {
        esp_http_client_cleanup(http_client_);
        http_client_ = nullptr;
    }
}

BoxArtScraper::DownloadStatus BoxArtScraper::download_to_file(const std::string& url, const char* tmp_path) {
    if (abort_active_.load(std::memory_order_relaxed)) return DownloadStatus::TransportError;
    mkdir("/sdcard/art", 0755);

    static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

    std::string cur_url = url;
    for (int hop = 0; hop < 3; ++hop) {
        bool followed_symlink = false;

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (abort_active_.load(std::memory_order_relaxed)) return DownloadStatus::TransportError;
            if (!ensure_http_client(cur_url)) return DownloadStatus::TransportError;

            dl_ctx_.fp       = std::fopen(tmp_path, "wb");
            dl_ctx_.total    = 0;
            dl_ctx_.write_ok = true;
            if (!dl_ctx_.fp) return DownloadStatus::TransportError;

            esp_err_t err = esp_http_client_perform(http_client_);
            int status    = esp_http_client_get_status_code(http_client_);
            std::fclose(dl_ctx_.fp);
            dl_ctx_.fp = nullptr;

            if (err == ESP_OK && status == 200 && dl_ctx_.write_ok && dl_ctx_.total > 0) {
                uint8_t head[256]{};
                size_t  head_n = 0;
                if (FILE* rf = std::fopen(tmp_path, "rb")) {
                    head_n = std::fread(head, 1, sizeof(head), rf);
                    std::fclose(rf);
                }

                const bool is_png = (head_n >= sizeof(kPngMagic) &&
                                     std::memcmp(head, kPngMagic, sizeof(kPngMagic)) == 0);
                if (is_png && dl_ctx_.total > 64) {
                    ESP_LOGI(TAG, "HTTP 200 (%u B): %s", static_cast<unsigned>(dl_ctx_.total), cur_url.c_str());
                    return DownloadStatus::Ok;
                }

                // libretro-thumbnails stores region/revision aliases (e.g. "Mega Man X (USA) (Rev 1).png")
                // as Git symlinks whose raw HTTP 200 body is the plain-text target filename ("Mega Man X (USA).png").
                if (!is_png && dl_ctx_.total <= 255 && head_n == dl_ctx_.total && hop < 2) {
                    std::string target(reinterpret_cast<const char*>(head), head_n);
                    while (!target.empty() &&
                           (target.back() == '\n' || target.back() == '\r' || target.back() == ' ')) {
                        target.pop_back();
                    }
                    if (target.size() >= 2 && target[0] == '.' && target[1] == '/') {
                        target.erase(0, 2);
                    }
                    bool safe_target = (target.size() > 4);
                    if (safe_target) {
                        const char* ext = target.c_str() + target.size() - 4;
                        safe_target = (std::tolower(static_cast<unsigned char>(ext[0])) == '.' &&
                                       std::tolower(static_cast<unsigned char>(ext[1])) == 'p' &&
                                       std::tolower(static_cast<unsigned char>(ext[2])) == 'n' &&
                                       std::tolower(static_cast<unsigned char>(ext[3])) == 'g');
                    }
                    for (size_t k = 0; k < target.size() && safe_target; ++k) {
                        unsigned char ch = static_cast<unsigned char>(target[k]);
                        if (ch < 0x20u || ch == '/' || ch == '\\') safe_target = false;
                    }
                    const size_t slash = cur_url.find_last_of('/');
                    if (safe_target && slash != std::string::npos) {
                        std::string next_url = cur_url.substr(0, slash + 1) + url_encode(target);
                        if (next_url != cur_url) {
                            ESP_LOGI(TAG, "Following boxart symlink -> %s", target.c_str());
                            std::remove(tmp_path);
                            cur_url          = std::move(next_url);
                            followed_symlink = true;
                            break;
                        }
                    }
                }

                std::remove(tmp_path);
                ESP_LOGW(TAG, "Non-PNG HTTP 200 (%u B): %s", static_cast<unsigned>(dl_ctx_.total), cur_url.c_str());
                return DownloadStatus::NotFound;
            }

            std::remove(tmp_path);

            if (abort_active_.load(std::memory_order_relaxed)) {
                reset_http_client();
                return DownloadStatus::TransportError;
            }

            if (err == ESP_OK && status > 0) {
                ESP_LOGD(TAG, "HTTP %d: %s", status, cur_url.c_str());
                return (status == 404 || status == 410) ? DownloadStatus::NotFound
                                                        : DownloadStatus::TransportError;
            }

            ESP_LOGW(TAG, "Transport err (%s, free=%u), resetting keep-alive client",
                     esp_err_to_name(err),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
            reset_http_client();
        }

        if (!followed_symlink) break;
    }
    return DownloadStatus::TransportError;
}

bool BoxArtScraper::ensure_system_index(core::SystemType sys, const std::string& gh_repo, std::string& out_index_path) {
    if (abort_active_.load(std::memory_order_relaxed)) return false;
    const std::string sys_dir = std::string("/sdcard/art/") + short_system_dir(sys);
    out_index_path = index_path_for(sys);

    struct stat st{};
    if (stat(out_index_path.c_str(), &st) == 0 && st.st_size > 64) {
        return true;
    }

    const int64_t now_us = esp_timer_get_time();
    {
        ScopedLock lock(state_mtx_);
        auto it = index_retry_after_us_.find(static_cast<uint8_t>(sys));
        if (it != index_retry_after_us_.end() && now_us < it->second) {
            return false;
        }
    }

    // Free persistent raw.githubusercontent.com TLS session first so we never hold
    // two concurrent mbedTLS sessions in internal SRAM.
    reset_http_client();

    mkdir("/sdcard/art", 0755);
    mkdir(sys_dir.c_str(), 0755);

    const std::string tmp_gz  = out_index_path + ".gz.tmp";
    const std::string tmp_idx = out_index_path + ".tmp";
    // Fetch ONLY the Named_Boxarts tree with gzip (~47 KB - 374 KB vs 6-16.5 MB recursive JSON)
    const std::string api_url = "https://api.github.com/repos/libretro-thumbnails/" + gh_repo +
                                "/git/trees/master:Named_Boxarts";

    // Phase 1: Stream compressed response directly to SD with ZERO zlib memory overhead
    RawFileDownloadCtx dl{};
    dl.abort_flag = &abort_active_;
    dl.fp = std::fopen(tmp_gz.c_str(), "wb");
    if (!dl.fp) return false;

    esp_http_client_config_t cfg{};
    cfg.url                   = api_url.c_str();
    cfg.event_handler         = &raw_file_http_event_handler;
    cfg.user_data             = &dl;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.timeout_ms            = 20000;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    ESP_LOGI(TAG, "Fetching gzipped Named_Boxarts index for %s (free=%u, largest=%u)...",
             gh_repo.c_str(),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));

    bool dl_ok = false;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client) {
        esp_http_client_set_header(client, "Accept-Encoding", "gzip");
        esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
        esp_err_t err = esp_http_client_perform(client);
        int status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        dl_ok = (err == ESP_OK && status == 200 && dl.write_ok && dl.rx_bytes > 32 &&
                 !abort_active_.load(std::memory_order_relaxed));
        if (!dl_ok) {
            ESP_LOGW(TAG, "Index fetch failed for %s (err=%s, status=%d, rx=%u)",
                     gh_repo.c_str(), esp_err_to_name(err), status,
                     static_cast<unsigned>(dl.rx_bytes));
        }
    }
    std::fclose(dl.fp);
    dl.fp = nullptr;

    // Phase 2: Now that mbedTLS + HTTP buffers are 100% freed, inflate & parse offline
    bool ok = false;
    size_t parsed_count = 0;
    bool was_gzip = false;
    if (dl_ok) {
        std::unique_ptr<TreeIndexCtx> ctx(new (std::nothrow) TreeIndexCtx());
        core::ScopedFile in_fp(std::fopen(tmp_gz.c_str(), "rb"));
        core::ScopedFile out_fp(std::fopen(tmp_idx.c_str(), "wb"));
        if (ctx && in_fp && out_fp) {
            ctx->fp = out_fp.get();
            uint32_t chunks = 0;
            while (ctx->write_ok && !ctx->z_err && !ctx->z_done &&
                   !abort_active_.load(std::memory_order_relaxed)) {
                size_t n = std::fread(ctx->in_buf, 1, sizeof(ctx->in_buf), in_fp.get());
                if (n == 0) break;
                ctx->feed_raw(ctx->in_buf, n);
                if ((++chunks & 15u) == 0u) {
                    vTaskDelay(1);
                }
            }
            ctx->flush_out();
            parsed_count = ctx->count;
            was_gzip     = ctx->is_gzip;
            ok = (ctx->write_ok && !ctx->z_err && ctx->count > 0 &&
                  !abort_active_.load(std::memory_order_relaxed));
            if (!ok) {
                ESP_LOGW(TAG, "Index parse failed for %s (rx=%u, count=%u, zerr=%d, wok=%d)",
                         gh_repo.c_str(), static_cast<unsigned>(dl.rx_bytes),
                         static_cast<unsigned>(ctx->count), ctx->z_err ? 1 : 0,
                         ctx->write_ok ? 1 : 0);
            }
        } else {
            ESP_LOGW(TAG, "Index offline parse alloc/open failed (free=%u)",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        }
    }
    std::remove(tmp_gz.c_str());

    if (ok) {
        std::remove(out_index_path.c_str());
        if (std::rename(tmp_idx.c_str(), out_index_path.c_str()) == 0) {
            ESP_LOGI(TAG, "Cached %u boxart entries for %s (%u B %s)",
                     static_cast<unsigned>(parsed_count), gh_repo.c_str(),
                     static_cast<unsigned>(dl.rx_bytes), was_gzip ? "gzip" : "raw");
            ScopedLock lock(state_mtx_);
            index_retry_after_us_.erase(static_cast<uint8_t>(sys));
            return true;
        }
    }
    std::remove(tmp_idx.c_str());
    if (!abort_active_.load(std::memory_order_relaxed)) {
        ScopedLock lock(state_mtx_);
        index_retry_after_us_[static_cast<uint8_t>(sys)] = now_us + INDEX_RETRY_COOLDOWN_US;
    }
    return false;
}

bool BoxArtScraper::find_best_index_match(const std::string& index_path, const char* rom_stem,
                                          std::string& out_name) const {
    core::ScopedFile f(std::fopen(index_path.c_str(), "rb"));
    if (!f) return false;

    const std::string query_raw(rom_stem ? rom_stem : "");
    const std::string exact_sanitized = sanitize_libretro_name(query_raw);

    std::unique_ptr<StackTokens> q_toks(new (std::nothrow) StackTokens());
    std::unique_ptr<StackTokens> c_toks(new (std::nothrow) StackTokens());
    if (!q_toks || !c_toks) return false;

    tokenize_title_stack(query_raw.data(), query_raw.size(), *q_toks);
    if (q_toks->count == 0) return false;

    const bool q_wants_beta  = contains_ci(query_raw, "beta");
    const bool q_wants_proto = contains_ci(query_raw, "proto");
    const bool q_wants_demo  = contains_ci(query_raw, "demo");
    const bool q_wants_unl   = contains_ci(query_raw, "unl") || contains_ci(query_raw, "pirate");
    const bool q_wants_eu    = contains_ci(query_raw, "(Europe)") || contains_ci(query_raw, "(E)");
    const bool q_wants_jp    = contains_ci(query_raw, "(Japan)")  || contains_ci(query_raw, "(J)");

    int best_score = 0;
    std::string best_name;

    // Self-managed 4 KiB read buffer (avoids setvbuf lifetime/picolibc issues and cuts SD I/O ~8x)
    constexpr size_t kReadBufSize = 4096;
    std::unique_ptr<char[]> heap_rbuf(new (std::nothrow) char[kReadBufSize]);
    char stack_rbuf[256];
    char*  rbuf     = heap_rbuf ? heap_rbuf.get() : stack_rbuf;
    size_t rbuf_cap = heap_rbuf ? kReadBufSize    : sizeof(stack_rbuf);

    char     line[256];
    size_t   line_len = 0;
    uint32_t line_num = 0;
    bool     exact_hit = false;

    auto process_line = [&]() {
        while (line_len > 0 && line[line_len - 1] == '\r') --line_len;
        if (line_len == 0) return;
        line[line_len] = '\0';

        if ((++line_num & 511u) == 0u) {
            vTaskDelay(1);
        }

        const size_t len = line_len;
        line_len = 0;

        // Instant exact match shortcut
        if (len == exact_sanitized.size() && std::memcmp(line, exact_sanitized.data(), len) == 0) {
            best_name.assign(line, len);
            best_score = 2000;
            exact_hit  = true;
            return;
        }

        tokenize_title_stack(line, len, *c_toks);
        if (c_toks->count == 0) return;

        const bool compact_exact = (q_toks->compact_len >= 2 &&
                                    q_toks->compact_len == c_toks->compact_len &&
                                    std::memcmp(q_toks->compact, c_toks->compact, q_toks->compact_len) == 0);

        int matched = 0;
        uint32_t q_used_mask = 0;
        uint32_t c_used_mask = 0;
        for (size_t qi = 0; qi < q_toks->count; ++qi) {
            const auto& qt = q_toks->toks[qi];
            for (size_t ci = 0; ci < c_toks->count; ++ci) {
                if (c_used_mask & (1u << ci)) continue;
                if (tok_equal(qt, c_toks->toks[ci])) {
                    q_used_mask |= (1u << qi);
                    c_used_mask |= (1u << ci);
                    ++matched;
                    break;
                }
            }
        }
        if (matched == 0 && !compact_exact) return;

        int score = (2000 * matched) / static_cast<int>(q_toks->count + c_toks->count);

        if (compact_exact) {
            score = std::max(score + 300, 1280);
        } else if (matched == static_cast<int>(q_toks->count) && q_toks->count >= 2) {
            score += 200;
            int extra = static_cast<int>(c_toks->count) - matched;
            score -= std::min(extra * 20, 120);
        } else if (c_toks->compact_len >= 6 && q_toks->compact_len >= 6 &&
                   (mem_contains(c_toks->compact, c_toks->compact_len, q_toks->compact, q_toks->compact_len) ||
                    mem_contains(q_toks->compact, q_toks->compact_len, c_toks->compact, c_toks->compact_len))) {
            score += 100;
        }

        // Penalize mismatched sequel numbers (e.g. "Advance Wars 2" vs "Advance Wars")
        if (!compact_exact) {
            auto is_digits = [](const TokSlice& t) {
                if (t.len == 0) return false;
                for (uint8_t k = 0; k < t.len; ++k) {
                    if (!std::isdigit(static_cast<unsigned char>(t.ptr[k]))) return false;
                }
                return true;
            };
            for (size_t qi = 0; qi < q_toks->count; ++qi) {
                if (!(q_used_mask & (1u << qi)) && is_digits(q_toks->toks[qi])) {
                    score -= 240;
                }
            }
            for (size_t ci = 0; ci < c_toks->count; ++ci) {
                if (!(c_used_mask & (1u << ci)) && is_digits(c_toks->toks[ci])) {
                    score -= 180;
                }
            }
        }

        if (score < 760) return;

        // Region preference tie-breakers (honor explicit ROM region if present, else USA-first)
        if (q_wants_eu && contains_ci_raw(line, len, "(Europe)"))         score += 34;
        else if (q_wants_jp && contains_ci_raw(line, len, "(Japan)"))     score += 34;
        else if (contains_ci_raw(line, len, "(USA)"))                     score += 30;
        else if (contains_ci_raw(line, len, "(USA, Europe)"))             score += 28;
        else if (contains_ci_raw(line, len, "(World)"))                   score += 24;
        else if (contains_ci_raw(line, len, "(Japan, USA)"))              score += 18;
        else if (contains_ci_raw(line, len, "(Europe)"))                  score += 16;
        else if (contains_ci_raw(line, len, "(Japan)"))                   score += 8;

        // Prefer clean canonical retail releases over variants/demos/collections/hacks
        int tag_count = 0;
        for (size_t k = 0; k < len; ++k) {
            if (line[k] == '(' || line[k] == '[') ++tag_count;
        }
        if (tag_count > 1) score -= std::min((tag_count - 1) * 8, 32);

        if (!q_wants_beta  && contains_ci_raw(line, len, "(Beta"))   score -= 60;
        if (!q_wants_proto && contains_ci_raw(line, len, "(Proto"))  score -= 60;
        if (!q_wants_demo  && (contains_ci_raw(line, len, "(Demo") || contains_ci_raw(line, len, "(Kiosk)"))) score -= 60;
        if (!q_wants_unl   && (contains_ci_raw(line, len, "(Unl)") || contains_ci_raw(line, len, "(Pirate)") ||
                               contains_ci_raw(line, len, "Hack"))) {
            score -= 60;
        }
        if (contains_ci_raw(line, len, "(Alternate)"))       score -= 30;
        if (contains_ci_raw(line, len, "(Virtual Console)")) score -= 25;
        if (contains_ci_raw(line, len, "(Switch Online)"))   score -= 25;
        if (contains_ci_raw(line, len, "Collection)"))       score -= 25;

        if (score > best_score) {
            best_score = score;
            best_name.assign(line, len);
        }
    };

    while (!exact_hit) {
        size_t n = std::fread(rbuf, 1, rbuf_cap, f.get());
        if (n == 0) break;
        for (size_t i = 0; i < n && !exact_hit; ++i) {
            char c = rbuf[i];
            if (c == '\n') {
                process_line();
            } else if (line_len + 1 < sizeof(line)) {
                line[line_len++] = c;
            }
        }
    }
    if (!exact_hit && line_len > 0) {
        process_line();
    }

    if (best_score < 760 || best_name.empty()) return false;
    out_name = std::move(best_name);
    ESP_LOGI(TAG, "Index match '%s' -> '%s' (score=%d, scanned=%lu)",
             query_raw.c_str(), out_name.c_str(), best_score, static_cast<unsigned long>(line_num));
    return true;
}

bool BoxArtScraper::stream_decode_resize_save(const char* tmp_png_path, const std::string& out_path) {
    // Ensure ample contiguous internal DRAM (~56 KiB) for libpng's 32 KiB zlib window
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 56 * 1024) {
        reset_http_client();
    }

    size_t slash = out_path.find_last_of('/');
    if (slash != std::string::npos) mkdir(out_path.substr(0, slash).c_str(), 0755);

    const std::string tmp_out = out_path + ".tmp";
    uint16_t dst_w = 0, dst_h = 0;
    if (!decode_png_to_raw_c(tmp_png_path, tmp_out.c_str(), TARGET_W, TARGET_H, dst_w, dst_h)) {
        return false;
    }

    std::remove(out_path.c_str());
    if (std::rename(tmp_out.c_str(), out_path.c_str()) != 0) {
        std::remove(tmp_out.c_str());
        return false;
    }
    ESP_LOGI(TAG, "Cached box art: %s (%ux%u)", out_path.c_str(), dst_w, dst_h);
    return true;
}

BoxArtScraper::ScrapeOutcome BoxArtScraper::process_job(const ScrapeJob& job) {
    const char* sys_dir = libretro_system_dir(job.system);
    if (!sys_dir) return ScrapeOutcome::NotFound;

    const std::string out_path = art_path_for(job.system, job.rom_stem);
    struct stat st{};
    if (stat(out_path.c_str(), &st) == 0) return ScrapeOutcome::Found;

    ESP_LOGI(TAG, "Scraping '%s' (%s)", job.rom_stem, short_system_dir(job.system));

    std::string gh_repo = sys_dir;
    for (char& c : gh_repo) if (c == ' ') c = '_';

    auto try_download = [&](const char* folder, const std::string& name) {
        std::string url = "https://raw.githubusercontent.com/libretro-thumbnails/" + gh_repo +
                          "/master/" + folder + "/" + url_encode(name) + ".png";
        return download_to_file(url, TMP_PNG_PATH);
    };

    const std::string exact   = sanitize_libretro_name(job.rom_stem);
    const std::string base    = sanitize_libretro_name(strip_tags(job.rom_stem));
    const std::string shifted = sanitize_libretro_name(shift_leading_article(strip_tags(job.rom_stem)));

    bool got = false;
    bool saw_transport_err = false;

    // Fast path: if local index is already cached on SD, resolve exact/fuzzy match offline
    // in ~30 ms and perform a SINGLE HTTPS GET (zero wasted 404 round-trips).
    std::string cached_idx = index_path_for(job.system);
    struct stat idx_st{};
    if (stat(cached_idx.c_str(), &idx_st) == 0 && idx_st.st_size > 64) {
        std::string match_name;
        if (find_best_index_match(cached_idx, job.rom_stem, match_name)) {
            DownloadStatus ds = try_download("Named_Boxarts", match_name);
            if (ds == DownloadStatus::Ok) got = true;
            else if (ds == DownloadStatus::TransportError) saw_transport_err = true;
        } else {
            // Not in Named_Boxarts index; do one quick Named_Titles check on exact name
            DownloadStatus ds = try_download("Named_Titles", exact);
            if (ds == DownloadStatus::Ok) got = true;
            else if (ds == DownloadStatus::TransportError) saw_transport_err = true;
        }
    } else {
        // Index not cached yet: try 1-2 direct hits first so exact No-Intro ROMs appear instantly
        std::vector<std::string> quick;
        if (!exact.empty()) quick.push_back(exact);
        if (!base.empty() && (base + " (USA)") != exact) quick.push_back(base + " (USA)");

        for (const auto& cand : quick) {
            DownloadStatus ds = try_download("Named_Boxarts", cand);
            if (ds == DownloadStatus::Ok) { got = true; break; }
            if (ds == DownloadStatus::TransportError) { saw_transport_err = true; break; }
        }

        // If direct hits missed cleanly (404), download compact gzipped Named_Boxarts index once
        if (!got && !saw_transport_err) {
            std::string index_path;
            if (ensure_system_index(job.system, gh_repo, index_path)) {
                std::string match_name;
                if (find_best_index_match(index_path, job.rom_stem, match_name)) {
                    DownloadStatus ds = try_download("Named_Boxarts", match_name);
                    if (ds == DownloadStatus::Ok) got = true;
                    else if (ds == DownloadStatus::TransportError) saw_transport_err = true;
                }
            } else {
                // Index API temporarily unavailable/rate-limited: try compact fallback list
                std::vector<std::string> fallback;
                auto add_unique = [&](const std::string& s) {
                    if (!s.empty() && s != exact &&
                        std::find(fallback.begin(), fallback.end(), s) == fallback.end()) {
                        fallback.push_back(s);
                    }
                };
                if (!base.empty()) {
                    add_unique(base + " (USA, Europe)");
                    add_unique(base + " (World)");
                    add_unique(base + " (Europe)");
                    add_unique(base + " (Japan)");
                }
                if (!shifted.empty()) {
                    add_unique(shifted + " (USA)");
                    add_unique(shifted + " (USA, Europe)");
                }
                for (const auto& cand : fallback) {
                    DownloadStatus ds = try_download("Named_Boxarts", cand);
                    if (ds == DownloadStatus::Ok) { got = true; break; }
                    if (ds == DownloadStatus::TransportError) { saw_transport_err = true; break; }
                }
                if (!got && !saw_transport_err && !exact.empty()) {
                    DownloadStatus ds = try_download("Named_Titles", exact);
                    if (ds == DownloadStatus::Ok) got = true;
                    else if (ds == DownloadStatus::TransportError) saw_transport_err = true;
                }
            }
        }
    }

    if (got) {
        bool saved = stream_decode_resize_save(TMP_PNG_PATH, out_path);
        std::remove(TMP_PNG_PATH);
        return saved ? ScrapeOutcome::Found : ScrapeOutcome::NetworkError;
    }
    if (saw_transport_err) {
        ESP_LOGW(TAG, "Network error scraping '%s' (will retry later)", job.rom_stem);
        return ScrapeOutcome::NetworkError;
    }
    ESP_LOGI(TAG, "No box art match found for '%s'", job.rom_stem);
    return ScrapeOutcome::NotFound;
}

} // namespace gamebub::net
