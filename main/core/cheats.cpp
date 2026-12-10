#include "core/cheats.hpp"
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
#include <sys/stat.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <zlib.h>

namespace gamebub::core {

using namespace gamebub::rev4;
static constexpr const char* TAG = "cheats";

namespace {

std::string to_lower_copy(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string rom_stem_from_path(const std::string& rom_path) {
    size_t slash = rom_path.find_last_of('/');
    std::string base = (slash != std::string::npos) ? rom_path.substr(slash + 1) : rom_path;
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base.resize(dot);
    return base;
}

std::string sidecar_cheat_path(const std::string& rom_path) {
    size_t dot = rom_path.find_last_of('.');
    size_t slash = rom_path.find_last_of('/');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        return rom_path.substr(0, dot) + ".cht";
    }
    return rom_path + ".cht";
}

const char* short_sys_dir(SystemType sys) {
    switch (sys) {
        case SystemType::GB:   return "gb";
        case SystemType::GBC:  return "gbc";
        case SystemType::GBA:  return "gba";
        case SystemType::NES:  return "nes";
        case SystemType::SNES: return "snes";
        default:               return nullptr;
    }
}

const char* libretro_cht_dir(SystemType sys) {
    switch (sys) {
        case SystemType::GB:   return "Nintendo - Game Boy";
        case SystemType::GBC:  return "Nintendo - Game Boy Color";
        case SystemType::GBA:  return "Nintendo - Game Boy Advance";
        case SystemType::NES:  return "Nintendo - Nintendo Entertainment System";
        case SystemType::SNES: return "Nintendo - Super Nintendo Entertainment System";
        default:               return nullptr;
    }
}

bool file_exists_reg(const std::string& path) {
    struct stat st{};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string url_encode(const std::string& s) {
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

bool contains_ci_raw(const char* hay, size_t hlen, const char* needle) {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || hlen < nlen) return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        bool ok = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

bool contains_ci(const std::string& hay, const char* needle) {
    return contains_ci_raw(hay.data(), hay.size(), needle);
}

// --- Zero-allocation fuzzy title tokenizer (mirrors BoxArtScraper) ---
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

void tokenize_title_stack(const char* src, size_t len, StackTokens& out) {
    out.count = 0;
    out.compact_len = 0;
    size_t buf_pos = 0;
    size_t tok_start = 0;
    int depth_p = 0, depth_b = 0;

    auto append_tok = [&](const char* p, uint8_t tlen) {
        if (tlen == 0 || out.count >= MAX_TOKENS) return;
        out.toks[out.count++] = {p, tlen};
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
            continue;
        } else if (uc == 0xE2 && i + 2 < len &&
                   static_cast<unsigned char>(src[i + 1]) == 0x80 &&
                   (static_cast<unsigned char>(src[i + 2]) == 0x99 ||
                    static_cast<unsigned char>(src[i + 2]) == 0x98)) {
            i += 2;
            continue;
        } else {
            flush();
        }
    }
    flush();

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
        if (buf_pos > 0) append_tok(out.buf, static_cast<uint8_t>(std::min<size_t>(buf_pos, 255)));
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

// --- Raw streaming HTTP download context ---
struct RawDlCtx {
    FILE*  fp{nullptr};
    bool   write_ok{true};
    size_t rx_bytes{0};
};

esp_err_t raw_dl_event_handler(esp_http_client_event_t* evt) {
    auto* ctx = static_cast<RawDlCtx*>(evt->user_data);
    if (!ctx) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if (esp_http_client_get_status_code(evt->client) == 200 && ctx->fp && ctx->write_ok) {
            const size_t n = static_cast<size_t>(evt->data_len);
            if (std::fwrite(evt->data, 1, n, ctx->fp) != n) {
                ctx->write_ok = false;
            } else {
                ctx->rx_bytes += n;
            }
        }
    }
    return ESP_OK;
}

// Offline streaming gzip + GitHub git/trees JSON "path" extractor for *.cht files
struct ChtTreeIndexCtx {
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

    ~ChtTreeIndexCtx() {
        if (z_init) {
            inflateEnd(&zs);
            z_init = false;
        }
    }

    void flush_out() {
        if (!fp || !write_ok || out_pos == 0) return;
        if (std::fwrite(out_buf, 1, out_pos, fp) != out_pos) write_ok = false;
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
            if (len >= 2 && data[0] == 0x1F && data[1] == 0x8B) is_gzip = true;
        }
        if (!is_gzip) {
            feed_json(reinterpret_cast<const char*>(data), len);
            return;
        }
        if (!z_init) {
            std::memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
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
            if (produced > 0) feed_json(reinterpret_cast<const char*>(inflate_buf), produced);
            if (ret == Z_STREAM_END) { z_done = true; break; }
            if (ret == Z_BUF_ERROR) {
                if (produced == 0 && zs.avail_in == prev_in) break;
                continue;
            }
            if (ret != Z_OK) { z_err = true; break; }
        }
    }

    void feed_json(const char* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            char c = data[i];
            switch (state) {
                case State::ScanKey:
                    if (c == '"') { key_pos = 0; state = State::MatchPathKey; }
                    break;
                case State::MatchPathKey:
                    if (c == '"') {
                        state = (key_pos == 4 && std::memcmp(key_buf, "path", 4) == 0)
                                    ? State::ScanColon
                                    : State::ScanKey;
                    } else if (c == '\\') {
                        state = State::SkipStrEscape;
                    } else if (key_pos < sizeof(key_buf)) {
                        key_buf[key_pos++] = c;
                    } else {
                        state = State::SkipStr;
                    }
                    break;
                case State::SkipStr:
                    if (c == '\\') state = State::SkipStrEscape;
                    else if (c == '"') state = State::ScanKey;
                    break;
                case State::SkipStrEscape:
                    state = State::SkipStr;
                    break;
                case State::ScanColon:
                    if (c == ':') state = State::ScanQuote;
                    else if (c == '"') { key_pos = 0; state = State::MatchPathKey; }
                    else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') state = State::ScanKey;
                    break;
                case State::ScanQuote:
                    if (c == '"') { val_len = 0; state = State::CollectVal; }
                    else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') state = State::ScanKey;
                    break;
                case State::CollectVal:
                    if (c == '\\') state = State::Escape;
                    else if (c == '"') { emit_path(); state = State::ScanKey; }
                    else if (val_len + 1 < sizeof(val_buf)) val_buf[val_len++] = c;
                    break;
                case State::Escape:
                    if (val_len + 1 < sizeof(val_buf)) val_buf[val_len++] = c;
                    state = State::CollectVal;
                    break;
            }
        }
    }

