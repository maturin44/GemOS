#include "net/scraper.hpp"
#include "net/paged_inflate.hpp"
#include "core/raii.hpp"
#include "core/title_match.hpp"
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
#include <unistd.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/task.h>
#include <esp32s3/rom/tjpgd.h>

namespace gamebub::net {

static constexpr const char* TAG = "scraper";
static constexpr const char* TMP_IMG_PATH = "/sdcard/art/.tmp.img";

namespace {

using ScopedLock = core::ScopedMutex;
using namespace core::title_match;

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
// paged-window gzip decompression (4 x 8 KiB window pages; max single alloc 8 KiB).
struct TreeIndexCtx {
    FILE*  fp{nullptr};
    bool   write_ok{true};
    size_t count{0};

    bool          is_gzip{false};
    bool          checked_magic{false};
    bool          z_init{false};
    bool          z_done{false};
    bool          z_err{false};
    bool          z_oom{false};
    PagedInflater inflater{};
    uint8_t       in_buf[1024]{};
    char          out_buf[2048]{};
    size_t        out_pos{0};

    enum class State {
        ScanKey, MatchPathKey, SkipStr, SkipStrEscape,
        ScanColon, ScanQuote, CollectVal, Escape
    } state{State::ScanKey};
    char   key_buf[8]{};
    size_t key_pos{0};
    char   val_buf[240]{};
    size_t val_len{0};

    ~TreeIndexCtx() {
        inflater.reset();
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
            if (!inflater.init(PagedInflater::Mode::Gzip)) {
                ESP_LOGW(TAG, "PagedInflater init failed (free=%u, largest=%u)",
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                z_err = true;
                z_oom = true;
                return;
            }
            z_init = true;
        }

        const auto st = inflater.feed(data, len, [&](const uint8_t* out, size_t n) {
            feed_json(reinterpret_cast<const char*>(out), n);
            return write_ok;
        });
        if (st == PagedInflater::Status::StreamEnd) {
            z_done = true;
        } else if (st == PagedInflater::Status::OutOfMemory) {
            z_oom = true;
            z_err = true;
        } else if (st != PagedInflater::Status::Ok) {
            ESP_LOGW(TAG, "PagedInflater error %d (free=%u, largest=%u)",
                     static_cast<int>(st),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            z_err = true;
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

bool decode_png_to_raw_c(const char* src_png, const char* dst_tmp_raw,
                         uint16_t target_w, uint16_t target_h,
                         uint16_t& out_w, uint16_t& out_h, bool& out_oom) {
    const bool ok = decode_png_to_raw_paged(src_png, dst_tmp_raw, target_w, target_h, out_w, out_h, out_oom);
    if (!ok) {
        ESP_LOGW(TAG, "Paged PNG decode failed (oom=%d, free=%u, largest=%u)",
                 out_oom ? 1 : 0,
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    }
    return ok;
}

// Baseline JPEG decoder backed by ESP32-S3 mask-ROM TJpgDec (zero flash cost, ~8.5 KiB peak SRAM).
// TJpgDec decodes MCUs in strict raster order (top-to-bottom bands of height <= 8*msy <= 16), so we
// buffer only the active MCU row band horizontally resampled to dst_w and flush completed destination
// rows directly to disk instead of allocating a full-frame ~39 KiB pixel buffer.
struct JpegDecodeCtx {
    FILE*     fp{nullptr};
    FILE*     out_fp{nullptr};
    uint16_t* band_buf{nullptr};
    uint16_t  band_rows{0};
    uint16_t  dst_w{0};
    uint16_t  dst_h{0};
    uint16_t  src_x[BoxArtScraper::TARGET_W]{};
    uint16_t  src_y[BoxArtScraper::TARGET_H]{};
    uint16_t  last_row[BoxArtScraper::TARGET_W]{};
    int32_t   cur_band_top{-1};
    int32_t   cur_band_bottom{-1};
    uint16_t  next_dst_y{0};
    bool      has_last_row{false};
    bool      write_ok{true};

    bool flush_current_band() {
        if (cur_band_top < 0 || !write_ok) return write_ok;
        while (next_dst_y < dst_h && src_y[next_dst_y] <= static_cast<uint16_t>(cur_band_bottom)) {
            const uint16_t sy = src_y[next_dst_y];
            const uint16_t row_off = (sy >= static_cast<uint16_t>(cur_band_top))
                                         ? static_cast<uint16_t>(sy - static_cast<uint16_t>(cur_band_top))
                                         : 0u;
            const uint16_t clamped_off = std::min<uint16_t>(row_off, static_cast<uint16_t>(band_rows - 1u));
            const uint16_t* row = band_buf + static_cast<size_t>(clamped_off) * dst_w;
            if (std::fwrite(row, sizeof(uint16_t), dst_w, out_fp) != dst_w) {
                write_ok = false;
                return false;
            }
            std::memcpy(last_row, row, static_cast<size_t>(dst_w) * sizeof(uint16_t));
            has_last_row = true;
            ++next_dst_y;
        }
        return true;
    }
};

UINT tjpgd_input_cb(JDEC* jd, BYTE* buf, UINT nbyte) {
    auto* ctx = static_cast<JpegDecodeCtx*>(jd->device);
    if (!ctx || !ctx->fp) return 0;
    if (buf) {
        return static_cast<UINT>(std::fread(buf, 1, nbyte, ctx->fp));
    }
    // Skip bytes (TJpgDec passes buf == nullptr to skip markers/metadata)
    return (std::fseek(ctx->fp, static_cast<long>(nbyte), SEEK_CUR) == 0) ? nbyte : 0;
}

UINT tjpgd_output_cb(JDEC* jd, void* bitmap, JRECT* rect) {
    auto* ctx = static_cast<JpegDecodeCtx*>(jd->device);
    if (!ctx || !ctx->band_buf || !ctx->out_fp || !ctx->write_ok || !bitmap || !rect) return 0;

    if (ctx->cur_band_top >= 0 && static_cast<int32_t>(rect->top) != ctx->cur_band_top) {
        if (!ctx->flush_current_band()) return 0;
        ctx->cur_band_top    = static_cast<int32_t>(rect->top);
        ctx->cur_band_bottom = static_cast<int32_t>(rect->bottom);
    } else if (ctx->cur_band_top < 0) {
        ctx->cur_band_top    = static_cast<int32_t>(rect->top);
        ctx->cur_band_bottom = static_cast<int32_t>(rect->bottom);
    } else if (static_cast<int32_t>(rect->bottom) > ctx->cur_band_bottom) {
        ctx->cur_band_bottom = static_cast<int32_t>(rect->bottom);
    }

    const auto* rgb   = static_cast<const uint8_t*>(bitmap);
    const uint32_t rw = static_cast<uint32_t>(rect->right - rect->left + 1);

    uint16_t last_filled_sy = 0xFFFFu;
    for (uint16_t dy = ctx->next_dst_y; dy < ctx->dst_h; ++dy) {
        const uint16_t sy = ctx->src_y[dy];
        if (sy < rect->top) continue;
        if (sy > rect->bottom) break;
        if (sy == last_filled_sy) continue;
        last_filled_sy = sy;

        const uint16_t band_row = static_cast<uint16_t>(sy - static_cast<uint16_t>(ctx->cur_band_top));
        if (band_row >= ctx->band_rows) continue;
        const uint8_t* src_row = rgb + static_cast<size_t>(sy - rect->top) * rw * 3u;
        uint16_t* dst_row      = ctx->band_buf + static_cast<size_t>(band_row) * ctx->dst_w;
        for (uint16_t dx = 0; dx < ctx->dst_w; ++dx) {
            const uint16_t sx = ctx->src_x[dx];
            if (sx < rect->left || sx > rect->right) continue;
            const uint8_t* p = src_row + static_cast<size_t>(sx - rect->left) * 3u;
            dst_row[dx] = rev4::rgb888_to_argb1555(p[0], p[1], p[2], true);
        }
    }
    return 1;
}

bool decode_jpeg_to_raw_c(const char* src_jpg, const char* dst_tmp_raw,
                          uint16_t target_w, uint16_t target_h,
                          uint16_t& out_w, uint16_t& out_h, bool& out_oom) {
    out_oom = false;
    core::ScopedFile in_fp(std::fopen(src_jpg, "rb"));
    if (!in_fp) return false;
    std::setvbuf(in_fp.get(), nullptr, _IONBF, 0);

    constexpr size_t kWorkSize = 4096;
    std::unique_ptr<uint8_t[]> work(new (std::nothrow) uint8_t[kWorkSize]);
    std::unique_ptr<JpegDecodeCtx> ctx(new (std::nothrow) JpegDecodeCtx());
    if (!work || !ctx) { out_oom = true; return false; }

    ctx->fp = in_fp.get();

    JDEC jdec{};
    JRESULT jr = jd_prepare(&jdec, &tjpgd_input_cb, work.get(), kWorkSize, ctx.get());
    if (jr != JDR_OK) {
        ESP_LOGW(TAG, "tjpgd prepare failed (jr=%d; progressive JPEGs require PNG fallback)", static_cast<int>(jr));
        return false;
    }
    if (jdec.width == 0 || jdec.height == 0 || jdec.width > 4096 || jdec.height > 4096) {
        ESP_LOGW(TAG, "Unsupported JPEG dimensions (%ux%u)", jdec.width, jdec.height);
        return false;
    }

    uint8_t jscale = 0;
    while (jscale < 3 &&
           (jdec.width >> (jscale + 1)) >= target_w &&
           (jdec.height >> (jscale + 1)) >= target_h) {
        ++jscale;
    }
    const uint32_t dec_w = std::max<uint32_t>(1, jdec.width >> jscale);
    const uint32_t dec_h = std::max<uint32_t>(1, jdec.height >> jscale);

    const float sc = std::min(static_cast<float>(target_w) / jdec.width,
                              static_cast<float>(target_h) / jdec.height);
    const uint16_t dst_w = std::clamp<uint16_t>(static_cast<uint16_t>(jdec.width * sc), 1, target_w);
    const uint16_t dst_h = std::clamp<uint16_t>(static_cast<uint16_t>(jdec.height * sc), 1, target_h);

    const uint16_t mcu_h = std::max<uint16_t>(1u, static_cast<uint16_t>((8u * std::max<uint16_t>(1u, jdec.msy)) >> jscale));
    const uint16_t band_rows = std::max<uint16_t>(mcu_h, 16u);
    std::unique_ptr<uint16_t[]> band_buf(new (std::nothrow) uint16_t[static_cast<size_t>(band_rows) * dst_w]());
    if (!band_buf) {
        out_oom = true;
        ESP_LOGW(TAG, "JPEG band buffer alloc failed (%u B, free=%u, largest=%u)",
                 static_cast<unsigned>(static_cast<size_t>(band_rows) * dst_w * 2u),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        return false;
    }

    core::ScopedFile out_fp(std::fopen(dst_tmp_raw, "wb"));
    if (!out_fp) return false;
    std::setvbuf(out_fp.get(), nullptr, _IONBF, 0);
    ArtHeader hdr{ {'G','B','A','R'}, dst_w, dst_h };
    if (std::fwrite(&hdr, sizeof(hdr), 1, out_fp.get()) != 1) {
        out_fp = core::ScopedFile();
        std::remove(dst_tmp_raw);
        return false;
    }

    ctx->out_fp    = out_fp.get();
    ctx->band_buf  = band_buf.get();
    ctx->band_rows = band_rows;
    ctx->dst_w     = dst_w;
    ctx->dst_h     = dst_h;
    for (uint16_t dx = 0; dx < dst_w; ++dx) {
        ctx->src_x[dx] = static_cast<uint16_t>(std::min<uint32_t>((static_cast<uint32_t>(dx) * dec_w) / dst_w, dec_w - 1u));
    }
    for (uint16_t dy = 0; dy < dst_h; ++dy) {
        ctx->src_y[dy] = static_cast<uint16_t>(std::min<uint32_t>((static_cast<uint32_t>(dy) * dec_h) / dst_h, dec_h - 1u));
    }

    jr = jd_decomp(&jdec, &tjpgd_output_cb, jscale);
    bool ok = (jr == JDR_OK) && ctx->write_ok && ctx->flush_current_band() && ctx->has_last_row;
    if (!ok && jr != JDR_OK) {
        ESP_LOGW(TAG, "tjpgd decomp failed (jr=%d)", static_cast<int>(jr));
    }

    // Clamp any trailing row if odd-sized scaling rounded 1 px past the last MCU band
    while (ok && ctx->next_dst_y < dst_h) {
        if (std::fwrite(ctx->last_row, sizeof(uint16_t), dst_w, out_fp.get()) != dst_w) {
            ok = false;
            break;
        }
        ++ctx->next_dst_y;
    }

    if (ok && out_fp) {
        std::fflush(out_fp.get());
        fsync(fileno(out_fp.get()));
    }
    out_fp = core::ScopedFile();
    if (!ok) {
        std::remove(dst_tmp_raw);
        return false;
    }
    out_w = dst_w;
    out_h = dst_h;
    return true;
}

bool decode_image_to_raw_c(const char* src_img, const char* dst_tmp_raw,
                           uint16_t target_w, uint16_t target_h,
                           uint16_t& out_w, uint16_t& out_h, bool& out_oom) {
    out_oom = false;
    static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    uint8_t head[8]{};
    size_t n = 0;
    if (FILE* f = std::fopen(src_img, "rb")) {
        n = std::fread(head, 1, sizeof(head), f);
        std::fclose(f);
    }
    if (n >= 8 && std::memcmp(head, kPngMagic, 8) == 0) {
        return decode_png_to_raw_c(src_img, dst_tmp_raw, target_w, target_h, out_w, out_h, out_oom);
    }
    if (n >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) {
        return decode_jpeg_to_raw_c(src_img, dst_tmp_raw, target_w, target_h, out_w, out_h, out_oom);
    }
    return false;
}

std::string extract_url_host(const std::string& url) {
    size_t pos = url.find("://");
    size_t start = (pos == std::string::npos) ? 0 : (pos + 3);
    size_t end = url.find('/', start);
    return (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
}

bool inflate_gzip_file_to_file(const char* src_gz, const char* dst_plain,
                               const std::atomic<bool>* abort_flag,
                               bool& out_oom) {
    out_oom = false;
    core::ScopedFile in_fp(std::fopen(src_gz, "rb"));
    core::ScopedFile out_fp(std::fopen(dst_plain, "wb"));
    if (!in_fp || !out_fp) return false;
    // We already perform explicit chunked I/O, so skip redundant stdio BUFSIZ heap buffers
    std::setvbuf(in_fp.get(), nullptr, _IONBF, 0);
    std::setvbuf(out_fp.get(), nullptr, _IONBF, 0);

    std::unique_ptr<uint8_t[]> in_buf(new (std::nothrow) uint8_t[1024]);
    if (!in_buf) {
        out_oom = true;
        return false;
    }

    size_t first_n = std::fread(in_buf.get(), 1, 1024, in_fp.get());
    if (first_n == 0) return false;

    const bool is_gzip = (first_n >= 2 && in_buf[0] == 0x1F && in_buf[1] == 0x8B);
    if (!is_gzip) {
        if (std::fwrite(in_buf.get(), 1, first_n, out_fp.get()) != first_n) return false;
        uint32_t chunks = 0;
        while (!abort_flag || !abort_flag->load(std::memory_order_relaxed)) {
            size_t n = std::fread(in_buf.get(), 1, 1024, in_fp.get());
            if (n == 0) break;
            if (std::fwrite(in_buf.get(), 1, n, out_fp.get()) != n) return false;
            if ((++chunks & 15u) == 0u) vTaskDelay(1);
        }
        return !abort_flag || !abort_flag->load(std::memory_order_relaxed);
    }

    std::unique_ptr<PagedInflater> inflater(new (std::nothrow) PagedInflater());
    if (!inflater || !inflater->init(PagedInflater::Mode::Gzip)) {
        out_oom = true;
        ESP_LOGW(TAG, "PagedInflater init failed for gzip index (free=%u, largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        return false;
    }

    bool ok = true;
    bool done = false;
    uint32_t chunks = 0;
    size_t cur_n = first_n;
    while (ok && !done && cur_n > 0 && (!abort_flag || !abort_flag->load(std::memory_order_relaxed))) {
        const auto st = inflater->feed(in_buf.get(), cur_n, [&](const uint8_t* ptr, size_t n) {
            if (std::fwrite(ptr, 1, n, out_fp.get()) != n) {
                ok = false;
                return false;
            }
            return true;
        });
        if (st == PagedInflater::Status::StreamEnd) {
            done = true;
            break;
        }
        if (st == PagedInflater::Status::OutOfMemory) {
            out_oom = true;
            ok = false;
            break;
        }
        if (st != PagedInflater::Status::Ok) {
            ESP_LOGW(TAG, "PagedInflater error %d on gzip index (free=%u, largest=%u)",
                     static_cast<int>(st),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            ok = false;
            break;
        }
        if ((++chunks & 15u) == 0u) vTaskDelay(1);
        if (ok && !done) {
            cur_n = std::fread(in_buf.get(), 1, 1024, in_fp.get());
        }
    }

    inflater.reset();
    if (abort_flag && abort_flag->load(std::memory_order_relaxed)) return false;
    return ok && done;
}

} // namespace

const char* BoxArtScraper::libretro_system_dir(core::SystemType sys) {
    switch (sys) {
        case core::SystemType::GB:        return "Nintendo - Game Boy";
        case core::SystemType::GBC:       return "Nintendo - Game Boy Color";
        case core::SystemType::GBA:       return "Nintendo - Game Boy Advance";
        case core::SystemType::NES:       return "Nintendo - Nintendo Entertainment System";
        case core::SystemType::SNES:      return "Nintendo - Super Nintendo Entertainment System";
        case core::SystemType::N64:       return "Nintendo - Nintendo 64";
        case core::SystemType::MegaDrive: return "Sega - Mega Drive - Genesis";
        default: return nullptr;
    }
}

const char* BoxArtScraper::short_system_dir(core::SystemType sys) {
    switch (sys) {
        case core::SystemType::GB:        return "gb";
        case core::SystemType::GBC:       return "gbc";
        case core::SystemType::GBA:       return "gba";
        case core::SystemType::NES:       return "nes";
        case core::SystemType::SNES:      return "snes";
        case core::SystemType::N64:       return "n64";
        case core::SystemType::MegaDrive: return "md";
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

std::string BoxArtScraper::launchbox_index_path_for(core::SystemType sys) {
    return std::string("/sdcard/art/") + short_system_dir(sys) + "/.lb_index_v1.tsv";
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

void BoxArtScraper::log_sram_regions(const char* phase) {
    multi_heap_info_t info_int{}, info_diram{}, info_dma{}, info_rtc{};
    heap_caps_get_info(&info_int,   MALLOC_CAP_INTERNAL);
    heap_caps_get_info(&info_diram, MALLOC_CAP_INTERNAL | MALLOC_CAP_RETENTION);
    heap_caps_get_info(&info_dma,   MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    heap_caps_get_info(&info_rtc,   MALLOC_CAP_RTCRAM);
    ESP_LOGI(TAG, "SRAM [%s]: int=%u(max=%u) diram=%u(max=%u) dma=%u(max=%u) rtc=%u(max=%u)",
             phase ? phase : "?",
             static_cast<unsigned>(info_int.total_free_bytes),
             static_cast<unsigned>(info_int.largest_free_block),
             static_cast<unsigned>(info_diram.total_free_bytes),
             static_cast<unsigned>(info_diram.largest_free_block),
             static_cast<unsigned>(info_dma.total_free_bytes),
             static_cast<unsigned>(info_dma.largest_free_block),
             static_cast<unsigned>(info_rtc.total_free_bytes),
             static_cast<unsigned>(info_rtc.largest_free_block));
}

uint64_t BoxArtScraper::hash_path64(const std::string& path) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : path) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

bool BoxArtScraper::has_attempted_locked(uint64_t h) const {
    for (size_t i = 0; i < attempted_count_; ++i) {
        if (attempted_hashes_[i] == h) return true;
    }
    return false;
}

void BoxArtScraper::mark_attempted_locked(uint64_t h) {
    if (has_attempted_locked(h)) return;
    attempted_hashes_[attempted_next_] = h;
    attempted_next_ = (attempted_next_ + 1u) % MAX_ATTEMPTED_CACHE;
    if (attempted_count_ < MAX_ATTEMPTED_CACHE) ++attempted_count_;
}

size_t BoxArtScraper::retry_slot_for(core::SystemType sys) {
    const size_t idx = static_cast<size_t>(static_cast<uint8_t>(sys));
    return (idx < MAX_RETRY_SLOTS) ? idx : (MAX_RETRY_SLOTS - 1u);
}

esp_err_t BoxArtScraper::start(DoneCallback on_done, BusyCallback on_busy) {
    on_done_ = std::move(on_done);
    on_busy_ = std::move(on_busy);
    esp_log_level_set("esp-x509-crt-bundle", ESP_LOG_WARN);
    if (!state_mtx_)  state_mtx_  = xSemaphoreCreateMutex();
    if (!scrape_mtx_) scrape_mtx_ = xSemaphoreCreateMutex();
    if (!work_sem_)   work_sem_   = xSemaphoreCreateBinary();
    if (!state_mtx_ || !scrape_mtx_ || !work_sem_) return ESP_ERR_NO_MEM;
    // On-demand worker: art_scraper (11 KiB stack) is spawned only when enqueue() has work
    // and exits automatically on disconnect or 6s idle so gameplay/RA/launching keep full SRAM.
    return ESP_OK;
}

bool BoxArtScraper::enqueue(core::SystemType sys, const char* rom_stem, bool high_priority) {
    if (!work_sem_ || !libretro_system_dir(sys) || !rom_stem || !rom_stem[0]) return false;
    std::string path = art_path_for(sys, rom_stem);
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(ArtHeader))) return false;
    const uint64_t path_hash = hash_path64(path);

    ScrapeJob job{};
    job.system = sys;
    {
        const size_t n = strnlen(rom_stem, sizeof(job.rom_stem) - 1);
        std::memcpy(job.rom_stem, rom_stem, n);
        job.rom_stem[n] = '\0';
    }

    auto same_job = [](const ScrapeJob& a, const ScrapeJob& b) {
        return a.system == b.system && std::strcmp(a.rom_stem, b.rom_stem) == 0;
    };

    bool signaled = false;
    {
        ScopedLock lock(state_mtx_);
        if (has_attempted_locked(path_hash)) return false;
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

        if (signaled) {
            disconnect_req_ = false;
            if (worker_task_.load(std::memory_order_acquire) == nullptr) {
                abort_active_.store(false, std::memory_order_release);
                TaskHandle_t hdl = nullptr;
                BaseType_t ok = xTaskCreatePinnedToCore(&worker_task, "art_scraper", 11 * 1024, this, 3, &hdl, 0);
                if (ok == pdPASS && hdl) {
                    worker_task_.store(hdl, std::memory_order_release);
                } else {
                    ESP_LOGW(TAG, "Deferred art_scraper spawn due to low SRAM (free=%u, largest=%u)",
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                    has_priority_job_ = false;
                    prefetch_queue_.clear();
                    last_low_mem_.store(true, std::memory_order_release);
                    last_error_ = "Low memory, retry later";
                    return false;
                }
            }
        }
    }

    if (signaled) {
        xSemaphoreGive(work_sem_);
    }
    return signaled;
}

bool BoxArtScraper::is_cached(core::SystemType sys, const char* rom_stem) const {
    if (!libretro_system_dir(sys)) return true;
    if (!rom_stem || !rom_stem[0]) return false;
    struct stat st{};
    return stat(art_path_for(sys, rom_stem).c_str(), &st) == 0 &&
           st.st_size >= static_cast<off_t>(sizeof(ArtHeader));
}

bool BoxArtScraper::needs_scrape(core::SystemType sys, const char* rom_stem) const {
    if (!state_mtx_ || !libretro_system_dir(sys) || !rom_stem || !rom_stem[0]) return false;
    std::string path = art_path_for(sys, rom_stem);
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(ArtHeader))) return false;
    const uint64_t path_hash = hash_path64(path);
    ScopedLock lock(state_mtx_);
    return !has_attempted_locked(path_hash);
}

std::string BoxArtScraper::last_error() const {
    if (!state_mtx_) return {};
    ScopedLock lock(state_mtx_);
    return last_error_;
}

void BoxArtScraper::set_last_error(const std::string& msg) {
    if (!state_mtx_) return;
    ScopedLock lock(state_mtx_);
    last_error_ = msg;
}

bool BoxArtScraper::is_pending_or_active(core::SystemType sys, const char* rom_stem) const {
    if (!state_mtx_ || !libretro_system_dir(sys) || !rom_stem || !rom_stem[0]) return false;
    std::string path = art_path_for(sys, rom_stem);
    ScopedLock lock(state_mtx_);
    if (active_path_ == path) return true;
    if (has_priority_job_ && priority_job_.system == sys &&
        std::strcmp(priority_job_.rom_stem, rom_stem) == 0) {
        return true;
    }
    for (const auto& queued : prefetch_queue_) {
        if (queued.system == sys && std::strcmp(queued.rom_stem, rom_stem) == 0) {
            return true;
        }
    }
    return false;
}

bool BoxArtScraper::scrape_sync(core::SystemType sys, const char* rom_stem) {
    if (!libretro_system_dir(sys) || !rom_stem || !rom_stem[0]) return false;
    if (is_cached(sys, rom_stem)) return true;
    ScrapeJob job{};
    job.system = sys;
    {
        const size_t n = strnlen(rom_stem, sizeof(job.rom_stem) - 1);
        std::memcpy(job.rom_stem, rom_stem, n);
        job.rom_stem[n] = '\0';
    }

    ScrapeOutcome outcome = ScrapeOutcome::NotFound;
    {
        ScopedLock lock(scrape_mtx_);
        abort_active_.store(false, std::memory_order_release);
        busy_.store(true, std::memory_order_release);
        outcome = process_job(job);
        busy_.store(false, std::memory_order_release);
    }
    if (outcome == ScrapeOutcome::NotFound) {
        const uint64_t h = hash_path64(art_path_for(sys, rom_stem));
        ScopedLock lock(state_mtx_);
        mark_attempted_locked(h);
    }
    return outcome == ScrapeOutcome::Found;
}

void BoxArtScraper::disconnect_now() {
    if (!work_sem_) return;
    bool wake = false;
    {
        ScopedLock lock(state_mtx_);
        has_priority_job_ = false;
        prefetch_queue_.clear();
        if (worker_task_.load(std::memory_order_acquire) != nullptr) {
            disconnect_req_ = true;
            wake = true;
        }
    }
    if (wake) {
        xSemaphoreGive(work_sem_);
    } else if (scrape_mtx_ && xSemaphoreTake(scrape_mtx_, 0) == pdTRUE) {
        if (http_client_) reset_http_client();
        xSemaphoreGive(scrape_mtx_);
    }
}

void BoxArtScraper::disconnect_and_wait(uint32_t timeout_ms) {
    if (!work_sem_ || !scrape_mtx_) return;
    const bool had_worker = (worker_task_.load(std::memory_order_acquire) != nullptr);
    abort_active_.store(true, std::memory_order_release);
    disconnect_now();
    if (xSemaphoreTake(scrape_mtx_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        reset_http_client();
        xSemaphoreGive(scrape_mtx_);
    } else {
        ESP_LOGW(TAG, "Timed out waiting for scraper idle before SD unmount");
    }
    if (had_worker) {
        const uint32_t max_steps = std::min<uint32_t>(timeout_ms / 15u + 1u, 40u);
        for (uint32_t i = 0; i < max_steps && worker_task_.load(std::memory_order_acquire) != nullptr; ++i) {
            xSemaphoreGive(work_sem_);
            vTaskDelay(pdMS_TO_TICKS(15));
        }
        // Let Core 0 IDLE task immediately reclaim the deleted 11 KiB art_scraper stack
        if (worker_task_.load(std::memory_order_acquire) == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(25));
        }
    }
    // Only clear abort_active_ once the worker has exited; otherwise keep it asserted so a slow
    // socket call aborts cleanly instead of writing to SD after disconnect_and_wait returns.
    if (worker_task_.load(std::memory_order_acquire) == nullptr) {
        abort_active_.store(false, std::memory_order_release);
    }
}

void BoxArtScraper::clear_attempted_cache() {
    if (!state_mtx_) return;
    ScopedLock lock(state_mtx_);
    attempted_count_ = 0;
    attempted_next_  = 0;
    std::memset(index_retry_after_us_, 0, sizeof(index_retry_after_us_));
    std::memset(lb_retry_after_us_, 0, sizeof(lb_retry_after_us_));
}

void BoxArtScraper::worker_task(void* arg) {
    auto* self = static_cast<BoxArtScraper*>(arg);
    bool wifi_boosted = false;
    int64_t last_work_us = esp_timer_get_time();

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
            {
                ScopedLock lock(self->scrape_mtx_);
                self->busy_.store(false, std::memory_order_release);
                if (self->http_client_) {
                    ESP_LOGD(TAG, "Closing TLS keep-alive on sleep/launch");
                    self->reset_http_client();
                }
            }
            set_boost(false);
            ScopedLock lock(self->state_mtx_);
            if (!self->has_priority_job_ && self->prefetch_queue_.empty()) {
                self->abort_active_.store(false, std::memory_order_release);
                self->worker_task_.store(nullptr, std::memory_order_release);
                break;
            }
            continue;
        }

        if (has_job) {
            set_boost(true);
            ScrapeOutcome outcome = ScrapeOutcome::NotFound;
            {
                ScopedLock lock(self->scrape_mtx_);
                self->busy_.store(true, std::memory_order_release);
                outcome = self->process_job(job);
                self->busy_.store(false, std::memory_order_release);
            }
            std::string path = art_path_for(job.system, job.rom_stem);
            {
                ScopedLock lock(self->state_mtx_);
                self->active_path_.clear();
                if (outcome == ScrapeOutcome::NotFound) {
                    self->mark_attempted_locked(hash_path64(path));
                }
            }
            last_work_us = esp_timer_get_time();
            if (self->on_done_) self->on_done_(path, outcome == ScrapeOutcome::Found);
            continue;
        }

        // Queue is empty: release Wi-Fi boost at 3s, close TLS at 4s, and exit worker at 6s
        // to return the 11 KiB contiguous task stack to internal SRAM when idle!
        const int64_t elapsed_ms = (esp_timer_get_time() - last_work_us) / 1000;
        int64_t next_ms = 6000 - elapsed_ms;
        bool has_http = false;
        if (xSemaphoreTake(self->scrape_mtx_, 0) == pdTRUE) {
            has_http = (self->http_client_ != nullptr);
            xSemaphoreGive(self->scrape_mtx_);
        }
        if (wifi_boosted && elapsed_ms < 3000) {
            next_ms = std::min<int64_t>(next_ms, 3000 - elapsed_ms);
        } else if (has_http && elapsed_ms < 4000) {
            next_ms = std::min<int64_t>(next_ms, 4000 - elapsed_ms);
        }
        const TickType_t wait_ticks = pdMS_TO_TICKS(next_ms > 200 ? static_cast<uint32_t>(next_ms) : 200u);

        if (xSemaphoreTake(self->work_sem_, wait_ticks) == pdFALSE) {
            const int64_t idle_ms = (esp_timer_get_time() - last_work_us) / 1000;
            if (wifi_boosted && idle_ms >= 2900) {
                set_boost(false);
            }
            if (idle_ms >= 3800) {
                ScopedLock lock(self->scrape_mtx_);
                if (self->http_client_) {
                    ESP_LOGD(TAG, "Scraper idle 4s, closing TLS keep-alive");
                    self->reset_http_client();
                }
            }
            if (idle_ms >= 5800) {
                set_boost(false);
                {
                    ScopedLock lock(self->scrape_mtx_);
                    if (self->http_client_) self->reset_http_client();
                }
                ScopedLock lock(self->state_mtx_);
                if (!self->has_priority_job_ && self->prefetch_queue_.empty() && !self->disconnect_req_) {
                    self->worker_task_.store(nullptr, std::memory_order_release);
                    break;
                }
            }
        }
    }

    vTaskDelete(nullptr);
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

bool BoxArtScraper::wait_for_sram(size_t min_free, size_t min_largest, uint32_t max_wait_ms) const {
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(max_wait_ms) * 1000LL;
    while (true) {
        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= min_free &&
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= min_largest) {
            return true;
        }
        if (abort_active_.load(std::memory_order_relaxed) || esp_timer_get_time() >= deadline) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

bool BoxArtScraper::ensure_http_client(const std::string& url) {
    const std::string host = extract_url_host(url);
    if (http_client_) {
        if (host == http_host_) {
            return esp_http_client_set_url(http_client_, url.c_str()) == ESP_OK;
        }
        reset_http_client();
    }
    // mbedTLS with dynamic buffers + asymmetric 16 KiB RX / 4 KiB TX peaks at ~16.7 KiB contiguous
    constexpr size_t kMinFree    = 48 * 1024;
    constexpr size_t kMinLargest = 20 * 1024;
    if (!wait_for_sram(kMinFree, kMinLargest)) {
        ESP_LOGW(TAG, "Skipping TLS connect due to low SRAM (free=%u, largest=%u, need_free=%u, need_largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(kMinFree),
                 static_cast<unsigned>(kMinLargest));
        log_sram_regions("tls_defer");
        return false;
    }

    esp_http_client_config_t cfg{};
    cfg.url                   = url.c_str();
    cfg.event_handler         = &BoxArtScraper::http_event_handler;
    cfg.user_data             = this;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.addr_type             = HTTP_ADDR_TYPE_INET;
    cfg.timeout_ms            = 15000;
    cfg.buffer_size           = 2048;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 4;
    cfg.keep_alive_enable     = true;
    cfg.keep_alive_idle       = 30;
    cfg.keep_alive_interval   = 5;
    cfg.keep_alive_count      = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    http_client_ = esp_http_client_init(&cfg);
    if (http_client_) {
        esp_http_client_set_header(http_client_, "Accept", "image/png,image/jpeg,*/*");
        http_host_ = host;
    }
    return http_client_ != nullptr;
}

void BoxArtScraper::reset_http_client() {
    if (http_client_) {
        esp_http_client_cleanup(http_client_);
        http_client_ = nullptr;
    }
    http_host_.clear();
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
            if (!ensure_http_client(cur_url)) {
                set_last_error("Low SRAM");
                return DownloadStatus::LowMemory;
            }

            dl_ctx_.fp       = std::fopen(tmp_path, "wb");
            dl_ctx_.total    = 0;
            dl_ctx_.write_ok = true;
            if (!dl_ctx_.fp) {
                set_last_error("SD write err");
                return DownloadStatus::TransportError;
            }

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

                const bool is_png  = (head_n >= sizeof(kPngMagic) &&
                                      std::memcmp(head, kPngMagic, sizeof(kPngMagic)) == 0);
                const bool is_jpeg = (head_n >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF);
                if ((is_png || is_jpeg) && dl_ctx_.total > 64) {
                    ESP_LOGD(TAG, "HTTP 200 (%u B %s): %s", static_cast<unsigned>(dl_ctx_.total),
                             is_png ? "PNG" : "JPEG", cur_url.c_str());
                    return DownloadStatus::Ok;
                }

                // libretro-thumbnails stores region/revision aliases (e.g. "Mega Man X (USA) (Rev 1).png")
                // as Git symlinks whose raw HTTP 200 body is the plain-text target filename ("Mega Man X (USA).png").
                if (!is_png && !is_jpeg && dl_ctx_.total <= 255 && head_n == dl_ctx_.total && hop < 2) {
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
                            ESP_LOGD(TAG, "Following boxart symlink -> %s", target.c_str());
                            std::remove(tmp_path);
                            cur_url          = std::move(next_url);
                            followed_symlink = true;
                            break;
                        }
                    }
                }

                std::remove(tmp_path);
                ESP_LOGW(TAG, "Non-image HTTP 200 (%u B): %s", static_cast<unsigned>(dl_ctx_.total), cur_url.c_str());
                return DownloadStatus::NotFound;
            }

            std::remove(tmp_path);

            if (abort_active_.load(std::memory_order_relaxed)) {
                reset_http_client();
                return DownloadStatus::TransportError;
            }

            if (err == ESP_OK && status > 0) {
                ESP_LOGD(TAG, "HTTP %d: %s", status, cur_url.c_str());
                if (status == 404 || status == 410) {
                    return DownloadStatus::NotFound;
                }
                char ebuf[24];
                std::snprintf(ebuf, sizeof(ebuf), "HTTP %d", status);
                set_last_error(ebuf);
                reset_http_client();
                if (attempt == 0 && (status == 408 || status == 429 || status >= 500) &&
                    !abort_active_.load(std::memory_order_relaxed)) {
                    vTaskDelay(pdMS_TO_TICKS(350));
                    continue;
                }
                return DownloadStatus::TransportError;
            }

            set_last_error(esp_err_to_name(err));
            ESP_LOGW(TAG, "Transport err (%s, free=%u), resetting keep-alive client",
                     esp_err_to_name(err),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
            reset_http_client();
            if (attempt == 0 && !abort_active_.load(std::memory_order_relaxed)) {
                vTaskDelay(pdMS_TO_TICKS(300));
            }
        }

        if (!followed_symlink) break;
    }
    return DownloadStatus::TransportError;
}

BoxArtScraper::IndexStatus BoxArtScraper::ensure_system_index(core::SystemType sys, const std::string& gh_repo, std::string& out_index_path) {
    if (abort_active_.load(std::memory_order_relaxed)) return IndexStatus::TransientError;
    const std::string sys_dir = std::string("/sdcard/art/") + short_system_dir(sys);
    out_index_path = index_path_for(sys);

    struct stat st{};
    if (stat(out_index_path.c_str(), &st) == 0 && st.st_size > 64) {
        return IndexStatus::Ready;
    }

    const int64_t now_us = esp_timer_get_time();
    const size_t  rslot  = retry_slot_for(sys);
    {
        ScopedLock lock(state_mtx_);
        if (index_retry_after_us_[rslot] > now_us) {
            return IndexStatus::TransientError;
        }
    }

    // Free persistent raw.githubusercontent.com TLS session first so we never hold
    // two concurrent mbedTLS sessions in internal SRAM.
    reset_http_client();
    constexpr size_t kIdxMinFree    = 48 * 1024;
    constexpr size_t kIdxMinLargest = 20 * 1024;
    if (!wait_for_sram(kIdxMinFree, kIdxMinLargest)) {
        ESP_LOGW(TAG, "Deferring boxart index fetch due to low SRAM (free=%u, largest=%u, need_free=%u, need_largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(kIdxMinFree),
                 static_cast<unsigned>(kIdxMinLargest));
        log_sram_regions("idx_defer");
        return IndexStatus::LowMemory;
    }

    mkdir("/sdcard/art", 0755);
    mkdir(sys_dir.c_str(), 0755);

    const std::string tmp_gz  = out_index_path + ".gz.tmp";
    const std::string tmp_idx = out_index_path + ".tmp";
    // Fetch ONLY the Named_Boxarts tree with gzip (~47 KB - 374 KB vs 6-16.5 MB recursive JSON).
    // If api.github.com fails (e.g. 403 rate-limit on ISP CGNAT/DS-Lite), fall back to prebuilt
    // plain-text gzipped indexes hosted on Fastly (raw.githubusercontent.com) and jsDelivr CDN.
    const std::string api_url = "https://api.github.com/repos/libretro-thumbnails/" + gh_repo +
                                "/git/trees/master:Named_Boxarts";
    const std::string mirror_raw = std::string("https://raw.githubusercontent.com/maturin44/GemOS/main/data/libretro_index/") +
                                   short_system_dir(sys) + ".txt.gz";
    const std::string mirror_cdn = std::string("https://cdn.jsdelivr.net/gh/maturin44/GemOS@main/data/libretro_index/") +
                                   short_system_dir(sys) + ".txt.gz";

    auto fetch_url_to_file = [&](const std::string& url, bool github_api, size_t& out_rx, int& out_status) -> bool {
        out_rx = 0;
        out_status = 0;
        RawFileDownloadCtx dl{};
        dl.abort_flag = &abort_active_;
        dl.fp = std::fopen(tmp_gz.c_str(), "wb");
        if (!dl.fp) return false;

        esp_http_client_config_t cfg{};
        cfg.url                   = url.c_str();
        cfg.event_handler         = &raw_file_http_event_handler;
        cfg.user_data             = &dl;
        cfg.crt_bundle_attach     = esp_crt_bundle_attach;
        cfg.addr_type             = HTTP_ADDR_TYPE_INET;
        cfg.timeout_ms            = 25000;
        cfg.buffer_size           = 2048;
        cfg.buffer_size_tx        = 1024;
        cfg.disable_auto_redirect = false;
        cfg.max_redirection_count = 4;
        cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

        bool ok_dl = false;
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            if (github_api) {
                esp_http_client_set_header(client, "Accept-Encoding", "gzip");
                esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
            }
            esp_err_t err = esp_http_client_perform(client);
            out_status = esp_http_client_get_status_code(client);
            esp_http_client_cleanup(client);
            out_rx = dl.rx_bytes;
            ok_dl = (err == ESP_OK && out_status == 200 && dl.write_ok && dl.rx_bytes > 32 &&
                     !abort_active_.load(std::memory_order_relaxed));
            if (!ok_dl) {
                ESP_LOGW(TAG, "Index fetch failed (%s): err=%s, status=%d, rx=%u",
                         url.c_str(), esp_err_to_name(err), out_status,
                         static_cast<unsigned>(dl.rx_bytes));
            }
        }
        std::fclose(dl.fp);
        dl.fp = nullptr;
        if (!ok_dl) std::remove(tmp_gz.c_str());
        return ok_dl;
    };

    ESP_LOGI(TAG, "Fetching Named_Boxarts index for %s (free=%u, largest=%u)...",
             gh_repo.c_str(),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));

    bool   dl_ok       = false;
    bool   is_plain_gz = false;
    size_t rx_bytes    = 0;
    int    http_status = 0;

    if (fetch_url_to_file(api_url, true, rx_bytes, http_status)) {
        dl_ok = true;
    } else if (!abort_active_.load(std::memory_order_relaxed)) {
        int m_status = 0;
        if (fetch_url_to_file(mirror_raw, false, rx_bytes, m_status) ||
            (!abort_active_.load(std::memory_order_relaxed) &&
             fetch_url_to_file(mirror_cdn, false, rx_bytes, m_status))) {
            dl_ok = true;
            is_plain_gz = true;
            http_status = 200;
        }
    }

    // Phase 2: Now that mbedTLS + HTTP buffers are 100% freed, inflate & parse offline
    bool ok = false;
    bool parse_oom = false;
    size_t parsed_count = 0;
    bool was_gzip = false;
    if (dl_ok && is_plain_gz) {
        ok = inflate_gzip_file_to_file(tmp_gz.c_str(), tmp_idx.c_str(), &abort_active_, parse_oom);
        if (ok) {
            struct stat out_st{};
            ok = (stat(tmp_idx.c_str(), &out_st) == 0 && out_st.st_size > 64);
            was_gzip = true;
        } else if (!parse_oom &&
                   (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 40 * 1024 ||
                    heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 12 * 1024)) {
            parse_oom = true;
        }
    } else if (dl_ok) {
        std::unique_ptr<TreeIndexCtx> ctx(new (std::nothrow) TreeIndexCtx());
        core::ScopedFile in_fp(std::fopen(tmp_gz.c_str(), "rb"));
        core::ScopedFile out_fp(std::fopen(tmp_idx.c_str(), "wb"));
        if (ctx && in_fp && out_fp) {
            // TreeIndexCtx already buffers in_buf[1024] & out_buf[2048]; skip redundant stdio BUFSIZ buffers
            std::setvbuf(in_fp.get(), nullptr, _IONBF, 0);
            std::setvbuf(out_fp.get(), nullptr, _IONBF, 0);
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
                if (ctx->z_oom ||
                    (ctx->z_err &&
                     (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 40 * 1024 ||
                      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 12 * 1024))) {
                    parse_oom = true;
                }
                ESP_LOGW(TAG, "Index parse failed for %s (rx=%u, count=%u, zerr=%d, zoom=%d, wok=%d)",
                         gh_repo.c_str(), static_cast<unsigned>(rx_bytes),
                         static_cast<unsigned>(ctx->count), ctx->z_err ? 1 : 0,
                         ctx->z_oom ? 1 : 0, ctx->write_ok ? 1 : 0);
            }
        } else {
            parse_oom = true;
            ESP_LOGW(TAG, "Index offline parse alloc/open failed (free=%u, largest=%u)",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        }
    }
    std::remove(tmp_gz.c_str());

    if (ok) {
        std::remove(out_index_path.c_str());
        if (std::rename(tmp_idx.c_str(), out_index_path.c_str()) == 0) {
            ESP_LOGI(TAG, "Cached boxart index for %s (%u B %s, %u entries)",
                     gh_repo.c_str(), static_cast<unsigned>(rx_bytes),
                     was_gzip ? "gzip" : "raw", static_cast<unsigned>(parsed_count));
            ScopedLock lock(state_mtx_);
            index_retry_after_us_[rslot] = 0;
            return IndexStatus::Ready;
        }
    }
    std::remove(tmp_idx.c_str());
    if (parse_oom) {
        return IndexStatus::LowMemory;
    }
    if (!abort_active_.load(std::memory_order_relaxed)) {
        ScopedLock lock(state_mtx_);
        index_retry_after_us_[rslot] = now_us + INDEX_RETRY_COOLDOWN_US;
    }
    return (http_status == 404 || http_status == 410) ? IndexStatus::Unavailable
                                                      : IndexStatus::TransientError;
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
    const bool q_wants_de    = contains_ci(query_raw, "(Germany)") || contains_ci(query_raw, "(G)") ||
                               contains_ci(query_raw, "(DE)") || contains_ci(query_raw, "(D)") ||
                               contains_ci(query_raw, "(Austria)");
    const bool q_wants_fr    = contains_ci(query_raw, "(France)") || contains_ci(query_raw, "(F)") ||
                               contains_ci(query_raw, "(FR)");
    const bool q_wants_es    = contains_ci(query_raw, "(Spain)") || contains_ci(query_raw, "(S)") ||
                               contains_ci(query_raw, "(ES)");
    const bool q_wants_it    = contains_ci(query_raw, "(Italy)") || contains_ci(query_raw, "(I)") ||
                               contains_ci(query_raw, "(IT)");
    const bool q_wants_eu    = q_wants_de || q_wants_fr || q_wants_es || q_wants_it ||
                               contains_ci(query_raw, "(Europe") || contains_ci(query_raw, "(E)") ||
                               contains_ci(query_raw, "(En,Fr,De");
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
        } else if (c_toks->compact_len >= 6 && q_toks->compact_len >= 6 && q_toks->count >= 2 &&
                   mem_contains(c_toks->compact, c_toks->compact_len, q_toks->compact, q_toks->compact_len)) {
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
        if (q_wants_de && contains_ci_raw(line, len, "(Germany)"))        score += 38;
        else if (q_wants_fr && contains_ci_raw(line, len, "(France)"))    score += 38;
        else if (q_wants_es && contains_ci_raw(line, len, "(Spain)"))     score += 38;
        else if (q_wants_it && contains_ci_raw(line, len, "(Italy)"))     score += 38;
        else if (q_wants_eu && contains_ci_raw(line, len, "(Europe"))     score += 34;
        else if (q_wants_jp && contains_ci_raw(line, len, "(Japan)"))     score += 34;
        else if (contains_ci_raw(line, len, "(USA)"))                     score += 30;
        else if (contains_ci_raw(line, len, "(USA, Europe)"))             score += 28;
        else if (contains_ci_raw(line, len, "(World)"))                   score += 24;
        else if (contains_ci_raw(line, len, "(Japan, USA)"))              score += 18;
        else if (contains_ci_raw(line, len, "(Europe"))                   score += 16;
        else if (contains_ci_raw(line, len, "(Japan)"))                   score += 8;

        // Prefer clean canonical retail releases over variants/demos/collections/hacks
        int tag_count = 0;
        for (size_t k = 0; k < len; ++k) {
            if (line[k] == '(' || line[k] == '[') ++tag_count;
        }
        if (tag_count > 1) score -= std::min((tag_count - 1) * 8, 32);

        if (!q_wants_beta  && contains_ci_raw(line, len, "(Beta"))   score -= 60;
        if (!q_wants_proto && contains_ci_raw(line, len, "(Proto"))  score -= 60;
        if (!q_wants_demo  && (contains_ci_raw(line, len, "(Demo") || contains_ci_raw(line, len, "(Kiosk)") ||
                               contains_ci_raw(line, len, "(Sample"))) {
            score -= 60;
        }
        if (!q_wants_unl   && (contains_ci_raw(line, len, "(Unl)") || contains_ci_raw(line, len, "(Pirate)") ||
                               contains_ci_raw(line, len, "Hack"))) {
            score -= 60;
        }
        if (contains_ci_raw(line, len, "(Alternate)"))       score -= 30;
        if (contains_ci_raw(line, len, "(Virtual Console)")) score -= 25;
        if (contains_ci_raw(line, len, "(Switch Online)"))   score -= 25;
        if (contains_ci_raw(line, len, "Mini)"))             score -= 25;
        if (contains_ci_raw(line, len, "Collection)"))       score -= 25;

        if (score > best_score) {
            best_score = score;
            best_name.assign(line, len);
        }
    };

    while (!exact_hit && !abort_active_.load(std::memory_order_acquire)) {
        size_t n = std::fread(rbuf, 1, rbuf_cap, f.get());
        if (n == 0) break;
        for (size_t i = 0; i < n && !exact_hit && !abort_active_.load(std::memory_order_acquire); ++i) {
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
    ESP_LOGD(TAG, "Index match '%s' -> '%s' (score=%d, scanned=%lu)",
             query_raw.c_str(), out_name.c_str(), best_score, static_cast<unsigned long>(line_num));
    return true;
}

BoxArtScraper::IndexStatus BoxArtScraper::ensure_launchbox_index(core::SystemType sys, std::string& out_index_path) {
    if (abort_active_.load(std::memory_order_relaxed)) return IndexStatus::TransientError;
    const std::string sys_dir = std::string("/sdcard/art/") + short_system_dir(sys);
    out_index_path = launchbox_index_path_for(sys);

    struct stat st{};
    if (stat(out_index_path.c_str(), &st) == 0 && st.st_size > 64) {
        return IndexStatus::Ready;
    }

    const int64_t now_us = esp_timer_get_time();
    const size_t  rslot  = retry_slot_for(sys);
    {
        ScopedLock lock(state_mtx_);
        if (lb_retry_after_us_[rslot] > now_us) {
            return IndexStatus::TransientError;
        }
    }

    // Free any active keep-alive TLS session first to keep internal DRAM headroom high
    reset_http_client();
    constexpr size_t kLbMinFree    = 48 * 1024;
    constexpr size_t kLbMinLargest = 20 * 1024;
    if (!wait_for_sram(kLbMinFree, kLbMinLargest)) {
        ESP_LOGW(TAG, "Deferring LaunchBox index fetch due to low SRAM (free=%u, largest=%u, need_free=%u, need_largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(kLbMinFree),
                 static_cast<unsigned>(kLbMinLargest));
        log_sram_regions("lb_idx_defer");
        return IndexStatus::LowMemory;
    }

    mkdir("/sdcard/art", 0755);
    mkdir(sys_dir.c_str(), 0755);

    const std::string tmp_gz  = out_index_path + ".gz.tmp";
    const std::string tmp_idx = out_index_path + ".tmp";

    // Pre-indexed LaunchBox Games DB bulk Metadata.zip table on public maturin44/GemOS:main
    // Primary: Fastly (raw.githubusercontent.com); fallback: jsDelivr multi-CDN (Cloudflare+Fastly+Gcore).
    const std::string urls[2] = {
        std::string("https://raw.githubusercontent.com/maturin44/GemOS/main/data/launchbox_index/") +
            short_system_dir(sys) + ".tsv.gz",
        std::string("https://cdn.jsdelivr.net/gh/maturin44/GemOS@main/data/launchbox_index/") +
            short_system_dir(sys) + ".tsv.gz",
    };

    bool dl_ok = false;
    size_t rx_bytes = 0;
    int last_status = 0;
    for (int ui = 0; ui < 2 && !dl_ok && !abort_active_.load(std::memory_order_relaxed); ++ui) {
        RawFileDownloadCtx dl{};
        dl.abort_flag = &abort_active_;
        dl.fp = std::fopen(tmp_gz.c_str(), "wb");
        if (!dl.fp) break;

        esp_http_client_config_t cfg{};
        cfg.url                   = urls[ui].c_str();
        cfg.event_handler         = &raw_file_http_event_handler;
        cfg.user_data             = &dl;
        cfg.crt_bundle_attach     = esp_crt_bundle_attach;
        cfg.addr_type             = HTTP_ADDR_TYPE_INET;
        cfg.timeout_ms            = 25000;
        cfg.buffer_size           = 2048;
        cfg.buffer_size_tx        = 1024;
        cfg.disable_auto_redirect = false;
        cfg.max_redirection_count = 4;
        cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

        ESP_LOGI(TAG, "Fetching LaunchBox index (%s, mirror %d)...", short_system_dir(sys), ui);

        esp_err_t err = ESP_FAIL;
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            err = esp_http_client_perform(client);
            last_status = esp_http_client_get_status_code(client);
            esp_http_client_cleanup(client);
        }
        std::fclose(dl.fp);
        dl.fp = nullptr;

        if (err == ESP_OK && last_status == 200 && dl.write_ok && dl.rx_bytes > 32 &&
            !abort_active_.load(std::memory_order_relaxed)) {
            dl_ok = true;
            rx_bytes = dl.rx_bytes;
        } else {
            std::remove(tmp_gz.c_str());
            ESP_LOGW(TAG, "LaunchBox index fetch (%s, mirror %d) failed (err=%s, status=%d, rx=%u)",
                     short_system_dir(sys), ui, esp_err_to_name(err), last_status,
                     static_cast<unsigned>(dl.rx_bytes));
        }
    }

    // Phase 2: Inflate offline after TLS memory is completely released
    bool ok = false;
    bool inflate_oom = false;
    if (dl_ok) {
        ok = inflate_gzip_file_to_file(tmp_gz.c_str(), tmp_idx.c_str(), &abort_active_, inflate_oom);
        if (ok) {
            struct stat out_st{};
            ok = (stat(tmp_idx.c_str(), &out_st) == 0 && out_st.st_size > 64);
        } else if (!inflate_oom &&
                   (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 40 * 1024 ||
                    heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 12 * 1024)) {
            inflate_oom = true;
        }
    }
    std::remove(tmp_gz.c_str());

    if (ok) {
        std::remove(out_index_path.c_str());
        if (std::rename(tmp_idx.c_str(), out_index_path.c_str()) == 0) {
            ESP_LOGI(TAG, "Cached LaunchBox boxart index for %s (%u B gz)",
                     short_system_dir(sys), static_cast<unsigned>(rx_bytes));
            ScopedLock lock(state_mtx_);
            lb_retry_after_us_[rslot] = 0;
            return IndexStatus::Ready;
        }
    }
    std::remove(tmp_idx.c_str());
    if (inflate_oom) {
        return IndexStatus::LowMemory;
    }
    if (!abort_active_.load(std::memory_order_relaxed)) {
        ScopedLock lock(state_mtx_);
        lb_retry_after_us_[rslot] = now_us + INDEX_RETRY_COOLDOWN_US;
    }
    return (last_status == 404 || last_status == 410) ? IndexStatus::Unavailable
                                                      : IndexStatus::TransientError;
}

bool BoxArtScraper::find_best_launchbox_match(const std::string& index_path, const char* rom_stem,
                                              std::string& out_primary, std::string& out_fallback,
                                              std::string& out_matched_title) const {
    core::ScopedFile f(std::fopen(index_path.c_str(), "rb"));
    if (!f) return false;

    const std::string query_raw(rom_stem ? rom_stem : "");
    std::unique_ptr<StackTokens> q_toks(new (std::nothrow) StackTokens());
    std::unique_ptr<StackTokens> c_toks(new (std::nothrow) StackTokens());
    if (!q_toks || !c_toks) return false;

    tokenize_title_stack(query_raw.data(), query_raw.size(), *q_toks);
    if (q_toks->count == 0) return false;

    int best_score = 0;
    std::string best_title;
    std::string best_primary;
    std::string best_fallback;

    constexpr size_t kReadBufSize = 4096;
    std::unique_ptr<char[]> heap_rbuf(new (std::nothrow) char[kReadBufSize]);
    char stack_rbuf[256];
    char*  rbuf     = heap_rbuf ? heap_rbuf.get() : stack_rbuf;
    size_t rbuf_cap = heap_rbuf ? kReadBufSize    : sizeof(stack_rbuf);

    char     line[320];
    size_t   line_len = 0;
    uint32_t line_num = 0;

    auto ends_with_png_ci = [](const char* s, size_t n) {
        return n >= 4 &&
               s[n - 4] == '.' &&
               std::tolower(static_cast<unsigned char>(s[n - 3])) == 'p' &&
               std::tolower(static_cast<unsigned char>(s[n - 2])) == 'n' &&
               std::tolower(static_cast<unsigned char>(s[n - 1])) == 'g';
    };

    auto process_line = [&]() {
        while (line_len > 0 && line[line_len - 1] == '\r') --line_len;
        if (line_len == 0) return;
        line[line_len] = '\0';

        if ((++line_num & 511u) == 0u) {
            vTaskDelay(1);
        }

        const size_t len = line_len;
        line_len = 0;

        // Format: <Title>\t<PrimaryFile>[|<FallbackPng>]
        const char* tab = static_cast<const char*>(std::memchr(line, '\t', len));
        if (!tab) return;
        const size_t title_len = static_cast<size_t>(tab - line);
        const char*  media_ptr = tab + 1;
        const size_t media_len = len - title_len - 1;
        if (title_len == 0 || media_len == 0) return;

        tokenize_title_stack(line, title_len, *c_toks);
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
            score -= std::min(extra * 25, 150);
        } else if (c_toks->compact_len >= 6 && q_toks->compact_len >= 6 && q_toks->count >= 2 &&
                   mem_contains(c_toks->compact, c_toks->compact_len, q_toks->compact, q_toks->compact_len)) {
            score += 100;
        }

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

        const char* pipe = static_cast<const char*>(std::memchr(media_ptr, '|', media_len));
        const char* pri_ptr = media_ptr;
        const size_t pri_len = pipe ? static_cast<size_t>(pipe - media_ptr) : media_len;
        const char* fb_ptr  = pipe ? (pipe + 1) : nullptr;
        const size_t fb_len  = pipe ? (media_len - pri_len - 1) : 0;
        if (pri_len == 0) return;

        // Slight tie-breaker preferring primary PNG (immune to progressive JPEG) when two titles match identically
        if (ends_with_png_ci(pri_ptr, pri_len)) {
            score += 4;
        }

        if (score > best_score) {
            best_score = score;
            best_title.assign(line, title_len);
            best_primary.assign(pri_ptr, pri_len);
            if (fb_ptr && fb_len > 0) best_fallback.assign(fb_ptr, fb_len);
            else best_fallback.clear();
        }
    };

    while (!abort_active_.load(std::memory_order_acquire)) {
        size_t n = std::fread(rbuf, 1, rbuf_cap, f.get());
        if (n == 0) break;
        for (size_t i = 0; i < n && !abort_active_.load(std::memory_order_acquire); ++i) {
            char c = rbuf[i];
            if (c == '\n') {
                process_line();
            } else if (line_len + 1 < sizeof(line)) {
                line[line_len++] = c;
            }
        }
    }
    if (line_len > 0) {
        process_line();
    }

    if (best_score < 760 || best_primary.empty()) return false;
    out_primary       = std::move(best_primary);
    out_fallback      = std::move(best_fallback);
    out_matched_title = std::move(best_title);
    ESP_LOGD(TAG, "LaunchBox match '%s' -> '%s' (score=%d, scanned=%lu)",
             query_raw.c_str(), out_matched_title.c_str(), best_score, static_cast<unsigned long>(line_num));
    return true;
}

BoxArtScraper::DecodeStatus BoxArtScraper::stream_decode_resize_save(const char* tmp_img_path, const std::string& out_path) {
    // Peek image format so the SRAM guard matches the actual decoder requirements:
    // - PNG (PagedInflater 4x8 KiB window + row buffers) peaks at 8 KiB contiguous -> needs >= 12 KiB.
    // - JPEG (row-band streaming TJpgDec) allocates 4 KiB work + <= 4.5 KiB band -> needs >= 10 KiB.
    bool is_jpeg = false;
    {
        uint8_t head[3]{};
        if (FILE* f = std::fopen(tmp_img_path, "rb")) {
            if (std::fread(head, 1, sizeof(head), f) == 3 &&
                head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) {
                is_jpeg = true;
            }
            std::fclose(f);
        }
    }

    const size_t min_free    = is_jpeg ? (24 * 1024) : (44 * 1024);
    const size_t min_largest = is_jpeg ? (10 * 1024) : (12 * 1024);

    // Release persistent keep-alive TLS session before decoding if internal DRAM headroom is tight
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < (is_jpeg ? 20 * 1024 : 24 * 1024) ||
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < (is_jpeg ? 44 * 1024 : 64 * 1024)) {
        reset_http_client();
    }
    if (!wait_for_sram(min_free, min_largest)) {
        ESP_LOGW(TAG, "Deferring %s decode due to low SRAM (free=%u, largest=%u, need_free=%u, need_largest=%u)",
                 is_jpeg ? "JPEG" : "PNG",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(min_free),
                 static_cast<unsigned>(min_largest));
        log_sram_regions("decode_defer");
        return DecodeStatus::LowMemory;
    }