    void emit_path() {
        if (!fp || !write_ok || val_len < 5) return;
        val_buf[val_len] = '\0';
        if (std::strcmp(val_buf + val_len - 4, ".cht") != 0) return;
        const size_t name_len = val_len - 4;
        if (name_len == 0 ||
            std::memchr(val_buf, '/', name_len) != nullptr ||
            std::memchr(val_buf, '\n', name_len) != nullptr) {
            return;
        }
        write_out(val_buf, name_len);
        const char nl = '\n';
        write_out(&nl, 1);
        if (write_ok) ++count;
    }
};

bool ensure_cheat_index(SystemType sys, std::string& out_index_path,
                        const std::function<void(const char*)>& progress_cb) {
    const char* sdir = short_sys_dir(sys);
    const char* ldir = libretro_cht_dir(sys);
    if (!sdir || !ldir) return false;

    mkdir("/sdcard/cheats", 0755);
    out_index_path = std::string("/sdcard/cheats/.idx_") + sdir + ".txt";
    struct stat st{};
    if (stat(out_index_path.c_str(), &st) == 0 && st.st_size > 64) {
        return true;
    }

    if (progress_cb) progress_cb("Downloading cheat catalog...");

    const std::string tmp_gz  = out_index_path + ".gz.tmp";
    const std::string tmp_idx = out_index_path + ".tmp";
    const std::string api_url = std::string("https://api.github.com/repos/libretro/libretro-database/git/trees/master:cht/") +
                                url_encode(ldir);

    RawDlCtx dl{};
    dl.fp = std::fopen(tmp_gz.c_str(), "wb");
    if (!dl.fp) return false;

    esp_http_client_config_t cfg{};
    cfg.url                   = api_url.c_str();
    cfg.event_handler         = &raw_dl_event_handler;
    cfg.user_data             = &dl;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.timeout_ms            = 20000;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    bool dl_ok = false;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client) {
        esp_http_client_set_header(client, "Accept-Encoding", "gzip");
        esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
        esp_err_t err = esp_http_client_perform(client);
        int status    = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        dl_ok = (err == ESP_OK && status == 200 && dl.write_ok && dl.rx_bytes > 32);
        if (!dl_ok) {
            ESP_LOGW(TAG, "Cheat index fetch failed for %s (err=%s, status=%d, rx=%u)",
                     sdir, esp_err_to_name(err), status, static_cast<unsigned>(dl.rx_bytes));
        }
    }
    std::fclose(dl.fp);
    dl.fp = nullptr;

    // Phase 2: Offline inflate + JSON parse after TLS buffers are freed
    bool ok = false;
    size_t parsed_count = 0;
    if (dl_ok) {
        if (progress_cb) progress_cb("Indexing cheat database...");
        std::unique_ptr<ChtTreeIndexCtx> ctx(new (std::nothrow) ChtTreeIndexCtx());
        ScopedFile in_fp(std::fopen(tmp_gz.c_str(), "rb"));
        ScopedFile out_fp(std::fopen(tmp_idx.c_str(), "wb"));
        if (ctx && in_fp && out_fp) {
            ctx->fp = out_fp.get();
            uint32_t chunks = 0;
            while (ctx->write_ok && !ctx->z_err && !ctx->z_done) {
                size_t n = std::fread(ctx->in_buf, 1, sizeof(ctx->in_buf), in_fp.get());
                if (n == 0) break;
                ctx->feed_raw(ctx->in_buf, n);
                if ((++chunks & 15u) == 0u) vTaskDelay(1);
            }
            ctx->flush_out();
            parsed_count = ctx->count;
            ok = (ctx->write_ok && !ctx->z_err && ctx->count > 0);
        }
    }
    std::remove(tmp_gz.c_str());

    if (ok) {
        std::remove(out_index_path.c_str());
        if (std::rename(tmp_idx.c_str(), out_index_path.c_str()) == 0) {
            ESP_LOGI(TAG, "Cached %u cheat index entries for %s",
                     static_cast<unsigned>(parsed_count), sdir);
            return true;
        }
    }
    std::remove(tmp_idx.c_str());
    return false;
}

bool find_best_cheat_match(SystemType sys, const std::string& index_path,
                           const std::string& rom_stem, std::string& out_name) {
    ScopedFile f(std::fopen(index_path.c_str(), "rb"));
    if (!f) return false;

    std::unique_ptr<StackTokens> q_toks(new (std::nothrow) StackTokens());
    std::unique_ptr<StackTokens> c_toks(new (std::nothrow) StackTokens());
    if (!q_toks || !c_toks) return false;

    tokenize_title_stack(rom_stem.data(), rom_stem.size(), *q_toks);
    if (q_toks->count == 0) return false;

    const bool q_wants_beta  = contains_ci(rom_stem, "beta");
    const bool q_wants_proto = contains_ci(rom_stem, "proto");
    const bool q_wants_demo  = contains_ci(rom_stem, "demo");
    const bool q_wants_unl   = contains_ci(rom_stem, "unl") || contains_ci(rom_stem, "pirate");
    const bool q_wants_eu    = contains_ci(rom_stem, "(Europe)") || contains_ci(rom_stem, "(E)");
    const bool q_wants_jp    = contains_ci(rom_stem, "(Japan)")  || contains_ci(rom_stem, "(J)");

    int best_score = 0;
    std::string best_name;

    constexpr size_t kReadBufSize = 4096;
    std::unique_ptr<char[]> heap_rbuf(new (std::nothrow) char[kReadBufSize]);
    char stack_rbuf[256];
    char*  rbuf     = heap_rbuf ? heap_rbuf.get() : stack_rbuf;
    size_t rbuf_cap = heap_rbuf ? kReadBufSize    : sizeof(stack_rbuf);

    char line[256];
    size_t line_len = 0;
    uint32_t line_num = 0;

    auto is_digits = [](const TokSlice& t) {
        if (t.len == 0) return false;
        for (uint8_t k = 0; k < t.len; ++k) {
            if (!std::isdigit(static_cast<unsigned char>(t.ptr[k]))) return false;
        }
        return true;
    };

    auto process_line = [&]() {
        while (line_len > 0 && line[line_len - 1] == '\r') --line_len;
        if (line_len == 0) return;
        line[line_len] = '\0';
        const size_t len = line_len;
        line_len = 0;

        if ((++line_num & 511u) == 0u) vTaskDelay(1);

        tokenize_title_stack(line, len, *c_toks);
        if (c_toks->count == 0) return;

        int matched = 0;
        uint32_t q_used = 0, c_used = 0;
        for (size_t qi = 0; qi < q_toks->count; ++qi) {
            for (size_t ci = 0; ci < c_toks->count; ++ci) {
                if (c_used & (1u << ci)) continue;
                if (tok_equal(q_toks->toks[qi], c_toks->toks[ci])) {
                    q_used |= (1u << qi);
                    c_used |= (1u << ci);
                    ++matched;
                    break;
                }
            }
        }
        if (matched == 0) return;

        int score = (2000 * matched) / static_cast<int>(q_toks->count + c_toks->count);
        if (q_toks->compact_len == c_toks->compact_len &&
            std::memcmp(q_toks->compact, c_toks->compact, q_toks->compact_len) == 0) {
            score += 320;
        } else if (matched == static_cast<int>(q_toks->count) && q_toks->count >= 2) {
            score += 200;
            int extra = static_cast<int>(c_toks->count) - matched;
            score -= std::min(extra * 22, 130);
        } else if (c_toks->compact_len >= 6 && q_toks->compact_len >= 6 &&
                   (mem_contains(c_toks->compact, c_toks->compact_len, q_toks->compact, q_toks->compact_len) ||
                    mem_contains(q_toks->compact, q_toks->compact_len, c_toks->compact, c_toks->compact_len))) {
            score += 90;
        }

        for (size_t qi = 0; qi < q_toks->count; ++qi) {
            if (!(q_used & (1u << qi)) && is_digits(q_toks->toks[qi])) score -= 240;
        }
        for (size_t ci = 0; ci < c_toks->count; ++ci) {
            if (!(c_used & (1u << ci)) && is_digits(c_toks->toks[ci])) score -= 180;
        }

        if (score < 760) return;

        // Region preference tie-breakers
        if (q_wants_eu && contains_ci_raw(line, len, "(Europe)"))         score += 34;
        else if (q_wants_jp && contains_ci_raw(line, len, "(Japan)"))     score += 34;
        else if (contains_ci_raw(line, len, "(USA)"))                     score += 30;
        else if (contains_ci_raw(line, len, "(USA, Europe)"))             score += 28;
        else if (contains_ci_raw(line, len, "(World)"))                   score += 24;
        else if (contains_ci_raw(line, len, "(Japan, USA)"))              score += 18;
        else if (contains_ci_raw(line, len, "(Europe)"))                  score += 16;
        else if (contains_ci_raw(line, len, "(Japan)"))                   score += 8;

        // Hardware-native cheat format preference:
        // - GB/GBC/NES/SNES: Game Genie patches SDRAM ROM cleanly; GameShark often targets FPGA-internal WRAM
        // - GBA: Code Breaker uses raw 82/32 EWRAM addresses that map directly to FPGA SRAM @ 0x4004_0000
        if (sys == SystemType::GBA) {
            if (contains_ci_raw(line, len, "(Code Breaker)"))             score += 95;
            else if (contains_ci_raw(line, len, "(GameShark)"))           score += 15;
            else if (contains_ci_raw(line, len, "(Action Replay)"))       score += 10;
        } else {
            if (contains_ci_raw(line, len, "(Game Genie)"))               score += 95;
            else if (contains_ci_raw(line, len, "(Pro Action Replay)"))   score += 20;
            else if (contains_ci_raw(line, len, "(GameShark)"))           score -= 20;
            else if (contains_ci_raw(line, len, "(Action Replay)"))       score -= 10;
        }

        if (!q_wants_beta  && contains_ci_raw(line, len, "(Beta"))  score -= 60;
        if (!q_wants_proto && contains_ci_raw(line, len, "(Proto")) score -= 60;
        if (!q_wants_demo  && contains_ci_raw(line, len, "(Demo"))  score -= 60;
        if (!q_wants_unl   && (contains_ci_raw(line, len, "(Unl)") || contains_ci_raw(line, len, "Hack"))) score -= 60;

        if (score > best_score) {
            best_score = score;
            best_name.assign(line, len);
        }
    };

    while (true) {
        size_t n = std::fread(rbuf, 1, rbuf_cap, f.get());
        if (n == 0) break;
        for (size_t i = 0; i < n; ++i) {
            char c = rbuf[i];
            if (c == '\n') process_line();
            else if (line_len + 1 < sizeof(line)) line[line_len++] = c;
        }
    }
    if (line_len > 0) process_line();

    if (best_score < 760 || best_name.empty()) return false;
    out_name = std::move(best_name);
    ESP_LOGI(TAG, "Cheat fuzzy match '%s' -> '%s' (score=%d)", rom_stem.c_str(), out_name.c_str(), best_score);
    return true;
}

// --- Cheat code decoding helpers ---

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool parse_hex_u32(const std::string& s, uint32_t& out) {
    if (s.empty() || s.size() > 8) return false;
    uint32_t v = 0;
    for (char c : s) {
        int h = hex_val(c);
        if (h < 0) return false;
        v = (v << 4) | static_cast<uint32_t>(h);
    }
    out = v;
    return true;
}

bool is_all_hex(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (hex_val(c) < 0) return false;
    }
    return true;
}

std::vector<std::string> split_delim(const std::string& s, const char* delims) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::strchr(delims, s[i])) ++i;
        size_t start = i;
        while (i < s.size() && !std::strchr(delims, s[i])) ++i;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

// --- GB / GBC Game Genie & Cart-SRAM GameShark ---
bool decode_gb_gg(const std::string& raw, uint16_t& addr, uint8_t& val, bool& has_cmp, uint8_t& cmp) {
    std::string h;
    h.reserve(9);
    for (char c : raw) {
        if (c == '-' || c == '+') continue;
        if (hex_val(c) < 0) return false;
        h.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    if (h.size() != 6 && h.size() != 9) return false;

    int d[9]{};
    for (size_t i = 0; i < h.size(); ++i) d[i] = hex_val(h[i]);
    val  = static_cast<uint8_t>((d[0] << 4) | d[1]);
    addr = static_cast<uint16_t>(((d[5] ^ 0xF) << 12) | (d[2] << 8) | (d[3] << 4) | d[4]);
    if (h.size() == 9) {
        uint8_t raw_cmp = static_cast<uint8_t>((d[6] << 4) | d[8]);
        uint8_t ror2    = static_cast<uint8_t>((raw_cmp >> 2) | ((raw_cmp & 3u) << 6));
        cmp     = static_cast<uint8_t>(ror2 ^ 0xBAu);
        has_cmp = true;
    } else {
        cmp     = 0;
        has_cmp = false;
    }
    return true;
}

void resolve_gb_cheat(CheatItem& item, const std::string& code_str,
                      FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size, uint32_t sram_size) {
    // Libretro GB/GBC .cht uses either "00A-17B-C49+..." OR "208+60A+E6E+..." (3-hex chunks separated by '+')
    std::vector<std::string> raw_toks = split_delim(code_str, "+;, \t\r\n");
    std::vector<std::string> codes;
    for (size_t i = 0; i < raw_toks.size(); ) {
        if (raw_toks[i].size() == 3 && is_all_hex(raw_toks[i])) {
            if (i + 2 < raw_toks.size() && raw_toks[i + 1].size() == 3 && is_all_hex(raw_toks[i + 1]) &&
                raw_toks[i + 2].size() == 3 && is_all_hex(raw_toks[i + 2])) {
                codes.push_back(raw_toks[i] + raw_toks[i + 1] + raw_toks[i + 2]);
                i += 3;
                continue;
            }
            if (i + 1 < raw_toks.size() && raw_toks[i + 1].size() == 3 && is_all_hex(raw_toks[i + 1])) {
                codes.push_back(raw_toks[i] + raw_toks[i + 1]);
                i += 2;
                continue;
            }
        }
        codes.push_back(raw_toks[i]);
        ++i;
    }

    bool saw_wram_gs = false;
    bool saw_unmatched = false;

    for (const auto& c : codes) {
        uint16_t addr = 0;
        uint8_t  val = 0, cmp = 0;
        bool     has_cmp = false;

        if (decode_gb_gg(c, addr, val, has_cmp, cmp)) {
            if (addr >= 0x8000u || !rom_fp || rom_size == 0) {
                saw_unmatched = true;
                continue;
            }
            if (addr < 0x4000u) {
                if (addr < rom_size && std::fseek(rom_fp, static_cast<long>(addr), SEEK_SET) == 0) {
                    int b = std::fgetc(rom_fp);
                    if (b >= 0 && (!has_cmp || static_cast<uint8_t>(b) == cmp)) {
                        item.rom_patches.push_back({rom_sdram_base + addr, static_cast<uint8_t>(b), val});
                    } else {
                        saw_unmatched = true;
                    }
                }
            } else {
                const uint32_t bank_off = static_cast<uint32_t>(addr - 0x4000u);
                const uint32_t num_banks = rom_size / 0x4000u;
                size_t hits = 0;
                for (uint32_t bank = 1; bank < num_banks && hits < 16; ++bank) {
                    const uint32_t off = bank * 0x4000u + bank_off;
                    if (off >= rom_size) break;
                    if (std::fseek(rom_fp, static_cast<long>(off), SEEK_SET) != 0) break;
                    int b = std::fgetc(rom_fp);
                    if (b < 0) break;
                    if (has_cmp) {
                        if (static_cast<uint8_t>(b) == cmp) {
                            item.rom_patches.push_back({rom_sdram_base + off, static_cast<uint8_t>(b), val});
                            ++hits;
                        }
                    } else if (num_banks <= 2) {
                        // 32 KiB ROM has only a single switchable bank (bank 1)
                        item.rom_patches.push_back({rom_sdram_base + off, static_cast<uint8_t>(b), val});
                        ++hits;
                    }
                }
                if (hits == 0) saw_unmatched = true;
            }
        } else if (c.size() == 8 && is_all_hex(c)) {
            // GameShark: BBVVLLHH (bank, val, addr_lo, addr_hi)
            uint32_t w = 0;
            if (parse_hex_u32(c, w)) {
                const uint8_t  bank = static_cast<uint8_t>((w >> 24) & 0xFFu);
                const uint8_t  gs_val = static_cast<uint8_t>((w >> 16) & 0xFFu);
                const uint16_t gs_addr = static_cast<uint16_t>(((w & 0xFFu) << 8) | ((w >> 8) & 0xFFu));
                if (gs_addr >= 0xA000u && gs_addr < 0xC000u && sram_size > 0) {
                    const uint32_t sram_off = static_cast<uint32_t>(bank & 0x0Fu) * 0x2000u + (gs_addr - 0xA000u);
                    if (sram_off < sram_size) {
                        item.live_ops.push_back({LiveCheatOpKind::Write8, 0x4000'0000u + sram_off, gs_val});
                    }
                } else if (gs_addr >= 0xC000u && gs_addr < 0xE000u) {
                    saw_wram_gs = true;
                }
            }
        }
    }

    if (!item.rom_patches.empty() || !item.live_ops.empty()) {
        item.supported = true;
        std::snprintf(item.tag, sizeof(item.tag), "%s", !item.rom_patches.empty() ? "ROM" : "SRAM");
    } else if (saw_wram_gs) {
        std::snprintf(item.tag, sizeof(item.tag), "WRAM N/A");
    } else if (saw_unmatched) {
        std::snprintf(item.tag, sizeof(item.tag), "REV N/A");
    } else {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
    }
}

// --- GBA CodeBreaker / Raw (Live EWRAM @ 0x4004_0000, Cart SRAM @ 0x4000_0000, ROM @ 0x3000_0000) ---
void resolve_gba_cheat(CheatItem& item, const std::string& code_str,
                       FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size, uint32_t sram_size) {
    std::vector<std::string> toks = split_delim(code_str, "+;, :\t\r\n");
    bool saw_iwram = false;
    bool saw_master_only = false;

    for (size_t i = 0; i + 1 < toks.size(); ) {
        const std::string& t0 = toks[i];
        const std::string& t1 = toks[i + 1];
        uint32_t a = 0, v = 0;
        if (t0.size() != 8 || !parse_hex_u32(t0, a) ||
            (t1.size() != 4 && t1.size() != 8) || !parse_hex_u32(t1, v)) {
            ++i;
            continue;
        }
        i += 2;

        // Skip CodeBreaker / GameShark master enable lines
        if (a == 0x00000000u || a == 0xDEADFACEu || (a >> 24) == 0x00u || (a >> 24) == 0x10u ||
            (a >> 24) == 0x90u) {
            saw_master_only = true;
            continue;
        }

        const uint8_t  type   = static_cast<uint8_t>((a >> 28) & 0x0Fu);
        const uint8_t  region = static_cast<uint8_t>((a >> 24) & 0x0Fu);
        const uint32_t off24  = a & 0x00FF'FFFFu;

        // Keypad conditional: 74000130 YYYY (CodeBreaker, active-low) or D0000020 YYYY (GameShark, active-high)
        if (type == 0x7u && region == 0x4u && off24 == 0x000130u) {
            item.live_ops.push_back({LiveCheatOpKind::CondKeypad, 0, v & 0x03FFu});
            continue;
        }
        if (a == 0xD0000020u) {
            item.live_ops.push_back({LiveCheatOpKind::CondKeypad, 0, (~v) & 0x03FFu});
            continue;
        }

        // EWRAM (0x0200_0000..0x0203_FFFF -> FPGA sramHost 0x4004_0000..0x4007_FFFF)
        if (region == 0x2u && off24 < 0x40000u) {
            const uint32_t fpga_addr = 0x4004'0000u + off24;
            if (type == 0x3u || (type == 0x0u && t1.size() == 4 && v <= 0xFFu)) {
                item.live_ops.push_back({LiveCheatOpKind::Write8, fpga_addr, v & 0xFFu});
            } else if (type == 0x8u || type == 0x1u) {
                item.live_ops.push_back({LiveCheatOpKind::Write16, fpga_addr & ~1u, v & 0xFFFFu});
            } else if (type == 0x0u && t1.size() == 8) {
                item.live_ops.push_back({LiveCheatOpKind::Write32, fpga_addr & ~3u, v});
            } else if (type == 0x2u) {
                item.live_ops.push_back({LiveCheatOpKind::Or16, fpga_addr & ~1u, v & 0xFFFFu});
            } else if (type == 0x6u) {
                item.live_ops.push_back({LiveCheatOpKind::And16, fpga_addr & ~1u, v & 0xFFFFu});
            } else if (type == 0x5u) {
                item.live_ops.push_back({LiveCheatOpKind::Add16, fpga_addr & ~1u, v & 0xFFFFu});
            } else if (type == 0x7u) {
                item.live_ops.push_back({LiveCheatOpKind::CondEq16, fpga_addr & ~1u, v & 0xFFFFu});
            } else if (type == 0xDu) {
                item.live_ops.push_back({LiveCheatOpKind::CondNe16, fpga_addr & ~1u, v & 0xFFFFu});
            } else if (type == 0x4u && i + 1 < toks.size()) {
                // CodeBreaker 16-bit slide: 42XXXXXX YYYY + TTTTCCCC SSSS
                uint32_t p0 = 0, p1 = 0;
                if (toks[i].size() == 8 && parse_hex_u32(toks[i], p0) &&
                    toks[i + 1].size() == 4 && parse_hex_u32(toks[i + 1], p1)) {
                    i += 2;
                    const uint32_t val_inc  = (p0 >> 16) & 0xFFFFu;
                    const uint32_t cnt      = std::min<uint32_t>(p0 & 0xFFFFu, 64u);
                    const uint32_t addr_inc = p1 & 0xFFFFu;
                    for (uint32_t k = 0; k < cnt; ++k) {
                        const uint32_t e_off = off24 + k * addr_inc;
                        if (e_off + 1 >= 0x40000u) break;
                        item.live_ops.push_back({
                            LiveCheatOpKind::Write16,
                            0x4004'0000u + (e_off & ~1u),
                            (v + k * val_inc) & 0xFFFFu
                        });
                    }
                }
            }
            continue;
        }

        // Cart SRAM (0x0E00_0000 -> FPGA 0x4000_0000)
        if (region == 0xEu && sram_size > 0 && off24 < sram_size) {
            const uint32_t fpga_addr = 0x4000'0000u + off24;
            if (type == 0x3u || type == 0x0u) {
                item.live_ops.push_back({LiveCheatOpKind::Write8, fpga_addr, v & 0xFFu});
            } else if (type == 0x8u || type == 0x1u) {
                item.live_ops.push_back({LiveCheatOpKind::Write16, fpga_addr & ~1u, v & 0xFFFFu});
            }
            continue;
        }

        // GBA ROM patch (0x0800_0000..0x09FF_FFFF -> FPGA SDRAM 0x3000_0000+)
        if ((region == 0x8u || region == 0x9u) && rom_fp && rom_size > 0) {
            const uint32_t rom_off = ((region - 0x8u) << 24) | off24;
            if (type == 0x3u && rom_off < rom_size) {
                if (std::fseek(rom_fp, static_cast<long>(rom_off), SEEK_SET) == 0) {
                    int b = std::fgetc(rom_fp);
                    if (b >= 0) {
                        item.rom_patches.push_back({rom_sdram_base + rom_off, static_cast<uint8_t>(b),
                                                    static_cast<uint8_t>(v & 0xFFu)});
                    }
                }
            } else if ((type == 0x8u || type == 0x1u) && (rom_off + 1u) < rom_size) {
                if (std::fseek(rom_fp, static_cast<long>(rom_off & ~1u), SEEK_SET) == 0) {
                    uint8_t orig[2]{};
                    if (std::fread(orig, 1, 2, rom_fp) == 2) {
                        item.rom_patches.push_back({rom_sdram_base + (rom_off & ~1u), orig[0],
                                                    static_cast<uint8_t>(v & 0xFFu)});
                        item.rom_patches.push_back({rom_sdram_base + (rom_off & ~1u) + 1u, orig[1],
                                                    static_cast<uint8_t>((v >> 8) & 0xFFu)});
                    }
                }
            }
            continue;
        }

        if (region == 0x3u) {
            saw_iwram = true;
        }
    }

    if (!item.live_ops.empty() || !item.rom_patches.empty()) {
        item.supported = true;
        std::snprintf(item.tag, sizeof(item.tag), "%s", !item.live_ops.empty() ? "EWRAM" : "ROM");
    } else if (saw_iwram) {
        std::snprintf(item.tag, sizeof(item.tag), "IWRAM N/A");
    } else if (saw_master_only) {
        std::snprintf(item.tag, sizeof(item.tag), "MASTER");
    } else {
        std::snprintf(item.tag, sizeof(item.tag), "ENC N/A");
    }
}

// --- NES Game Genie (6-char & 8-char) ---
bool decode_nes_gg(const std::string& raw, uint16_t& addr, uint8_t& val, bool& has_cmp, uint8_t& cmp) {
    static constexpr const char* kAlpha = "APZLGITYEOXUKSVN";
    uint8_t n[8]{};
    size_t cnt = 0;
    for (char c : raw) {
        if (c == '-') continue;
        const char* p = std::strchr(kAlpha, std::toupper(static_cast<unsigned char>(c)));
        if (!p || cnt >= 8) return false;
        n[cnt++] = static_cast<uint8_t>(p - kAlpha);
    }
    if (cnt != 6 && cnt != 8) return false;

    addr = static_cast<uint16_t>(
        0x8000u
        | ((n[3] & 7u) << 12)
        | ((n[5] & 7u) << 8) | ((n[4] & 8u) << 8)
        | ((n[2] & 7u) << 4) | ((n[1] & 8u) << 4)
        | (n[4] & 7u) | (n[3] & 8u));
    if (cnt == 6) {
        val     = static_cast<uint8_t>(((n[1] & 7u) << 4) | ((n[0] & 8u) << 4) | (n[0] & 7u) | (n[5] & 8u));
        cmp     = 0;
        has_cmp = false;
    } else {
        val     = static_cast<uint8_t>(((n[1] & 7u) << 4) | ((n[0] & 8u) << 4) | (n[0] & 7u) | (n[7] & 8u));
        cmp     = static_cast<uint8_t>(((n[7] & 7u) << 4) | ((n[6] & 8u) << 4) | (n[6] & 7u) | (n[5] & 8u));
        has_cmp = true;
    }
    return true;
}

void resolve_nes_cheat(CheatItem& item, const std::string& code_str,
                       FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size) {
    if (!rom_fp || rom_size <= 16) {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
        return;
    }
    uint8_t hdr[16]{};
    if (std::fseek(rom_fp, 0, SEEK_SET) != 0 || std::fread(hdr, 1, 16, rom_fp) != 16 ||
        std::memcmp(hdr, "NES\x1A", 4) != 0) {
        std::snprintf(item.tag, sizeof(item.tag), "HDR N/A");
        return;
    }
    const uint32_t prg_off  = 16u + ((hdr[6] & 0x04u) ? 512u : 0u);
    uint32_t       prg_size = static_cast<uint32_t>(hdr[4]) * 16384u;
    if (prg_size == 0 || prg_off + prg_size > rom_size) {
        prg_size = (rom_size > prg_off) ? (rom_size - prg_off) : 0;
    }

    auto toks = split_delim(code_str, "+;, \t\r\n");
    for (const auto& t : toks) {
        uint16_t addr = 0;
        uint8_t  val = 0, cmp = 0;
        bool     has_cmp = false;
        if (!decode_nes_gg(t, addr, val, has_cmp, cmp)) continue;
        if (prg_size == 0) continue;

        if (prg_size <= 0x8000u) {
            const uint32_t off = prg_off + (static_cast<uint32_t>(addr - 0x8000u) % prg_size);
            if (off < rom_size && std::fseek(rom_fp, static_cast<long>(off), SEEK_SET) == 0) {
                int b = std::fgetc(rom_fp);
                if (b >= 0 && (!has_cmp || static_cast<uint8_t>(b) == cmp)) {
                    item.rom_patches.push_back({rom_sdram_base + off, static_cast<uint8_t>(b), val});
                }
            }
        } else if (has_cmp) {
            // Scan all 8 KiB PRG banks for matching compare byte
            const uint32_t bank_off = addr & 0x1FFFu;
            size_t hits = 0;
            for (uint32_t base = 0; base + bank_off < prg_size && hits < 16; base += 0x2000u) {
                const uint32_t off = prg_off + base + bank_off;
                if (std::fseek(rom_fp, static_cast<long>(off), SEEK_SET) != 0) break;
                int b = std::fgetc(rom_fp);
                if (b >= 0 && static_cast<uint8_t>(b) == cmp) {
                    item.rom_patches.push_back({rom_sdram_base + off, static_cast<uint8_t>(b), val});
                    ++hits;
                }
            }
        }
    }

    if (!item.rom_patches.empty()) {
        item.supported = true;
        std::snprintf(item.tag, sizeof(item.tag), "ROM");
    } else {
        std::snprintf(item.tag, sizeof(item.tag), "RAM N/A");
    }
}

// --- SNES Game Genie (verified snes9x bit transposition) & ROM PAR ---
bool decode_snes_gg(const std::string& raw, uint32_t& addr, uint8_t& val) {
    static constexpr const char* kGenie = "DF4709156BC8A23E";
    uint32_t data = 0;
    size_t cnt = 0;
    for (char c : raw) {
        if (c == '-') continue;
        const char* p = std::strchr(kGenie, std::toupper(static_cast<unsigned char>(c)));
        if (!p || cnt >= 8) return false;
        data = (data << 4) | static_cast<uint32_t>(p - kGenie);
        ++cnt;
    }
    if (cnt != 8) return false;
    val = static_cast<uint8_t>((data >> 24) & 0xFFu);
    const uint32_t a = data & 0x00FF'FFFFu;
    addr = ((a & 0x003C00u) << 10)
         + ((a & 0x00003Cu) << 14)
         + ((a & 0xF00000u) >> 8)
         + ((a & 0x000003u) << 10)
         + ((a & 0x00C000u) >> 6)
         + ((a & 0x0F0000u) >> 12)
         + ((a & 0x0003C0u) >> 6);
    return true;
}

bool detect_snes_hirom(FILE* rom_fp, uint32_t smc_off, uint32_t rom_size) {
    auto score_header = [&](uint32_t hdr_off, bool expect_hi) -> int {
        if (hdr_off + 32 > rom_size) return -1;
        uint8_t h[32]{};
        if (std::fseek(rom_fp, static_cast<long>(hdr_off), SEEK_SET) != 0 ||
            std::fread(h, 1, 32, rom_fp) != 32) return -1;
        int s = 0;
        const uint16_t comp = static_cast<uint16_t>(h[0x1C] | (h[0x1D] << 8));
        const uint16_t sum  = static_cast<uint16_t>(h[0x1E] | (h[0x1F] << 8));
        if (static_cast<uint16_t>(comp + sum) == 0xFFFFu) s += 8;
        const uint8_t map_mode = h[0x15];
        if (expect_hi == ((map_mode & 1u) != 0)) s += 4;
        if ((map_mode & 0xE0u) == 0x20u) s += 2;
        return s;
    };
    int lo = score_header(smc_off + 0x7FC0u, false);
    int hi = score_header(smc_off + 0xFFC0u, true);
    return hi > lo;
}

bool snes_cpu_to_rom_offset(uint32_t cpu_addr, bool is_hirom, uint32_t payload_size, uint32_t& out_off) {
    const uint8_t  bank = static_cast<uint8_t>((cpu_addr >> 16) & 0xFFu);
    const uint16_t off  = static_cast<uint16_t>(cpu_addr & 0xFFFFu);
    if (bank == 0x7Eu || bank == 0x7Fu) return false; // SNES WRAM

    uint32_t rom_off = 0;
    if (is_hirom) {
        if ((bank >= 0xC0u) || (bank >= 0x40u && bank <= 0x7Du)) {
            rom_off = ((static_cast<uint32_t>(bank & 0x3Fu) << 16) | off);
        } else if (off >= 0x8000u) {
            rom_off = ((static_cast<uint32_t>(bank & 0x3Fu) << 16) | off);
        } else {
            return false;
        }
    } else {
        // LoROM
        if (off < 0x8000u) return false;
        rom_off = ((static_cast<uint32_t>(bank & 0x7Fu) << 15) | (off & 0x7FFFu));
    }
    if (payload_size == 0) return false;
    if (rom_off >= payload_size) rom_off %= payload_size;
    out_off = rom_off;
    return true;
}

void resolve_snes_cheat(CheatItem& item, const std::string& code_str,
                        FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size) {
    if (!rom_fp || rom_size < 0x8000u) {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
        return;
    }
    const uint32_t smc_off = ((rom_size % 1024u) == 512u) ? 512u : 0u;
    const uint32_t payload = rom_size - smc_off;
    const bool     hirom   = detect_snes_hirom(rom_fp, smc_off, rom_size);
    bool saw_wram = false;

    auto toks = split_delim(code_str, "+;, \t\r\n");
    for (const auto& t : toks) {
        uint32_t addr = 0;
        uint8_t  val = 0;
        bool decoded = false;

        if (t.size() == 9 && t[4] == '-') {
            decoded = decode_snes_gg(t, addr, val);
        } else if (t.size() == 8 && is_all_hex(t)) {
            uint32_t w = 0;
            if (parse_hex_u32(t, w)) {
                addr = (w >> 8) & 0x00FF'FFFFu;
                val  = static_cast<uint8_t>(w & 0xFFu);
                decoded = true;
            }
        }
        if (!decoded) continue;

        uint32_t mapped = 0;
        if (!snes_cpu_to_rom_offset(addr, hirom, payload, mapped)) {
            if (((addr >> 16) & 0xFEu) == 0x7Eu) saw_wram = true;
            continue;
        }
        const uint32_t file_off = smc_off + mapped;
        if (file_off < rom_size && std::fseek(rom_fp, static_cast<long>(file_off), SEEK_SET) == 0) {
            int b = std::fgetc(rom_fp);
            if (b >= 0) {
                item.rom_patches.push_back({rom_sdram_base + file_off, static_cast<uint8_t>(b), val});
            }
        }
    }

    if (!item.rom_patches.empty()) {
        item.supported = true;
        std::snprintf(item.tag, sizeof(item.tag), "ROM");
    } else if (saw_wram) {
        std::snprintf(item.tag, sizeof(item.tag), "WRAM N/A");
    } else {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
    }
}

struct ParsedChtEntry {
    std::string desc;
    std::string code;
};

// Lightweight RetroArch .cht parser (caps at MAX_CHEATS to keep SRAM lean)
std::vector<ParsedChtEntry> parse_cht_file(const std::string& path, size_t max_entries) {
    std::vector<ParsedChtEntry> out;
    ScopedFile f(std::fopen(path.c_str(), "rb"));
    if (!f) return out;

    char line[384];
    while (std::fgets(line, sizeof(line), f.get())) {
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#' || *p == '\r' || *p == '\n') continue;

        if (std::strncmp(p, "cheat", 5) != 0 || !std::isdigit(static_cast<unsigned char>(p[5]))) {
            continue;
        }
        char* end_idx = nullptr;
        unsigned long idx = std::strtoul(p + 5, &end_idx, 10);
        if (!end_idx || idx >= max_entries) continue;

        bool is_desc = (std::strncmp(end_idx, "_desc", 5) == 0);
        bool is_code = (std::strncmp(end_idx, "_code", 5) == 0);
        if (!is_desc && !is_code) continue;

        char* eq = std::strchr(end_idx, '=');
        if (!eq) continue;
        ++eq;
        while (*eq == ' ' || *eq == '\t') ++eq;

        std::string val;
        if (*eq == '"') {
            ++eq;
            while (*eq && *eq != '"' && *eq != '\r' && *eq != '\n') {
                if (*eq == '\\' && eq[1] != '\0') ++eq;
                val.push_back(*eq++);
            }
        } else {
            char* e = eq + std::strlen(eq);
            while (e > eq && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t')) --e;
            val.assign(eq, static_cast<size_t>(e - eq));
        }

        if (out.size() <= idx) out.resize(idx + 1);
        if (is_desc) out[idx].desc = std::move(val);
        else         out[idx].code = std::move(val);
    }

    // Remove empty slots
    out.erase(std::remove_if(out.begin(), out.end(), [](const ParsedChtEntry& e) {
        return e.code.empty();
    }), out.end());
    return out;
}

} // namespace

SystemType CheatEngine::infer_system(SystemType sys, const std::string& rom_path) {
    if (sys == SystemType::GB || sys == SystemType::GBC || sys == SystemType::GBA ||
        sys == SystemType::NES || sys == SystemType::SNES) {
        return sys;
    }
    if (!rom_path.empty()) {
        size_t dot = rom_path.find_last_of('.');
        if (dot != std::string::npos) {
            std::string ext = to_lower_copy(rom_path.substr(dot));
            if (ext == ".gb") return SystemType::GB;
            if (ext == ".gbc") return SystemType::GBC;
            if (ext == ".gba") return SystemType::GBA;
            if (ext == ".nes") return SystemType::NES;
            if (ext == ".sfc" || ext == ".smc") return SystemType::SNES;
        }
    }
    return SystemType::Unknown;
}

bool CheatEngine::is_system_supported(SystemType sys, const std::string& rom_path) {
    return short_sys_dir(infer_system(sys, rom_path)) != nullptr;
}

std::string CheatEngine::canonical_cheat_path(SystemType sys, const std::string& rom_path) {
    const SystemType eff = infer_system(sys, rom_path);
    const char* sdir = short_sys_dir(eff);
    if (!sdir || rom_path.empty()) return {};
    return std::string("/sdcard/cheats/") + sdir + "/" + rom_stem_from_path(rom_path) + ".cht";
}

std::string CheatEngine::resolve_cheat_file(SystemType sys, const std::string& rom_path) {
    const std::string primary = canonical_cheat_path(sys, rom_path);
    if (!primary.empty() && file_exists_reg(primary)) return primary;
    if (!rom_path.empty()) {
        const std::string sidecar = sidecar_cheat_path(rom_path);
        if (file_exists_reg(sidecar)) return sidecar;
    }
    return {};
}

bool CheatEngine::has_cheat_file(SystemType sys, const std::string& rom_path) {
    return !resolve_cheat_file(sys, rom_path).empty();
}

bool CheatEngine::delete_cheat_file(SystemType sys, const std::string& rom_path) {
    bool removed = false;
    const std::string primary = canonical_cheat_path(sys, rom_path);
    if (!primary.empty() && file_exists_reg(primary)) {
        if (std::remove(primary.c_str()) == 0) removed = true;
    }
    if (!rom_path.empty()) {
        const std::string sidecar = sidecar_cheat_path(rom_path);
        if (file_exists_reg(sidecar)) {
            if (std::remove(sidecar.c_str()) == 0) removed = true;
        }
    }
    return removed;
}

size_t CheatEngine::count_cheats_in_file(const std::string& cht_path) {
    ScopedFile f(std::fopen(cht_path.c_str(), "rb"));
    if (!f) return 0;
    size_t count = 0;
    char line[192];
    while (std::fgets(line, sizeof(line), f.get())) {
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (std::strncmp(p, "cheats", 6) == 0 && (p[6] == ' ' || p[6] == '\t' || p[6] == '=')) {
            if (char* eq = std::strchr(p, '=')) {
                unsigned long n = std::strtoul(eq + 1, nullptr, 10);
                if (n > 0) return static_cast<size_t>(std::min<unsigned long>(n, MAX_CHEATS));
            }
        }
        if (std::strncmp(p, "cheat", 5) == 0 && std::strstr(p, "_code")) {
            ++count;
        }
    }
    return std::min(count, MAX_CHEATS);
}

CheatDownloadResult CheatEngine::download_for_rom(
    SystemType sys,
    const std::string& rom_path,
    const std::function<void(const char*)>& progress_cb) {
    CheatDownloadResult res{};
    const SystemType eff = infer_system(sys, rom_path);
    const char* sdir = short_sys_dir(eff);
    const char* ldir = libretro_cht_dir(eff);
    if (!sdir || !ldir) {
        res.error_msg = "Cheats unsupported for system";
        return res;
    }

    std::string index_path;
    if (!ensure_cheat_index(eff, index_path, progress_cb)) {
        res.error_msg = "Catalog fetch failed";
        return res;
    }

    if (progress_cb) progress_cb("Matching ROM title...");
    const std::string stem = rom_stem_from_path(rom_path);
    std::string matched;
    if (!find_best_cheat_match(eff, index_path, stem, matched)) {
        res.not_found = true;
        res.error_msg = "No matching cheat file found";
        return res;
    }

    if (progress_cb) progress_cb("Downloading cheat file...");
    mkdir("/sdcard/cheats", 0755);
    const std::string sys_out_dir = std::string("/sdcard/cheats/") + sdir;
    mkdir(sys_out_dir.c_str(), 0755);

    const std::string final_path = canonical_cheat_path(eff, rom_path);
    const std::string tmp_path   = final_path + ".tmp";
    const std::string raw_url    = std::string("https://raw.githubusercontent.com/libretro/libretro-database/master/cht/") +
                                   url_encode(ldir) + "/" + url_encode(matched) + ".cht";

    RawDlCtx dl{};
    dl.fp = std::fopen(tmp_path.c_str(), "wb");
    if (!dl.fp) {
        res.error_msg = "SD card write failed";
        return res;
    }

    esp_http_client_config_t cfg{};
    cfg.url                   = raw_url.c_str();
    cfg.event_handler         = &raw_dl_event_handler;
    cfg.user_data             = &dl;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.timeout_ms            = 15000;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    bool dl_ok = false;
    int status = 0;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client) {
        esp_err_t err = esp_http_client_perform(client);
        status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        dl_ok = (err == ESP_OK && status == 200 && dl.write_ok && dl.rx_bytes > 12);
    }
    std::fclose(dl.fp);
    dl.fp = nullptr;

    if (!dl_ok) {
        std::remove(tmp_path.c_str());
        res.error_msg = (status == 404) ? "Cheat file missing upstream" : "Network download error";
        return res;
    }

    std::remove(final_path.c_str());
    if (std::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        res.error_msg = "Failed to save .cht file";
        return res;
    }

    // Quick dry-run decode against the ROM so we can show exact supported cheat count immediately
    CheatEngine probe;
    struct stat rst{};
    uint32_t rom_sz = (stat(rom_path.c_str(), &rst) == 0 && rst.st_size > 0)
                          ? static_cast<uint32_t>(rst.st_size)
                          : 0;
    probe.load_for_rom(eff, rom_path, 0x3000'0000u, rom_sz, 32 * 1024);

    res.ok               = true;
    res.matched_name     = matched;
    res.saved_path       = final_path;
    res.total_cheats     = probe.count();
    res.supported_cheats = probe.supported_count();
    ESP_LOGI(TAG, "Saved cheats: %s (%u/%u supported)",
             final_path.c_str(),
             static_cast<unsigned>(res.supported_cheats),
             static_cast<unsigned>(res.total_cheats));
    return res;
}

bool CheatEngine::load_for_rom(SystemType sys,
                               const std::string& rom_path,
                               uint32_t rom_sdram_base,
                               uint32_t rom_size,
                               uint32_t cart_sram_size) {
    clear();
    sys_ = infer_system(sys, rom_path);
    if (!is_system_supported(sys_, rom_path)) return false;

    cht_path_ = resolve_cheat_file(sys_, rom_path);
    if (cht_path_.empty()) return false;

    auto parsed = parse_cht_file(cht_path_, MAX_CHEATS);
    if (parsed.empty()) {
        cht_path_.clear();
        return false;
    }

    ScopedFile rom_fp(std::fopen(rom_path.c_str(), "rb"));
    cheats_.reserve(parsed.size());
    for (size_t i = 0; i < parsed.size(); ++i) {
        CheatItem item{};
        item.desc = parsed[i].desc.empty()
                        ? ("Cheat #" + std::to_string(i + 1))
                        : std::move(parsed[i].desc);
        item.enabled = false; // Always start OFF for a fresh gaming session

        switch (sys_) {
            case SystemType::GB:
            case SystemType::GBC:
                resolve_gb_cheat(item, parsed[i].code, rom_fp.get(), rom_sdram_base, rom_size, cart_sram_size);
                break;
            case SystemType::GBA:
                resolve_gba_cheat(item, parsed[i].code, rom_fp.get(), rom_sdram_base, rom_size, cart_sram_size);
                break;
            case SystemType::NES:
                resolve_nes_cheat(item, parsed[i].code, rom_fp.get(), rom_sdram_base, rom_size);
                break;
            case SystemType::SNES:
                resolve_snes_cheat(item, parsed[i].code, rom_fp.get(), rom_sdram_base, rom_size);
                break;
            default:
                break;
        }
        cheats_.push_back(std::move(item));
    }

    ESP_LOGI(TAG, "Loaded %u cheats (%u hardware-supported) from %s",
             static_cast<unsigned>(cheats_.size()),
             static_cast<unsigned>(supported_count()),
             cht_path_.c_str());
    return !cheats_.empty();
}

void CheatEngine::clear() {
    sys_ = SystemType::Unknown;
    cht_path_.clear();
    cheats_.clear();
    active_live_count_ = 0;
}

size_t CheatEngine::enabled_count() const {
    size_t n = 0;
    for (const auto& c : cheats_) {
        if (c.enabled) ++n;
    }
    return n;
}

size_t CheatEngine::supported_count() const {
    size_t n = 0;
    for (const auto& c : cheats_) {
        if (c.supported) ++n;
    }
    return n;
}

void CheatEngine::recompute_active_live_count() {
    size_t n = 0;
    for (const auto& c : cheats_) {
        if (c.enabled && !c.live_ops.empty()) ++n;
    }
    active_live_count_ = n;
}

bool CheatEngine::patch_sdram_byte(hal::FpgaBus& fpga, uint32_t sdram_addr, uint8_t value) {
    const uint32_t aligned = sdram_addr & ~3u;
    const uint32_t lane    = sdram_addr & 3u;
    alignas(4) uint8_t word[4]{};
    if (fpga.read_block(4'000'000, hal::WordSize::Bits32, aligned, {word, 4}) != ESP_OK) {
        return false;
    }
    word[lane] = value;
    return fpga.write_block(10'000'000, hal::WordSize::Bits32, aligned, {word, 4}) == ESP_OK;
}

bool CheatEngine::read_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t& out_val) {
    alignas(4) uint8_t buf[2]{};
    if (fpga.read_block(4'000'000, hal::WordSize::Bits16, fpga_addr & ~1u, {buf, 2}) != ESP_OK) {
        return false;
    }
    out_val = static_cast<uint16_t>(buf[0] | (static_cast<uint16_t>(buf[1]) << 8));
    return true;
}

bool CheatEngine::write_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t val) {
    alignas(4) uint8_t buf[2] = {
        static_cast<uint8_t>(val & 0xFFu),
        static_cast<uint8_t>((val >> 8) & 0xFFu)
    };
    return fpga.write_block(10'000'000, hal::WordSize::Bits16, fpga_addr & ~1u, {buf, 2}) == ESP_OK;
}

bool CheatEngine::write_sram8(hal::FpgaBus& fpga, uint32_t fpga_addr, uint8_t val) {
    uint16_t cur = 0;
    if (!read_sram16(fpga, fpga_addr, cur)) return false;
    if (fpga_addr & 1u) {
        cur = static_cast<uint16_t>((cur & 0x00FFu) | (static_cast<uint16_t>(val) << 8));
    } else {
        cur = static_cast<uint16_t>((cur & 0xFF00u) | val);
    }
    return write_sram16(fpga, fpga_addr, cur);
}

bool CheatEngine::set_enabled(hal::FpgaBus& fpga, size_t idx, bool enable) {
    if (idx >= cheats_.size()) return false;
    auto& c = cheats_[idx];
    if (!c.supported) return false;
    if (c.enabled == enable) return true;

    c.enabled = enable;

    // Apply or restore SDRAM ROM patches cleanly
    if (!c.rom_patches.empty()) {
        if (enable) {
            for (const auto& p : c.rom_patches) {
                patch_sdram_byte(fpga, p.sdram_addr, p.new_byte);
            }
            c.applied_rom = true;
        } else {
            for (const auto& p : c.rom_patches) {
                // Only restore original byte if no other currently-enabled cheat targets this same address
                bool still_patched = false;
                for (size_t j = 0; j < cheats_.size(); ++j) {
                    if (j == idx || !cheats_[j].enabled) continue;
                    for (const auto& op : cheats_[j].rom_patches) {
                        if (op.sdram_addr == p.sdram_addr) {
                            patch_sdram_byte(fpga, op.sdram_addr, op.new_byte);
                            still_patched = true;
                            break;
                        }
                    }
                    if (still_patched) break;
                }
                if (!still_patched) {
                    patch_sdram_byte(fpga, p.sdram_addr, p.orig_byte);
                }
            }
            c.applied_rom = false;
        }
    }

    recompute_active_live_count();
    return true;
}

bool CheatEngine::toggle(hal::FpgaBus& fpga, size_t idx) {
    if (idx >= cheats_.size() || !cheats_[idx].supported) return false;
    return set_enabled(fpga, idx, !cheats_[idx].enabled);
}

void CheatEngine::disable_all(hal::FpgaBus& fpga) {
    for (size_t i = 0; i < cheats_.size(); ++i) {
        if (cheats_[i].enabled) {
            set_enabled(fpga, i, false);
        }
    }
    active_live_count_ = 0;
}

void CheatEngine::reapply_enabled_rom_patches(hal::FpgaBus& fpga) {
    for (auto& c : cheats_) {
        if (c.enabled && !c.rom_patches.empty()) {
            for (const auto& p : c.rom_patches) {
                patch_sdram_byte(fpga, p.sdram_addr, p.new_byte);
            }
            c.applied_rom = true;
        }
    }
}

void CheatEngine::tick_live_ram(hal::FpgaBus& fpga) {
    if (active_live_count_ == 0) return;

    bool have_keypad = false;
    uint16_t gba_keyinput = 0x03FFu; // Active-low (1 = released)

    auto get_gba_keyinput = [&]() -> uint16_t {
        if (have_keypad) return gba_keyinput;
        have_keypad = true;
        uint32_t raw = 0;
        if (fpga.read_u32(reg::STATUS_BUTTON, raw) == ESP_OK) {
            uint16_t pressed = 0;
            if (raw & (1u << 11)) pressed |= (1u << 0); // A
            if (raw & (1u << 10)) pressed |= (1u << 1); // B
            if (raw & (1u << 0))  pressed |= (1u << 2); // Select
            if (raw & (1u << 1))  pressed |= (1u << 3); // Start
            if (raw & (1u << 4))  pressed |= (1u << 4); // Right
            if (raw & (1u << 5))  pressed |= (1u << 5); // Left
            if (raw & (1u << 7))  pressed |= (1u << 6); // Up
            if (raw & (1u << 6))  pressed |= (1u << 7); // Down
            if (raw & (1u << 2))  pressed |= (1u << 8); // R
            if (raw & (1u << 3))  pressed |= (1u << 9); // L
            gba_keyinput = static_cast<uint16_t>((~pressed) & 0x03FFu);
        }
        return gba_keyinput;
    };

    for (const auto& c : cheats_) {
        if (!c.enabled || c.live_ops.empty()) continue;

        bool skip_next = false;
        for (const auto& op : c.live_ops) {
            if (skip_next) {
                skip_next = false;
                continue;
            }
            switch (op.kind) {
                case LiveCheatOpKind::Write8:
                    write_sram8(fpga, op.fpga_addr, static_cast<uint8_t>(op.value & 0xFFu));
                    break;
                case LiveCheatOpKind::Write16:
                    write_sram16(fpga, op.fpga_addr, static_cast<uint16_t>(op.value & 0xFFFFu));
                    break;
                case LiveCheatOpKind::Write32:
                    write_sram16(fpga, op.fpga_addr, static_cast<uint16_t>(op.value & 0xFFFFu));
                    write_sram16(fpga, op.fpga_addr + 2u, static_cast<uint16_t>((op.value >> 16) & 0xFFFFu));
                    break;
                case LiveCheatOpKind::Or16: {
                    uint16_t cur = 0;
                    if (read_sram16(fpga, op.fpga_addr, cur)) {
                        write_sram16(fpga, op.fpga_addr, static_cast<uint16_t>(cur | (op.value & 0xFFFFu)));
                    }
                    break;
                }
                case LiveCheatOpKind::And16: {
                    uint16_t cur = 0;
                    if (read_sram16(fpga, op.fpga_addr, cur)) {
                        write_sram16(fpga, op.fpga_addr, static_cast<uint16_t>(cur & (op.value & 0xFFFFu)));
                    }
                    break;
                }
                case LiveCheatOpKind::Add16: {
                    uint16_t cur = 0;
                    if (read_sram16(fpga, op.fpga_addr, cur)) {
                        write_sram16(fpga, op.fpga_addr, static_cast<uint16_t>(cur + (op.value & 0xFFFFu)));
                    }
                    break;
                }
                case LiveCheatOpKind::CondEq16: {
                    uint16_t cur = 0;
                    if (!read_sram16(fpga, op.fpga_addr, cur) || cur != static_cast<uint16_t>(op.value & 0xFFFFu)) {
                        skip_next = true;
                    }
                    break;
                }
                case LiveCheatOpKind::CondNe16: {
                    uint16_t cur = 0;
                    if (!read_sram16(fpga, op.fpga_addr, cur) || cur == static_cast<uint16_t>(op.value & 0xFFFFu)) {
                        skip_next = true;
                    }
                    break;
                }
                case LiveCheatOpKind::CondKeypad: {
                    // CodeBreaker 74000130 YYYY compares directly against GBA KEYINPUT (active-low)
                    if (get_gba_keyinput() != static_cast<uint16_t>(op.value & 0x03FFu)) {
                        skip_next = true;
                    }
                    break;
                }
            }
        }
    }
}

} // namespace gamebub::core