    static bool s_logged_first_decode = false;
    if (!s_logged_first_decode) {
        s_logged_first_decode = true;
        log_sram_regions("pre_decode");
    }

    mkdir("/sdcard/art", 0755);
    size_t slash = out_path.find_last_of('/');
    if (slash != std::string::npos) mkdir(out_path.substr(0, slash).c_str(), 0755);

    const std::string tmp_out = out_path + ".tmp";
    uint16_t dst_w = 0, dst_h = 0;
    bool oom = false;
    if (!decode_image_to_raw_c(tmp_img_path, tmp_out.c_str(), TARGET_W, TARGET_H, dst_w, dst_h, oom)) {
        return oom ? DecodeStatus::LowMemory : DecodeStatus::InvalidImage;
    }

    std::remove(out_path.c_str());
    if (std::rename(tmp_out.c_str(), out_path.c_str()) != 0) {
        std::remove(tmp_out.c_str());
        return DecodeStatus::InvalidImage;
    }
    ESP_LOGI(TAG, "Cached box art: %s (%ux%u)", out_path.c_str(), dst_w, dst_h);
    return DecodeStatus::Ok;
}

BoxArtScraper::ScrapeOutcome BoxArtScraper::process_job(const ScrapeJob& job) {
    last_low_mem_.store(false, std::memory_order_release);
    const char* sys_dir = libretro_system_dir(job.system);
    if (!sys_dir) return ScrapeOutcome::NotFound;

    const std::string out_path = art_path_for(job.system, job.rom_stem);
    struct stat st{};
    if (stat(out_path.c_str(), &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(ArtHeader))) {
        return ScrapeOutcome::Found;
    }

    ESP_LOGD(TAG, "Scraping '%s' (%s)", job.rom_stem, short_system_dir(job.system));

    std::string gh_repo = sys_dir;
    for (char& c : gh_repo) if (c == ' ') c = '_';

    auto return_low_mem = [&]() -> ScrapeOutcome {
        last_low_mem_.store(true, std::memory_order_release);
        set_last_error("Low SRAM");
        ESP_LOGW(TAG, "Low SRAM scraping '%s' (will retry later; free=%u, largest=%u)",
                 job.rom_stem,
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        return ScrapeOutcome::LowMemory;
    };

    // Try raw.githubusercontent.com (Fastly) first; if a transport/TLS/ISP error occurs,
    // automatically retry via jsDelivr multi-CDN (Cloudflare + Fastly + Gcore).
    auto try_download = [&](const char* folder, const std::string& name) {
        const std::string enc = url_encode(name);
        std::string url = "https://raw.githubusercontent.com/libretro-thumbnails/" + gh_repo +
                          "/master/" + folder + "/" + enc + ".png";
        DownloadStatus ds = download_to_file(url, TMP_IMG_PATH);
        if (ds == DownloadStatus::TransportError && !abort_active_.load(std::memory_order_relaxed)) {
            std::string mirror_url = "https://cdn.jsdelivr.net/gh/libretro-thumbnails/" + gh_repo +
                                     "@master/" + folder + "/" + enc + ".png";
            ds = download_to_file(mirror_url, TMP_IMG_PATH);
        }
        return ds;
    };

    const std::string exact   = sanitize_libretro_name(job.rom_stem);
    const std::string base    = sanitize_libretro_name(strip_tags(job.rom_stem));
    const std::string shifted = sanitize_libretro_name(shift_leading_article(strip_tags(job.rom_stem)));

    bool got = false;
    bool saw_transport_err = false;
    bool saw_index_transient_err = false;

    // Fast path: if local index is already cached on SD, resolve exact/fuzzy match offline
    // in ~30 ms and perform a SINGLE HTTPS GET (zero wasted 404 round-trips).
    std::string cached_idx = index_path_for(job.system);
    struct stat idx_st{};
    if (stat(cached_idx.c_str(), &idx_st) == 0 && idx_st.st_size > 64) {
        std::string match_name;
        if (find_best_index_match(cached_idx, job.rom_stem, match_name)) {
            DownloadStatus ds = try_download("Named_Boxarts", match_name);
            if (ds == DownloadStatus::Ok) got = true;
            else if (ds == DownloadStatus::LowMemory) return return_low_mem();
            else if (ds == DownloadStatus::TransportError) saw_transport_err = true;
        } else {
            // Not in Named_Boxarts index; do one quick Named_Titles check on exact name
            DownloadStatus ds = try_download("Named_Titles", exact);
            if (ds == DownloadStatus::Ok) got = true;
            else if (ds == DownloadStatus::LowMemory) return return_low_mem();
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
            if (ds == DownloadStatus::LowMemory) return return_low_mem();
            if (ds == DownloadStatus::TransportError) { saw_transport_err = true; break; }
        }

        // If direct hits missed cleanly (404), download compact gzipped Named_Boxarts index once
        if (!got && !saw_transport_err) {
            std::string index_path;
            const IndexStatus idx_st_res = ensure_system_index(job.system, gh_repo, index_path);
            if (idx_st_res == IndexStatus::LowMemory) {
                return return_low_mem();
            }
            if (idx_st_res == IndexStatus::Ready) {
                std::string match_name;
                if (find_best_index_match(index_path, job.rom_stem, match_name)) {
                    DownloadStatus ds = try_download("Named_Boxarts", match_name);
                    if (ds == DownloadStatus::Ok) got = true;
                    else if (ds == DownloadStatus::LowMemory) return return_low_mem();
                    else if (ds == DownloadStatus::TransportError) saw_transport_err = true;
                }
            } else {
                if (idx_st_res == IndexStatus::TransientError) {
                    saw_index_transient_err = true;
                }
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
                    add_unique(base + " (Europe) (En,Fr,De,Es,It)");
                    add_unique(base + " (Europe) (En,Fr,De)");
                    add_unique(base + " (Germany)");
                    add_unique(base + " (Japan)");
                }
                if (!shifted.empty()) {
                    add_unique(shifted + " (USA)");
                    add_unique(shifted + " (USA, Europe)");
                    add_unique(shifted + " (Europe)");
                }
                for (const auto& cand : fallback) {
                    DownloadStatus ds = try_download("Named_Boxarts", cand);
                    if (ds == DownloadStatus::Ok) { got = true; break; }
                    if (ds == DownloadStatus::LowMemory) return return_low_mem();
                    if (ds == DownloadStatus::TransportError) { saw_transport_err = true; break; }
                }
                if (!got && !saw_transport_err && !exact.empty()) {
                    DownloadStatus ds = try_download("Named_Titles", exact);
                    if (ds == DownloadStatus::Ok) got = true;
                    else if (ds == DownloadStatus::LowMemory) return return_low_mem();
                    else if (ds == DownloadStatus::TransportError) saw_transport_err = true;
                }
            }
        }
    }

    if (got) {
        const DecodeStatus dec = stream_decode_resize_save(TMP_IMG_PATH, out_path);
        std::remove(TMP_IMG_PATH);
        if (dec == DecodeStatus::Ok) {
            set_last_error("OK");
            return ScrapeOutcome::Found;
        }
        if (dec == DecodeStatus::LowMemory) {
            // Local SRAM is too tight to decode right now: abort immediately instead of falling
            // through into LaunchBox and wasting another HTTPS + gzip index round-trip.
            return return_low_mem();
        }
        // Fall through to LaunchBox fallback only if primary PNG was genuinely invalid
        got = false;
    }

    // Fallback source: LaunchBox Games DB (official bulk Metadata.zip index + images.launchbox-app.com CDN).
    // Runs even if libretro/GitHub had a transport error so an ISP hiccup on one host never blocks the other.
    // Covers ROM hacks (e.g. Pokemon Unbound), homebrews (e.g. Apotris), and ModRetro Chromatic releases
    // missing from libretro-thumbnails. For GB/GBC, cross-checks sibling platform if primary has no match.
    if (!got && !abort_active_.load(std::memory_order_relaxed)) {
        core::SystemType lb_systems[2] = { job.system, job.system };
        int lb_sys_count = 1;
        if (job.system == core::SystemType::GB) {
            lb_systems[lb_sys_count++] = core::SystemType::GBC;
        } else if (job.system == core::SystemType::GBC) {
            lb_systems[lb_sys_count++] = core::SystemType::GB;
        }

        bool lb_transport_err = false;
        bool lb_low_mem       = false;
        auto try_lb_image = [&](const std::string& rel_file) -> bool {
            if (rel_file.empty() || abort_active_.load(std::memory_order_relaxed)) return false;
            std::string url = "https://images.launchbox-app.com/" + rel_file;
            DownloadStatus ds = download_to_file(url, TMP_IMG_PATH);
            if (ds == DownloadStatus::Ok) {
                const DecodeStatus dec = stream_decode_resize_save(TMP_IMG_PATH, out_path);
                std::remove(TMP_IMG_PATH);
                if (dec == DecodeStatus::Ok) return true;
                if (dec == DecodeStatus::LowMemory) {
                    lb_low_mem = true;
                    return false;
                }
                ESP_LOGW(TAG, "LaunchBox image decode failed (e.g. progressive JPEG): %s", rel_file.c_str());
            } else if (ds == DownloadStatus::LowMemory) {
                lb_low_mem = true;
            } else if (ds == DownloadStatus::TransportError) {
                lb_transport_err = true;
            }
            return false;
        };

        for (int si = 0; si < lb_sys_count && !lb_transport_err && !lb_low_mem; ++si) {
            std::string lb_idx;
            const IndexStatus lb_st = ensure_launchbox_index(lb_systems[si], lb_idx);
            if (lb_st == IndexStatus::LowMemory) {
                lb_low_mem = true;
                break;
            }
            if (lb_st != IndexStatus::Ready) {
                if (lb_st == IndexStatus::TransientError) {
                    saw_index_transient_err = true;
                }
                continue;
            }

            std::string primary_file, fallback_png, matched_title;
            if (!find_best_launchbox_match(lb_idx, job.rom_stem, primary_file, fallback_png, matched_title)) {
                continue;
            }
            if (try_lb_image(primary_file)) {
                set_last_error("OK");
                return ScrapeOutcome::Found;
            }
            if (!lb_transport_err && !lb_low_mem && !fallback_png.empty() && fallback_png != primary_file) {
                ESP_LOGD(TAG, "Trying LaunchBox PNG fallback for '%s'", matched_title.c_str());
                if (try_lb_image(fallback_png)) {
                    set_last_error("OK");
                    return ScrapeOutcome::Found;
                }
            }
            break;
        }
        if (lb_low_mem) return return_low_mem();
        if (lb_transport_err) saw_transport_err = true;
    }

    if (saw_transport_err || saw_index_transient_err || abort_active_.load(std::memory_order_relaxed)) {
        ESP_LOGW(TAG, "Transient scrape error for '%s' (will retry later)", job.rom_stem);
        return ScrapeOutcome::NetworkError;
    }
    set_last_error("Not found");
    ESP_LOGD(TAG, "No box art match found for '%s'", job.rom_stem);
    return ScrapeOutcome::NotFound;
}

} // namespace gamebub::net
