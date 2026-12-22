#include "core/cheats.hpp"
#include "core/raii.hpp"
#include "core/title_match.hpp"
#include "hal/board_rev4.hpp"
#include "net/paged_inflate.hpp"
#include "ui/i18n.hpp"
#include "version.hpp"

#include <algorithm>
#include <array>
#include <atomic>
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
#include <esp_rom_crc.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace gamebub::core {

using namespace gamebub::rev4;
static constexpr const char* TAG = "cheats";

namespace {

using namespace title_match;

constexpr uint8_t  kChtFlagMaster   = 0x01u;
constexpr uint8_t  kChtFlagHasRom   = 0x02u;
constexpr uint8_t  kChtFlagHasLive  = 0x04u;
constexpr uint32_t kCheatCacheMagic = 0x31584347u; // "GCX1"
constexpr uint16_t kCheatCacheVer   = 1u;

struct CheatCatalogRecord {
    uint32_t code_off{0};
    uint16_t code_len{0};
    uint16_t catalog_index{0};
    uint8_t  flags{0};
    uint8_t  _pad{0};
    char     tag[14]{};
    char     desc[136]{};
};
static_assert(sizeof(CheatCatalogRecord) == 160, "Fixed-size SD cheat catalog record");

struct CheatCacheHeader {
    uint32_t magic{kCheatCacheMagic};
    uint16_t version{kCheatCacheVer};
    uint16_t record_size{sizeof(CheatCatalogRecord)};
    int64_t  cht_mtime{0};
    uint32_t cht_size{0};
    uint32_t rom_size{0};
    uint32_t flags_sig{0};
    uint32_t catalog_count{0};
    uint32_t raw_parsed_count{0};
    uint32_t dat_size{0};
    uint32_t rom_path_hash{0};
    uint32_t reserved{0};
};
static_assert(sizeof(CheatCacheHeader) == 48, "Fixed-size persistent cheat cache header");

uint32_t fnv1a_32_str(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

uint64_t fnv1a_64_str(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

const char* cheat_cache_dir() {
#ifdef ESP_PLATFORM
    return "/sdcard/system/cht_cache";
#else
    return "/tmp/gemos_cht_cache";
#endif
}

void ensure_cheat_cache_dir() {
#ifdef ESP_PLATFORM
    mkdir("/sdcard/system", 0775);
#endif
    mkdir(cheat_cache_dir(), 0775);
}

void cheat_cache_paths(const std::string& cht_path, std::string& out_idx, std::string& out_dat) {
    if (cht_path.empty()) {
        out_idx.clear();
        out_dat.clear();
        return;
    }
    const uint64_t h = fnv1a_64_str(cht_path);
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "%s/%016llx.idx", cheat_cache_dir(), static_cast<unsigned long long>(h));
    out_idx = buf;
    std::snprintf(buf, sizeof(buf), "%s/%016llx.dat", cheat_cache_dir(), static_cast<unsigned long long>(h));
    out_dat = buf;
}

void invalidate_cheat_cache_paths(const std::string& cht_path) {
    std::string idx, dat;
    cheat_cache_paths(cht_path, idx, dat);
    if (!idx.empty()) {
        std::remove(idx.c_str());
        std::remove((idx + ".tmp").c_str());
    }
    if (!dat.empty()) {
        std::remove(dat.c_str());
        std::remove((dat + ".tmp").c_str());
    }
}

void copy_utf8_trunc(char* dst, size_t dst_sz, const std::string& src) {
    if (dst_sz == 0) return;
    size_t n = std::min(src.size(), dst_sz - 1u);
    // Avoid slicing in the middle of a multi-byte UTF-8 sequence
    if (n < src.size()) {
        while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0u) == 0x80u) {
            --n;
        }
    }
    if (n > 0) std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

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
        case SystemType::GB:        return "gb";
        case SystemType::GBC:       return "gbc";
        case SystemType::GBA:       return "gba";
        case SystemType::NES:       return "nes";
        case SystemType::SNES:      return "snes";
        case SystemType::MegaDrive: return "md";
        default:                    return nullptr;
    }
}

const char* libretro_cht_dir(SystemType sys) {
    switch (sys) {
        case SystemType::GB:        return "Nintendo - Game Boy";
        case SystemType::GBC:       return "Nintendo - Game Boy Color";
        case SystemType::GBA:       return "Nintendo - Game Boy Advance";
        case SystemType::NES:       return "Nintendo - Nintendo Entertainment System";
        case SystemType::SNES:      return "Nintendo - Super Nintendo Entertainment System";
        case SystemType::MegaDrive: return "Sega - Mega Drive - Genesis";
        default:                    return nullptr;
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

std::string unescape_html_entities(const std::string& s) {
    if (s.find('&') == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            auto match = [&](const char* ent, char rep) -> bool {
                const size_t elen = std::strlen(ent);
                if (i + elen <= s.size() && std::memcmp(s.data() + i, ent, elen) == 0) {
                    out.push_back(rep);
                    i += elen - 1;
                    return true;
                }
                return false;
            };
            if (match("&amp;", '&') || match("&quot;", '"') || match("&#39;", '\'') ||
                match("&apos;", '\'') || match("&lt;", '<') || match("&gt;", '>') ||
                match("&eacute;", 'e') || match("&Eacute;", 'E') || match("&nbsp;", ' ')) {
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

// Identify real Master / Enable codes without matching gameplay cheats like "Master Balls",
// "Master Sword", "Boss ... master code", or "Regional lockout bypass. Master code is necessary"
bool is_master_cheat_desc(const std::string& desc) {
    size_t a = 0, b = desc.size();
    while (a < b && std::isspace(static_cast<unsigned char>(desc[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(desc[b - 1]))) --b;
    if (a >= b) return false;

    const char* s = desc.data() + a;
    const size_t n = b - a;
    if (contains_ci_raw(s, n, "is necessary") ||
        contains_ci_raw(s, n, "is required") ||
        contains_ci_raw(s, n, "needs master") ||
        contains_ci_raw(s, n, "requires master")) {
        return false;
    }
    auto starts_ci = [&](const char* pfx) {
        const size_t pl = std::strlen(pfx);
        return n >= pl && equals_ci_raw(s, pfx, pl);
    };
    if (n == 6 && equals_ci_raw(s, "master", 6)) return true;
    return starts_ci("master code") ||
           starts_ci("master (") ||
           starts_ci("master [") ||
           starts_ci("master:") ||
           starts_ci("master -") ||
           starts_ci("enable code") ||
           starts_ci("must be on") ||
           contains_ci_raw(s, n, "(m)") ||
           contains_ci_raw(s, n, "[m]") ||
           contains_ci_raw(s, n, "(must be on)");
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
    bool                     z_init{false};
    bool                     z_done{false};
    bool                     z_err{false};
    gamebub::net::PagedInflater inflater{};
    uint8_t                  in_buf[1024]{};
    char                     out_buf[2048]{};
    size_t                   out_pos{0};

    enum class State {
        ScanKey, MatchPathKey, SkipStr, SkipStrEscape,
        ScanColon, ScanQuote, CollectVal, Escape
    } state{State::ScanKey};
    char   key_buf[8]{};
    size_t key_pos{0};
    char   val_buf[240]{};
    size_t val_len{0};

    ~ChtTreeIndexCtx() {
        inflater.reset();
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
            if (!inflater.init(gamebub::net::PagedInflater::Mode::Gzip)) {
                z_err = true;
                return;
            }
            z_init = true;
        }
        const auto st = inflater.feed(data, len, [&](const uint8_t* out, size_t n) {
            feed_json(reinterpret_cast<const char*>(out), n);
            return write_ok;
        });
        if (st == gamebub::net::PagedInflater::Status::StreamEnd) z_done = true;
        else if (st != gamebub::net::PagedInflater::Status::Ok)   z_err  = true;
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
        if (!fp || !write_ok || val_len == 0) return;
        val_buf[val_len] = '\0';
        if (val_buf[0] == '.' ||
            std::memchr(val_buf, '/', val_len) != nullptr ||
            std::memchr(val_buf, '\n', val_len) != nullptr) {
            return;
        }

        size_t name_len = val_len;
        if (val_len > 4 && equals_ci_raw(val_buf + val_len - 4, ".cht", 4)) {
            name_len = val_len - 4;
        } else {
            // Accept extensionless cheat files (e.g. "Pokemon Unbound" in libretro-database),
            // while skipping non-cheat files that carry an alphabetic extension (e.g. ".xml", ".md", ".txt").
            const char* dot = std::strrchr(val_buf, '.');
            if (dot != nullptr) {
                const size_t ext_len = static_cast<size_t>((val_buf + val_len) - (dot + 1));
                bool all_alpha = (ext_len >= 1 && ext_len <= 6);
                for (size_t k = 0; k < ext_len && all_alpha; ++k) {
                    if (!std::isalpha(static_cast<unsigned char>(dot[1 + k]))) all_alpha = false;
                }
                if (all_alpha) return;
            }
        }
        if (name_len == 0) return;

        write_out(val_buf, name_len);
        const char nl = '\n';
        write_out(&nl, 1);
        if (write_ok) ++count;
    }
};

bool check_https_heap_ready(const char* phase, std::string* out_err = nullptr) {
    constexpr size_t kMinFree    = 38 * 1024u;
    constexpr size_t kMinLargest = 18 * 1024u;
    size_t free_now    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    for (int i = 0; i < 6 && (free_now < kMinFree || largest_now < kMinLargest); ++i) {
        vTaskDelay(pdMS_TO_TICKS(40));
        free_now    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    }
    const uint32_t stack_hwm = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr)) * sizeof(StackType_t);
    if (free_now < kMinFree || largest_now < kMinLargest) {
        ESP_LOGW(TAG, "Deferring cheat HTTPS [%s]: low SRAM (free=%u, largest=%u, stack_hwm=%lu)",
                 phase ? phase : "http",
                 static_cast<unsigned>(free_now),
                 static_cast<unsigned>(largest_now),
                 static_cast<unsigned long>(stack_hwm));
        if (out_err) {
            char msg[48];
            std::snprintf(msg, sizeof(msg), "Low RAM (%u/%uKB)",
                          static_cast<unsigned>(free_now / 1024u),
                          static_cast<unsigned>(largest_now / 1024u));
            *out_err = msg;
        }
        return false;
    }
    ESP_LOGI(TAG, "Cheat HTTPS [%s]: free=%u largest=%u stack_hwm=%lu",
             phase ? phase : "http",
             static_cast<unsigned>(free_now),
             static_cast<unsigned>(largest_now),
             static_cast<unsigned long>(stack_hwm));
    return true;
}

struct CheatHttpsJob {
    const char*                     phase{nullptr};
    const esp_http_client_config_t* cfg{nullptr};
    bool                            send_gzip{false};
    bool                            send_github_accept{false};
    SemaphoreHandle_t               done_sem{nullptr};
    esp_err_t                       err{ESP_FAIL};
    int                             status{0};
    bool                            low_ram{false};
    char                            err_msg[64]{};
};

void cheat_https_worker_entry(void* arg) {
    auto* job = static_cast<CheatHttpsJob*>(arg);
    if (job && job->cfg) {
        std::string ram_err;
        if (!check_https_heap_ready(job->phase, &ram_err)) {
            job->err     = ESP_ERR_NO_MEM;
            job->low_ram = true;
            std::snprintf(job->err_msg, sizeof(job->err_msg), "%s", ram_err.c_str());
        } else {
            esp_http_client_handle_t client = esp_http_client_init(job->cfg);
            if (!client) {
                job->err = ESP_ERR_NO_MEM;
            } else {
                if (job->send_gzip) {
                    esp_http_client_set_header(client, "Accept-Encoding", "gzip");
                }
                if (job->send_github_accept) {
                    esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
                }
                job->err    = esp_http_client_perform(client);
                job->status = esp_http_client_get_status_code(client);
                esp_http_client_cleanup(client);
            }
            const uint32_t post_hwm =
                static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr)) * sizeof(StackType_t);
            ESP_LOGI(TAG, "Cheat HTTPS [%s] done: err=%s status=%d free=%u largest=%u stack_hwm=%lu",
                     job->phase ? job->phase : "http",
                     esp_err_to_name(job->err), job->status,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned long>(post_hwm));
        }
    }
    if (job && job->done_sem) {
        xSemaphoreGive(job->done_sem);
    }
    vTaskDelete(nullptr);
}

// Offload mbedTLS/X.509 handshake onto a pristine 10 KiB Core-0 stack so ui_task never overflows.
esp_err_t perform_cheat_https_on_core0(const char* phase,
                                       const esp_http_client_config_t& cfg,
                                       bool send_gzip,
                                       bool send_github_accept,
                                       int& out_status,
                                       std::string* out_err = nullptr) {
    out_status = 0;
    StaticSemaphore_t sem_buf{};
    SemaphoreHandle_t done_sem = xSemaphoreCreateBinaryStatic(&sem_buf);
    CheatHttpsJob job{};
    job.phase              = phase;
    job.cfg                = &cfg;
    job.send_gzip          = send_gzip;
    job.send_github_accept = send_github_accept;
    job.done_sem           = done_sem;

    constexpr uint32_t kWorkerStack = 10 * 1024;
    if (xTaskCreatePinnedToCore(&cheat_https_worker_entry, "cht_http", kWorkerStack, &job, 4, nullptr, 0) != pdPASS) {
        const size_t free_now    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        ESP_LOGW(TAG, "Failed to spawn cht_http [%s]: free=%u largest=%u",
                 phase ? phase : "http",
                 static_cast<unsigned>(free_now),
                 static_cast<unsigned>(largest_now));
        if (out_err) {
            char msg[48];
            std::snprintf(msg, sizeof(msg), "Low RAM (%u/%uKB)",
                          static_cast<unsigned>(free_now / 1024u),
                          static_cast<unsigned>(largest_now / 1024u));
            *out_err = msg;
        }
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(done_sem, portMAX_DELAY);
    // Let Core 0 IDLE task immediately reclaim the deleted 10 KiB worker stack
    vTaskDelay(pdMS_TO_TICKS(25));

    out_status = job.status;
    if (job.low_ram && out_err && job.err_msg[0]) {
        *out_err = job.err_msg;
    }
    return job.err;
}

bool ensure_cheat_index(SystemType sys, std::string& out_index_path,
                        const std::function<void(const char*)>& progress_cb) {
    const char* sdir = short_sys_dir(sys);
    const char* ldir = libretro_cht_dir(sys);
    if (!sdir || !ldir) return false;

    mkdir("/sdcard/cheats", 0755);
    out_index_path = std::string("/sdcard/cheats/.idx2_") + sdir + ".txt";
    struct stat st{};
    if (stat(out_index_path.c_str(), &st) == 0 && st.st_size > 64) {
        return true;
    }
    // Remove legacy v1 index cache (which omitted extensionless cheat files like "Pokemon Unbound")
    std::remove((std::string("/sdcard/cheats/.idx_") + sdir + ".txt").c_str());

    if (progress_cb) progress_cb(TRW("Downloading cheat catalog...", 34));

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
    cfg.buffer_size           = 2048;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    int status = 0;
    esp_err_t err = perform_cheat_https_on_core0("cht_index", cfg, /*send_gzip=*/true,
                                                 /*send_github_accept=*/true, status);
    const bool dl_ok = (err == ESP_OK && status == 200 && dl.write_ok && dl.rx_bytes > 32);
    if (!dl_ok) {
        ESP_LOGW(TAG, "Cheat index fetch failed for %s (err=%s, status=%d, rx=%u)",
                 sdir, esp_err_to_name(err), status, static_cast<unsigned>(dl.rx_bytes));
    }
    std::fclose(dl.fp);
    dl.fp = nullptr;

    // Phase 2: Offline inflate + JSON parse after TLS buffers are freed
    bool ok = false;
    size_t parsed_count = 0;
    if (dl_ok) {
        if (progress_cb) progress_cb(TRW("Indexing cheat database...", 34));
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

// Offline streaming gzip + No-Intro .dat parser emitting compact "<CRC8>|<SERIAL>|<Name>\n" lines
struct DatIndexCtx {
    FILE*  fp{nullptr};
    bool   write_ok{true};
    size_t count{0};

    bool     is_gzip{false};
    bool     checked_magic{false};
    bool                        z_init{false};
    bool                        z_done{false};
    bool                        z_err{false};
    gamebub::net::PagedInflater inflater{};
    uint8_t                     in_buf[1024]{};
    char                        out_buf[2048]{};
    size_t                      out_pos{0};

    char     line_buf[512]{};
    size_t   line_len{0};
    bool     in_game{false};
    char     cur_name[240]{};
    size_t   cur_name_len{0};
    char     cur_serial[16]{};
    size_t   cur_serial_len{0};

    ~DatIndexCtx() {
        inflater.reset();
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

    static bool is_hex8(const char* p) {
        for (int i = 0; i < 8; ++i) {
            unsigned char c = static_cast<unsigned char>(p[i]);
            if (!std::isxdigit(c)) return false;
        }
        return true;
    }

    static size_t extract_quoted(const char* start, char* dst, size_t cap, bool to_upper = false) {
        const char* q1 = std::strchr(start, '"');
        if (!q1) return 0;
        ++q1;
        size_t n = 0;
        while (*q1 && *q1 != '"' && *q1 != '\r' && *q1 != '\n') {
            char c = *q1++;
            if (c == '|') c = '-';
            if (to_upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (n + 1 < cap) dst[n++] = c;
        }
        dst[n] = '\0';
        return n;
    }

    void process_line() {
        while (line_len > 0 && (line_buf[line_len - 1] == '\r' || line_buf[line_len - 1] == ' ' || line_buf[line_len - 1] == '\t')) {
            --line_len;
        }
        line_buf[line_len] = '\0';
        const char* p = line_buf;
        while (*p == ' ' || *p == '\t') ++p;
        const size_t rem = line_len - static_cast<size_t>(p - line_buf);
        line_len = 0;
        if (rem == 0) return;

        if (std::strncmp(p, "game (", 6) == 0 || std::strcmp(p, "game(") == 0) {
            in_game        = true;
            cur_name_len   = 0;
            cur_serial_len = 0;
            return;
        }
        if (p[0] == ')' && p[1] == '\0') {
            in_game = false;
            return;
        }
        if (!in_game) return;

        if (std::strncmp(p, "name ", 5) == 0 || std::strncmp(p, "name\t", 5) == 0) {
            cur_name_len = extract_quoted(p + 5, cur_name, sizeof(cur_name));
            return;
        }
        if (std::strncmp(p, "serial ", 7) == 0 || std::strncmp(p, "serial\t", 7) == 0) {
            cur_serial_len = extract_quoted(p + 7, cur_serial, sizeof(cur_serial), true);
            return;
        }
        if (std::strncmp(p, "rom (", 5) == 0 && cur_name_len > 0) {
            // Skip past quoted ROM filename so words inside titles can never confuse field parsing
            const char* scan = p + 5;
            if (const char* q1 = std::strchr(scan, '"')) {
                if (const char* q2 = std::strchr(q1 + 1, '"')) {
                    scan = q2 + 1;
                }
            }
            const char* crc_pos = std::strstr(scan, " crc ");
            if (!crc_pos) return;
            crc_pos += 5;
            if (std::strlen(crc_pos) < 8 || !is_hex8(crc_pos)) return;

            char crc8[8];
            for (int i = 0; i < 8; ++i) {
                crc8[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(crc_pos[i])));
            }

            char rom_serial[16]{};
            size_t ser_len = cur_serial_len;
            const char* ser_ptr = cur_serial;
            if (ser_len == 0) {
                if (const char* sp = std::strstr(scan, " serial ")) {
                    ser_len = extract_quoted(sp + 8, rom_serial, sizeof(rom_serial), true);
                    ser_ptr = rom_serial;
                }
            }

            const char bar = '|';
            const char nl  = '\n';
            write_out(crc8, 8);
            write_out(&bar, 1);
            if (ser_len > 0) write_out(ser_ptr, ser_len);
            write_out(&bar, 1);
            write_out(cur_name, cur_name_len);
            write_out(&nl, 1);
            if (write_ok) ++count;
        }
    }

    void feed_text(const char* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            char c = data[i];
            if (c == '\n') {
                process_line();
            } else if (line_len + 1 < sizeof(line_buf)) {
                line_buf[line_len++] = c;
            }
        }
    }

    void feed_raw(const uint8_t* data, size_t len) {
        if (len == 0 || !write_ok || z_err || z_done) return;
        if (!checked_magic) {
            checked_magic = true;
            if (len >= 2 && data[0] == 0x1F && data[1] == 0x8B) is_gzip = true;
        }
        if (!is_gzip) {
            feed_text(reinterpret_cast<const char*>(data), len);
            return;
        }
        if (!z_init) {
            if (!inflater.init(gamebub::net::PagedInflater::Mode::Gzip)) {
                z_err = true;
                return;
            }
            z_init = true;
        }
        const auto st = inflater.feed(data, len, [&](const uint8_t* out, size_t n) {
            feed_text(reinterpret_cast<const char*>(out), n);
            return write_ok;
        });
        if (st == gamebub::net::PagedInflater::Status::StreamEnd) z_done = true;
        else if (st != gamebub::net::PagedInflater::Status::Ok)   z_err  = true;
    }

    void finish() {
        if (line_len > 0) process_line();
        flush_out();
    }
};

bool ensure_dat_index(SystemType sys, std::string& out_dat_path,
                      const std::function<void(const char*)>& progress_cb) {
    const char* sdir = short_sys_dir(sys);
    const char* ldir = libretro_cht_dir(sys);
    if (!sdir || !ldir) return false;

    mkdir("/sdcard/cheats", 0755);
    out_dat_path = std::string("/sdcard/cheats/.dat_") + sdir + ".txt";
    struct stat st{};
    if (stat(out_dat_path.c_str(), &st) == 0 && st.st_size > 128) {
        return true;
    }

    if (progress_cb) progress_cb(TRW("Downloading ROM database...", 34));

    const std::string tmp_gz  = out_dat_path + ".gz.tmp";
    const std::string tmp_idx = out_dat_path + ".tmp";
    const std::string dat_url = std::string("https://raw.githubusercontent.com/libretro/libretro-database/master/metadat/no-intro/") +
                                url_encode(ldir) + ".dat";

    RawDlCtx dl{};
    dl.fp = std::fopen(tmp_gz.c_str(), "wb");
    if (!dl.fp) return false;

    esp_http_client_config_t cfg{};
    cfg.url                   = dat_url.c_str();
    cfg.event_handler         = &raw_dl_event_handler;
    cfg.user_data             = &dl;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.timeout_ms            = 25000;
    cfg.buffer_size           = 2048;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    int status = 0;
    esp_err_t err = perform_cheat_https_on_core0("dat_index", cfg, /*send_gzip=*/true,
                                                 /*send_github_accept=*/false, status);
    const bool dl_ok = (err == ESP_OK && status == 200 && dl.write_ok && dl.rx_bytes > 128);
    if (!dl_ok) {
        ESP_LOGW(TAG, "No-Intro DAT fetch failed for %s (err=%s, status=%d, rx=%u)",
                 sdir, esp_err_to_name(err), status, static_cast<unsigned>(dl.rx_bytes));
    }
    std::fclose(dl.fp);
    dl.fp = nullptr;

    // Phase 2: Offline inflate + line parse after TLS buffers are freed
    bool ok = false;
    size_t parsed_count = 0;
    if (dl_ok) {
        if (progress_cb) progress_cb(TRW("Indexing ROM database...", 34));
        std::unique_ptr<DatIndexCtx> ctx(new (std::nothrow) DatIndexCtx());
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
            ctx->finish();
            parsed_count = ctx->count;
            ok = (ctx->write_ok && !ctx->z_err && ctx->count > 0);
        }
    }
    std::remove(tmp_gz.c_str());

    if (ok) {
        std::remove(out_dat_path.c_str());
        if (std::rename(tmp_idx.c_str(), out_dat_path.c_str()) == 0) {
            ESP_LOGI(TAG, "Cached %u No-Intro DAT entries for %s",
                     static_cast<unsigned>(parsed_count), sdir);
            return true;
        }
    }
    std::remove(tmp_idx.c_str());
    return false;
}

// Compute IEEE 802.3 CRC32(s) matching No-Intro DAT entries in a single read-only pass over the SD ROM
bool compute_rom_crcs(SystemType sys, const std::string& rom_path,
                      uint32_t& out_primary, bool& out_has_fallback, uint32_t& out_fallback) {
    out_primary      = 0;
    out_has_fallback = false;
    out_fallback     = 0;

    struct stat st{};
    if (stat(rom_path.c_str(), &st) != 0 || st.st_size <= 0) return false;
    const uint64_t file_sz = static_cast<uint64_t>(st.st_size);

    ScopedFile f(std::fopen(rom_path.c_str(), "rb"));
    if (!f) return false;

    constexpr size_t kBufSz = 4096;
    std::unique_ptr<uint8_t[]> heap_buf(new (std::nothrow) uint8_t[kBufSz]);
    uint8_t stack_buf[512];
    uint8_t* buf = heap_buf ? heap_buf.get() : stack_buf;
    size_t   cap = heap_buf ? kBufSz         : sizeof(stack_buf);

    if (sys == SystemType::SNES && (file_sz % 1024ULL) == 512ULL) {
        // No-Intro SNES DAT CRCs are headerless (strip 512-byte SMC copier header)
        if (std::fseek(f.get(), 512, SEEK_SET) != 0) return false;
    }

    uint32_t crc_full  = 0;
    uint32_t crc_nohdr = 0;
    bool     track_nes_nohdr = false;
    bool     first_chunk     = true;
    uint32_t chunks          = 0;

    while (true) {
        size_t n = std::fread(buf, 1, cap, f.get());
        if (n == 0) break;
        crc_full = esp_rom_crc32_le(crc_full, buf, static_cast<uint32_t>(n));
        if (first_chunk) {
            first_chunk = false;
            if (sys == SystemType::NES && n >= 16 && std::memcmp(buf, "NES\x1A", 4) == 0) {
                track_nes_nohdr = true;
                if (n > 16) {
                    crc_nohdr = esp_rom_crc32_le(0, buf + 16, static_cast<uint32_t>(n - 16));
                }
            }
        } else if (track_nes_nohdr) {
            crc_nohdr = esp_rom_crc32_le(crc_nohdr, buf, static_cast<uint32_t>(n));
        }
        if ((++chunks & 31u) == 0u) vTaskDelay(1);
    }

    out_primary = crc_full;
    if (track_nes_nohdr) {
        out_has_fallback = true;
        out_fallback     = crc_nohdr;
    }
    return true;
}

// Parse revision number from No-Intro / GoodTools tags: (Rev 1), (Rev 2), (Rev A), (v1.1), (V1.2), etc.
int extract_revision_tag(const char* s, size_t len, bool* out_explicit = nullptr) {
    if (out_explicit) *out_explicit = false;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] != '(') continue;
        size_t j = i + 1;
        while (j < len && s[j] != ')') ++j;
        if (j >= len) break;

        size_t a = i + 1, b = j;
        while (a < b && s[a] == ' ') ++a;
        while (b > a && s[b - 1] == ' ') --b;
        const size_t tlen = b - a;
        const char*  tok  = s + a;

        // "(Rev 1)", "(Rev 2)", "(Rev A)", "(Rev B)"
        if (tlen >= 5 &&
            std::tolower(static_cast<unsigned char>(tok[0])) == 'r' &&
            std::tolower(static_cast<unsigned char>(tok[1])) == 'e' &&
            std::tolower(static_cast<unsigned char>(tok[2])) == 'v' &&
            (tok[3] == ' ' || tok[3] == '.')) {
            size_t k = 4;
            while (k < tlen && tok[k] == ' ') ++k;
            if (k < tlen) {
                unsigned char rc = static_cast<unsigned char>(tok[k]);
                if (std::isdigit(rc) && (k + 1 == tlen || tok[k + 1] == ' ')) {
                    if (out_explicit) *out_explicit = true;
                    return rc - '0';
                }
                char rl = static_cast<char>(std::tolower(rc));
                if (rl >= 'a' && rl <= 'e' && (k + 1 == tlen || tok[k + 1] == ' ')) {
                    if (out_explicit) *out_explicit = true;
                    return (rl - 'a') + 1;
                }
            }
        }
        // "(v1.1)", "(V1.2)", "(v1.0)", "(v11)"
        if (tlen >= 3 && std::tolower(static_cast<unsigned char>(tok[0])) == 'v' && tok[1] == '1') {
            if (tlen >= 4 && tok[2] == '.' && std::isdigit(static_cast<unsigned char>(tok[3]))) {
                if (out_explicit) *out_explicit = true;
                return tok[3] - '0';
            }
            if (tlen == 3 && std::isdigit(static_cast<unsigned char>(tok[2]))) {
                if (out_explicit) *out_explicit = true;
                return tok[2] - '0';
            }
        }
        i = j;
    }
    return 0;
}

bool lookup_dat_by_crc(const std::string& dat_path,
                       uint32_t crc_primary, bool has_fallback, uint32_t crc_fallback,
                       std::string& out_name) {
    ScopedFile f(std::fopen(dat_path.c_str(), "rb"));
    if (!f) return false;

    char hex_pri[12]{};
    char hex_fb[12]{};
    std::snprintf(hex_pri, sizeof(hex_pri), "%08lX", static_cast<unsigned long>(crc_primary));
    if (has_fallback) {
        std::snprintf(hex_fb, sizeof(hex_fb), "%08lX", static_cast<unsigned long>(crc_fallback));
    }

    constexpr size_t kReadBufSize = 4096;
    std::unique_ptr<char[]> heap_rbuf(new (std::nothrow) char[kReadBufSize]);
    char stack_rbuf[256];
    char*  rbuf     = heap_rbuf ? heap_rbuf.get() : stack_rbuf;
    size_t rbuf_cap = heap_rbuf ? kReadBufSize    : sizeof(stack_rbuf);

    char line[300];
    size_t line_len = 0;
    uint32_t line_num = 0;
    bool found_primary = false;
    std::string fallback_name;

    auto process_line = [&]() {
        while (line_len > 0 && line[line_len - 1] == '\r') --line_len;
        if (line_len <= 10) { line_len = 0; return; }
        line[line_len] = '\0';
        const size_t len = line_len;
        line_len = 0;
        if ((++line_num & 511u) == 0u) vTaskDelay(1);
        if (line[8] != '|') return;

        const bool hit_pri = (std::memcmp(line, hex_pri, 8) == 0);
        const bool hit_fb  = (!hit_pri && has_fallback && fallback_name.empty() &&
                              std::memcmp(line, hex_fb, 8) == 0);
        if (!hit_pri && !hit_fb) return;

        const char* bar2 = std::strchr(line + 9, '|');
        if (!bar2 || bar2[1] == '\0') return;
        const size_t name_off = static_cast<size_t>((bar2 + 1) - line);
        if (name_off >= len) return;

        if (hit_pri) {
            out_name.assign(bar2 + 1, len - name_off);
            found_primary = true;
        } else {
            fallback_name.assign(bar2 + 1, len - name_off);
        }
    };

    while (!found_primary) {
        size_t n = std::fread(rbuf, 1, rbuf_cap, f.get());
        if (n == 0) break;
        for (size_t i = 0; i < n && !found_primary; ++i) {
            char c = rbuf[i];
            if (c == '\n') process_line();
            else if (line_len + 1 < sizeof(line)) line[line_len++] = c;
        }
    }
    if (!found_primary && line_len > 0) process_line();

    if (found_primary) return true;
    if (!fallback_name.empty()) {
        out_name = std::move(fallback_name);
        return true;
    }
    return false;
}

bool lookup_dat_by_serial(const std::string& dat_path, const std::string& serial4,
                          uint8_t target_rev, std::string& out_name) {
    if (serial4.size() != 4) return false;
    ScopedFile f(std::fopen(dat_path.c_str(), "rb"));
    if (!f) return false;

    char want[5]{};
    for (int i = 0; i < 4; ++i) want[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(serial4[i])));

    constexpr size_t kReadBufSize = 4096;
    std::unique_ptr<char[]> heap_rbuf(new (std::nothrow) char[kReadBufSize]);
    char stack_rbuf[256];
    char*  rbuf     = heap_rbuf ? heap_rbuf.get() : stack_rbuf;
    size_t rbuf_cap = heap_rbuf ? kReadBufSize    : sizeof(stack_rbuf);

    char line[300];
    size_t line_len = 0;
    uint32_t line_num = 0;
    int best_score = -10000;
    std::string best_name;

    auto process_line = [&]() {
        while (line_len > 0 && line[line_len - 1] == '\r') --line_len;
        if (line_len <= 14) { line_len = 0; return; }
        line[line_len] = '\0';
        const size_t len = line_len;
        line_len = 0;
        if ((++line_num & 511u) == 0u) vTaskDelay(1);
        if (line[8] != '|') return;

        const char* bar2 = std::strchr(line + 9, '|');
        if (!bar2 || (bar2 - (line + 9)) != 4) return;
        if (std::memcmp(line + 9, want, 4) != 0) return;

        const char* name_p = bar2 + 1;
        const size_t nlen  = len - static_cast<size_t>(name_p - line);
        if (nlen == 0) return;

        int score = 1000;
        const int c_rev = extract_revision_tag(name_p, nlen);
        if (c_rev == static_cast<int>(target_rev)) score += 200;
        else                                       score -= 120;

        // Prefer retail cartridge release over Virtual Console / Switch Online / Collection / Beta re-releases
        if (contains_ci_raw(name_p, nlen, "(Virtual Console)")) score -= 180;
        if (contains_ci_raw(name_p, nlen, "(Switch Online)"))   score -= 180;
        if (contains_ci_raw(name_p, nlen, "(Wii U"))            score -= 180;
        if (contains_ci_raw(name_p, nlen, "Collection)"))       score -= 150;
        if (contains_ci_raw(name_p, nlen, "(Beta"))             score -= 150;
        if (contains_ci_raw(name_p, nlen, "(Proto"))            score -= 150;
        if (contains_ci_raw(name_p, nlen, "(Demo"))             score -= 150;
        if (contains_ci_raw(name_p, nlen, "(Sample"))           score -= 150;
        if (contains_ci_raw(name_p, nlen, "(Kiosk"))            score -= 150;
        if (contains_ci_raw(name_p, nlen, "(Debug"))            score -= 150;
        if (contains_ci_raw(name_p, nlen, "(Promo"))            score -= 150;
        score -= static_cast<int>(std::min<size_t>(nlen, 120)) / 4;

        if (score > best_score) {
            best_score = score;
            best_name.assign(name_p, nlen);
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

    if (best_name.empty()) return false;
    out_name = std::move(best_name);
    ESP_LOGD(TAG, "DAT serial '%s' (rev %u) -> '%s'", want, static_cast<unsigned>(target_rev), out_name.c_str());
    return true;
}

bool is_exact_version_match(const std::string& cand, const std::string& id_name) {
    if (id_name.empty()) return false;
    if (cand.size() == id_name.size() && equals_ci_raw(cand.data(), id_name.data(), id_name.size())) {
        return true;
    }
    if (cand.size() > id_name.size() + 1 &&
        equals_ci_raw(cand.data(), id_name.data(), id_name.size()) &&
        cand[id_name.size()] == ' ') {
        const char*  tail = cand.c_str() + id_name.size() + 1;
        const size_t tlen = cand.size() - id_name.size() - 1;
        auto eq = [&](const char* tag) {
            const size_t n = std::strlen(tag);
            return tlen == n && equals_ci_raw(tail, tag, n);
        };
        if (eq("(Game Genie)") || eq("(Code Breaker)") || eq("(GameShark)") ||
            eq("(Action Replay)") || eq("(Pro Action Replay)")) {
            return true;
        }
    }
    return false;
}

bool find_cheat_candidates(SystemType sys, const std::string& index_path,
                           const std::string& query_title,
                           int target_rev, char region_hint,
                           bool prefer_snes_wram,
                           size_t max_candidates,
                           std::vector<CheatCandidate>& out_candidates,
                           bool allow_relaxed_substring = false) {
    out_candidates.clear();
    ScopedFile f(std::fopen(index_path.c_str(), "rb"));
    if (!f) return false;

    std::unique_ptr<StackTokens> q_toks(new (std::nothrow) StackTokens());
    std::unique_ptr<StackTokens> c_toks(new (std::nothrow) StackTokens());
    if (!q_toks || !c_toks) return false;

    tokenize_title_stack(query_title.data(), query_title.size(), *q_toks);
    if (q_toks->count == 0) return false;

    const bool q_wants_beta  = contains_ci(query_title, "beta");
    const bool q_wants_proto = contains_ci(query_title, "proto");
    const bool q_wants_demo  = contains_ci(query_title, "demo");
    const bool q_wants_unl   = contains_ci(query_title, "unl") || contains_ci(query_title, "pirate");
    const bool q_tag_eu      = contains_ci(query_title, "(Europe)") || contains_ci(query_title, "(E)");
    const bool q_tag_jp      = contains_ci(query_title, "(Japan)")  || contains_ci(query_title, "(J)");
    const bool q_tag_us      = contains_ci(query_title, "(USA)")    || contains_ci(query_title, "(U)");
    const bool q_wants_eu    = q_tag_eu || (!q_tag_us && !q_tag_jp && region_hint == 'E');
    const bool q_wants_jp    = q_tag_jp || (!q_tag_us && !q_tag_eu && region_hint == 'J');
    const bool q_wants_us    = q_tag_us || (!q_tag_eu && !q_tag_jp && region_hint == 'U');

    struct RawCand {
        std::string name;
        int         score{0};
        int         non_exact_score{0};
    };
    std::vector<RawCand> pool;
    const size_t pool_cap = std::max<size_t>(max_candidates, 1u);
    pool.reserve(pool_cap + 1u);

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

        const bool compact_exact = (q_toks->compact_len >= 2 &&
                                    q_toks->compact_len == c_toks->compact_len &&
                                    std::memcmp(q_toks->compact, c_toks->compact, q_toks->compact_len) == 0);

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

        int score = 0;
        if (matched > 0 || compact_exact) {
            score = (2000 * matched) / static_cast<int>(q_toks->count + c_toks->count);
            if (compact_exact) {
                score = std::max(score + 320, 1280);
            } else if (matched == static_cast<int>(q_toks->count) && q_toks->count >= 2) {
                score += 200;
                int extra = static_cast<int>(c_toks->count) - matched;
                score -= std::min(extra * 22, 130);
            } else if (c_toks->compact_len >= 6 && q_toks->compact_len >= 6 && q_toks->count >= 2 &&
                       mem_contains(c_toks->compact, c_toks->compact_len, q_toks->compact, q_toks->compact_len)) {
                score += 90;
            }

            if (!compact_exact && !allow_relaxed_substring) {
                for (size_t qi = 0; qi < q_toks->count; ++qi) {
                    if (!(q_used & (1u << qi)) && is_digits(q_toks->toks[qi])) score -= 240;
                }
                for (size_t ci = 0; ci < c_toks->count; ++ci) {
                    if (!(c_used & (1u << ci)) && is_digits(c_toks->toks[ci])) score -= 180;
                }
            }
        }

        if (score < 760 && allow_relaxed_substring) {
            bool all_tok_sub = (q_toks->count > 0);
            for (size_t qi = 0; qi < q_toks->count && all_tok_sub; ++qi) {
                const auto& qt = q_toks->toks[qi];
                if (!mem_contains(c_toks->compact, c_toks->compact_len, qt.ptr, qt.len)) {
                    all_tok_sub = false;
                }
            }
            const bool compact_sub = (q_toks->compact_len >= 2 &&
                                      mem_contains(c_toks->compact, c_toks->compact_len,
                                                   q_toks->compact, q_toks->compact_len));
            const bool raw_sub     = (query_title.size() >= 2 &&
                                      contains_ci_raw(line, len, query_title.c_str()));
            if (all_tok_sub || compact_sub || raw_sub) {
                const size_t denom = std::max<size_t>(c_toks->compact_len, std::max<size_t>(q_toks->compact_len, 1u));
                const int cov      = static_cast<int>((200u * std::min(q_toks->compact_len, denom)) / denom);
                int sub_score      = 780 + cov + (compact_sub ? 60 : 0) + (raw_sub ? 40 : 0);
                if (sub_score > score) score = sub_score;
            }
        }

        if (score < 760) return;

        int exact_bonus = 0;
        // Exact canonical No-Intro name match bonus (when CRC/serial DAT matched)
        if (len == query_title.size() && equals_ci_raw(line, query_title.data(), len)) {
            exact_bonus = 120;
        }

        // Region preference tie-breakers
        if (q_wants_eu && (contains_ci_raw(line, len, "(Europe)") || contains_ci_raw(line, len, "(USA, Europe)"))) {
            score += 38;
        } else if (q_wants_jp && (contains_ci_raw(line, len, "(Japan)") || contains_ci_raw(line, len, "(Japan, USA)"))) {
            score += 38;
        } else if (q_wants_us && (contains_ci_raw(line, len, "(USA)") || contains_ci_raw(line, len, "(USA, Europe)") ||
                                  contains_ci_raw(line, len, "(Japan, USA)"))) {
            score += 38;
        } else if (contains_ci_raw(line, len, "(USA)"))          score += 30;
        else if (contains_ci_raw(line, len, "(USA, Europe)"))    score += 28;
        else if (contains_ci_raw(line, len, "(World)"))          score += 24;
        else if (contains_ci_raw(line, len, "(Japan, USA)"))     score += 18;
        else if (contains_ci_raw(line, len, "(Europe)"))         score += 16;
        else if (contains_ci_raw(line, len, "(Japan)"))          score += 8;

        // ROM revision tie-breaker: critical for SNES/NES/GB/GBA where GG/PAR offsets shift across Rev 1/Rev 2
        if (target_rev >= 0) {
            const int c_rev = extract_revision_tag(line, len);
            if (target_rev > 0) {
                if (c_rev == target_rev) score += 180;
                else                     score -= 90;
            } else {
                if (c_rev == 0)          score += 30;
                else                     score -= 120;
            }
        }

        // Format preference tie-breakers within libretro-database
        const bool is_gg  = contains_ci_raw(line, len, "(Game Genie)");
        const bool is_par = contains_ci_raw(line, len, "(Pro Action Replay)");
        const bool is_ar  = !is_par && contains_ci_raw(line, len, "(Action Replay)");
        const bool is_gs  = contains_ci_raw(line, len, "(GameShark)");
        const bool is_cb  = contains_ci_raw(line, len, "(Code Breaker)");
        const bool is_plain_master = !is_gg && !is_par && !is_ar && !is_gs && !is_cb;

        if (sys == SystemType::GBA) {
            if (is_cb)      score += 60;
            else if (is_gs) score += 35;
            else if (is_ar) score += 30;
        } else if (sys == SystemType::GB || sys == SystemType::GBC) {
            if (is_gs)      score += 40;
            else if (is_gg) score += 36;
            else if (is_ar) score += 25;
        } else if (sys == SystemType::SNES) {
            if (prefer_snes_wram) {
                if (is_plain_master) score += 115;
                else if (is_gg)      score += 90;
                else if (is_par)     score += 85;
                else if (is_ar)      score += 80;
                else if (is_gs)      score += 70;
            } else {
                if (is_gg)           score += 95;
                else if (is_plain_master) score += 55;
                else if (is_par)     score += 20;
                else if (is_ar)      score -= 10;
                else if (is_gs)      score -= 20;
            }
        } else if (sys == SystemType::MegaDrive) {
            if (is_plain_master) score += 115;
            else if (is_gg)      score += 90;
            else if (is_par)     score += 85;
            else if (is_ar)      score += 80;
        } else {
            if (is_gg)               score += 95;
            else if (is_plain_master) score += 40;
            else if (is_par)         score += 20;
            else if (is_gs)          score -= 20;
            else if (is_ar)          score -= 10;
        }

        if (!q_wants_beta  && contains_ci_raw(line, len, "(Beta"))  score -= 60;
        if (!q_wants_proto && contains_ci_raw(line, len, "(Proto")) score -= 60;
        if (!q_wants_demo  && contains_ci_raw(line, len, "(Demo"))  score -= 60;
        if (!q_wants_unl   && (contains_ci_raw(line, len, "(Unl)") || contains_ci_raw(line, len, "Hack"))) score -= 60;
        if (contains_ci_raw(line, len, "(Rumbles)"))                score -= 400;

        const int non_exact_score = score;
        score += exact_bonus;
        if (score < 760) return;

        // Keep top pool_cap candidates sorted descending by score
        if (pool.size() == pool_cap && score <= pool.back().score) return;
        RawCand rc{std::string(line, len), score, non_exact_score};
        auto pos = std::find_if(pool.begin(), pool.end(), [&](const RawCand& e) {
            return rc.score > e.score || (rc.score == e.score && rc.name < e.name);
        });
        pool.insert(pos, std::move(rc));
        if (pool.size() > pool_cap) pool.pop_back();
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

    if (pool.empty() || pool[0].score < 760) return false;

    // Keep all relevant versions/regions/devices of the matched game while pruning unrelated sequels
    const int cutoff = allow_relaxed_substring ? 760 : std::max(760, pool[0].non_exact_score - 350);
    out_candidates.reserve(pool.size());
    for (const auto& c : pool) {
        if (c.non_exact_score >= cutoff || out_candidates.empty()) {
            out_candidates.push_back({c.name, c.score});
        }
    }
    ESP_LOGD(TAG, "Cheat search '%s' (rev=%d, reg=%c, relaxed=%d) -> %u candidates (top='%s', score=%d)",
             query_title.c_str(), target_rev, region_hint ? region_hint : '-',
             allow_relaxed_substring ? 1 : 0,
             static_cast<unsigned>(out_candidates.size()),
             out_candidates[0].name.c_str(), out_candidates[0].score);
    return !out_candidates.empty();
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

bool has_placeholder_chars(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        char c = static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
        if (c == '?' || c == 'X' || c == 'Y' || c == 'Z') return true;
    }
    return false;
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

CheatRomPatch make_rom_patch(FILE* rom_fp, uint32_t rom_size,
                             uint32_t file_off, uint32_t sdram_addr,
                             uint8_t orig_byte, uint8_t new_byte) {
    CheatRomPatch p{};
    p.file_off   = file_off;
    p.sdram_addr = sdram_addr;
    p.orig_byte  = orig_byte;
    p.new_byte   = new_byte;
    if (rom_fp && (file_off & 3u) == (sdram_addr & 3u)) {
        const uint32_t word_off = file_off & ~3u;
        if (word_off < rom_size && std::fseek(rom_fp, static_cast<long>(word_off), SEEK_SET) == 0) {
            const size_t avail = std::min<size_t>(4u, static_cast<size_t>(rom_size - word_off));
            if (std::fread(p.orig_word, 1, avail, rom_fp) == avail) {
                p.orig_word[file_off & 3u] = orig_byte;
                p.has_orig_word = true;
            }
        }
    }
    return p;
}

// --- GB / GBC Game Genie & GameShark (WRAM VBlank Hook + Cart SRAM) ---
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
                      FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size,
                      uint32_t sram_size, bool is_cgb_mode, bool gb_hook_avail) {
    // Libretro GB/GBC .cht uses either "00A-17B-C49+..." OR "208+60A+E6E+..." (3-hex chunks separated by '+')
    std::vector<std::string> raw_toks = split_delim(code_str, "+;, \t\r\n");
    std::vector<std::string> codes;
    bool saw_var = false;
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

    bool saw_wram_unavail = false;
    bool saw_rom_phys_na  = false;
    bool saw_unmatched    = false;

    for (const auto& c : codes) {
        if (c.size() >= 6 && !is_all_hex(c) && c.find('(') == std::string::npos && has_placeholder_chars(c)) {
            saw_var = true;
            continue;
        }
        uint16_t addr = 0;
        uint8_t  val = 0, cmp = 0;
        bool     has_cmp = false;

        if (decode_gb_gg(c, addr, val, has_cmp, cmp)) {
            if (!rom_fp || rom_size == 0) {
                saw_rom_phys_na = true;
                continue;
            }
            if (addr >= 0x8000u) {
                saw_unmatched = true;
                continue;
            }
            if (addr < 0x4000u) {
                if (addr < rom_size && std::fseek(rom_fp, static_cast<long>(addr), SEEK_SET) == 0) {
                    int b = std::fgetc(rom_fp);
                    if (b >= 0 && (!has_cmp || static_cast<uint8_t>(b) == cmp)) {
                        item.rom_patches.push_back(make_rom_patch(
                            rom_fp, rom_size, addr, rom_sdram_base + addr, static_cast<uint8_t>(b), val));
                    } else {
                        saw_unmatched = true;
                    }
                }
            } else {
                const uint32_t bank_off  = static_cast<uint32_t>(addr - 0x4000u);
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
                            item.rom_patches.push_back(make_rom_patch(
                                rom_fp, rom_size, off, rom_sdram_base + off, static_cast<uint8_t>(b), val));
                            ++hits;
                        }
                    } else if (num_banks <= 2) {
                        item.rom_patches.push_back(make_rom_patch(
                            rom_fp, rom_size, off, rom_sdram_base + off, static_cast<uint8_t>(b), val));
                        ++hits;
                    }
                }
                if (hits == 0) saw_unmatched = true;
            }
        } else if (c.size() == 8 && is_all_hex(c)) {
            // GameShark: BBVVLLHH (bank, val, addr_lo, addr_hi)
            uint32_t w = 0;
            if (parse_hex_u32(c, w)) {
                const uint8_t  bank    = static_cast<uint8_t>((w >> 24) & 0xFFu);
                const uint8_t  gs_val  = static_cast<uint8_t>((w >> 16) & 0xFFu);
                uint16_t       gs_addr = static_cast<uint16_t>(((w & 0xFFu) << 8) | ((w >> 8) & 0xFFu));
                if (gs_addr >= 0xE000u && gs_addr < 0xFE00u) {
                    gs_addr = static_cast<uint16_t>(gs_addr - 0x2000u); // Echo RAM -> WRAM mirror
                }
                if (gs_addr >= 0xA000u && gs_addr < 0xC000u && sram_size > 0) {
                    const uint32_t sram_off = static_cast<uint32_t>(bank & 0x0Fu) * 0x2000u + (gs_addr - 0xA000u);
                    if (sram_off < sram_size) {
                        item.live_ops.push_back({LiveCheatOpKind::Write8, 0x4000'0000u + sram_off, gs_val});
                    }
                } else if (gs_addr >= 0xC000u && gs_addr < 0xE000u) {
                    if (gb_hook_avail) {
                        uint8_t wb = 0;
                        if (is_cgb_mode && gs_addr >= 0xD000u) {
                            // GBC WRAM bank: 01 or 90..97 or 02..07
                            uint8_t hi = bank & 0xF0u;
                            if (hi == 0x00u || hi == 0x90u) {
                                wb = static_cast<uint8_t>(bank & 0x07u);
                                if (wb == 0) wb = 1;
                            } else {
                                wb = 1;
                            }
                        }
                        item.gb_wram_ops.push_back({gs_addr, gs_val, wb});
                    } else {
                        saw_wram_unavail = true;
                    }
                } else if (gs_addr >= 0xFF80u && gs_addr <= 0xFFFEu) {
                    // HRAM (0xFF80..0xFFFE) — heavily used by games like Donkey Kong Land III
                    if (gb_hook_avail) {
                        item.gb_wram_ops.push_back({gs_addr, gs_val, 0});
                    } else {
                        saw_wram_unavail = true;
                    }
                }
            }
        }
    }

    if (!item.live_ops.empty() || !item.gb_wram_ops.empty() || !item.rom_patches.empty()) {
        item.supported = true;
        const bool has_ram = !item.live_ops.empty() || !item.gb_wram_ops.empty();
        const bool has_gg  = !item.rom_patches.empty();
        if (has_ram && has_gg) std::snprintf(item.tag, sizeof(item.tag), "RAM+GG");
        else                   std::snprintf(item.tag, sizeof(item.tag), "%s", has_ram ? "RAM" : "GENIE");
    } else if (saw_var) {
        std::snprintf(item.tag, sizeof(item.tag), "VAR N/A");
    } else if (saw_wram_unavail) {
        std::snprintf(item.tag, sizeof(item.tag), "WRAM N/A");
    } else if (saw_rom_phys_na) {
        std::snprintf(item.tag, sizeof(item.tag), "ROM N/A");
    } else if (saw_unmatched) {
        std::snprintf(item.tag, sizeof(item.tag), "REV N/A");
    } else {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
    }
}

// --- GBA TEA decryption for Action Replay v3 / GameShark v1/v2 ---
constexpr uint32_t kArv3Seeds[4] = {0x7AA9648Fu, 0x7FAE6994u, 0xC0EFAAD5u, 0x42712C57u};
constexpr uint32_t kGsv1Seeds[4] = {0x09F4FBBDu, 0x9681884Au, 0x352027E9u, 0xF3DEE5A7u};

void gba_tea_decrypt(uint32_t& v0, uint32_t& v1, const uint32_t seeds[4]) {
    uint32_t sum = 0xC6EF3720u; // 0x9E3779B9 * 32
    for (int i = 0; i < 32; ++i) {
        v1 -= ((v0 << 4) + seeds[2]) ^ (v0 + sum) ^ ((v0 >> 5) + seeds[3]);
        v0 -= ((v1 << 4) + seeds[0]) ^ (v1 + sum) ^ ((v1 >> 5) + seeds[1]);
        sum -= 0x9E3779B9u;
    }
}

bool is_valid_raw_gsv1_pair(uint32_t a, uint32_t v) {
    if (a == 0x00000000u || a == 0xDEADFACEu || a == 0xD0000020u) return true;
    const uint8_t  cmd = static_cast<uint8_t>((a >> 28) & 0x0Fu);
    const uint8_t  reg = static_cast<uint8_t>((a >> 24) & 0x0Fu);
    const uint32_t off = a & 0x00FF'FFFFu;
    if (cmd == 0xFu && (reg == 0x8u || reg == 0x0u)) return true; // GSv1 master
    if (cmd == 0x0u || cmd == 0x1u || cmd == 0x2u || cmd == 0xDu) {
        if (reg == 0x2u && off < 0x40000u) {
            if (cmd == 0x0u && v > 0xFFu) return false;
            if ((cmd == 0x1u || cmd == 0xDu) && v > 0xFFFFu) return false;
            return true;
        }
        if (reg == 0x3u && off < 0x8000u) {
            if (cmd == 0x0u && v > 0xFFu) return false;
            if ((cmd == 0x1u || cmd == 0xDu) && v > 0xFFFFu) return false;
            return true;
        }
        if (reg == 0xEu && off < 0x20000u && v <= 0xFFFFu) return true;
    }
    return false;
}

bool is_valid_raw_arv3_pair(uint32_t a, uint32_t v) {
    if (a == 0x00000000u) {
        const uint8_t sub = static_cast<uint8_t>((v >> 24) & 0xFFu);
        if (sub == 0x80u || sub == 0x82u || sub == 0x84u ||
            sub == 0x18u || sub == 0x1Au || sub == 0x1Cu || sub == 0x1Eu ||
            sub == 0x10u || sub == 0x12u || sub == 0x14u) {
            return true;
        }
        return (v == 0x00000000u || v == 0x001DC0DEu);
    }
    if (a == 0xDEADFACEu || v == 0x001DC0DEu) return true;
    const uint8_t  type = static_cast<uint8_t>((a >> 24) & 0xFFu);
    const uint8_t  reg  = static_cast<uint8_t>((a >> 20) & 0x0Fu);
    const uint32_t off  = a & 0x000F'FFFFu;
    if (type == 0xC4u || type == 0xC6u || type == 0x42u) return true; // ARv3 master / special
    if (type == 0x00u || type == 0x02u || type == 0x04u ||
        type == 0x08u || type == 0x0Au || type == 0x0Cu ||
        type == 0x10u || type == 0x12u || type == 0x14u ||
        type == 0x40u || type == 0x42u || type == 0x44u) {
        if (reg == 0x2u && off < 0x40000u) return true;
        if (reg == 0x3u && off < 0x8000u)  return true;
        if (reg == 0x4u && off == 0x00130u) return true; // KEYINPUT
    }
    return false;
}

// --- GBA CodeBreaker + Raw + GameShark v1/v2 + Action Replay v3 ---
void resolve_gba_cheat(CheatItem& item, const std::string& code_str,
                       FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size,
                       uint32_t sram_size, bool gba_bios_avail) {
    std::vector<std::string> toks = split_delim(code_str, "+;, :\t\r\n");
    bool saw_iwram_unavail = false;
    bool saw_rom_unavail   = false;
    bool saw_master_only   = false;
    bool saw_var           = false;

    for (const auto& t : toks) {
        if (t.size() >= 4 && !is_all_hex(t) && has_placeholder_chars(t)) {
            saw_var = true;
        }
    }

    // Pending single-op conditionals (routed cleanly to either live_ops or iwram_ops based on the next target!)
    struct PendingCond {
        LiveCheatOpKind kind;
        uint32_t        addr; // 0 for keypad, EWRAM FPGA addr or IWRAM offset for mem cond
        uint32_t        val;
        bool            is_iwram{false};
        bool            is_keypad{false};
    };
    std::vector<PendingCond> pending_conds;

    auto emit_ram_op = [&](uint8_t region, uint32_t off24, LiveCheatOpKind kind, uint32_t val) {
        if (region == 0x2u && off24 < 0x40000u) {
            const uint32_t fpga_addr = 0x4004'0000u + off24;
            for (const auto& pc : pending_conds) {
                if (pc.is_keypad) {
                    item.live_ops.push_back({LiveCheatOpKind::CondKeypad, 0, pc.val});
                } else if (!pc.is_iwram) {
                    item.live_ops.push_back({pc.kind, pc.addr, pc.val});
                }
            }
            pending_conds.clear();
            uint32_t aligned = fpga_addr;
            if (kind == LiveCheatOpKind::Write32) aligned &= ~3u;
            else if (kind != LiveCheatOpKind::Write8) aligned &= ~1u;
            item.live_ops.push_back({kind, aligned, val});
        } else if (region == 0x3u && off24 < 0x8000u) {
            if (!gba_bios_avail) {
                saw_iwram_unavail = true;
                pending_conds.clear();
                return;
            }
            for (const auto& pc : pending_conds) {
                if (pc.is_keypad) {
                    item.iwram_ops.push_back({LiveCheatOpKind::CondKeypad, 0, pc.val});
                } else if (pc.is_iwram) {
                    item.iwram_ops.push_back({pc.kind, pc.addr, pc.val});
                }
            }
            pending_conds.clear();
            uint32_t aligned = off24;
            if (kind == LiveCheatOpKind::Write32) aligned &= ~3u;
            else if (kind != LiveCheatOpKind::Write8) aligned &= ~1u;
            item.iwram_ops.push_back({kind, aligned, val});
        } else if (region == 0xEu && sram_size > 0 && off24 < sram_size) {
            const uint32_t fpga_addr = 0x4000'0000u + off24;
            for (const auto& pc : pending_conds) {
                if (pc.is_keypad) {
                    item.live_ops.push_back({LiveCheatOpKind::CondKeypad, 0, pc.val});
                } else if (!pc.is_iwram) {
                    item.live_ops.push_back({pc.kind, pc.addr, pc.val});
                }
            }
            pending_conds.clear();
            uint32_t aligned = (kind == LiveCheatOpKind::Write8) ? fpga_addr : (fpga_addr & ~1u);
            item.live_ops.push_back({kind, aligned, val});
        } else {
            pending_conds.clear();
        }
    };

    // Check if the entire cheat consists of 8+8 hex pairs (ARv3 / GSv1 encrypted or raw)
    std::vector<std::pair<uint32_t, uint32_t>> pairs88;
    bool all_pairs88 = !toks.empty() && ((toks.size() & 1u) == 0u);
    if (all_pairs88) {
        pairs88.reserve(toks.size() / 2);
        for (size_t i = 0; i < toks.size(); i += 2) {
            uint32_t a = 0, v = 0;
            if (toks[i].size() == 8 && toks[i + 1].size() == 8 &&
                parse_hex_u32(toks[i], a) && parse_hex_u32(toks[i + 1], v)) {
                pairs88.push_back({a, v});
            } else {
                all_pairs88 = false;
                break;
            }
        }
    }

    if (all_pairs88 && !pairs88.empty()) {
        // Score Raw ARv3, Raw GSv1, Decrypted ARv3, Decrypted GSv1
        auto score_list = [](const std::vector<std::pair<uint32_t, uint32_t>>& ps, bool arv3) -> int {
            int s = 0;
            for (size_t i = 0; i < ps.size(); ++i) {
                const auto [a, v] = ps[i];
                if (arv3) {
                    if (is_valid_raw_arv3_pair(a, v)) {
                        s += 2;
                        // Slide / ROM patch / button-trigger consumes next pair as payload data
                        const uint8_t sub = static_cast<uint8_t>((v >> 24) & 0xFFu);
                        if (a == 0x00000000u &&
                            (sub == 0x80u || sub == 0x82u || sub == 0x84u ||
                             sub == 0x18u || sub == 0x1Au || sub == 0x1Cu || sub == 0x1Eu ||
                             sub == 0x10u || sub == 0x12u || sub == 0x14u)) {
                            if (i + 1 < ps.size()) { s += 2; ++i; }
                        }
                    } else {
                        s -= 2;
                    }
                } else {
                    if (is_valid_raw_gsv1_pair(a, v)) s += 2;
                    else s -= 2;
                }
            }
            return s;
        };

        std::vector<std::pair<uint32_t, uint32_t>> dec_arv3 = pairs88;
        std::vector<std::pair<uint32_t, uint32_t>> dec_gsv1 = pairs88;
        for (auto& p : dec_arv3) gba_tea_decrypt(p.first, p.second, kArv3Seeds);
        for (auto& p : dec_gsv1) gba_tea_decrypt(p.first, p.second, kGsv1Seeds);

        const int sc_raw_ar = score_list(pairs88, true);
        const int sc_raw_gs = score_list(pairs88, false);
        const int sc_dec_ar = score_list(dec_arv3, true);
        const int sc_dec_gs = score_list(dec_gsv1, false);

        enum class Mode88 { None, RawAr3, RawGs1, DecAr3, DecGs1 };
        Mode88 mode = Mode88::None;
        int best = 0;
        if (sc_raw_ar > best) { best = sc_raw_ar; mode = Mode88::RawAr3; }
        if (sc_raw_gs > best) { best = sc_raw_gs; mode = Mode88::RawGs1; }
        if (sc_dec_ar > best) { best = sc_dec_ar; mode = Mode88::DecAr3; }
        if (sc_dec_gs > best) { best = sc_dec_gs; mode = Mode88::DecGs1; }

        if (mode == Mode88::RawAr3 || mode == Mode88::DecAr3) {
            const auto& ps = (mode == Mode88::RawAr3) ? pairs88 : dec_arv3;
            for (size_t i = 0; i < ps.size(); ++i) {
                const uint32_t a = ps[i].first;
                const uint32_t v = ps[i].second;

                if (a == 0xDEADFACEu || v == 0x001DC0DEu || (a >> 24) == 0xC4u || (a >> 24) == 0xC6u) {
                    saw_master_only = true;
                    continue;
                }

                // ARv3 Special codes (Slide / 16-bit ROM Patch / Button trigger)
                if (a == 0x00000000u) {
                    const uint8_t sub = static_cast<uint8_t>((v >> 24) & 0xFFu);
                    if ((sub == 0x80u || sub == 0x82u || sub == 0x84u) && i + 1 < ps.size()) {
                        const uint8_t  reg   = static_cast<uint8_t>((v >> 20) & 0x0Fu);
                        const uint32_t off   = v & 0x000F'FFFFu;
                        const uint32_t val0  = ps[i + 1].first;
                        const uint32_t meta  = ps[i + 1].second;
                        ++i;
                        const uint32_t width    = (sub == 0x80u) ? 1u : ((sub == 0x82u) ? 2u : 4u);
                        const uint32_t step_b   = ((meta >> 24) & 0xFFu) * width;
                        const uint32_t max_cnt  = (reg == 0x3u) ? 10u : 64u;
                        const uint32_t cnt      = std::min<uint32_t>((meta >> 16) & 0xFFu, max_cnt);
                        const uint32_t val_inc  = meta & 0xFFFFu;
                        const LiveCheatOpKind opk = (sub == 0x80u) ? LiveCheatOpKind::Write8
                                                  : ((sub == 0x82u) ? LiveCheatOpKind::Write16
                                                                    : LiveCheatOpKind::Write32);
                        for (uint32_t k = 0; k < cnt; ++k) {
                            emit_ram_op(reg, off + k * step_b, opk, val0 + k * val_inc);
                        }
                    } else if ((sub == 0x18u || sub == 0x1Au || sub == 0x1Cu || sub == 0x1Eu) && i + 1 < ps.size()) {
                        // ARv3 16-bit ROM patch: 00000000 1{8,A,C,E}XXXXXX + 0000YYYY 00000000
                        // Patches volatile FPGA SDRAM at 0x0800_0000 + ((v & 0x00FF_FFFF) << 1)
                        const uint32_t rom_off = (v & 0x00FF'FFFFu) << 1;
                        const uint16_t patch16 = static_cast<uint16_t>(ps[i + 1].first & 0xFFFFu);
                        ++i;
                        if (rom_fp && rom_size > 0 && (rom_off + 1u) < rom_size) {
                            if (std::fseek(rom_fp, static_cast<long>(rom_off), SEEK_SET) == 0) {
                                uint8_t orig[2]{};
                                if (std::fread(orig, 1, 2, rom_fp) == 2) {
                                    item.rom_patches.push_back(make_rom_patch(
                                        rom_fp, rom_size, rom_off, rom_sdram_base + rom_off,
                                        orig[0], static_cast<uint8_t>(patch16 & 0xFFu)));
                                    item.rom_patches.push_back(make_rom_patch(
                                        rom_fp, rom_size, rom_off + 1u, rom_sdram_base + rom_off + 1u,
                                        orig[1], static_cast<uint8_t>((patch16 >> 8) & 0xFFu)));
                                }
                            }
                        } else {
                            saw_rom_unavail = true;
                        }
                    } else if (sub == 0x10u || sub == 0x12u || sub == 0x14u) {
                        saw_master_only = true;
                        if (i + 1 < ps.size()) ++i;
                    } else {
                        saw_master_only = true;
                    }
                    continue;
                }

                const uint8_t  type = static_cast<uint8_t>((a >> 24) & 0xFFu);
                const uint8_t  reg  = static_cast<uint8_t>((a >> 20) & 0x0Fu);
                const uint32_t off  = a & 0x000F'FFFFu;

                if (type == 0x00u) {
                    const uint32_t rep = std::min<uint32_t>((v >> 8) & 0xFFFFu, (reg == 0x3u) ? 8u : 64u);
                    for (uint32_t k = 0; k <= rep; ++k) {
                        emit_ram_op(reg, off + k, LiveCheatOpKind::Write8, v & 0xFFu);
                    }
                } else if (type == 0x02u) {
                    const uint32_t rep = std::min<uint32_t>((v >> 16) & 0xFFFFu, (reg == 0x3u) ? 8u : 64u);
                    for (uint32_t k = 0; k <= rep; ++k) {
                        emit_ram_op(reg, off + k * 2u, LiveCheatOpKind::Write16, v & 0xFFFFu);
                    }
                } else if (type == 0x04u) {
                    emit_ram_op(reg, off, LiveCheatOpKind::Write32, v);
                } else if (type == 0x42u) {
                    emit_ram_op(reg, off, LiveCheatOpKind::Add16, v & 0xFFFFu);
                } else if (type == 0x0Au || type == 0x12u) {
                    const auto ck = (type == 0x0Au) ? LiveCheatOpKind::CondEq16 : LiveCheatOpKind::CondNe16;
                    if (reg == 0x4u && off == 0x00130u && type == 0x0Au) {
                        pending_conds.push_back({LiveCheatOpKind::CondKeypad, 0, v & 0x03FFu, false, true});
                    } else if (reg == 0x2u && off < 0x40000u) {
                        pending_conds.push_back({ck, (0x4004'0000u + off) & ~1u, v & 0xFFFFu, false, false});
                    } else if (reg == 0x3u && off < 0x8000u) {
                        pending_conds.push_back({ck, off & ~1u, v & 0xFFFFu, true, false});
                    }
                }
            }
        } else if (mode == Mode88::RawGs1 || mode == Mode88::DecGs1) {
            const auto& ps = (mode == Mode88::RawGs1) ? pairs88 : dec_gsv1;
            for (const auto& [a, v] : ps) {
                if (a == 0x00000000u || a == 0xDEADFACEu || (a >> 28) == 0xFu) {
                    saw_master_only = true;
                    continue;
                }
                if (a == 0xD0000020u) {
                    pending_conds.push_back({LiveCheatOpKind::CondKeypad, 0, (~v) & 0x03FFu, false, true});
                    continue;
                }
                const uint8_t  cmd = static_cast<uint8_t>((a >> 28) & 0x0Fu);
                const uint8_t  reg = static_cast<uint8_t>((a >> 24) & 0x0Fu);
                const uint32_t off = a & 0x00FF'FFFFu;
                if (cmd == 0x0u) {
                    emit_ram_op(reg, off, LiveCheatOpKind::Write8, v & 0xFFu);
                } else if (cmd == 0x1u) {
                    emit_ram_op(reg, off, LiveCheatOpKind::Write16, v & 0xFFFFu);
                } else if (cmd == 0x2u) {
                    emit_ram_op(reg, off, LiveCheatOpKind::Write32, v);
                } else if (cmd == 0xDu) {
                    // GSv1 0xD is 16-bit equality conditional (if mem16 == v)
                    if (reg == 0x2u && off < 0x40000u) {
                        pending_conds.push_back({LiveCheatOpKind::CondEq16, (0x4004'0000u + off) & ~1u, v & 0xFFFFu, false, false});
                    } else if (reg == 0x3u && off < 0x8000u) {
                        pending_conds.push_back({LiveCheatOpKind::CondEq16, off & ~1u, v & 0xFFFFu, true, false});
                    }
                }
            }
        }
    } else {
        // CodeBreaker (8+4) & mixed raw syntax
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
            if (a == 0x00000000u || a == 0xDEADFACEu || (a >> 24) == 0x00u ||
                (a >> 24) == 0x10u || (a >> 24) == 0x90u) {
                saw_master_only = true;
                continue;
            }

            const uint8_t  type   = static_cast<uint8_t>((a >> 28) & 0x0Fu);
            const uint8_t  region = static_cast<uint8_t>((a >> 24) & 0x0Fu);
            const uint32_t off24  = a & 0x00FF'FFFFu;

            // Keypad conditional: 74000130 YYYY (CodeBreaker, active-low) or D0000020 YYYY (GameShark, active-high)
            if (type == 0x7u && region == 0x4u && off24 == 0x000130u) {
                pending_conds.push_back({LiveCheatOpKind::CondKeypad, 0, v & 0x03FFu, false, true});
                continue;
            }
            if (a == 0xD0000020u) {
                pending_conds.push_back({LiveCheatOpKind::CondKeypad, 0, (~v) & 0x03FFu, false, true});
                continue;
            }

            // EWRAM (0x02) or IWRAM (0x03)
            if ((region == 0x2u && off24 < 0x40000u) || (region == 0x3u && off24 < 0x8000u)) {
                if (type == 0x3u || (type == 0x0u && t1.size() == 4 && v <= 0xFFu)) {
                    emit_ram_op(region, off24, LiveCheatOpKind::Write8, v & 0xFFu);
                } else if (type == 0x8u || type == 0x1u) {
                    emit_ram_op(region, off24, LiveCheatOpKind::Write16, v & 0xFFFFu);
                } else if (type == 0x0u && t1.size() == 8) {
                    emit_ram_op(region, off24, LiveCheatOpKind::Write32, v);
                } else if (type == 0x2u) {
                    emit_ram_op(region, off24, LiveCheatOpKind::Or16, v & 0xFFFFu);
                } else if (type == 0x6u) {
                    emit_ram_op(region, off24, LiveCheatOpKind::And16, v & 0xFFFFu);
                } else if (type == 0x5u) {
                    emit_ram_op(region, off24, LiveCheatOpKind::Add16, v & 0xFFFFu);
                } else if (type == 0x7u) {
                    const bool is_iw = (region == 0x3u);
                    const uint32_t caddr = is_iw ? (off24 & ~1u) : ((0x4004'0000u + off24) & ~1u);
                    pending_conds.push_back({LiveCheatOpKind::CondEq16, caddr, v & 0xFFFFu, is_iw, false});
                } else if (type == 0xDu) {
                    const bool is_iw = (region == 0x3u);
                    const uint32_t caddr = is_iw ? (off24 & ~1u) : ((0x4004'0000u + off24) & ~1u);
                    pending_conds.push_back({LiveCheatOpKind::CondNe16, caddr, v & 0xFFFFu, is_iw, false});
                } else if (type == 0x4u && i + 1 < toks.size()) {
                    // CodeBreaker 16-bit slide: 42/43XXXXXX YYYY + TTTTCCCC SSSS
                    uint32_t p0 = 0, p1 = 0;
                    if (toks[i].size() == 8 && parse_hex_u32(toks[i], p0) &&
                        toks[i + 1].size() == 4 && parse_hex_u32(toks[i + 1], p1)) {
                        i += 2;
                        const uint32_t val_inc  = (p0 >> 16) & 0xFFFFu;
                        const uint32_t max_cnt  = (region == 0x3u) ? 10u : 64u;
                        const uint32_t cnt      = std::min<uint32_t>(p0 & 0xFFFFu, max_cnt);
                        const uint32_t addr_inc = p1 & 0xFFFFu;
                        const uint32_t limit    = (region == 0x3u) ? 0x8000u : 0x40000u;
                        for (uint32_t k = 0; k < cnt; ++k) {
                            const uint32_t e_off = off24 + k * addr_inc;
                            if (e_off + 1 >= limit) break;
                            emit_ram_op(region, e_off, LiveCheatOpKind::Write16, (v + k * val_inc) & 0xFFFFu);
                        }
                    }
                }
                continue;
            }

            // Cart SRAM (0x0E00_0000 -> FPGA 0x4000_0000)
            if (region == 0xEu && sram_size > 0 && off24 < sram_size) {
                if (type == 0x3u || type == 0x0u) {
                    emit_ram_op(0xEu, off24, LiveCheatOpKind::Write8, v & 0xFFu);
                } else if (type == 0x8u || type == 0x1u) {
                    emit_ram_op(0xEu, off24, LiveCheatOpKind::Write16, v & 0xFFFFu);
                }
                continue;
            }

            // GBA volatile SDRAM ROM-bus code (0x0800_0000..0x09FF_FFFF -> FPGA SDRAM 0x3000_0000+)
            if ((region == 0x8u || region == 0x9u) && rom_fp && rom_size > 0) {
                const uint32_t rom_off = ((region - 0x8u) << 24) | off24;
                if (type == 0x3u && rom_off < rom_size) {
                    if (std::fseek(rom_fp, static_cast<long>(rom_off), SEEK_SET) == 0) {
                        int b = std::fgetc(rom_fp);
                        if (b >= 0) {
                            item.rom_patches.push_back(make_rom_patch(
                                rom_fp, rom_size, rom_off, rom_sdram_base + rom_off,
                                static_cast<uint8_t>(b), static_cast<uint8_t>(v & 0xFFu)));
                        }
                    }
                } else if ((type == 0x8u || type == 0x1u) && (rom_off + 1u) < rom_size) {
                    const uint32_t aligned16 = rom_off & ~1u;
                    if (std::fseek(rom_fp, static_cast<long>(aligned16), SEEK_SET) == 0) {
                        uint8_t orig[2]{};
                        if (std::fread(orig, 1, 2, rom_fp) == 2) {
                            item.rom_patches.push_back(make_rom_patch(
                                rom_fp, rom_size, aligned16, rom_sdram_base + aligned16,
                                orig[0], static_cast<uint8_t>(v & 0xFFu)));
                            item.rom_patches.push_back(make_rom_patch(
                                rom_fp, rom_size, aligned16 + 1u, rom_sdram_base + aligned16 + 1u,
                                orig[1], static_cast<uint8_t>((v >> 8) & 0xFFu)));
                        }
                    }
                }
                continue;
            }
        }
    }

    if (!item.live_ops.empty() || !item.iwram_ops.empty() || !item.rom_patches.empty()) {
        item.supported = true;
        if (saw_master_only) {
            item.is_master = true;
        }
        const bool has_ram = !item.live_ops.empty() || !item.iwram_ops.empty();
        if (has_ram && !item.rom_patches.empty()) {
            std::snprintf(item.tag, sizeof(item.tag), "RAM+GG");
        } else {
            std::snprintf(item.tag, sizeof(item.tag), "%s", has_ram ? "RAM" : "GENIE");
        }
    } else if (saw_var) {
        std::snprintf(item.tag, sizeof(item.tag), "VAR N/A");
    } else if (saw_iwram_unavail) {
        std::snprintf(item.tag, sizeof(item.tag), "IWRAM N/A");
    } else if (saw_rom_unavail) {
        std::snprintf(item.tag, sizeof(item.tag), "ROM N/A");
    } else if (saw_master_only) {
        std::snprintf(item.tag, sizeof(item.tag), "MASTER");
    } else {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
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
    const bool     is_nes20 = ((hdr[7] & 0x0Cu) == 0x08u);
    const uint32_t prg_off  = 16u + ((hdr[6] & 0x04u) ? 512u : 0u);
    uint32_t       prg_size = 0;
    if (is_nes20 && (hdr[9] & 0x0Fu) != 0x0Fu) {
        prg_size = ((static_cast<uint32_t>(hdr[9] & 0x0Fu) << 8) | hdr[4]) * 16384u;
    } else if (!is_nes20) {
        prg_size = static_cast<uint32_t>(hdr[4]) * 16384u;
    }
    if (prg_size == 0 || prg_off + prg_size > rom_size) {
        prg_size = (rom_size > prg_off) ? (rom_size - prg_off) : 0;
    }
    if (prg_size == 0) {
        std::snprintf(item.tag, sizeof(item.tag), "HDR N/A");
        return;
    }

    uint16_t mapper = static_cast<uint16_t>(((hdr[6] >> 4) & 0x0Fu) | (hdr[7] & 0xF0u));
    if (is_nes20) {
        mapper |= static_cast<uint16_t>((hdr[8] & 0x0Fu) << 8);
    }

    const bool fixed_last_16k = (mapper == 1u || mapper == 2u || mapper == 10u ||
                                 mapper == 71u || mapper == 94u);
    const bool fixed_last_8k  = (mapper == 4u || mapper == 19u ||
                                 (mapper >= 21u && mapper <= 26u) ||
                                 mapper == 64u || mapper == 69u ||
                                 mapper == 118u || mapper == 119u || mapper == 206u);
    const bool bank_32k       = (mapper == 7u || mapper == 11u || mapper == 34u || mapper == 66u);
    const bool bank_16k       = fixed_last_16k || (mapper == 180u);

    auto try_add_prg = [&](uint32_t prg_byte_off, bool has_cmp, uint8_t cmp, uint8_t val) -> bool {
        const uint32_t file_off = prg_off + prg_byte_off;
        if (prg_byte_off >= prg_size || file_off >= rom_size) return false;
        if (std::fseek(rom_fp, static_cast<long>(file_off), SEEK_SET) != 0) return false;
        int b = std::fgetc(rom_fp);
        if (b < 0) return false;
        if (has_cmp && static_cast<uint8_t>(b) != cmp) return false;
        // jeremy.NES's GameLoader strips the 16-byte iNES header and places PRG byte 0 at rom_sdram_base (0x3000_0000).
        item.rom_patches.push_back(make_rom_patch(
            rom_fp, rom_size, file_off, rom_sdram_base + prg_byte_off, static_cast<uint8_t>(b), val));
        return true;
    };

    bool saw_ram       = false;
    bool saw_var       = false;
    bool saw_bank      = false;
    bool saw_unmatched = false;
    bool all_ok        = true;

    auto toks = split_delim(code_str, "+;, \t\r\n");
    if (toks.empty()) all_ok = false;

    for (const auto& t : toks) {
        if (t.find('*') != std::string::npos || t.find('?') != std::string::npos ||
            t == "N/A" || t == "n/a") {
            saw_var = true;
            all_ok  = false;
            break;
        }

        uint16_t addr = 0;
        uint8_t  val = 0, cmp = 0;
        bool     has_cmp = false;
        bool     decoded = decode_nes_gg(t, addr, val, has_cmp, cmp);

        if (!decoded) {
            // RetroArch raw NES format: AAAA:VV or AAAA:VV:CC (RAM if < 0x8000, ROM if >= 0x8000)
            const size_t c1 = t.find(':');
            if (c1 != std::string::npos) {
                const size_t c2 = t.find(':', c1 + 1);
                std::string s_addr = t.substr(0, c1);
                std::string s_val  = (c2 == std::string::npos) ? t.substr(c1 + 1) : t.substr(c1 + 1, c2 - c1 - 1);
                std::string s_cmp  = (c2 == std::string::npos) ? std::string{}    : t.substr(c2 + 1);
                uint32_t a32 = 0, v32 = 0, c32 = 0;
                if (s_addr.size() == 4 && s_val.size() == 2 &&
                    parse_hex_u32(s_addr, a32) && parse_hex_u32(s_val, v32) &&
                    (s_cmp.empty() || (s_cmp.size() == 2 && parse_hex_u32(s_cmp, c32)))) {
                    if (a32 < 0x8000u) {
                        saw_ram = true;
                        all_ok  = false;
                        break;
                    }
                    addr    = static_cast<uint16_t>(a32);
                    val     = static_cast<uint8_t>(v32);
                    has_cmp = !s_cmp.empty();
                    cmp     = static_cast<uint8_t>(c32);
                    decoded = true;
                }
            }
        }
        if (!decoded) {
            all_ok = false;
            break;
        }

        size_t hits = 0;
        if (prg_size <= 0x8000u) {
            if (try_add_prg(static_cast<uint32_t>(addr - 0x8000u) % prg_size, has_cmp, cmp, val)) {
                hits = 1;
            }
        } else if (fixed_last_16k && addr >= 0xC000u && prg_size >= 0x4000u) {
            if (try_add_prg(prg_size - 0x4000u + static_cast<uint32_t>(addr - 0xC000u), has_cmp, cmp, val)) {
                hits = 1;
            } else if (mapper == 1u && has_cmp) {
                // MMC1 mode 2 / 32 KiB bank fallback when fixed last-bank compare did not match
                const uint32_t boff = addr & 0x3FFFu;
                for (uint32_t base = 0; base + boff < prg_size && hits < 16; base += 0x4000u) {
                    if (try_add_prg(base + boff, true, cmp, val)) ++hits;
                }
            }
        } else if (mapper == 180u && addr < 0xC000u && prg_size >= 0x4000u) {
            if (try_add_prg(static_cast<uint32_t>(addr - 0x8000u), has_cmp, cmp, val)) {
                hits = 1;
            }
        } else if (fixed_last_8k && addr >= 0xE000u && prg_size >= 0x2000u) {
            if (try_add_prg(prg_size - 0x2000u + static_cast<uint32_t>(addr - 0xE000u), has_cmp, cmp, val)) {
                hits = 1;
            }
        } else if (mapper == 9u && addr >= 0xA000u && prg_size >= 0x6000u) {
            if (try_add_prg(prg_size - 0x6000u + static_cast<uint32_t>(addr - 0xA000u), has_cmp, cmp, val)) {
                hits = 1;
            }
        } else if (has_cmp) {
            const uint32_t stride   = bank_32k ? 0x8000u : (bank_16k ? 0x4000u : 0x2000u);
            const uint32_t bank_off = static_cast<uint32_t>(addr) & (stride - 1u);
            for (uint32_t base = 0; base + bank_off < prg_size && hits < 16; base += stride) {
                if (try_add_prg(base + bank_off, true, cmp, val)) ++hits;
            }
        } else {
            saw_bank = true;
            all_ok   = false;
            break;
        }

        if (hits == 0) {
            saw_unmatched = true;
            all_ok        = false;
            break;
        }
    }

    if (all_ok && !item.rom_patches.empty()) {
        item.supported = true;
        std::snprintf(item.tag, sizeof(item.tag), "GENIE");
    } else {
        item.rom_patches.clear();
        if (saw_var)            std::snprintf(item.tag, sizeof(item.tag), "VAR N/A");
        else if (saw_ram)       std::snprintf(item.tag, sizeof(item.tag), "RAM N/A");
        else if (saw_bank)      std::snprintf(item.tag, sizeof(item.tag), "BANK N/A");
        else if (saw_unmatched) std::snprintf(item.tag, sizeof(item.tag), "ROM DIFF");
        else                    std::snprintf(item.tag, sizeof(item.tag), "N/A");
    }
}

// --- SNES Game Genie (verified snes9x bit transposition) & ROM PAR ---
enum class SnesMap : uint8_t { LoRom = 0, HiRom = 1, ExHiRom = 2 };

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

// Mirrors jeremy.SNES RomHeaderAnalyzer.scala scoring (LoROM 0x7FC0, HiROM 0xFFC0, ExHiROM 0x40FFC0)
SnesMap detect_snes_mapping(FILE* rom_fp, uint32_t smc_off, uint32_t payload_size) {
    static constexpr uint32_t kCandOff[3] = {0x007FC0u, 0x00FFC0u, 0x40FFC0u};
    int best_score = 0;
    SnesMap best_map = SnesMap::LoRom;

    for (int ci = 0; ci < 3; ++ci) {
        const uint32_t cand = kCandOff[ci];
        if (cand + 64u > payload_size) continue;
        uint8_t h[64]{};
        if (std::fseek(rom_fp, static_cast<long>(smc_off + cand), SEEK_SET) != 0 ||
            std::fread(h, 1, 64, rom_fp) != 64) continue;

        const uint16_t reset_vec = static_cast<uint16_t>(h[0x3C] | (h[0x3D] << 8));
        if (reset_vec < 0x8000u) continue;

        const uint32_t op_off = smc_off + ((cand & ~0x7FFFu) | (reset_vec & 0x7FFFu));
        uint8_t op = 0x00u;
        if (std::fseek(rom_fp, static_cast<long>(op_off), SEEK_SET) == 0) {
            int b = std::fgetc(rom_fp);
            if (b >= 0) op = static_cast<uint8_t>(b);
        }

        int s = 0;
        if (op == 0x78u || op == 0x18u || op == 0x38u || op == 0x9Cu || op == 0x4Cu || op == 0x5Cu) {
            s += 8;
        } else if (op == 0xC2u || op == 0xE2u || op == 0xADu || op == 0xAEu || op == 0xACu ||
                   op == 0xAFu || op == 0xA9u || op == 0xA2u || op == 0xA0u || op == 0x20u || op == 0x22u) {
            s += 4;
        } else if (op == 0x40u || op == 0x60u || op == 0x6Bu || op == 0xCDu || op == 0xECu || op == 0xCCu) {
            s -= 4;
        } else if (op == 0x00u || op == 0x02u || op == 0xDBu || op == 0x42u || op == 0xFFu) {
            s -= 8;
        }

        const uint16_t comp = static_cast<uint16_t>(h[0x1C] | (h[0x1D] << 8));
        const uint16_t sum  = static_cast<uint16_t>(h[0x1E] | (h[0x1F] << 8));
        if (static_cast<uint16_t>(comp + sum) == 0xFFFFu && sum != 0u && comp != 0u) s += 4;

        const uint8_t mapper = static_cast<uint8_t>(h[0x15] & ~0x10u);
        if (ci == 0 && (mapper == 0x20u || mapper == 0x22u)) s += 2;
        if (ci == 1 && mapper == 0x21u)                      s += 2;
        if (ci == 2 && mapper == 0x25u)                      s += 2;
        if (h[0x1A] == 0x33u) s += 2;
        if (h[0x16] < 0x08u)  s += 1;
        if (h[0x17] < 0x10u)  s += 1;
        if (h[0x18] < 0x08u)  s += 1;
        if (h[0x19] < 14u)    s += 1;

        if (s < 0) s = 0;
        if (ci == 2 && s > 0) s += 4;

        if (s > best_score) {
            best_score = s;
            best_map   = static_cast<SnesMap>(ci);
        }
    }
    return best_map;
}

// Non-power-of-two cartridge address mirroring matching jeremy.SNES RomMirrorTable.scala
uint32_t snes_mirror_address(uint32_t addr, uint32_t size) {
    if (size == 0) return 0;
    uint32_t base = 0;
    while (addr >= size) {
        uint32_t mask = 0x8000'0000u;
        while ((addr & mask) == 0u && mask > 1u) mask >>= 1;
        addr -= mask;
        if (size > mask) {
            size -= mask;
            base += mask;
        }
    }
    return base + addr;
}

bool snes_cpu_to_rom_offset(uint32_t cpu_addr, SnesMap map, uint32_t payload_size, uint32_t& out_off) {
    if (payload_size == 0) return false;
    const uint8_t  bank = static_cast<uint8_t>((cpu_addr >> 16) & 0xFFu);
    const uint16_t off  = static_cast<uint16_t>(cpu_addr & 0xFFFFu);
    if (bank == 0x7Eu || bank == 0x7Fu) return false; // SNES WRAM

    uint32_t rom_off = 0;
    if (map == SnesMap::LoRom) {
        if (off < 0x8000u) return false; // WRAM mirror, PPU/CPU I/O, or BSRAM
        rom_off = ((static_cast<uint32_t>(bank & 0x7Fu) << 15) | (off & 0x7FFFu));
        if (payload_size > 0x40'0000u && (bank & 0x80u) == 0u) {
            rom_off |= 0x40'0000u; // ExLoROM upper 4 MiB in banks $00-$7D
        }
    } else {
        const bool full_bank = (bank >= 0xC0u) || (bank >= 0x40u && bank <= 0x7Du);
        if (!full_bank && off < 0x8000u) return false; // WRAM mirror, I/O, or BSRAM/DSP
        rom_off = ((static_cast<uint32_t>(bank & 0x3Fu) << 16) | off);
        if (map == SnesMap::ExHiRom && payload_size > 0x40'0000u && (bank & 0x80u) == 0u) {
            rom_off |= 0x40'0000u; // ExHiROM upper half in banks $00-$7D
        }
    }

    out_off = snes_mirror_address(rom_off, payload_size);
    return out_off < payload_size;
}

// Read ROM mask revision & region code directly from cartridge header (strictly read-only).
void inspect_rom_header_meta(SystemType sys, const std::string& rom_path, int& out_rev, char& out_region) {
    out_rev    = -1;
    out_region = 0;
    if (rom_path.empty()) return;

    struct stat st{};
    if (stat(rom_path.c_str(), &st) != 0 || st.st_size <= 0) return;
    const uint32_t rom_sz = static_cast<uint32_t>(st.st_size);
    ScopedFile f(std::fopen(rom_path.c_str(), "rb"));
    if (!f) return;

    if (sys == SystemType::SNES && rom_sz >= 0x8000u) {
        static constexpr uint32_t kCandOff[3] = {0x007FC0u, 0x00FFC0u, 0x40FFC0u};
        const uint32_t smc_off = ((rom_sz % 1024u) == 512u) ? 512u : 0u;
        const uint32_t payload = rom_sz - smc_off;
        const SnesMap  map     = detect_snes_mapping(f.get(), smc_off, payload);
        const uint32_t hdr_off = smc_off + kCandOff[static_cast<int>(map)];
        uint8_t h[64]{};
        if (hdr_off + 64u <= rom_sz &&
            std::fseek(f.get(), static_cast<long>(hdr_off), SEEK_SET) == 0 &&
            std::fread(h, 1, 64, f.get()) == 64) {
            if (h[0x1B] <= 9u) out_rev = static_cast<int>(h[0x1B]);
            const uint8_t country = h[0x19];
            if (country == 0x00u)                         out_region = 'J';
            else if (country == 0x01u)                    out_region = 'U';
            else if (country >= 0x02u && country <= 0x0Cu) out_region = 'E';
        }
    } else if ((sys == SystemType::GB || sys == SystemType::GBC) && rom_sz >= 0x150u) {
        uint8_t hdr[0x150]{};
        if (std::fread(hdr, 1, sizeof(hdr), f.get()) == sizeof(hdr)) {
            if (hdr[0x14C] <= 9u) out_rev = static_cast<int>(hdr[0x14C]);
            if (hdr[0x14A] == 0x00u) out_region = 'J';
        }
    } else if (sys == SystemType::GBA && rom_sz >= 0xC0u) {
        uint8_t hdr[0xC0]{};
        if (std::fread(hdr, 1, sizeof(hdr), f.get()) == sizeof(hdr) && hdr[0xB2] == 0x96u) {
            if (hdr[0xBC] <= 9u) out_rev = static_cast<int>(hdr[0xBC]);
            const char rc = static_cast<char>(std::toupper(static_cast<unsigned char>(hdr[0xAF])));
            if (rc == 'E')                                         out_region = 'U';
            else if (rc == 'J')                                    out_region = 'J';
            else if (rc == 'P' || rc == 'D' || rc == 'F' ||
                     rc == 'I' || rc == 'S' || rc == 'X' || rc == 'Y') out_region = 'E';
        }
    } else if (sys == SystemType::MegaDrive && rom_sz >= 0x200u) {
        uint8_t hdr[0x200]{};
        if (std::fread(hdr, 1, sizeof(hdr), f.get()) == sizeof(hdr)) {
            // Skip interleaved Super Magic Drive (.smd) dumps renamed to .bin/.md/.gen
            if ((rom_sz % 16384u) == 512u && hdr[8] == 0xAAu && hdr[9] == 0xBBu) {
                return;
            }
            // Revision at $0180..$018D (e.g., "GM 00001009-00" -> rev 0, "-01" -> rev 1 / Rev A)
            for (int i = 0x18B; i >= 0x180; --i) {
                if (hdr[i] == '-' &&
                    std::isdigit(static_cast<unsigned char>(hdr[i + 1])) &&
                    std::isdigit(static_cast<unsigned char>(hdr[i + 2]))) {
                    const int rev = (hdr[i + 1] - '0') * 10 + (hdr[i + 2] - '0');
                    if (rev >= 0 && rev <= 9) out_rev = rev;
                    break;
                }
            }
            // Region at $01F0..$01F2 ('J'/'U'/'E' letters, ASCII "USA"/"JAPAN"/"EUROPE", or single-char hex bitmask)
            uint8_t rmask = 0; // bit0=J, bit1=U, bit2=E
            const bool single_char = (hdr[0x1F1] == ' ' || hdr[0x1F1] == '\0');
            if (single_char && ((hdr[0x1F0] >= '0' && hdr[0x1F0] <= '9') ||
                                (hdr[0x1F0] >= 'A' && hdr[0x1F0] <= 'F'))) {
                const uint8_t ch = hdr[0x1F0];
                const uint8_t nib = (ch <= '9') ? static_cast<uint8_t>(ch - '0')
                                                : static_cast<uint8_t>(ch - 'A' + 10);
                rmask = static_cast<uint8_t>((nib & 1u) | ((nib & 4u) >> 1) | ((nib & 8u) >> 1));
            } else if (std::memcmp(&hdr[0x1F0], "USA", 3) == 0) {
                rmask = 2u;
            } else if (std::memcmp(&hdr[0x1F0], "EUR", 3) == 0) {
                rmask = 4u;
            } else if (std::memcmp(&hdr[0x1F0], "JAP", 3) == 0) {
                rmask = 1u;
            } else {
                for (int i = 0x1F0; i <= 0x1F2; ++i) {
                    if (hdr[i] == 'J')      rmask |= 1u;
                    else if (hdr[i] == 'U') rmask |= 2u;
                    else if (hdr[i] == 'E') rmask |= 4u;
                }
            }
            if (rmask == 2u)      out_region = 'U';
            else if (rmask == 4u) out_region = 'E';
            else if (rmask == 1u) out_region = 'J';
        }
    }
}

void resolve_snes_cheat(CheatItem& item, const std::string& code_str,
                        FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size,
                        bool snes_wram_direct) {
    const bool has_rom = (rom_fp != nullptr && rom_size >= 0x8000u);
    if (!has_rom && !snes_wram_direct) {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
        return;
    }
    const uint32_t smc_off = (has_rom && (rom_size % 1024u) == 512u) ? 512u : 0u;
    const uint32_t payload = has_rom ? (rom_size - smc_off) : 0u;
    const SnesMap  map     = has_rom ? detect_snes_mapping(rom_fp, smc_off, payload) : SnesMap::LoRom;
    bool saw_wram = false;
    bool saw_var  = false;
    bool all_ok   = true;

    auto toks = split_delim(code_str, "+;, \t\r\n");
    if (toks.empty()) all_ok = false;

    for (size_t ti = 0; ti < toks.size(); ++ti) {
        const auto& t = toks[ti];
        if (has_placeholder_chars(t) || t.find('*') != std::string::npos ||
            t == "N/A" || t == "n/a") {
            saw_var = true;
            all_ok  = false;
            break;
        }
        uint32_t addr = 0;
        uint8_t  val = 0;
        bool decoded = false;

        if (t.size() == 9 && t[4] == '-') {
            decoded = decode_snes_gg(t, addr, val);
        } else if (t.size() == 9 && t[6] == ':') {
            uint32_t a24 = 0, v8 = 0;
            if (parse_hex_u32(t.substr(0, 6), a24) && parse_hex_u32(t.substr(7, 2), v8)) {
                addr    = a24 & 0x00FF'FFFFu;
                val     = static_cast<uint8_t>(v8 & 0xFFu);
                decoded = true;
            }
        } else if (t.size() == 8 && is_all_hex(t)) {
            uint32_t w = 0;
            if (parse_hex_u32(t, w)) {
                addr    = (w >> 8) & 0x00FF'FFFFu;
                val     = static_cast<uint8_t>(w & 0xFFu);
                decoded = true;
            }
        } else if (t.size() == 6 && is_all_hex(t) &&
                   ti + 1 < toks.size() && toks[ti + 1].size() == 2 && is_all_hex(toks[ti + 1])) {
            uint32_t a24 = 0, v8 = 0;
            if (parse_hex_u32(t, a24) && parse_hex_u32(toks[ti + 1], v8)) {
                addr    = a24 & 0x00FF'FFFFu;
                val     = static_cast<uint8_t>(v8 & 0xFFu);
                decoded = true;
                ++ti;
            }
        }
        if (!decoded) {
            all_ok = false;
            break;
        }

        // SNES 128 KiB WRAM ($7E:0000..$7F:FFFF and low-RAM mirror $00..$3F/$80..$BF:$0000..$1FFF)
        // maps directly to jeremy.SNES external SRAM byte window 0x4004_0000..0x4005_FFFF (uncached).
        const uint8_t  bank           = static_cast<uint8_t>((addr >> 16) & 0xFFu);
        const uint16_t off            = static_cast<uint16_t>(addr & 0xFFFFu);
        const bool     is_wram_bank   = (bank == 0x7Eu || bank == 0x7Fu);
        const bool     is_wram_mirror = ((bank & 0x40u) == 0u) && (off < 0x2000u);
        if (is_wram_bank || is_wram_mirror) {
            if (snes_wram_direct) {
                const uint32_t wram_off = (bank == 0x7Fu) ? (0x10000u + off) : static_cast<uint32_t>(off);
                item.live_ops.push_back({LiveCheatOpKind::Write8, 0x4004'0000u + wram_off, val});
                continue;
            }
            saw_wram = true;
            all_ok   = false;
            break;
        }

        uint32_t mapped = 0;
        if (!has_rom || !snes_cpu_to_rom_offset(addr, map, payload, mapped)) {
            all_ok = false;
            break;
        }
        const uint32_t file_off = smc_off + mapped;
        if (file_off < rom_size && std::fseek(rom_fp, static_cast<long>(file_off), SEEK_SET) == 0) {
            int b = std::fgetc(rom_fp);
            if (b >= 0) {
                item.rom_patches.push_back(make_rom_patch(
                    rom_fp, rom_size, file_off, rom_sdram_base + file_off, static_cast<uint8_t>(b), val));
                continue;
            }
        }
        all_ok = false;
        break;
    }

    if (all_ok && (!item.rom_patches.empty() || !item.live_ops.empty())) {
        item.supported = true;
        if (!item.live_ops.empty() && !item.rom_patches.empty()) {
            std::snprintf(item.tag, sizeof(item.tag), "RAM+GG");
        } else if (!item.live_ops.empty()) {
            std::snprintf(item.tag, sizeof(item.tag), "RAM");
        } else {
            std::snprintf(item.tag, sizeof(item.tag), "GENIE");
        }
    } else {
        item.rom_patches.clear();
        item.live_ops.clear();
        if (saw_var)       std::snprintf(item.tag, sizeof(item.tag), "VAR N/A");
        else if (saw_wram) std::snprintf(item.tag, sizeof(item.tag), "WRAM N/A");
        else               std::snprintf(item.tag, sizeof(item.tag), "N/A");
    }
}

// Decode 8-character Galoob Mega Drive / Genesis Game Genie code (XXXX-XXXX) into 24-bit ROM addr + 16-bit big-endian word
bool decode_md_gg(const std::string& tok, uint32_t& out_addr, uint16_t& out_val) {
    static constexpr const char* kAlpha = "ABCDEFGHJKLMNPRSTVWXYZ0123456789";
    if (tok.size() != 9 || tok[4] != '-') return false;

    uint32_t n[8]{};
    int k = 0;
    for (size_t i = 0; i < tok.size(); ++i) {
        if (i == 4) continue;
        const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(tok[i])));
        const char* p = std::strchr(kAlpha, ch);
        if (!p) return false;
        n[k++] = static_cast<uint32_t>(p - kAlpha);
    }

    const uint32_t data_lo  = ((n[0] & 0x1Fu) << 3)  | ((n[1] & 0x1Cu) >> 2);
    const uint32_t data_hi  = ((n[5] & 0x01u) << 7)  | ((n[6] & 0x18u) << 2) |
                              ((n[4] & 0x01u) << 4)  | ((n[5] & 0x1Eu) >> 1);
    const uint32_t addr_hi  = ((n[3] & 0x0Fu) << 20) | ((n[4] & 0x1Eu) << 15);
    const uint32_t addr_mid = ((n[1] & 0x03u) << 14) | ((n[2] & 0x1Fu) << 9) |
                              ((n[3] & 0x10u) << 4);
    const uint32_t addr_lo  = ((n[6] & 0x07u) << 5)  |  (n[7] & 0x1Fu);

    out_addr = addr_hi | addr_mid | addr_lo;
    out_val  = static_cast<uint16_t>((data_hi << 8) | data_lo);
    return true;
}

void resolve_md_cheat(CheatItem& item, const std::string& code_str,
                      FILE* rom_fp, uint32_t rom_sdram_base, uint32_t rom_size,
                      bool md_hook_avail, bool is_smd_interleaved) {
    const bool has_rom = (rom_fp != nullptr && rom_size >= 0x204u && !is_smd_interleaved);
    if (!has_rom && !md_hook_avail) {
        std::snprintf(item.tag, sizeof(item.tag), "N/A");
        return;
    }
    bool saw_wram = false;
    bool saw_var  = false;
    bool all_ok   = true;

    auto toks = split_delim(code_str, "+;, \t\r\n");
    if (toks.empty()) all_ok = false;

    auto push_rom_byte = [&](uint32_t file_off, uint8_t new_b) -> bool {
        if (!has_rom || file_off >= rom_size) return false;
        if (std::fseek(rom_fp, static_cast<long>(file_off), SEEK_SET) != 0) return false;
        const int orig_b = std::fgetc(rom_fp);
        if (orig_b < 0) return false;
        item.rom_patches.push_back(make_rom_patch(
            rom_fp, rom_size, file_off, rom_sdram_base + file_off,
            static_cast<uint8_t>(orig_b), new_b));
        return true;
    };

    for (size_t ti = 0; ti < toks.size(); ++ti) {
        const auto& t = toks[ti];
        // Note: Mega Drive Game Genie alphabet includes valid letters 'X', 'Y', 'Z', so only reject
        // '?'/'*'/"N/A" unconditionally and defer has_placeholder_chars() to non-GG hex tokens!
        if (t.find('?') != std::string::npos || t.find('*') != std::string::npos ||
            t == "N/A" || t == "n/a") {
            saw_var = true;
            all_ok  = false;
            break;
        }

        uint32_t addr     = 0;
        uint16_t val      = 0;
        bool     is_16bit = false;
        bool     from_gg  = false;
        bool     decoded  = false;

        if (t.size() == 9 && t[4] == '-') {
            if (decode_md_gg(t, addr, val)) {
                is_16bit = true;
                from_gg  = true;
                decoded  = true;
            }
        } else {
            if (has_placeholder_chars(t)) {
                saw_var = true;
                all_ok  = false;
                break;
            }
            if ((t.size() == 11 || t.size() == 9) && t[6] == ':') {
                uint32_t a24 = 0, v = 0;
                const std::string vs = t.substr(7);
                if (parse_hex_u32(t.substr(0, 6), a24) && parse_hex_u32(vs, v)) {
                    addr     = a24 & 0x00FF'FFFFu;
                    val      = static_cast<uint16_t>(v & 0xFFFFu);
                    is_16bit = (vs.size() == 4);
                    decoded  = true;
                }
            } else if ((t.size() == 13 || t.size() == 11) && t[8] == ':') {
                uint32_t a32 = 0, v = 0;
                const std::string vs = t.substr(9);
                if (parse_hex_u32(t.substr(0, 8), a32) && parse_hex_u32(vs, v) &&
                    ((a32 >> 24) == 0x00u || (a32 >> 24) == 0xFFu)) {
                    addr     = a32 & 0x00FF'FFFFu;
                    val      = static_cast<uint16_t>(v & 0xFFFFu);
                    is_16bit = (vs.size() == 4);
                    decoded  = true;
                }
            } else if ((t.size() == 6 || t.size() == 8) && is_all_hex(t) &&
                       ti + 1 < toks.size() &&
                       (toks[ti + 1].size() == 2 || toks[ti + 1].size() == 4) &&
                       is_all_hex(toks[ti + 1])) {
                uint32_t a = 0, v = 0;
                if (parse_hex_u32(t, a) && parse_hex_u32(toks[ti + 1], v) &&
                    (t.size() == 6 || (a >> 24) == 0x00u || (a >> 24) == 0xFFu)) {
                    addr     = a & 0x00FF'FFFFu;
                    val      = static_cast<uint16_t>(v & 0xFFFFu);
                    is_16bit = (toks[ti + 1].size() == 4);
                    decoded  = true;
                    ++ti;
                }
            }
        }

        if (!decoded) {
            all_ok = false;
            break;
        }

        // 68000 WRAM ($E00000..$FFFFFF -> 64 KiB mirrored at $FF0000..$FFFFFF)
        if (addr >= 0x00E0'0000u && addr <= 0x00FF'FFFFu) {
            if (!md_hook_avail) {
                saw_wram = true;
                all_ok   = false;
                break;
            }
            const uint16_t wram_off = static_cast<uint16_t>(addr & 0xFFFFu);
            // Pro Action Replay 4-digit codes on odd addresses write the low byte only (prevents 68K Address Error)
            if (is_16bit && (wram_off & 1u) == 0u) {
                item.md_wram_ops.push_back({wram_off, val, true});
            } else {
                item.md_wram_ops.push_back({wram_off, static_cast<uint16_t>(val & 0xFFu), false});
            }
            continue;
        }

        // Mega Drive Cartridge ROM ($000000..$7FFFFF, big-endian 68000 word order)
        if (addr < 0x0080'0000u && has_rom) {
            // Galoob Genesis Game Genie has no A0 pin on the cartridge bus -> always word-aligned
            if (from_gg) addr &= ~1u;
            if (is_16bit) {
                if ((addr & 1u) == 0u && addr + 1u < rom_size) {
                    if (push_rom_byte(addr, static_cast<uint8_t>((val >> 8) & 0xFFu)) &&
                        push_rom_byte(addr + 1u, static_cast<uint8_t>(val & 0xFFu))) {
                        continue;
                    }
                } else if ((addr & 1u) == 1u && addr < rom_size) {
                    if (push_rom_byte(addr, static_cast<uint8_t>(val & 0xFFu))) {
                        continue;
                    }
                }
            } else if (addr < rom_size) {
                if (push_rom_byte(addr, static_cast<uint8_t>(val & 0xFFu))) {
                    continue;
                }
            }
        }

        all_ok = false;
        break;
    }

    if (all_ok && (!item.rom_patches.empty() || !item.md_wram_ops.empty())) {
        item.supported = true;
        if (!item.md_wram_ops.empty() && !item.rom_patches.empty()) {
            std::snprintf(item.tag, sizeof(item.tag), "RAM+GG");
        } else if (!item.md_wram_ops.empty()) {
            std::snprintf(item.tag, sizeof(item.tag), "RAM");
        } else {
            std::snprintf(item.tag, sizeof(item.tag), "GENIE");
        }
    } else {
        item.rom_patches.clear();
        item.md_wram_ops.clear();
        if (saw_var)       std::snprintf(item.tag, sizeof(item.tag), "VAR N/A");
        else if (saw_wram) std::snprintf(item.tag, sizeof(item.tag), "WRAM N/A");
        else               std::snprintf(item.tag, sizeof(item.tag), "N/A");
    }
}

struct ParsedChtEntry {
    std::string desc;
    std::string code;
};

// Full-line RetroArch .cht parser (handles long multi-part codes up to 4 KiB & HTML entities)
std::vector<ParsedChtEntry> parse_cht_file(const std::string& path, size_t max_entries) {
    std::vector<ParsedChtEntry> out;
    ScopedFile f(std::fopen(path.c_str(), "rb"));
    if (!f) return out;

    std::string line_str;
    char chunk[256];
    auto process_line = [&](const std::string& ln) {
        const char* p = ln.c_str();
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#' || *p == '\r' || *p == '\n') return;

        if (std::strncmp(p, "cheat", 5) != 0 || !std::isdigit(static_cast<unsigned char>(p[5]))) {
            return;
        }
        char* end_idx = nullptr;
        unsigned long idx = std::strtoul(p + 5, &end_idx, 10);
        if (!end_idx || idx >= max_entries) return;
        if (idx >= out.size() &&
            (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 28 * 1024u ||
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 14 * 1024u)) {
            return;
        }

        bool is_desc = (std::strncmp(end_idx, "_desc", 5) == 0);
        bool is_code = (std::strncmp(end_idx, "_code", 5) == 0);
        if (!is_desc && !is_code) return;

        const char* eq = std::strchr(end_idx, '=');
        if (!eq) return;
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
            const char* e = eq + std::strlen(eq);
            while (e > eq && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t')) --e;
            val.assign(eq, static_cast<size_t>(e - eq));
        }

        if (out.size() <= idx) out.resize(idx + 1);
        if (is_desc) {
            val = unescape_html_entities(val);
            while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.pop_back();
            out[idx].desc = std::move(val);
        } else {
            out[idx].code = std::move(val);
        }
    };

    while (std::fgets(chunk, sizeof(chunk), f.get())) {
        const size_t n = std::strlen(chunk);
        if (line_str.size() < 4096) {
            line_str.append(chunk, std::min<size_t>(n, 4096 - line_str.size()));
        }
        if (n > 0 && chunk[n - 1] == '\n') {
            process_line(line_str);
            line_str.clear();
        }
    }
    if (!line_str.empty()) process_line(line_str);

    out.erase(std::remove_if(out.begin(), out.end(), [](const ParsedChtEntry& e) {
        return e.code.empty();
    }), out.end());
    return out;
}

// Streaming .cht parser: reads arbitrarily large libretro .cht files (e.g. 591+ entries)
// with ~512 B transient RAM by emitting each cheatN_{desc,code} pair as soon as cheat index advances.
// Returns total raw cheat entries emitted (0 if file uses non-sequential layout, allowing fallback).
template <typename EmitFn>
size_t stream_cht_file(const std::string& path, EmitFn&& on_entry) {
    ScopedFile f(std::fopen(path.c_str(), "rb"));
    if (!f) return 0;

    long        cur_idx          = -1;
    std::string cur_desc;
    std::string cur_code;
    size_t      emitted          = 0;
    size_t      orphan_desc_cnt  = 0;
    size_t      with_desc_cnt    = 0;
    bool        non_sequential   = false;

    auto flush_cur = [&]() {
        if (cur_idx >= 0) {
            if (!cur_code.empty()) {
                if (!cur_desc.empty()) {
                    ++with_desc_cnt;
                } else if (orphan_desc_cnt >= 3u && with_desc_cnt == 0) {
                    // File separates all cheatN_desc lines from cheatN_code lines; abort so fallback handles it
                    non_sequential = true;
                    cur_desc.clear();
                    cur_code.clear();
                    return;
                }
                ++emitted;
                on_entry(static_cast<size_t>(cur_idx), cur_desc, cur_code);
            } else if (!cur_desc.empty()) {
                ++orphan_desc_cnt;
            }
        }
        cur_desc.clear();
        cur_code.clear();
    };

    std::string line_str;
    char chunk[256];
    auto process_line = [&](const std::string& ln) {
        if (non_sequential) return;
        const char* p = ln.c_str();
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#' || *p == '\r' || *p == '\n') return;
        if (std::strncmp(p, "cheat", 5) != 0 || !std::isdigit(static_cast<unsigned char>(p[5]))) return;

        char* end_idx = nullptr;
        unsigned long idx = std::strtoul(p + 5, &end_idx, 10);
        if (!end_idx) return;

        const bool is_desc = (std::strncmp(end_idx, "_desc", 5) == 0);
        const bool is_code = (std::strncmp(end_idx, "_code", 5) == 0);
        if (!is_desc && !is_code) return;

        const char* eq = std::strchr(end_idx, '=');
        if (!eq) return;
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
            const char* e = eq + std::strlen(eq);
            while (e > eq && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t')) --e;
            val.assign(eq, static_cast<size_t>(e - eq));
        }

        if (static_cast<long>(idx) != cur_idx) {
            flush_cur();
            if (non_sequential) return;
            cur_idx = static_cast<long>(idx);
        }
        if (is_desc) {
            val = unescape_html_entities(val);
            while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.pop_back();
            cur_desc = std::move(val);
        } else {
            cur_code = std::move(val);
        }
    };

    while (!non_sequential && std::fgets(chunk, sizeof(chunk), f.get())) {
        const size_t n = std::strlen(chunk);
        if (line_str.size() < 4096) {
            line_str.append(chunk, std::min<size_t>(n, 4096 - line_str.size()));
        }
        if (n > 0 && chunk[n - 1] == '\n') {
            process_line(line_str);
            line_str.clear();
        }
    }
    if (!non_sequential && !line_str.empty()) process_line(line_str);
    if (!non_sequential) flush_cur();
    return non_sequential ? 0 : emitted;
}

// --- ARMv4T instruction encoding helpers for GBA BIOS VBlank IRQ IWRAM stub ---
uint32_t ror32(uint32_t v, uint32_t r) {
    r &= 31u;
    return r ? ((v >> r) | (v << (32u - r))) : v;
}

bool encode_arm_imm12(uint32_t val, uint32_t& out_imm12) {
    for (uint32_t rot = 0; rot < 16u; ++rot) {
        uint32_t cand = ror32(val, (32u - rot * 2u) & 31u);
        if (cand <= 0xFFu) {
            out_imm12 = (rot << 8) | cand;
            return true;
        }
    }
    return false;
}

uint32_t arm_branch(uint32_t cond, uint32_t pc_addr, uint32_t target_addr) {
    int32_t diff = static_cast<int32_t>(target_addr) - static_cast<int32_t>(pc_addr + 8u);
    return (cond << 28) | 0x0A00'0000u | (static_cast<uint32_t>(diff >> 2) & 0x00FF'FFFFu);
}

uint32_t arm_str(uint32_t rd, uint32_t rn, uint32_t imm12) {
    return 0xE580'0000u | (rn << 16) | (rd << 12) | (imm12 & 0xFFFu);
}

uint32_t arm_strb(uint32_t rd, uint32_t rn, uint32_t imm12) {
    return 0xE5C0'0000u | (rn << 16) | (rd << 12) | (imm12 & 0xFFFu);
}

uint32_t arm_strh(uint32_t rd, uint32_t rn, uint32_t imm8) {
    return 0xE1C0'00B0u | (rn << 16) | (rd << 12) | ((imm8 & 0xF0u) << 4) | (imm8 & 0x0Fu);
}

uint32_t arm_ldrh(uint32_t rd, uint32_t rn, uint32_t imm8) {
    return 0xE1D0'00B0u | (rn << 16) | (rd << 12) | ((imm8 & 0xF0u) << 4) | (imm8 & 0x0Fu);
}

uint32_t emit_load_u16(std::vector<uint32_t>& code, uint32_t rd, uint16_t val, bool allow_mvn) {
    uint32_t imm12 = 0;
    if (encode_arm_imm12(val, imm12)) {
        code.push_back(0xE3A0'0000u | (rd << 12) | imm12); // MOV rd, #val
        return static_cast<uint32_t>(val);
    }
    const uint32_t inv16 = static_cast<uint32_t>(static_cast<uint16_t>(~val));
    if (allow_mvn && encode_arm_imm12(inv16, imm12)) {
        code.push_back(0xE3E0'0000u | (rd << 12) | imm12); // MVN rd, #(~val & 0xFFFF) -> 0xFFFF0000 | val
        return 0xFFFF'0000u | static_cast<uint32_t>(val);
    }
    code.push_back(0xE3A0'0000u | (rd << 12) | (val & 0xFFu));                          // MOV rd, #lo8
    code.push_back(0xE380'0C00u | (rd << 16) | (rd << 12) | ((val >> 8) & 0xFFu));      // ORR rd, rd, #hi8<<8
    return static_cast<uint32_t>(val);
}

void emit_load_u32(std::vector<uint32_t>& code, uint32_t rd, uint32_t val) {
    uint32_t imm12 = 0;
    if (encode_arm_imm12(val, imm12)) {
        code.push_back(0xE3A0'0000u | (rd << 12) | imm12); // MOV rd, #val
        return;
    }
    const uint32_t inv = ~val;
    if (encode_arm_imm12(inv, imm12)) {
        code.push_back(0xE3E0'0000u | (rd << 12) | imm12); // MVN rd, #~val
        return;
    }
    int nz_pos = 0, nz_inv = 0;
    for (int lane = 0; lane < 4; ++lane) {
        if (((val >> (lane * 8)) & 0xFFu) != 0) ++nz_pos;
        if (((inv >> (lane * 8)) & 0xFFu) != 0) ++nz_inv;
    }
    const bool use_inv = (nz_inv < nz_pos);
    const uint32_t src = use_inv ? inv : val;
    bool first = true;
    for (int lane = 0; lane < 4; ++lane) {
        const uint32_t b = (src >> (lane * 8)) & 0xFFu;
        if (b == 0) continue;
        const uint32_t rot = (lane == 0) ? 0u : static_cast<uint32_t>(16 - lane * 4);
        const uint32_t enc = (rot << 8) | b;
        if (first) {
            code.push_back((use_inv ? 0xE3E0'0000u : 0xE3A0'0000u) | (rd << 12) | enc); // MVN / MOV
            first = false;
        } else {
            code.push_back((use_inv ? 0xE3C0'0000u : 0xE380'0000u) | (rd << 16) | (rd << 12) | enc); // BIC / ORR
        }
    }
    if (first) {
        code.push_back((use_inv ? 0xE3E0'0000u : 0xE3A0'0000u) | (rd << 12));
    }
}

} // namespace

SystemType CheatEngine::infer_system(SystemType sys, const std::string& rom_path) {
    if (sys == SystemType::GB || sys == SystemType::GBC || sys == SystemType::GBA ||
        sys == SystemType::NES || sys == SystemType::SNES || sys == SystemType::MegaDrive) {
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
            if (ext == ".md"  || ext == ".gen") return SystemType::MegaDrive;
            if (ext == ".bin") {
                ScopedFile f(std::fopen(rom_path.c_str(), "rb"));
                if (f && std::fseek(f.get(), 0x100, SEEK_SET) == 0) {
                    char hdr[16]{};
                    if (std::fread(hdr, 1, sizeof(hdr), f.get()) == sizeof(hdr)) {
                        for (size_t i = 0; i + 4 <= sizeof(hdr); ++i) {
                            if (std::toupper(static_cast<unsigned char>(hdr[i + 0])) == 'S' &&
                                std::toupper(static_cast<unsigned char>(hdr[i + 1])) == 'E' &&
                                std::toupper(static_cast<unsigned char>(hdr[i + 2])) == 'G' &&
                                std::toupper(static_cast<unsigned char>(hdr[i + 3])) == 'A') {
                                return SystemType::MegaDrive;
                            }
                        }
                    }
                }
            }
        }
    }
    return SystemType::Unknown;
}

bool CheatEngine::is_system_supported(SystemType sys, const std::string& rom_path) {
    return short_sys_dir(infer_system(sys, rom_path)) != nullptr;
}

GbaBiosHookInfo CheatEngine::inspect_gba_bios(const std::string& bios_path) {
    GbaBiosHookInfo info{};
    if (bios_path.empty()) return info;
    ScopedFile f(std::fopen(bios_path.c_str(), "rb"));
    if (!f) return info;

    // Stream the 16 KiB BIOS through a small stack buffer: only word 6 (IRQ vector) and the index of the last
    // non-zero word are needed, so there is no reason to demand a contiguous 16 KiB heap block at launch time.
    constexpr size_t kWords      = 4096;
    constexpr size_t kChunkWords = 64;
    uint32_t chunk[kChunkWords];
    uint32_t vec6_w   = 0;
    uint32_t last_nz_w = 0; // 1 + index of the last non-zero word (0 if the BIOS is all zeros)
    for (size_t base = 0; base < kWords; base += kChunkWords) {
        if (std::fread(chunk, 4, kChunkWords, f.get()) != kChunkWords) return info;
        if (base == 0) vec6_w = chunk[6];
        for (size_t i = 0; i < kChunkWords; ++i) {
            if (chunk[i] != 0u) last_nz_w = static_cast<uint32_t>(base + i + 1u);
        }
    }

    const uint32_t vec6 = vec6_w; // Offset 0x0018 (ARM IRQ vector)
    if ((vec6 & 0xFF00'0000u) != 0xEA00'0000u) return info;

    int32_t off24 = static_cast<int32_t>(vec6 & 0x00FF'FFFFu);
    if (off24 & 0x0080'0000) off24 |= static_cast<int32_t>(0xFF00'0000u);
    const uint32_t target = static_cast<uint32_t>(0x18 + 8 + off24 * 4);
    if (target >= 0x3E00u || (target & 3u) != 0u) return info;

    // Scan backwards from 0x4000 for trailing all-zero padding words (leave 1 guard word)
    const uint32_t last_nz = last_nz_w;
    const uint32_t cave_word_idx = last_nz + 1u; // 4-byte guard after last used word
    if (cave_word_idx + 20u > 4096u) return info; // Need at least 20 words (80 bytes)

    info.available       = true;
    info.orig_vec6       = vec6;
    info.orig_irq_target = target;
    info.cave_start      = cave_word_idx * 4u;
    info.cave_words      = 4096u - cave_word_idx;
    return info;
}

namespace {

// Exact SM83 instruction byte length table (0 = illegal or unsafe to relocate inside a 3-byte vector prefix)
uint8_t sm83_reloc_insn_len(uint8_t op) {
    // Illegal opcodes, STOP (0x10), HALT (0x76), and RST (xx111 -> may consume inline return-address bytes)
    if (op == 0x10u || op == 0x76u || (op >= 0xC7u && (op & 0x07u) == 0x07u)) return 0;
    switch (op) {
        case 0xD3u: case 0xDBu: case 0xDDu: case 0xE3u: case 0xE4u:
        case 0xEBu: case 0xECu: case 0xEDu: case 0xF4u: case 0xFCu: case 0xFDu:
            return 0;
        // 3-byte instructions
        case 0x01u: case 0x08u: case 0x11u: case 0x21u: case 0x31u:
        case 0xC2u: case 0xC3u: case 0xC4u: case 0xCAu: case 0xCCu: case 0xCDu:
        case 0xD2u: case 0xD4u: case 0xDAu: case 0xDCu: case 0xEAu: case 0xFAu:
            return 3;
        // 2-byte instructions (including 0xCB prefix and PC-relative JR / JR cc)
        case 0x06u: case 0x0Eu: case 0x16u: case 0x18u: case 0x1Eu: case 0x20u:
        case 0x26u: case 0x28u: case 0x2Eu: case 0x30u: case 0x36u: case 0x38u: case 0x3Eu:
        case 0xC6u: case 0xCBu: case 0xCEu: case 0xD6u: case 0xDEu:
        case 0xE0u: case 0xE6u: case 0xE8u: case 0xEEu: case 0xF0u: case 0xF6u: case 0xF8u: case 0xFEu:
            return 2;
        default:
            return 1;
    }
}

bool is_sm83_vec_pad(uint8_t b) {
    return b == 0x00u || b == 0xFFu || b == 0xC9u || b == 0xD9u || b == 0x76u;
}

bool sm83_can_jr(uint16_t from_pc, uint16_t target) {
    const int delta = static_cast<int>(target) - static_cast<int>(from_pc + 2u);
    return delta >= -128 && delta <= 127;
}

uint8_t sm83_bridge_len(uint16_t from_pc, uint16_t target) {
    return sm83_can_jr(from_pc, target) ? 2u : 3u;
}

struct Sm83Insn {
    uint8_t bytes[12]{};
    uint8_t len{0};
};

struct Sm83PackedChunk {
    uint16_t             start{0};
    std::vector<uint8_t> bytes;
};

bool append_sm83_epilogue_insns(const uint8_t* epi, uint8_t epi_len, std::vector<Sm83Insn>& out) {
    uint8_t p = 0;
    while (p < epi_len) {
        const uint8_t l = sm83_reloc_insn_len(epi[p]);
        if (l == 0 || static_cast<uint8_t>(p + l) > epi_len) return false;
        Sm83Insn ins{};
        ins.len = l;
        for (uint8_t k = 0; k < l; ++k) ins.bytes[k] = epi[p + k];
        out.push_back(ins);
        p = static_cast<uint8_t>(p + l);
    }
    return !out.empty();
}

// Pack atomic SM83 instructions across 1 or more non-overlapping cave chunks using exact DP
// (or an O(n) zero-heap greedy fallback when C*n is very large), minimizing bridge jumps
// (2-byte JR rel8 or 3-byte JP abs16 when > 127B apart).
bool pack_sm83_insns_into_chunks(const std::vector<Sm83Insn>& insns,
                                 const GbCaveChunk* chunks,
                                 uint8_t chunk_count,
                                 uint16_t vec_addr,
                                 uint8_t vec_patch_len,
                                 std::vector<Sm83PackedChunk>& out_packed,
                                 uint16_t& out_entry) {
    out_packed.clear();
    out_entry = 0;
    if (insns.empty() || !chunks || chunk_count == 0) return false;

    const size_t n = insns.size();
    std::vector<size_t> rem(n + 1, 0);
    for (size_t i = n; i-- > 0; ) {
        rem[i] = rem[i + 1] + insns[i].len;
    }

    // Fast path: if any single reachable chunk holds the entire stub, use the first (largest) one directly
    size_t total_cap = 0;
    for (size_t ci = 0; ci < chunk_count; ++ci) {
        total_cap += chunks[ci].size;
        if (rem[0] <= chunks[ci].size &&
            (vec_patch_len != 2u || sm83_can_jr(vec_addr, chunks[ci].start))) {
            Sm83PackedChunk pc{};
            pc.start = chunks[ci].start;
            pc.bytes.reserve(rem[0]);
            for (const auto& ins : insns) {
                for (uint8_t k = 0; k < ins.len; ++k) pc.bytes.push_back(ins.bytes[k]);
            }
            out_entry = pc.start;
            out_packed.push_back(std::move(pc));
            return true;
        }
    }
    if (chunk_count == 1u || rem[0] > total_cap) return false;

    const size_t C = chunk_count;
    const size_t states = C * n;

    // Zero-heap O(n) greedy sequential packer when DP table would exceed ~48 KiB
    if (states > 8192u) {
        size_t start_ci = C;
        for (size_t ci = 0; ci < C; ++ci) {
            if (vec_patch_len == 2u && !sm83_can_jr(vec_addr, chunks[ci].start)) continue;
            if (chunks[ci].size >= insns[0].len + 2u) {
                start_ci = ci;
                break;
            }
        }
        if (start_ci >= C) return false;

        std::vector<Sm83PackedChunk> greedy;
        size_t ci = start_ci;
        size_t ii = 0;
        while (ii < n && ci < C) {
            const uint16_t c_start = chunks[ci].start;
            const uint16_t c_size  = chunks[ci].size;
            if (rem[ii] <= c_size) {
                Sm83PackedChunk cur{};
                cur.start = c_start;
                cur.bytes.reserve(rem[ii]);
                for (size_t p = ii; p < n; ++p) {
                    for (uint8_t k = 0; k < insns[p].len; ++k) cur.bytes.push_back(insns[p].bytes[k]);
                }
                greedy.push_back(std::move(cur));
                ii = n;
                break;
            }
            // Find next usable chunk ci_next > ci that can hold at least 1 instruction (+ bridge if needed)
            size_t next_ci = ci + 1;
            size_t best_k  = ii;
            size_t sum     = 0;
            // First try jumping to the next chunk with non-trivial space
            while (next_ci < C) {
                size_t s = 0;
                size_t k = ii;
                while (k < n) {
                    const size_t ns = s + insns[k].len;
                    const uint8_t bl = sm83_bridge_len(static_cast<uint16_t>(c_start + ns), chunks[next_ci].start);
                    if (ns + bl > c_size) break;
                    s = ns;
                    ++k;
                }
                if (k > ii && k < n && chunks[next_ci].size >= insns[k].len) {
                    best_k = k;
                    sum    = s;
                    break;
                }
                ++next_ci;
            }
            if (next_ci >= C || best_k <= ii) return false;

            Sm83PackedChunk cur{};
            cur.start = c_start;
            cur.bytes.reserve(sum + 3u);
            for (size_t p = ii; p < best_k; ++p) {
                for (uint8_t k = 0; k < insns[p].len; ++k) cur.bytes.push_back(insns[p].bytes[k]);
            }
            const uint16_t jmp_pc = static_cast<uint16_t>(c_start + cur.bytes.size());
            const uint16_t dst    = chunks[next_ci].start;
            if (sm83_can_jr(jmp_pc, dst)) {
                const int8_t disp = static_cast<int8_t>(static_cast<int>(dst) - static_cast<int>(jmp_pc + 2u));
                cur.bytes.push_back(0x18u);
                cur.bytes.push_back(static_cast<uint8_t>(disp));
            } else {
                cur.bytes.push_back(0xC3u);
                cur.bytes.push_back(static_cast<uint8_t>(dst & 0xFFu));
                cur.bytes.push_back(static_cast<uint8_t>((dst >> 8) & 0xFFu));
            }
            greedy.push_back(std::move(cur));
            ii = best_k;
            ci = next_ci;
        }
        if (ii == n && !greedy.empty()) {
            out_entry  = greedy[0].start;
            out_packed = std::move(greedy);
            return true;
        }
        return false;
    }

    constexpr uint8_t  kInfC = 0xFFu;
    constexpr uint16_t kInfB = 0xFFFFu;

    std::vector<uint8_t>  dp_c(states, kInfC);
    std::vector<uint16_t> dp_b(states, kInfB);
    std::vector<uint16_t> ch_kend(states, 0);
    std::vector<uint8_t>  ch_next(states, static_cast<uint8_t>(C));

    auto idx = [n](size_t ci, size_t ii) { return ci * n + ii; };

    for (size_t ci = C; ci-- > 0; ) {
        const uint16_t c_start = chunks[ci].start;
        const uint16_t c_size  = chunks[ci].size;

        for (size_t ii = n; ii-- > 0; ) {
            const size_t cell = idx(ci, ii);

            // Option 1: All remaining instructions fit directly inside chunks[ci] (1 chunk, optimal)
            if (rem[ii] <= c_size) {
                dp_c[cell]    = 1u;
                dp_b[cell]    = static_cast<uint16_t>(rem[ii]);
                ch_kend[cell] = static_cast<uint16_t>(n);
                ch_next[cell] = static_cast<uint8_t>(C);
                continue;
            }

            // Option 2: Place insns[ii..k-1] in chunks[ci], then jump to some later chunk nj > ci
            uint8_t  best_c    = kInfC;
            uint16_t best_b    = kInfB;
            uint16_t best_kend = 0;
            uint8_t  best_next = static_cast<uint8_t>(C);

            size_t sum = 0;
            for (size_t k = ii + 1; k < n; ++k) {
                sum += insns[k - 1].len;
                if (sum + 2u > c_size) break; // Not even a 2-byte JR fits anymore
                const uint16_t jmp_pc = static_cast<uint16_t>(c_start + sum);

                for (size_t nj = ci + 1; nj < C; ++nj) {
                    const size_t ncell = idx(nj, k);
                    if (dp_c[ncell] == kInfC) continue;
                    const uint8_t bl = sm83_bridge_len(jmp_pc, chunks[nj].start);
                    if (sum + bl > c_size) continue;

                    const uint8_t  cand_c = static_cast<uint8_t>(1u + dp_c[ncell]);
                    const uint16_t cand_b = static_cast<uint16_t>(sum + bl + dp_b[ncell]);
                    if (cand_c < best_c || (cand_c == best_c && cand_b < best_b)) {
                        best_c    = cand_c;
                        best_b    = cand_b;
                        best_kend = static_cast<uint16_t>(k);
                        best_next = static_cast<uint8_t>(nj);
                    }
                }
            }

            dp_c[cell]    = best_c;
            dp_b[cell]    = best_b;
            ch_kend[cell] = best_kend;
            ch_next[cell] = best_next;
        }
    }

    // Pick best entry chunk reachable from vec_addr with vec_patch_len
    int      best_start = -1;
    uint8_t  best_c     = kInfC;
    uint16_t best_b     = kInfB;
    for (size_t ci = 0; ci < C; ++ci) {
        if (vec_patch_len == 2u && !sm83_can_jr(vec_addr, chunks[ci].start)) continue;
        const size_t cell = idx(ci, 0);
        if (dp_c[cell] == kInfC) continue;
        if (dp_c[cell] < best_c || (dp_c[cell] == best_c && dp_b[cell] < best_b)) {
            best_c     = dp_c[cell];
            best_b     = dp_b[cell];
            best_start = static_cast<int>(ci);
        }
    }
    if (best_start < 0) return false;

    out_entry = chunks[best_start].start;
    size_t ci = static_cast<size_t>(best_start);
    size_t ii = 0;
    while (ii < n) {
        const size_t   cell = idx(ci, ii);
        const size_t   kend = ch_kend[cell];
        const size_t   next = ch_next[cell];
        if (kend <= ii || kend > n) return false;

        Sm83PackedChunk cur{};
        cur.start = chunks[ci].start;
        cur.bytes.reserve(chunks[ci].size);
        for (size_t p = ii; p < kend; ++p) {
            for (uint8_t k = 0; k < insns[p].len; ++k) cur.bytes.push_back(insns[p].bytes[k]);
        }

        if (kend < n) {
            if (next >= C || next <= ci) return false;
            const uint16_t jmp_pc = static_cast<uint16_t>(cur.start + cur.bytes.size());
            const uint16_t dst    = chunks[next].start;
            if (sm83_can_jr(jmp_pc, dst)) {
                const int8_t disp = static_cast<int8_t>(static_cast<int>(dst) - static_cast<int>(jmp_pc + 2u));
                cur.bytes.push_back(0x18u);
                cur.bytes.push_back(static_cast<uint8_t>(disp));
            } else {
                cur.bytes.push_back(0xC3u);
                cur.bytes.push_back(static_cast<uint8_t>(dst & 0xFFu));
                cur.bytes.push_back(static_cast<uint8_t>((dst >> 8) & 0xFFu));
            }
        }

        if (cur.bytes.size() > chunks[ci].size) return false;
        out_packed.push_back(std::move(cur));
        ii = kend;
        ci = next;
    }

    return !out_packed.empty();
}

// Analyze an SM83 interrupt vector slot (vec..vec+7) and build a position-independent epilogue
// that executes the exact original handler after our cheat stub runs PUSH AF / <writes> / POP AF.
// Sets out_patch_len = 3 (JP abs16) normally, or 2 (JR rel8) if vec+2 holds non-pad code.
bool build_sm83_vector_epilogue(const uint8_t* rom, size_t rom_len, uint16_t vec,
                                uint8_t out_epilogue[16], uint8_t& out_len,
                                uint8_t& out_patch_len, bool& out_is_trivial) {
    out_len        = 0;
    out_patch_len  = 3;
    out_is_trivial = false;
    if (!rom || static_cast<size_t>(vec) + 8u > rom_len) return false;

    const uint8_t op0 = rom[vec];
    // Blank / unimplemented interrupt vector (only blank when all 3 bytes are uniform 0x00 or 0xFF)
    if ((op0 == 0x00u && rom[vec + 1u] == 0x00u && rom[vec + 2u] == 0x00u) ||
        (op0 == 0xFFu && rom[vec + 1u] == 0xFFu && rom[vec + 2u] == 0xFFu)) {
        return false;
    }

    // Bare RETI (0xD9) or RET (0xC9) — e.g., HALT-wakeup VBlank handler
    if (op0 == 0xD9u || op0 == 0xC9u) {
        if (!is_sm83_vec_pad(rom[vec + 1u])) return false;
        out_epilogue[0] = op0;
        out_len         = 1;
        out_patch_len   = is_sm83_vec_pad(rom[vec + 2u]) ? 3u : 2u;
        out_is_trivial  = true;
        return true;
    }

    // Standard JP nn (0xC3 lo hi)
    if (op0 == 0xC3u) {
        const uint16_t target = static_cast<uint16_t>(rom[vec + 1u] | (static_cast<uint16_t>(rom[vec + 2u]) << 8));
        if (target >= vec && target < vec + 3u) return false;
        out_epilogue[0] = 0xC3u;
        out_epilogue[1] = rom[vec + 1u];
        out_epilogue[2] = rom[vec + 2u];
        out_len         = 3;
        out_patch_len   = 3;
        return true;
    }

    // General inline handler (including JR, PUSH AF; JP, CALL; RETI, RST; RETI, NOP; JP, LDH ...; RETI, etc.)
    uint16_t pc        = vec;
    uint8_t  out       = 0;
    bool     terminated = false;

    while (pc < vec + 3u) {
        const uint8_t op = rom[pc];

        // Relocate safe RST 00..30 when immediately followed by RETI/RET (cannot be an inline-table RST)
        if (op >= 0xC7u && op <= 0xF7u && (op & 0x07u) == 0x07u &&
            pc + 1u < vec + 8u && (rom[pc + 1u] == 0xD9u || rom[pc + 1u] == 0xC9u)) {
            if (out + 4u > 16u) return false;
            out_epilogue[out++] = 0xCDu; // CALL 0x00xx
            out_epilogue[out++] = static_cast<uint8_t>(op & 0x38u);
            out_epilogue[out++] = 0x00u;
            out_epilogue[out++] = rom[pc + 1u];
            pc = static_cast<uint16_t>(pc + 2u);
            if (pc == vec + 2u && !is_sm83_vec_pad(rom[vec + 2u])) {
                out_patch_len = 2u;
            }
            terminated = true;
            break;
        }

        const uint8_t len = sm83_reloc_insn_len(op);
        if (len == 0 || static_cast<uint16_t>(pc + len) > static_cast<uint16_t>(vec + 8u)) return false;

        if (op == 0x18u) {
            // Unconditional JR e8 -> JP abs16
            const uint16_t target = static_cast<uint16_t>((pc + 2u) + static_cast<int8_t>(rom[pc + 1u]));
            if (target >= vec && target < vec + 3u) return false;
            if (pc + 2u < vec + 3u && !is_sm83_vec_pad(rom[pc + 2u])) {
                if (pc == vec) {
                    out_patch_len = 2u; // Use 2-byte JR hook so rom[vec+2] is untouched
                } else {
                    return false;
                }
            }
            if (out + 3u > 16u) return false;
            out_epilogue[out++] = 0xC3u;
            out_epilogue[out++] = static_cast<uint8_t>(target & 0xFFu);
            out_epilogue[out++] = static_cast<uint8_t>((target >> 8) & 0xFFu);
            terminated = true;
            break;
        }
        if (op == 0x20u || op == 0x28u || op == 0x30u || op == 0x38u) {
            // Conditional JR cc, e8 -> JP cc, abs16
            const uint16_t target = static_cast<uint16_t>((pc + 2u) + static_cast<int8_t>(rom[pc + 1u]));
            if (target >= vec && target < vec + 3u) return false;
            if (out + 3u > 16u) return false;
            const uint8_t jp_cc = (op == 0x20u) ? 0xC2u : (op == 0x28u) ? 0xCAu : (op == 0x30u) ? 0xD2u : 0xDAu;
            out_epilogue[out++] = jp_cc;
            out_epilogue[out++] = static_cast<uint8_t>(target & 0xFFu);
            out_epilogue[out++] = static_cast<uint8_t>((target >> 8) & 0xFFu);
            pc = static_cast<uint16_t>(pc + 2u);
            continue;
        }

        if (out + len > 16u) return false;
        for (uint8_t k = 0; k < len; ++k) {
            out_epilogue[out++] = rom[pc + k];
        }
        pc = static_cast<uint16_t>(pc + len);

        if (op == 0xC3u || op == 0xD9u || op == 0xC9u || op == 0xE9u) {
            bool all_pad = true;
            for (uint16_t k = pc; k < vec + 3u; ++k) {
                if (!is_sm83_vec_pad(rom[k])) { all_pad = false; break; }
            }
            if (!all_pad) {
                if (pc == vec + 2u) {
                    out_patch_len = 2u; // Use 2-byte JR hook so rom[vec+2] is untouched
                } else {
                    return false;
                }
            }
            terminated = true;
            break;
        }
    }

    // Compact optimization: if the very next byte after our relocated prefix is RETI/RET (e.g. CALL xxxx; RETI),
    // fold it directly into the epilogue to save 2 bytes and avoid returning through the vector slot.
    if (!terminated && pc < static_cast<uint16_t>(vec + 8u) &&
        (rom[pc] == 0xD9u || rom[pc] == 0xC9u) && out + 1u <= 16u) {
        out_epilogue[out++] = rom[pc];
        terminated = true;
    }

    if (!terminated) {
        if (out + 3u > 16u) return false;
        out_epilogue[out++] = 0xC3u;
        out_epilogue[out++] = static_cast<uint8_t>(pc & 0xFFu);
        out_epilogue[out++] = static_cast<uint8_t>((pc >> 8) & 0xFFu);
    }

    out_len = out;
    return out > 0;
}

// Pick the best active GB/GBC interrupt vector:
//   1) Non-trivial VBlank (0x0040)
//   2) Non-trivial Timer (0x0050) if VBlank is bare RETI/blank
//   3) Bare RETI/RET VBlank (0x0040) (HALT-wakeup games)
//   4) Non-trivial STAT (0x0048) fallback if VBlank & Timer are both blank/unhookable
bool select_gb_hook_vector(const uint8_t* rom, size_t rom_len,
                           uint16_t& out_vec, uint8_t out_epilogue[16], uint8_t& out_len,
                           uint8_t* out_patch_len = nullptr) {
    uint8_t epi[16]{};
    uint8_t len       = 0;
    uint8_t patch_len = 3;
    bool    trivial   = false;

    bool    has_vb_trivial = false;
    uint8_t vb_epi[16]{};
    uint8_t vb_len       = 0;
    uint8_t vb_patch_len = 3;

    if (build_sm83_vector_epilogue(rom, rom_len, 0x0040u, epi, len, patch_len, trivial)) {
        if (!trivial) {
            out_vec = 0x0040u;
            std::memcpy(out_epilogue, epi, len);
            out_len = len;
            if (out_patch_len) *out_patch_len = patch_len;
            return true;
        }
        has_vb_trivial = true;
        std::memcpy(vb_epi, epi, len);
        vb_len       = len;
        vb_patch_len = patch_len;
    }
    if (build_sm83_vector_epilogue(rom, rom_len, 0x0050u, epi, len, patch_len, trivial) && !trivial) {
        out_vec = 0x0050u;
        std::memcpy(out_epilogue, epi, len);
        out_len = len;
        if (out_patch_len) *out_patch_len = patch_len;
        return true;
    }
    if (has_vb_trivial) {
        out_vec = 0x0040u;
        std::memcpy(out_epilogue, vb_epi, vb_len);
        out_len = vb_len;
        if (out_patch_len) *out_patch_len = vb_patch_len;
        return true;
    }
    if (build_sm83_vector_epilogue(rom, rom_len, 0x0048u, epi, len, patch_len, trivial) && !trivial) {
        out_vec = 0x0048u;
        std::memcpy(out_epilogue, epi, len);
        out_len = len;
        if (out_patch_len) *out_patch_len = patch_len;
        return true;
    }
    return false;
}

// Harvest dead RST/IRQ vector tails (0x0000..0x0067) and low-page padding gaps (0x0068..0x00FF)
// from a GB/GBC ROM's Bank 0 page 0 for multi-chunk SDRAM VBlank cheat hooks.
void scan_gb_low_page_caves(const uint8_t rom0_low[0x100],
                            uint16_t vec_addr,
                            uint8_t vec_patch_len,
                            std::vector<GbCaveChunk>& out_chunks) {
    out_chunks.clear();
    if (!rom0_low) return;

    // Record any explicit jump/call targets inside 0x0000..0x00FF so we never overwrite a live target
    bool targeted[256]{};
    for (uint16_t s = 0x0000u; s <= 0x0060u; s += 8u) {
        uint16_t p = s;
        while (p < s + 8u) {
            const uint8_t op = rom0_low[p];
            const uint8_t l  = sm83_reloc_insn_len(op);
            if (l == 0 || p + l > s + 8u) break;
            if (op == 0x18u || op == 0x20u || op == 0x28u || op == 0x30u || op == 0x38u) {
                const uint16_t tgt = static_cast<uint16_t>((p + 2u) + static_cast<int8_t>(rom0_low[p + 1u]));
                if (tgt < 0x0100u) targeted[tgt] = true;
            } else if (op == 0xC3u || op == 0xC2u || op == 0xCAu || op == 0xD2u || op == 0xDAu ||
                       op == 0xCDu || op == 0xC4u || op == 0xCCu || op == 0xD4u || op == 0xDCu) {
                const uint16_t tgt = static_cast<uint16_t>(
                    rom0_low[p + 1u] | (static_cast<uint16_t>(rom0_low[p + 2u]) << 8));
                if (tgt < 0x0100u) targeted[tgt] = true;
            }
            p = static_cast<uint16_t>(p + l);
            if (op == 0xC3u || op == 0x18u || op == 0xC9u || op == 0xD9u || op == 0xE9u) break;
        }
    }

    auto is_uniform_pad = [&](uint16_t a, uint16_t b, uint8_t& out_fill, bool strict_zero_ff = false) -> bool {
        if (b <= a) return false;
        const uint8_t f = rom0_low[a];
        const bool ok_f = strict_zero_ff ? (f == 0x00u || f == 0xFFu) : is_sm83_vec_pad(f);
        if (!ok_f) return false;
        for (uint16_t k = a; k < b; ++k) {
            if (rom0_low[k] != f || targeted[k]) return false;
        }
        out_fill = f;
        return true;
    };

    std::vector<GbCaveChunk> raw_chunks;

    // 1) Scan all 13 hardware 8-byte vector slots (RST 00..38 + IRQ 40..60)
    uint16_t merged_0060_end = 0x0068u;
    for (uint16_t s = 0x0000u; s <= 0x0060u; s += 8u) {
        uint8_t fill = 0;
        if (s != vec_addr && is_uniform_pad(s, static_cast<uint16_t>(s + 8u), fill, /*strict_zero_ff=*/true)) {
            bool safe_all8 = true;
            if (fill == 0x00u && s < 0x0040u) {
                uint8_t nf = 0;
                const bool next_is_blank = (s + 8u == 0x0040u) ||
                                           is_uniform_pad(static_cast<uint16_t>(s + 8u),
                                                          static_cast<uint16_t>(s + 16u), nf, true);
                if (!next_is_blank) safe_all8 = false;
            }
            if (safe_all8) {
                uint16_t hi = static_cast<uint16_t>(s + 8u);
                if (s == 0x0060u && rom0_low[0x0068u] == fill) {
                    uint16_t j = 0x0068u;
                    while (j < 0x0100u && rom0_low[j] == fill && !targeted[j]) ++j;
                    hi = (j == 0x0100u) ? 0x0100u : static_cast<uint16_t>((j >= 0x006Au) ? (j - 2u) : 0x0068u);
                    merged_0060_end = j;
                }
                raw_chunks.push_back({s, static_cast<uint16_t>(hi - s), fill});
                continue;
            }
        }

        uint16_t p = s;
        uint16_t term_end = 0;
        while (p < s + 5u) {
            const uint8_t op = rom0_low[p];
            if (op >= 0xC7u && op <= 0xF7u && (op & 0x07u) == 0x07u &&
                p + 1u < s + 8u && (rom0_low[p + 1u] == 0xD9u || rom0_low[p + 1u] == 0xC9u)) {
                term_end = static_cast<uint16_t>(p + 2u);
                break;
            }
            const uint8_t l = sm83_reloc_insn_len(op);
            if (l == 0 || p + l > s + 5u) break;
            p = static_cast<uint16_t>(p + l);
            if (op == 0xC3u || op == 0x18u || op == 0xC9u || op == 0xD9u || op == 0xE9u) {
                term_end = p;
                break;
            }
        }
        if (term_end == 0) continue;
        if (s == vec_addr && term_end < static_cast<uint16_t>(vec_addr + vec_patch_len)) {
            term_end = static_cast<uint16_t>(vec_addr + vec_patch_len);
        }

        uint16_t tail_lo = term_end;
        const uint16_t slot_end = static_cast<uint16_t>(s + 8u);
        bool tail_ok = false;

        if (tail_lo + 4u <= slot_end && is_uniform_pad(tail_lo, slot_end, fill, false)) {
            tail_ok = true;
        } else if (tail_lo + 3u == slot_end && is_uniform_pad(tail_lo, slot_end, fill, true)) {
            tail_ok = true;
        } else if (tail_lo + 4u < slot_end) {
            const uint8_t end_f = rom0_low[slot_end - 1u];
            if (end_f == 0x00u || end_f == 0xFFu) {
                uint16_t k = slot_end;
                while (k > tail_lo && rom0_low[k - 1u] == end_f && !targeted[k - 1u]) --k;
                if (static_cast<uint16_t>(slot_end - k) >= 4u) {
                    tail_lo = k;
                    fill    = end_f;
                    tail_ok = true;
                }
            }
        }

        if (tail_ok) {
            uint16_t hi = slot_end;
            if (s == 0x0060u && rom0_low[0x0068u] == fill) {
                uint16_t j = 0x0068u;
                while (j < 0x0100u && rom0_low[j] == fill && !targeted[j]) ++j;
                hi = (j == 0x0100u) ? 0x0100u : static_cast<uint16_t>((j >= 0x006Au) ? (j - 2u) : 0x0068u);
                merged_0060_end = j;
            }
            raw_chunks.push_back({tail_lo, static_cast<uint16_t>(hi - tail_lo), fill});
        }
    }

    // 2) Scan 0x0068..0x00FF for uniform padding gaps (>= 4B usable)
    uint16_t i = merged_0060_end;
    while (i < 0x0100u) {
        const uint8_t v = rom0_low[i];
        if (!is_sm83_vec_pad(v)) { ++i; continue; }
        uint16_t j = i;
        while (j < 0x0100u && rom0_low[j] == v && !targeted[j]) ++j;
        const uint16_t raw_len = static_cast<uint16_t>(j - i);
        const uint16_t min_raw = (v == 0x00u || v == 0xFFu) ? 6u : 12u;
        if (raw_len >= min_raw) {
            uint16_t lo = (i > merged_0060_end || (merged_0060_end > 0u && rom0_low[merged_0060_end - 1u] != v))
                              ? static_cast<uint16_t>(i + 2u)
                              : i;
            uint16_t hi = (j == 0x0100u) ? j : static_cast<uint16_t>((j >= 2u) ? (j - 2u) : 0u);
            if (hi > lo && static_cast<uint16_t>(hi - lo) >= 4u) {
                raw_chunks.push_back({lo, static_cast<uint16_t>(hi - lo), v});
            }
        }
        i = (j > i) ? j : static_cast<uint16_t>(i + 1u);
    }

    // 3) Sort ascending by SM83 address (enables 2-byte JR bridges) and coalesce adjacent chunks
    std::sort(raw_chunks.begin(), raw_chunks.end(),
              [](const GbCaveChunk& a, const GbCaveChunk& b) { return a.start < b.start; });
    for (const auto& c : raw_chunks) {
        if (!out_chunks.empty() && c.start <= static_cast<uint16_t>(out_chunks.back().start + out_chunks.back().size)) {
            const uint16_t end_a = static_cast<uint16_t>(out_chunks.back().start + out_chunks.back().size);
            const uint16_t end_b = static_cast<uint16_t>(c.start + c.size);
            if (end_b > end_a) {
                out_chunks.back().size = static_cast<uint16_t>(end_b - out_chunks.back().start);
            }
        } else {
            out_chunks.push_back(c);
        }
    }
}

} // namespace

std::string CheatEngine::canonical_cheat_path(SystemType sys, const std::string& rom_path) {
    const SystemType eff = infer_system(sys, rom_path);
    const char* sdir = short_sys_dir(eff);
    if (!sdir || rom_path.empty()) return {};
    return std::string("/sdcard/cheats/") + sdir + "/" + rom_stem_from_path(rom_path) + ".cht";
}

static std::string physical_cart_legacy_cheat_path(const PhysicalCartInfo& cart) {
    const char* sdir = short_sys_dir(cart.sys);
    if (!sdir) return {};
    std::string key;
    const std::string& src = !cart.code.empty() ? cart.code : cart.title;
    key.reserve(src.size());
    for (char c : src) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc)) {
            key.push_back(static_cast<char>(std::toupper(uc)));
        } else if (c == ' ' || c == '-' || c == '_') {
            key.push_back('_');
        }
    }
    if (key.empty()) return {};
    return std::string("/sdcard/cheats/") + sdir + "/_cart_" + key + "_v" + std::to_string(cart.rev) + ".cht";
}

std::string CheatEngine::physical_cart_cheat_path(const PhysicalCartInfo& cart) {
    const char* sdir = short_sys_dir(cart.sys);
    if (!sdir || !cart.valid()) return {};
    if (cart.has_crc32) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "/sdcard/cheats/%s/_cart_%08lX.cht",
                      sdir, static_cast<unsigned long>(cart.crc32));
        return buf;
    }
    return physical_cart_legacy_cheat_path(cart);
}

std::string CheatEngine::resolve_physical_cart_cheat_path(const PhysicalCartInfo& cart) {
    const std::string primary = physical_cart_cheat_path(cart);
    if (!primary.empty() && file_exists_reg(primary)) return primary;
    if (cart.has_crc32) {
        // Also check fallback trimmed CRC path or legacy header-code path (from beta-5/6)
        if (cart.has_crc32_fallback) {
            const char* sdir = short_sys_dir(cart.sys);
            if (sdir) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "/sdcard/cheats/%s/_cart_%08lX.cht",
                              sdir, static_cast<unsigned long>(cart.crc32_fallback));
                if (file_exists_reg(buf)) return buf;
            }
        }
        const std::string legacy = physical_cart_legacy_cheat_path(cart);
        if (!legacy.empty() && file_exists_reg(legacy)) return legacy;
    }
    return {};
}

bool CheatEngine::delete_physical_cart_cheat_file(const PhysicalCartInfo& cart) {
    bool removed = false;
    const std::string primary = physical_cart_cheat_path(cart);
    if (!primary.empty()) {
        invalidate_cheat_cache_paths(primary);
        if (file_exists_reg(primary) && std::remove(primary.c_str()) == 0) removed = true;
    }
    if (cart.has_crc32 && cart.has_crc32_fallback) {
        const char* sdir = short_sys_dir(cart.sys);
        if (sdir) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "/sdcard/cheats/%s/_cart_%08lX.cht",
                          sdir, static_cast<unsigned long>(cart.crc32_fallback));
            invalidate_cheat_cache_paths(buf);
            if (file_exists_reg(buf) && std::remove(buf) == 0) removed = true;
        }
    }
    const std::string legacy = physical_cart_legacy_cheat_path(cart);
    if (!legacy.empty() && legacy != primary) {
        invalidate_cheat_cache_paths(legacy);
        if (file_exists_reg(legacy) && std::remove(legacy.c_str()) == 0) removed = true;
    }
    return removed;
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

bool CheatEngine::catalog_cache_cold(SystemType sys, const std::string& rom_path,
                                     const std::string& explicit_cht_path) {
    std::string cht = explicit_cht_path;
    if (cht.empty()) cht = resolve_cheat_file(infer_system(sys, rom_path), rom_path);
    if (cht.empty()) return false; // no cheat file -> nothing to build
    struct stat cst{};
    if (stat(cht.c_str(), &cst) != 0 || cst.st_size <= 0) return false;
    std::string idx, dat;
    cheat_cache_paths(cht, idx, dat);
    struct stat ist{};
    if (idx.empty() || stat(idx.c_str(), &ist) != 0 || stat(dat.c_str(), &ist) != 0) return true;
    ScopedFile f(std::fopen(idx.c_str(), "rb"));
    CheatCacheHeader hdr{};
    if (!f || std::fread(&hdr, sizeof(hdr), 1, f.get()) != 1) return true;
    return !(hdr.magic == kCheatCacheMagic && hdr.version == kCheatCacheVer &&
             hdr.record_size == sizeof(CheatCatalogRecord) &&
             hdr.cht_size == static_cast<uint32_t>(cst.st_size) &&
             hdr.cht_mtime == static_cast<int64_t>(cst.st_mtime));
}

bool CheatEngine::delete_cheat_file(SystemType sys, const std::string& rom_path) {
    bool removed = false;
    const std::string primary = canonical_cheat_path(sys, rom_path);
    if (!primary.empty()) {
        invalidate_cheat_cache_paths(primary);
        if (file_exists_reg(primary) && std::remove(primary.c_str()) == 0) removed = true;
    }
    if (!rom_path.empty()) {
        const std::string sidecar = sidecar_cheat_path(rom_path);
        invalidate_cheat_cache_paths(sidecar);
        if (file_exists_reg(sidecar) && std::remove(sidecar.c_str()) == 0) removed = true;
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

namespace {

bool fetch_cht_file_to_path(const char* sdir, const char* ldir,
                            const std::string& matched, const std::string& final_path,
                            const std::function<void(const char*)>& progress_cb,
                            std::string& out_err) {
    if (progress_cb) progress_cb(TRW("Downloading cheat file...", 34));
    mkdir("/sdcard/cheats", 0755);
    const std::string sys_out_dir = std::string("/sdcard/cheats/") + sdir;
    mkdir(sys_out_dir.c_str(), 0755);

    const std::string tmp_path = final_path + ".tmp";
    const std::string base_url = std::string("https://raw.githubusercontent.com/libretro/libretro-database/master/cht/") +
                                 url_encode(ldir) + "/" + url_encode(matched);

    bool dl_ok = false;
    int status = 0;

    // Try standard "<name>.cht" first; if 404, retry bare "<name>" for extensionless files (e.g. "Pokemon Unbound")
    for (int attempt = 0; attempt < 2; ++attempt) {
        const std::string raw_url = (attempt == 0) ? (base_url + ".cht") : base_url;

        RawDlCtx dl{};
        dl.fp = std::fopen(tmp_path.c_str(), "wb");
        if (!dl.fp) {
            out_err = TRW("SD card write failed", 34);
            return false;
        }

        esp_http_client_config_t cfg{};
        cfg.url                   = raw_url.c_str();
        cfg.event_handler         = &raw_dl_event_handler;
        cfg.user_data             = &dl;
        cfg.crt_bundle_attach     = esp_crt_bundle_attach;
        cfg.timeout_ms            = 15000;
        cfg.buffer_size           = 2048;
        cfg.buffer_size_tx        = 1024;
        cfg.disable_auto_redirect = false;
        cfg.max_redirection_count = 3;
        cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

        status = 0;
        std::string ram_err;
        esp_err_t err = perform_cheat_https_on_core0("cht_file", cfg, /*send_gzip=*/false,
                                                     /*send_github_accept=*/false, status, &ram_err);
        dl_ok = (err == ESP_OK && status == 200 && dl.write_ok && dl.rx_bytes > 12);
        std::fclose(dl.fp);
        dl.fp = nullptr;

        if (dl_ok) break;
        std::remove(tmp_path.c_str());
        if (!ram_err.empty()) {
            out_err = std::move(ram_err);
            return false;
        }
        if (status != 404) break;
    }

    if (!dl_ok) {
        std::remove(tmp_path.c_str());
        out_err = (status == 404) ? TRW("Cheat file missing upstream", 34) : TRW("Network download error", 34);
        return false;
    }

    std::remove(final_path.c_str());
    if (std::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        out_err = TRW("Failed to save .cht file", 34);
        return false;
    }
    invalidate_cheat_cache_paths(final_path);
    return true;
}

} // namespace

CheatSearchResult CheatEngine::search_for_rom(
    SystemType sys,
    const std::string& rom_path,
    const std::function<void(const char*)>& progress_cb,
    bool prefer_snes_wram) {
    CheatSearchResult res{};
    const SystemType eff = infer_system(sys, rom_path);
    const char* sdir = short_sys_dir(eff);
    const char* ldir = libretro_cht_dir(eff);
    if (!sdir || !ldir) {
        res.error_msg = TRW("Cheats unsupported for system", 34);
        return res;
    }

    // Step 1: Inspect cartridge header revision/region + compute CRC32 to identify exact ROM version
    int  hdr_rev    = -1;
    char hdr_region = 0;
    inspect_rom_header_meta(eff, rom_path, hdr_rev, hdr_region);

    std::string query_title = rom_stem_from_path(rom_path);
    int         target_rev  = hdr_rev;
    bool        crc_matched = false;
    SystemType  matched_sys = eff;

    if (progress_cb) progress_cb(TRW("Checking ROM CRC32...", 34));
    uint32_t crc_pri = 0, crc_fb = 0;
    bool     has_fb  = false;
    if (compute_rom_crcs(eff, rom_path, crc_pri, has_fb, crc_fb)) {
        auto try_dat_crc = [&](SystemType dat_sys) -> bool {
            std::string dat_path;
            if (!ensure_dat_index(dat_sys, dat_path, progress_cb)) return false;
            std::string dat_name;
            if (!lookup_dat_by_crc(dat_path, crc_pri, has_fb, crc_fb, dat_name)) return false;
            crc_matched = true;
            matched_sys = dat_sys;
            query_title = dat_name;
            bool explicit_rev = false;
            const int dat_rev = extract_revision_tag(dat_name.data(), dat_name.size(), &explicit_rev);
            if (explicit_rev) {
                target_rev = dat_rev;
            } else if (hdr_rev >= 0 && (contains_ci(dat_name, "Collection") ||
                                        contains_ci(dat_name, "Virtual Console") ||
                                        contains_ci(dat_name, "Switch Online") ||
                                        contains_ci(dat_name, "Town"))) {
                target_rev = hdr_rev;
            } else {
                target_rev = 0;
            }
            ESP_LOGD(TAG, "CRC32 %08lX matched No-Intro (%s) '%s' (rev=%d, hdr_rev=%d)",
                     static_cast<unsigned long>(crc_pri), short_sys_dir(dat_sys),
                     dat_name.c_str(), target_rev, hdr_rev);
            return true;
        };

        if (!try_dat_crc(eff)) {
            // Dual-mode CGB-compatible games named .gb live in the GBC No-Intro DAT (and vice versa)
            if (eff == SystemType::GB)       try_dat_crc(SystemType::GBC);
            else if (eff == SystemType::GBC) try_dat_crc(SystemType::GB);
        }
    }
    if (!crc_matched) {
        bool explicit_rev = false;
        const int stem_rev = extract_revision_tag(query_title.data(), query_title.size(), &explicit_rev);
        if (explicit_rev) target_rev = stem_rev;
    }

    // Step 2: Fetch & match against libretro-database cheat catalog (try matched_sys first, then GB/GBC sibling)
    auto try_catalog = [&](SystemType cat_sys) -> bool {
        std::string index_path;
        if (!ensure_cheat_index(cat_sys, index_path, progress_cb)) return false;
        if (progress_cb) progress_cb(TRW("Searching cheat catalog...", 34));
        bool ok = find_cheat_candidates(cat_sys, index_path, query_title, target_rev, hdr_region,
                                        prefer_snes_wram, MAX_CANDIDATES, res.candidates);
        if (!ok) {
            const std::string stem = rom_stem_from_path(rom_path);
            if (crc_matched && stem != query_title) {
                ok = find_cheat_candidates(cat_sys, index_path, stem, target_rev, hdr_region,
                                           prefer_snes_wram, MAX_CANDIDATES, res.candidates);
            }
        }
        if (ok && !res.candidates.empty()) {
            res.catalog_sys = cat_sys;
            return true;
        }
        return false;
    };

    bool catalog_ready = true;
    std::string primary_idx;
    if (!ensure_cheat_index(matched_sys, primary_idx, progress_cb)) {
        catalog_ready = false;
    }
    if (!catalog_ready) {
        res.error_msg = TRW("Catalog fetch failed", 34);
        return res;
    }

    bool found = try_catalog(matched_sys);
    if (!found && (eff == SystemType::GB || eff == SystemType::GBC)) {
        const SystemType alt_sys = (matched_sys == SystemType::GB) ? SystemType::GBC : SystemType::GB;
        found = try_catalog(alt_sys);
    }

    res.ok              = true;
    res.crc_matched     = crc_matched;
    res.identified_name = query_title;
    if (!found || res.candidates.empty()) {
        res.error_msg = TRW("No matching cheat file found", 34);
        return res;
    }
    res.exact_match = crc_matched && is_exact_version_match(res.candidates[0].name, query_title);
    return res;
}

bool CheatEngine::has_cached_dat_for(SystemType sys) {
    auto has_one = [](SystemType s) -> bool {
        const char* sdir = short_sys_dir(s);
        if (!sdir) return false;
        const std::string p = std::string("/sdcard/cheats/.dat_") + sdir + ".txt";
        struct stat st{};
        return (stat(p.c_str(), &st) == 0 && st.st_size > 128);
    };
    if (sys == SystemType::GB || sys == SystemType::GBC) {
        return has_one(SystemType::GB) && has_one(SystemType::GBC);
    }
    return has_one(sys);
}

bool CheatEngine::identify_physical_cart_nointro(
    const PhysicalCartInfo& cart,
    bool allow_online,
    std::string& out_name,
    SystemType& out_matched_sys,
    const std::function<void(const char*)>& progress_cb) {
    out_name.clear();
    out_matched_sys = cart.sys;
    if (!cart.valid() ||
        (cart.sys != SystemType::GB && cart.sys != SystemType::GBC && cart.sys != SystemType::GBA)) {
        return false;
    }

    auto resolve_dat_path = [&](SystemType dat_sys, std::string& out_dat) -> bool {
        const char* sdir = short_sys_dir(dat_sys);
        if (!sdir) return false;
        out_dat = std::string("/sdcard/cheats/.dat_") + sdir + ".txt";
        struct stat st{};
        if (stat(out_dat.c_str(), &st) == 0 && st.st_size > 128) {
            return true;
        }
        if (!allow_online) return false;
        return ensure_dat_index(dat_sys, out_dat, progress_cb);
    };

    // Step 1 (PRIMARY): Full-ROM CRC32 lookup in No-Intro DAT (with GB <-> GBC fallback for dual-mode carts)
    if (cart.has_crc32) {
        if (progress_cb) progress_cb(TRW("Matching cart CRC32...", 34));
        auto try_cart_crc = [&](SystemType dat_sys) -> bool {
            std::string dat_path;
            if (!resolve_dat_path(dat_sys, dat_path)) return false;
            std::string dat_name;
            if (!lookup_dat_by_crc(dat_path, cart.crc32, cart.has_crc32_fallback, cart.crc32_fallback, dat_name)) {
                return false;
            }
            out_name        = std::move(dat_name);
            out_matched_sys = dat_sys;
            ESP_LOGD(TAG, "Physical %s cart CRC32 %08lX matched No-Intro '%s'",
                     short_sys_dir(dat_sys), static_cast<unsigned long>(cart.crc32),
                     out_name.c_str());
            return true;
        };

        if (try_cart_crc(cart.sys)) return true;
        if (cart.sys == SystemType::GB  && try_cart_crc(SystemType::GBC)) return true;
        if (cart.sys == SystemType::GBC && try_cart_crc(SystemType::GB))  return true;
    }

    // Step 2 (Fallback if CRC32 not in No-Intro DAT): GBA 4-char serial + revision lookup
    if (cart.sys == SystemType::GBA && cart.code.size() == 4) {
        std::string dat_path;
        if (resolve_dat_path(SystemType::GBA, dat_path)) {
            std::string dat_name;
            if (lookup_dat_by_serial(dat_path, cart.code, cart.rev, dat_name)) {
                out_name        = std::move(dat_name);
                out_matched_sys = SystemType::GBA;
                return true;
            }
        }
    }

    return false;
}

CheatSearchResult CheatEngine::search_for_physical_cart(
    const PhysicalCartInfo& cart,
    const std::function<void(const char*)>& progress_cb) {
    CheatSearchResult res{};
    if (!cart.valid() ||
        (cart.sys != SystemType::GB && cart.sys != SystemType::GBC && cart.sys != SystemType::GBA)) {
        res.error_msg = TRW("Unrecognized physical cartridge", 34);
        return res;
    }

    char region_hint = 0;
    if (cart.sys == SystemType::GBA && cart.code.size() == 4) {
        const char rc = static_cast<char>(std::toupper(static_cast<unsigned char>(cart.code[3])));
        if (rc == 'E')                                              region_hint = 'U';
        else if (rc == 'J')                                         region_hint = 'J';
        else if (rc == 'P' || rc == 'D' || rc == 'F' ||
                 rc == 'I' || rc == 'S' || rc == 'X' || rc == 'Y')  region_hint = 'E';
    }

    std::string query_title = cart.title;
    int         target_rev  = static_cast<int>(cart.rev);
    SystemType  matched_sys = cart.sys;
    std::string dat_name;
    const bool  dat_hit     = identify_physical_cart_nointro(cart, /*allow_online=*/true, dat_name, matched_sys, progress_cb);
    if (dat_hit) {
        query_title = dat_name;
        bool explicit_rev = false;
        const int dat_rev = extract_revision_tag(dat_name.data(), dat_name.size(), &explicit_rev);
        target_rev = explicit_rev ? dat_rev : 0;
    }

    if (query_title.empty()) {
        res.error_msg = TRW("Unrecognized cartridge header", 34);
        return res;
    }

    // Step 3: Search libretro cheat catalog (with GB <-> GBC fallback for dual-mode cartridges)
    std::string primary_idx;
    if (!ensure_cheat_index(matched_sys, primary_idx, progress_cb)) {
        res.error_msg = TRW("Catalog fetch failed", 34);
        return res;
    }

    auto try_cart_catalog = [&](SystemType cat_sys) -> bool {
        std::string index_path;
        if (!ensure_cheat_index(cat_sys, index_path, progress_cb)) return false;
        if (progress_cb) progress_cb(TRW("Searching cheat catalog...", 34));
        bool ok = find_cheat_candidates(cat_sys, index_path, query_title,
                                        target_rev, region_hint, false,
                                        MAX_CANDIDATES, res.candidates,
                                        /*allow_relaxed_substring=*/false);
        if (!ok && dat_hit && !cart.title.empty() && cart.title != query_title) {
            ok = find_cheat_candidates(cat_sys, index_path, cart.title,
                                       static_cast<int>(cart.rev), region_hint, false,
                                       MAX_CANDIDATES, res.candidates,
                                       /*allow_relaxed_substring=*/false);
        }
        if (ok && !res.candidates.empty()) {
            res.catalog_sys = cat_sys;
            return true;
        }
        return false;
    };

    bool found = try_cart_catalog(matched_sys);
    if (!found && (cart.sys == SystemType::GB || cart.sys == SystemType::GBC)) {
        const SystemType alt_sys = (matched_sys == SystemType::GB) ? SystemType::GBC : SystemType::GB;
        found = try_cart_catalog(alt_sys);
    }

    res.ok              = true;
    res.crc_matched     = dat_hit;
    res.identified_name = query_title;
    if (!found || res.candidates.empty()) {
        res.error_msg = TRW("No matching cheat file found", 34);
        return res;
    }
    res.exact_match = dat_hit && is_exact_version_match(res.candidates[0].name, query_title);
    return res;
}

CheatSearchResult CheatEngine::search_catalog_by_query(
    SystemType sys,
    const std::string& custom_query,
    const std::function<void(const char*)>& progress_cb,
    bool prefer_snes_wram) {
    CheatSearchResult res{};
    if (!short_sys_dir(sys) || !libretro_cht_dir(sys)) {
        res.error_msg = TRW("Cheats unsupported for system", 34);
        return res;
    }

    // Trim whitespace from user query
    size_t a = 0, b = custom_query.size();
    while (a < b && std::isspace(static_cast<unsigned char>(custom_query[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(custom_query[b - 1]))) --b;
    const std::string query = custom_query.substr(a, b - a);
    if (query.empty()) {
        res.ok        = true;
        res.error_msg = TRW("Enter a game title to search", 34);
        return res;
    }

    std::string primary_idx;
    if (!ensure_cheat_index(sys, primary_idx, progress_cb)) {
        res.error_msg = TRW("Catalog fetch failed", 34);
        return res;
    }

    auto try_manual = [&](SystemType cat_sys) -> bool {
        std::string index_path;
        if (!ensure_cheat_index(cat_sys, index_path, progress_cb)) return false;
        if (progress_cb) progress_cb(TRW("Searching cheat catalog...", 34));
        bool ok = find_cheat_candidates(cat_sys, index_path, query, -1, 0,
                                        prefer_snes_wram, MAX_CANDIDATES, res.candidates,
                                        /*allow_relaxed_substring=*/true);
        if (ok && !res.candidates.empty()) {
            res.catalog_sys = cat_sys;
            return true;
        }
        return false;
    };

    bool found = try_manual(sys);
    if (!found && (sys == SystemType::GB || sys == SystemType::GBC)) {
        const SystemType alt_sys = (sys == SystemType::GB) ? SystemType::GBC : SystemType::GB;
        found = try_manual(alt_sys);
    }

    res.ok              = true;
    res.crc_matched     = false;
    res.exact_match     = false;
    res.identified_name = query;
    if (!found || res.candidates.empty()) {
        res.error_msg = TRW("No matching cheat file found", 34);
    }
    return res;
}

CheatDownloadResult CheatEngine::download_candidate_for_rom(
    SystemType sys,
    const std::string& rom_path,
    const std::string& candidate_name,
    const std::function<void(const char*)>& progress_cb,
    const GbaBiosHookInfo* gba_bios,
    bool prefer_snes_wram,
    SystemType catalog_sys,
    bool skip_probe) {
    CheatDownloadResult res{};
    const SystemType eff  = infer_system(sys, rom_path);
    const SystemType csys = (catalog_sys != SystemType::Unknown) ? catalog_sys : eff;
    const char* sdir = short_sys_dir(eff);
    const char* ldir = libretro_cht_dir(csys);
    if (!sdir || !ldir || candidate_name.empty()) {
        res.error_msg = TRW("Cheats unsupported for system", 34);
        return res;
    }

    const std::string final_path = canonical_cheat_path(eff, rom_path);
    if (!fetch_cht_file_to_path(sdir, ldir, candidate_name, final_path, progress_cb, res.error_msg)) {
        return res;
    }

    // Dry-run decode against the ROM (read-only) when caller won't immediately reload live
    if (!skip_probe) {
        std::unique_ptr<CheatEngine> probe(new (std::nothrow) CheatEngine());
        if (probe) {
            struct stat rst{};
            uint32_t rom_sz = (stat(rom_path.c_str(), &rst) == 0 && rst.st_size > 0)
                                  ? static_cast<uint32_t>(rst.st_size)
                                  : 0;
            const bool is_cgb = (eff == SystemType::GBC);
            probe->load_for_rom(eff, rom_path, 0x3000'0000u, rom_sz, 32 * 1024, is_cgb, gba_bios, prefer_snes_wram);
            res.total_cheats     = probe->raw_parsed_count();
            res.supported_cheats = probe->count();
        }
    }

    res.ok           = true;
    res.matched_name = candidate_name;
    res.saved_path   = final_path;
    ESP_LOGI(TAG, "Saved cheats: %s (%u ready / %u parsed, source='%s'%s)",
             final_path.c_str(),
             static_cast<unsigned>(res.supported_cheats),
             static_cast<unsigned>(res.total_cheats),
             candidate_name.c_str(),
             skip_probe ? ", deferred probe" : "");
    return res;
}

CheatDownloadResult CheatEngine::download_candidate_for_physical_cart(
    const PhysicalCartInfo& cart,
    const std::string& candidate_name,
    const std::function<void(const char*)>& progress_cb,
    const GbaBiosHookInfo* gba_bios,
    SystemType catalog_sys,
    const std::string& shadow_rom_path,
    bool skip_probe) {
    CheatDownloadResult res{};
    if (!cart.valid() || candidate_name.empty() ||
        (cart.sys != SystemType::GB && cart.sys != SystemType::GBC && cart.sys != SystemType::GBA)) {
        res.error_msg = TRW("Invalid physical cartridge", 34);
        return res;
    }

    const SystemType csys = (catalog_sys != SystemType::Unknown) ? catalog_sys : cart.sys;
    const char* sdir = short_sys_dir(cart.sys);
    const char* ldir = libretro_cht_dir(csys);
    const std::string final_path = physical_cart_cheat_path(cart);
    if (!sdir || !ldir || final_path.empty()) {
        res.error_msg = TRW("Invalid cartridge header", 34);
        return res;
    }

    if (!fetch_cht_file_to_path(sdir, ldir, candidate_name, final_path, progress_cb, res.error_msg)) {
        return res;
    }

    // Dry-run decode: GBA physical cart (EWRAM+BIOS) or GB/GBC Cheat Mode (against dumped shadow ROM)
    if (!skip_probe) {
        std::unique_ptr<CheatEngine> probe(new (std::nothrow) CheatEngine());
        if (probe) {
            if (cart.sys == SystemType::GBA) {
                probe->load_for_rom(SystemType::GBA, "", 0x3000'0000u, 0, 0, false, gba_bios, false, final_path);
            } else {
                struct stat rst{};
                const uint32_t rom_sz = (!shadow_rom_path.empty() && stat(shadow_rom_path.c_str(), &rst) == 0 && rst.st_size > 0)
                                            ? static_cast<uint32_t>(rst.st_size)
                                            : 0u;
                const bool is_cgb = (cart.sys == SystemType::GBC);
                probe->load_for_rom(cart.sys, shadow_rom_path, 0x3000'0000u, rom_sz, 32 * 1024, is_cgb, nullptr, false, final_path);
            }
            res.total_cheats     = probe->raw_parsed_count();
            res.supported_cheats = probe->count();
        }
    }

    res.ok           = true;
    res.matched_name = candidate_name;
    res.saved_path   = final_path;
    ESP_LOGI(TAG, "Saved physical %s cart cheats: %s (%u ready / %u parsed, source='%s')",
             sdir, final_path.c_str(),
             static_cast<unsigned>(res.supported_cheats),
             static_cast<unsigned>(res.total_cheats),
             candidate_name.c_str());
    return res;
}

CheatEngine::CheatEngine() = default;

CheatEngine::~CheatEngine() {
    detach_cache_paths();
}

std::string CheatEngine::cache_index_path_for(const std::string& cht_path) {
    std::string idx, dat;
    cheat_cache_paths(cht_path, idx, dat);
    return idx;
}

void CheatEngine::invalidate_cache_for_file(const std::string& cht_path) {
    invalidate_cheat_cache_paths(cht_path);
}

void CheatEngine::detach_cache_paths() {
    idx_path_.clear();
    idx_path_.shrink_to_fit();
    dat_path_.clear();
    dat_path_.shrink_to_fit();
}

bool CheatEngine::load_for_rom(SystemType sys,
                               const std::string& rom_path,
                               uint32_t rom_sdram_base,
                               uint32_t rom_size,
                               uint32_t cart_sram_size,
                               bool is_cgb_mode,
                               const GbaBiosHookInfo* gba_bios,
                               bool snes_wram_direct,
                               const std::string& explicit_cht_path) {
    clear();
    sys_              = infer_system(sys, rom_path);
    is_cgb_mode_      = is_cgb_mode || (sys_ == SystemType::GBC);
    snes_wram_direct_ = snes_wram_direct;
    rom_sdram_base_   = rom_sdram_base;
    rom_size_         = rom_size;
    cart_sram_size_   = cart_sram_size;
    rom_path_         = rom_path;
    if (!is_system_supported(sys_, rom_path)) return false;

    if (!explicit_cht_path.empty()) {
        if (!file_exists_reg(explicit_cht_path)) return false;
        cht_path_ = explicit_cht_path;
    } else {
        cht_path_ = resolve_cheat_file(sys_, rom_path);
        if (cht_path_.empty()) return false;
    }

    // Always open ROM strictly read-only — original ROM files on SD are NEVER modified
    ScopedFile rom_fp(rom_path.empty() ? nullptr : std::fopen(rom_path.c_str(), "rb"));

    // Setup GBA BIOS VBlank IRQ IWRAM hook geometry
    if (sys_ == SystemType::GBA && gba_bios && gba_bios->available) {
        gba_bios_ = *gba_bios;
    }

    // Setup GB / GBC VBlank/IRQ WRAM+HRAM hook geometry (multi-cave SDRAM Bank 0 hook)
    if ((sys_ == SystemType::GB || sys_ == SystemType::GBC) && rom_fp && rom_size >= 0x4000u) {
        auto scan_sdram_gb_hook = [this](FILE* fp) __attribute__((noinline)) {
            std::vector<uint8_t> rom0_low(0x100u, 0);
            if (std::fseek(fp, 0, SEEK_SET) != 0 ||
                std::fread(rom0_low.data(), 1, rom0_low.size(), fp) != rom0_low.size()) {
                return;
            }
            uint16_t vec_addr      = 0x0040u;
            uint8_t  epi[16]{};
            uint8_t  epi_len       = 0;
            uint8_t  vec_patch_len = 3;
            if (!select_gb_hook_vector(rom0_low.data(), rom0_low.size(), vec_addr, epi, epi_len, &vec_patch_len)) {
                return;
            }

            std::vector<uint8_t> buf(1024u, 0);

            // Fast path: if end of Bank 0 (0x3C00..0x3FFF) already has >= 256B trailing uniform pad,
            // keep a single huge contiguous cave (allows 60+ cheats AND zero-window ping-pong swap).
            if (vec_patch_len == 3u &&
                std::fseek(fp, 0x3C00, SEEK_SET) == 0 &&
                std::fread(buf.data(), 1, buf.size(), fp) == buf.size()) {
                const uint8_t fill = buf.back();
                if (fill == 0x00u || fill == 0xFFu || fill == 0xC9u || fill == 0xD9u) {
                    size_t run = 0;
                    while (run < buf.size() && buf[buf.size() - 1u - run] == fill) {
                        ++run;
                    }
                    if (run >= 256u) {
                        const uint16_t usable = static_cast<uint16_t>(run - 32u);
                        const uint16_t start  = static_cast<uint16_t>(0x4000u - usable);
                        gb_hook_avail_         = true;
                        gb_hook_vec_addr_      = vec_addr;
                        gb_hook_vec_patch_len_ = 3u;
                        gb_hook_orig_vec_[0]   = rom0_low[vec_addr];
                        gb_hook_orig_vec_[1]   = rom0_low[vec_addr + 1u];
                        gb_hook_orig_vec_[2]   = rom0_low[vec_addr + 2u];
                        std::memcpy(gb_hook_epilogue_, epi, epi_len);
                        gb_hook_epilogue_len_  = epi_len;
                        gb_hook_cave_start_    = start;
                        gb_hook_cave_size_     = usable;
                        gb_hook_fill_          = fill;
                        gb_hook_chunks_[0]     = {start, usable, fill};
                        gb_hook_chunk_count_   = 1u;
                        return;
                    }
                }
            }

            // Thorough multi-cave harvester for packed Bank 0 ROMs (e.g., Pokemon Red, Donkey Kong Land III):
            // 1) Collect Bank 0 end-padding (>=16B) and safe mid-Bank 0 padding runs (0xFF >=36B, 0x00 >=80B).
            //    Conservative mid-bank thresholds prevent ever touching 16B blank 2bpp tiles or small data tables.
            std::vector<GbCaveChunk> bank0_chunks;
            if (std::fseek(fp, 0x0150, SEEK_SET) == 0) {
                uint8_t  cur_val = 0xAAu; // non-pad sentinel
                uint16_t run_pos = 0x0150u;
                uint16_t run_len = 0;

                auto finish_run = [&](uint16_t end_addr) {
                    const bool at_bank_end = (end_addr == 0x4000u);
                    if (at_bank_end) {
                        const bool end_pad = (cur_val == 0x00u || cur_val == 0xFFu ||
                                              cur_val == 0xC9u || cur_val == 0xD9u);
                        if (!end_pad || run_len < 16u) return;
                        const uint16_t g_pre = (run_len >= 96u) ? 16u : (run_len >= 48u) ? 8u : 4u;
                        if (run_len <= g_pre) return;
                        const uint16_t usable = static_cast<uint16_t>(run_len - g_pre);
                        if (usable >= 8u) {
                            bank0_chunks.push_back({static_cast<uint16_t>(run_pos + g_pre), usable, cur_val});
                        }
                        return;
                    }
                    if (cur_val == 0xFFu) {
                        if (run_len < 36u) return;
                        const uint16_t g = (run_len >= 64u) ? 12u : 6u;
                        const uint16_t usable = static_cast<uint16_t>(run_len - 2u * g);
                        if (usable >= 12u) {
                            bank0_chunks.push_back({static_cast<uint16_t>(run_pos + g), usable, cur_val});
                        }
                    } else if (cur_val == 0x00u) {
                        if (run_len < 80u) return;
                        const uint16_t g = 16u;
                        const uint16_t usable = static_cast<uint16_t>(run_len - 2u * g);
                        if (usable >= 16u) {
                            bank0_chunks.push_back({static_cast<uint16_t>(run_pos + g), usable, cur_val});
                        }
                    }
                };

                uint16_t addr = 0x0150u;
                while (addr < 0x4000u) {
                    const size_t want = std::min<size_t>(buf.size(), 0x4000u - addr);
                    if (std::fread(buf.data(), 1, want, fp) != want) break;
                    for (size_t k = 0; k < want; ++k, ++addr) {
                        const uint8_t b = buf[k];
                        const bool is_pad = (b == 0x00u || b == 0xFFu || b == 0xC9u || b == 0xD9u);
                        if (is_pad) {
                            if (run_len > 0 && b == cur_val) {
                                ++run_len;
                            } else {
                                if (run_len > 0) finish_run(addr);
                                cur_val = b;
                                run_pos = addr;
                                run_len = 1;
                            }
                        } else if (run_len > 0) {
                            finish_run(addr);
                            run_len = 0;
                        }
                    }
                }
                if (run_len > 0) finish_run(addr);
            }

            // Sort Bank 0 caves largest-first (tie-break: highest address / end-of-bank first)
            std::sort(bank0_chunks.begin(), bank0_chunks.end(),
                      [](const GbCaveChunk& a, const GbCaveChunk& b) {
                          if (a.size != b.size) return a.size > b.size;
                          return a.start > b.start;
                      });

            // 2) Harvest dead RST/IRQ vector tails & low-page gaps in 0x0000..0x00FF
            std::vector<GbCaveChunk> low_chunks;
            scan_gb_low_page_caves(rom0_low.data(), vec_addr, vec_patch_len, low_chunks);

            // 3) Assemble final chunk list:
            //    - vec_patch_len == 3: [bank0_chunks (largest first), low_chunks (ascending for 2B JR), logo overflow]
            //    - vec_patch_len == 2: [low_chunks (must be entry via 2B JR), bank0_chunks, logo overflow]
            if (vec_patch_len == 2u && low_chunks.empty()) {
                return;
            }

            std::vector<GbCaveChunk> all_chunks;
            auto append_unique = [&](const GbCaveChunk& c) {
                if (c.size == 0) return;
                const uint16_t c_end = static_cast<uint16_t>(c.start + c.size);
                for (const auto& ex : all_chunks) {
                    const uint16_t ex_end = static_cast<uint16_t>(ex.start + ex.size);
                    if (c.start < ex_end && ex.start < c_end) return; // overlap
                }
                all_chunks.push_back(c);
            };

            if (vec_patch_len == 2u) {
                for (const auto& c : low_chunks)   append_unique(c);
                for (const auto& c : bank0_chunks) append_unique(c);
            } else {
                for (const auto& c : bank0_chunks) append_unique(c);
                for (const auto& c : low_chunks)   append_unique(c);
            }

            // Cap normal chunks to leave room for the 48B boot-logo overflow cave at 0x0104..0x0133.
            // Both GameBub's built-in DMG and CGB boot ROMs skip logo lockup verification, and
            // build_gb_wram_stub() only spills into 0x0104..0x0133 when normal caves alone are full.
            if (all_chunks.size() >= MAX_GB_CAVE_CHUNKS) {
                all_chunks.resize(MAX_GB_CAVE_CHUNKS - 1u);
            }
            append_unique({0x0104u, 48u, 0x00u});

            if (all_chunks.empty()) return;

            uint32_t total_sz = 0;
            for (const auto& c : all_chunks) total_sz += c.size;
            if (total_sz < static_cast<uint32_t>(7u + epi_len)) return;

            gb_hook_avail_         = true;
            gb_hook_vec_addr_      = vec_addr;
            gb_hook_vec_patch_len_ = vec_patch_len;
            gb_hook_orig_vec_[0]   = rom0_low[vec_addr];
            gb_hook_orig_vec_[1]   = rom0_low[vec_addr + 1u];
            gb_hook_orig_vec_[2]   = rom0_low[vec_addr + 2u];
            std::memcpy(gb_hook_epilogue_, epi, epi_len);
            gb_hook_epilogue_len_  = epi_len;
            gb_hook_cave_start_    = all_chunks[0].start;
            gb_hook_cave_size_     = static_cast<uint16_t>(std::min<uint32_t>(total_sz, 0xFFFFu));
            gb_hook_fill_          = all_chunks[0].fill;
            gb_hook_chunk_count_   = static_cast<uint8_t>(std::min<size_t>(all_chunks.size(), MAX_GB_CAVE_CHUNKS));
            for (uint8_t ci = 0; ci < gb_hook_chunk_count_; ++ci) {
                gb_hook_chunks_[ci] = all_chunks[ci];
            }
        };
        scan_sdram_gb_hook(rom_fp.get());
    }

    // Setup Sega Mega Drive / Genesis 68K VBlank WRAM hook geometry & header checksum metadata
    bool md_is_smd = false;
    if (sys_ == SystemType::MegaDrive && rom_fp && rom_size >= 0x204u) {
        md_rom_path_ = rom_path;
        auto scan_sdram_md_hook = [this, &md_is_smd](FILE* fp, uint32_t rsize) __attribute__((noinline)) {
            uint8_t hdr[0x200]{};
            if (std::fseek(fp, 0, SEEK_SET) != 0 ||
                std::fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
                return;
            }
            // Reject interleaved Super Magic Drive (.smd) dumps renamed to .bin/.md/.gen
            if ((rsize % 16384u) == 512u && hdr[8] == 0xAAu && hdr[9] == 0xBBu) {
                md_is_smd = true;
                ESP_LOGW(TAG, "MD ROM appears to be SMD-interleaved; disabling MD cheats");
                return;
            }

            // Capture standard Mega Drive ROM header checksum ($018E..$018F) and range ($0200..hdr_end)
            md_csum_orig_ = static_cast<uint16_t>((static_cast<uint16_t>(hdr[0x18E]) << 8) | hdr[0x18F]);
            std::memcpy(md_csum_orig_word_, &hdr[0x18C], 4);
            const uint32_t hdr_end = (static_cast<uint32_t>(hdr[0x1A4]) << 24) |
                                     (static_cast<uint32_t>(hdr[0x1A5]) << 16) |
                                     (static_cast<uint32_t>(hdr[0x1A6]) << 8)  |
                                      static_cast<uint32_t>(hdr[0x1A7]);
            uint32_t csum_end = (hdr_end >= 0x0201u && hdr_end < rsize) ? (hdr_end + 1u) : rsize;
            md_csum_end_      = csum_end & ~1u;

            // Validate 68000 Level 6 VBlank vector at ROM $000078..$00007B (24-bit external address bus)
            const uint32_t orig_vbl = (static_cast<uint32_t>(hdr[0x78]) << 24) |
                                      (static_cast<uint32_t>(hdr[0x79]) << 16) |
                                      (static_cast<uint32_t>(hdr[0x7A]) << 8)  |
                                       static_cast<uint32_t>(hdr[0x7B]);
            const uint32_t vbl24       = orig_vbl & 0x00FF'FFFFu;
            const bool     vbl_in_rom  = (vbl24 >= 0x000200u && vbl24 < 0x0040'0000u);
            const bool     vbl_in_wram = ((vbl24 & 0x00E0'0000u) == 0x00E0'0000u);
            if (vbl24 == 0u || (vbl24 & 1u) != 0u || (!vbl_in_rom && !vbl_in_wram)) {
                return;
            }
            md_hook_orig_vbl_ = orig_vbl;

            // Keep cave strictly inside never-banked ROM space:
            //   - <= 4 MiB ROMs: < 0x200000 (never overlapped by $200000 SRAM banking via $A130F1)
            //   - >  4 MiB SSF2 ROMs: < 0x080000 (fixed Bank 0, never bank-switched via $A130F3..F)
            const uint32_t safe_limit = ((rsize > 0x0040'0000u)
                                             ? 0x0008'0000u
                                             : std::min<uint32_t>(rsize, 0x0020'0000u)) & ~3u;

            constexpr size_t kBufSz = 4096;
            std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[kBufSz]);
            if (buf && safe_limit >= 0x1000u) {
                // Fast path (Priority 1): trailing uniform 0xFF/0x00 padding at end of safe_limit
                // (avoids scanning up to 2 MiB on SD for >2 MiB ROMs that pad their 2 MiB bank boundary)
                if (std::fseek(fp, static_cast<long>(safe_limit - kBufSz), SEEK_SET) == 0 &&
                    std::fread(buf.get(), 1, kBufSz, fp) == kBufSz) {
                    const uint8_t fill = buf[kBufSz - 1u];
                    const bool is_true_eof = (rsize <= 0x0020'0000u);
                    if (fill == 0xFFu || (is_true_eof && fill == 0x00u)) {
                        size_t run = 0;
                        while (run < kBufSz && buf[kBufSz - 1u - run] == fill) {
                            ++run;
                        }
                        if (run >= 256u) {
                            const uint32_t usable = std::min<uint32_t>(static_cast<uint32_t>(run - 64u), 1024u) & ~3u;
                            if (usable >= 64u) {
                                md_hook_avail_      = true;
                                md_hook_cave_start_ = (safe_limit - usable) & ~3u;
                                md_hook_cave_size_  = static_cast<uint16_t>(usable);
                                md_hook_fill_       = fill;
                                return;
                            }
                        }
                    }
                }

                // Priority 2 & 3: stream-scan [0x0200 .. safe_limit) for large uniform 0xFF (>=256 B) or 0x00 (>=4096 B) pad
                uint32_t best_ff_start = 0, best_ff_size = 0;
                uint32_t best_00_start = 0, best_00_size = 0;
                if (std::fseek(fp, 0x0200, SEEK_SET) == 0) {
                    uint8_t  cur_val = 0xAAu;
                    uint32_t run_pos = 0x0200u;
                    uint32_t run_len = 0;

                    auto finish_run = [&](uint32_t end_addr) {
                        if (cur_val == 0xFFu && run_len >= 256u) {
                            const uint32_t g      = 64u;
                            const uint32_t s      = (run_pos + g + 3u) & ~3u;
                            const uint32_t e      = (end_addr - g) & ~3u;
                            if (e > s) {
                                const uint32_t u = std::min<uint32_t>(e - s, 1024u) & ~3u;
                                if (u > best_ff_size) {
                                    best_ff_size  = u;
                                    best_ff_start = (e - u) & ~3u;
                                }
                            }
                        } else if (cur_val == 0x00u && run_len >= 4096u) {
                            // Require >= 4 KiB of zeros with 256 B guards to avoid overwriting blank tiles/audio tables
                            const uint32_t g      = 256u;
                            const uint32_t s      = (run_pos + g + 3u) & ~3u;
                            const uint32_t e      = (end_addr - g) & ~3u;
                            if (e > s) {
                                const uint32_t u = std::min<uint32_t>(e - s, 1024u) & ~3u;
                                if (u > best_00_size) {
                                    best_00_size  = u;
                                    best_00_start = (e - u) & ~3u;
                                }
                            }
                        }
                    };

                    uint32_t addr   = 0x0200u;
                    uint32_t chunks = 0;
                    while (addr < safe_limit) {
                        const size_t want = std::min<size_t>(kBufSz, static_cast<size_t>(safe_limit - addr));
                        if (std::fread(buf.get(), 1, want, fp) != want) break;
                        for (size_t k = 0; k < want; ++k, ++addr) {
                            const uint8_t b = buf[k];
                            if (b == 0xFFu || b == 0x00u) {
                                if (run_len > 0 && b == cur_val) {
                                    ++run_len;
                                } else {
                                    if (run_len > 0) finish_run(addr);
                                    cur_val = b;
                                    run_pos = addr;
                                    run_len = 1;
                                }
                            } else if (run_len > 0) {
                                finish_run(addr);
                                run_len = 0;
                            }
                        }
                        if (best_ff_size >= 1024u) break; // Already found max-size 0xFF cave
                        if ((++chunks & 15u) == 0u) {
                            vTaskDelay(1);
                        }
                    }
                    if (run_len > 0) finish_run(addr);
                }

                if (best_ff_size >= 128u) {
                    md_hook_avail_      = true;
                    md_hook_cave_start_ = best_ff_start;
                    md_hook_cave_size_  = static_cast<uint16_t>(best_ff_size);
                    md_hook_fill_       = 0xFFu;
                    return;
                }
                if (best_00_size >= 256u) {
                    md_hook_avail_      = true;
                    md_hook_cave_start_ = best_00_start;
                    md_hook_cave_size_  = static_cast<uint16_t>(best_00_size);
                    md_hook_fill_       = 0x00u;
                    return;
                }
            }

            // Priority 4 fallback (100% packed ROM): Motorola reserved 68000 vectors $0000C0..$0000FF (64 B).
            // Strictly validate that no exception vector in $0004..$00BF points into $00C0..$00FF
            // AND all 16 longwords in $00C0..$00FF are uniform (e.g. 0x00000000, 0xFFFFFFFF, or default handler).
            bool vec_cave_safe = true;
            for (uint32_t vo = 0x0004u; vo < 0x00C0u; vo += 4u) {
                const uint32_t target24 = ((static_cast<uint32_t>(hdr[vo + 1u]) << 16) |
                                           (static_cast<uint32_t>(hdr[vo + 2u]) << 8)  |
                                            static_cast<uint32_t>(hdr[vo + 3u]));
                if (target24 >= 0x0000C0u && target24 < 0x000100u) {
                    vec_cave_safe = false;
                    break;
                }
            }
            if (vec_cave_safe) {
                for (uint32_t vo = 0x00C4u; vo < 0x0100u; vo += 4u) {
                    if (std::memcmp(&hdr[0x00C0u], &hdr[vo], 4) != 0) {
                        vec_cave_safe = false;
                        break;
                    }
                }
            }
            if (!vec_cave_safe) {
                ESP_LOGW(TAG, "MD ROM packed and $00C0..$00FF contains custom code/data; WRAM hook disabled");
                return;
            }
            std::memcpy(md_hook_orig_vec_cave_, &hdr[0x00C0], 64);
            md_hook_avail_          = true;
            md_hook_uses_vec_table_ = true;
            md_hook_cave_start_     = 0x0000C0u;
            md_hook_cave_size_      = 64u;
            md_hook_fill_           = 0x00u;
        };
        scan_sdram_md_hook(rom_fp.get(), rom_size);
    }
    md_is_smd_ = md_is_smd;

    // Persistent validated SD catalog cache (.idx = 48 B header + fixed 160 B rows, .dat = raw codes)
    // so ONLY enabled cheats live in internal SRAM (0 B for disabled cheats) AND repeat launches /
    // ROM Options opens perform ZERO SD writes!
    struct stat cht_st{};
    if (stat(cht_path_.c_str(), &cht_st) != 0 || cht_st.st_size <= 0) {
        cht_path_.clear();
        return false;
    }

    const bool sram_relevant = (sys_ == SystemType::GB || sys_ == SystemType::GBC || sys_ == SystemType::GBA);
    const uint32_t flags_sig =
        (static_cast<uint32_t>(sys_) & 0xFFu) |
        (is_cgb_mode_         ? (1u << 8)  : 0u) |
        (snes_wram_direct_    ? (1u << 9)  : 0u) |
        (gba_bios_.available  ? (1u << 10) : 0u) |
        (gb_hook_avail_       ? (1u << 11) : 0u) |
        (md_hook_avail_       ? (1u << 12) : 0u) |
        (md_is_smd_           ? (1u << 13) : 0u) |
        ((sram_relevant && cart_sram_size_ > 0) ? (1u << 14) : 0u);
    const uint32_t rom_hash = fnv1a_32_str(rom_path_);

    cheat_cache_paths(cht_path_, idx_path_, dat_path_);

    // Fast path: check persistent SD cache (strictly read-only, 0 bytes written to SD!)
    {
        struct stat ist{};
        struct stat dst{};
        if (stat(idx_path_.c_str(), &ist) == 0 && stat(dat_path_.c_str(), &dst) == 0 &&
            ist.st_size >= static_cast<off_t>(sizeof(CheatCacheHeader))) {
            ScopedFile idx_in(std::fopen(idx_path_.c_str(), "rb"));
            CheatCacheHeader hdr{};
            if (idx_in && std::fread(&hdr, sizeof(hdr), 1, idx_in.get()) == 1 &&
                hdr.magic == kCheatCacheMagic &&
                hdr.version == kCheatCacheVer &&
                hdr.record_size == sizeof(CheatCatalogRecord) &&
                hdr.cht_size == static_cast<uint32_t>(cht_st.st_size) &&
                hdr.cht_mtime == static_cast<int64_t>(cht_st.st_mtime) &&
                hdr.rom_size == rom_size_ &&
                hdr.flags_sig == flags_sig &&
                hdr.rom_path_hash == rom_hash &&
                hdr.catalog_count > 0 &&
                hdr.catalog_count <= MAX_CHEATS &&
                static_cast<uint64_t>(ist.st_size) ==
                    sizeof(CheatCacheHeader) + static_cast<uint64_t>(hdr.catalog_count) * sizeof(CheatCatalogRecord) &&
                static_cast<uint64_t>(dst.st_size) == static_cast<uint64_t>(hdr.dat_size)) {
                bool scan_ok = true;
                master_indices_.clear();
                for (uint32_t i = 0; i < hdr.catalog_count; ++i) {
                    CheatCatalogRecord rec{};
                    if (std::fread(&rec, sizeof(rec), 1, idx_in.get()) != 1) {
                        scan_ok = false;
                        break;
                    }
                    if (rec.flags & kChtFlagMaster) {
                        master_indices_.push_back(rec.catalog_index);
                    }
                }
                if (scan_ok) {
                    catalog_count_     = hdr.catalog_count;
                    raw_parsed_count_  = hdr.raw_parsed_count;
                    loaded_from_cache_ = true;
                    master_indices_.shrink_to_fit();
                    ESP_LOGD(TAG, "Cheat cache hit: %u working cheats (0 SD writes) for %s",
                             static_cast<unsigned>(catalog_count_), cht_path_.c_str());
                    return true;
                }
                master_indices_.clear();
            }
        }
    }

    // Cold path: build persistent cache ONCE into buffered temp files, then atomically rename.
    // Building the catalog opens two temp files and grows std::string / std::vector buffers; with C++
    // exceptions disabled a failed operator new aborts the whole device (panic reset). When internal RAM is
    // too fragmented/low (e.g. big ROMs that leave the heap with only ~10 KB contiguous), skip cheats for
    // this session instead of crashing the launch. The cache will be built on a later, roomier launch.
    {
        const size_t free_now    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (free_now < 32 * 1024u || largest_now < 16 * 1024u) {
            ESP_LOGW(TAG, "Low RAM (free=%u largest=%u): skipping cheat catalog build for this session",
                     static_cast<unsigned>(free_now), static_cast<unsigned>(largest_now));
            detach_cache_paths();
            cht_path_.clear();
            return false;
        }
    }
    ensure_cheat_cache_dir();
    const std::string idx_tmp = idx_path_ + ".tmp";
    const std::string dat_tmp = dat_path_ + ".tmp";

    std::unique_ptr<char[]> idx_vbuf(new (std::nothrow) char[2048]);
    std::unique_ptr<char[]> dat_vbuf(new (std::nothrow) char[2048]);

    auto open_tmp_pair = [&](ScopedFile& ifp, ScopedFile& dfp) -> bool {
        ifp.reset(std::fopen(idx_tmp.c_str(), "wb"));
        dfp.reset(std::fopen(dat_tmp.c_str(), "wb"));
        if (!ifp || !dfp) {
            ifp.reset();
            dfp.reset();
            return false;
        }
        if (idx_vbuf) std::setvbuf(ifp.get(), idx_vbuf.get(), _IOFBF, 2048);
        if (dat_vbuf) std::setvbuf(dfp.get(), dat_vbuf.get(), _IOFBF, 2048);
        CheatCacheHeader placeholder{};
        if (std::fwrite(&placeholder, sizeof(placeholder), 1, ifp.get()) != 1) {
            ifp.reset();
            dfp.reset();
            return false;
        }
        return true;
    };

    ScopedFile idx_fp;
    ScopedFile dat_fp;
    if (!open_tmp_pair(idx_fp, dat_fp)) {
        std::remove(idx_tmp.c_str());
        std::remove(dat_tmp.c_str());
        detach_cache_paths();
        cht_path_.clear();
        return false;
    }

    uint32_t dat_pos = 0;
    bool io_failed = false;

    auto process_raw_entry = [&](size_t idx, std::string desc, const std::string& code) {
        ++raw_parsed_count_;
        if (catalog_count_ >= MAX_CHEATS || io_failed) return;

        CheatItem item{};
        item.desc = desc.empty()
                        ? TRF("Cheat #%u", static_cast<unsigned>(idx + 1))
                        : std::move(desc);
        item.enabled = false;

        switch (sys_) {
            case SystemType::GB:
            case SystemType::GBC:
                resolve_gb_cheat(item, code, rom_fp.get(), rom_sdram_base, rom_size,
                                 cart_sram_size, is_cgb_mode_, gb_hook_avail_);
                break;
            case SystemType::GBA:
                resolve_gba_cheat(item, code, rom_fp.get(), rom_sdram_base, rom_size,
                                  cart_sram_size, gba_bios_.available);
                break;
            case SystemType::NES:
                resolve_nes_cheat(item, code, rom_fp.get(), rom_sdram_base, rom_size);
                break;
            case SystemType::SNES:
                resolve_snes_cheat(item, code, rom_fp.get(), rom_sdram_base, rom_size, snes_wram_direct_);
                break;
            case SystemType::MegaDrive:
                resolve_md_cheat(item, code, rom_fp.get(), rom_sdram_base, rom_size, md_hook_avail_, md_is_smd_);
                break;
            default:
                break;
        }
        // Only index working cheats — never clutter the UI with N/A or dummy enabler-only rows
        if (!item.supported) return;

        if (item.is_master || is_master_cheat_desc(item.desc)) {
            item.is_master = true;
            std::snprintf(item.tag, sizeof(item.tag), "MASTER");
        }

        const uint16_t clen = static_cast<uint16_t>(std::min<size_t>(code.size(), 65535u));
        if (clen > 0 && std::fwrite(code.data(), 1, clen, dat_fp.get()) != clen) {
            io_failed = true;
            return;
        }

        CheatCatalogRecord rec{};
        rec.code_off      = dat_pos;
        rec.code_len      = clen;
        rec.catalog_index = static_cast<uint16_t>(catalog_count_);
        if (item.is_master)            rec.flags |= kChtFlagMaster;
        if (!item.rom_patches.empty()) rec.flags |= kChtFlagHasRom;
        if (!item.live_ops.empty())    rec.flags |= kChtFlagHasLive;
        const size_t tlen = std::min(std::strlen(item.tag), sizeof(rec.tag) - 1u);
        if (tlen > 0) std::memcpy(rec.tag, item.tag, tlen);
        rec.tag[tlen] = '\0';
        copy_utf8_trunc(rec.desc, sizeof(rec.desc), item.desc);

        if (std::fwrite(&rec, sizeof(rec), 1, idx_fp.get()) != 1) {
            io_failed = true;
            return;
        }
        dat_pos += clen;
        if (item.is_master) {
            master_indices_.push_back(rec.catalog_index);
        }
        ++catalog_count_;
    };

    const size_t streamed = stream_cht_file(
        cht_path_, [&](size_t idx, std::string& desc, const std::string& code) {
            process_raw_entry(idx, std::move(desc), code);
        });
    if (streamed == 0 && !io_failed) {
        // Fallback for non-sequential .cht files where cheatN_desc and cheatN_code are separated
        idx_fp.reset();
        dat_fp.reset();
        catalog_count_    = 0;
        raw_parsed_count_ = 0;
        dat_pos           = 0;
        master_indices_.clear();
        if (!open_tmp_pair(idx_fp, dat_fp)) {
            std::remove(idx_tmp.c_str());
            std::remove(dat_tmp.c_str());
            detach_cache_paths();
            cht_path_.clear();
            return false;
        }
        auto parsed = parse_cht_file(cht_path_, MAX_CHEATS);
        if (parsed.empty()) {
            idx_fp.reset();
            dat_fp.reset();
            std::remove(idx_tmp.c_str());
            std::remove(dat_tmp.c_str());
            detach_cache_paths();
            cht_path_.clear();
            return false;
        }
        for (size_t i = 0; i < parsed.size() && !io_failed; ++i) {
            process_raw_entry(i, std::move(parsed[i].desc), parsed[i].code);
        }
    }

    if (!io_failed && raw_parsed_count_ > 0 && catalog_count_ > 0) {
        CheatCacheHeader hdr{};
        hdr.magic            = kCheatCacheMagic;
        hdr.version          = kCheatCacheVer;
        hdr.record_size      = sizeof(CheatCatalogRecord);
        hdr.cht_mtime        = static_cast<int64_t>(cht_st.st_mtime);
        hdr.cht_size         = static_cast<uint32_t>(cht_st.st_size);
        hdr.rom_size         = rom_size_;
        hdr.flags_sig        = flags_sig;
        hdr.catalog_count    = static_cast<uint32_t>(catalog_count_);
        hdr.raw_parsed_count = static_cast<uint32_t>(raw_parsed_count_);
        hdr.dat_size         = dat_pos;
        hdr.rom_path_hash    = rom_hash;
        hdr.reserved         = 0;
        if (std::fseek(idx_fp.get(), 0, SEEK_SET) != 0 ||
            std::fwrite(&hdr, sizeof(hdr), 1, idx_fp.get()) != 1) {
            io_failed = true;
        }
    }

    idx_fp.reset();
    dat_fp.reset();
    master_indices_.shrink_to_fit();

    if (io_failed || raw_parsed_count_ == 0 || catalog_count_ == 0) {
        std::remove(idx_tmp.c_str());
        std::remove(dat_tmp.c_str());
        invalidate_cheat_cache_paths(cht_path_);
        detach_cache_paths();
        catalog_count_ = 0;
        master_indices_.clear();
        master_indices_.shrink_to_fit();
        cht_path_.clear();
        return false;
    }

    std::remove(idx_path_.c_str());
    std::remove(dat_path_.c_str());
    if (std::rename(idx_tmp.c_str(), idx_path_.c_str()) != 0 ||
        std::rename(dat_tmp.c_str(), dat_path_.c_str()) != 0) {
        std::remove(idx_tmp.c_str());
        std::remove(dat_tmp.c_str());
        invalidate_cheat_cache_paths(cht_path_);
        detach_cache_paths();
        catalog_count_ = 0;
        master_indices_.clear();
        master_indices_.shrink_to_fit();
        cht_path_.clear();
        return false;
    }

    loaded_from_cache_ = false;
    ESP_LOGD(TAG, "Cached %u working cheats on SD (filtered from %u raw, snes_wram=%d, gba_bios_words=%lu, gb_cave=%uB/%u, md_cave=%uB) from %s",
             static_cast<unsigned>(catalog_count_),
             static_cast<unsigned>(raw_parsed_count_),
             snes_wram_direct_ ? 1 : 0,
             static_cast<unsigned long>(gba_bios_.available ? gba_bios_.cave_words : 0u),
             static_cast<unsigned>(gb_hook_avail_ ? gb_hook_cave_size_ : 0u),
             static_cast<unsigned>(gb_hook_avail_ ? gb_hook_chunk_count_ : 0u),
             static_cast<unsigned>(md_hook_avail_ ? md_hook_cave_size_ : 0u),
             cht_path_.c_str());
    return true;
}

void CheatEngine::clear() {
    detach_cache_paths();
    loaded_from_cache_     = false;
    sys_                   = SystemType::Unknown;
    is_cgb_mode_           = false;
    snes_wram_direct_      = false;
    md_is_smd_             = false;
    rom_sdram_base_        = 0x3000'0000u;
    rom_size_              = 0;
    cart_sram_size_        = 0;
    catalog_count_         = 0;
    rom_path_.clear();
    rom_path_.shrink_to_fit();
    cht_path_.clear();
    cht_path_.shrink_to_fit();
    last_error_.clear();
    last_error_.shrink_to_fit();
    std::vector<CheatItem>().swap(cheats_);
    std::vector<uint16_t>().swap(master_indices_);
    std::vector<SnesWordPatch>().swap(snes_words_buf_);
    raw_parsed_count_      = 0;
    active_live_count_     = 0;
    active_live_keypad_    = false;
    gba_bios_              = {};
    gba_bios_hook_active_  = false;
    gb_hook_avail_         = false;
    gb_hook_vec_addr_      = 0x0040u;
    gb_hook_vec_patch_len_ = 3u;
    std::memset(gb_hook_orig_vec_, 0, sizeof(gb_hook_orig_vec_));
    std::memset(gb_hook_epilogue_, 0, sizeof(gb_hook_epilogue_));
    gb_hook_epilogue_len_  = 0;
    gb_hook_cave_start_    = 0;
    gb_hook_cave_size_     = 0;
    gb_hook_fill_          = 0xFF;
    for (auto& ch : gb_hook_chunks_) ch = {};
    gb_hook_chunk_count_   = 0;
    gb_hook_active_        = false;
    gb_hook_slot_          = 0;
    md_hook_avail_         = false;
    md_hook_orig_vbl_      = 0;
    md_hook_cave_start_    = 0;
    md_hook_cave_size_     = 0;
    md_hook_fill_          = 0xFF;
    md_hook_uses_vec_table_ = false;
    std::memset(md_hook_orig_vec_cave_, 0, sizeof(md_hook_orig_vec_cave_));
    md_hook_active_        = false;
    md_hook_slot_          = 0;
    md_hook_active_addr_   = 0;
    md_hook_active_len_    = 0;
    md_csum_checked_       = false;
    md_csum_valid_         = false;
    md_csum_orig_          = 0;
    std::memset(md_csum_orig_word_, 0, sizeof(md_csum_orig_word_));
    md_csum_end_           = 0;
    md_rom_path_.clear();
    md_rom_path_.shrink_to_fit();
}

void CheatEngine::compact_for_gameplay() {
    if (cheats_.empty()) {
        std::vector<CheatItem>().swap(cheats_);
    }
    if (active_live_count_ == 0) {
        std::vector<SnesWordPatch>().swap(snes_words_buf_);
    }
}

bool CheatEngine::expand_from_disk(SystemType /*sys*/,
                                   const std::string& /*rom_path*/,
                                   uint32_t /*rom_sdram_base*/,
                                   uint32_t /*rom_size*/,
                                   uint32_t /*cart_sram_size*/,
                                   bool /*is_cgb_mode*/,
                                   const GbaBiosHookInfo* /*gba_bios*/,
                                   bool /*snes_wram_direct*/,
                                   const std::string& /*explicit_cht_path*/) {
    return has_cheats();
}

bool CheatEngine::is_enabled(size_t catalog_idx) const {
    for (const auto& c : cheats_) {
        if (c.enabled && c.catalog_index == catalog_idx) return true;
    }
    return false;
}

size_t CheatEngine::enabled_count() const {
    size_t n = 0;
    for (const auto& c : cheats_) {
        if (c.enabled) ++n;
    }
    return n;
}

size_t CheatEngine::read_catalog_window(size_t start, size_t max_count, std::vector<CheatMenuEntry>& out) const {
    out.clear();
    if (idx_path_.empty() || start >= catalog_count_ || max_count == 0) return 0;

    ScopedFile f(std::fopen(idx_path_.c_str(), "rb"));
    if (!f) return 0;
    const long off = static_cast<long>(sizeof(CheatCacheHeader) + start * sizeof(CheatCatalogRecord));
    if (std::fseek(f.get(), off, SEEK_SET) != 0) {
        return 0;
    }

    const size_t want = std::min<size_t>(max_count, catalog_count_ - start);
    out.reserve(want);
    for (size_t i = 0; i < want; ++i) {
        CheatCatalogRecord rec{};
        if (std::fread(&rec, sizeof(rec), 1, f.get()) != 1) break;
        rec.tag[sizeof(rec.tag) - 1u]   = '\0';
        rec.desc[sizeof(rec.desc) - 1u] = '\0';

        CheatMenuEntry e{};
        e.catalog_index   = rec.catalog_index;
        e.desc            = rec.desc;
        std::strncpy(e.tag, rec.tag, sizeof(e.tag) - 1u);
        e.tag[sizeof(e.tag) - 1u] = '\0';
        e.enabled         = is_enabled(rec.catalog_index);
        e.is_master       = (rec.flags & kChtFlagMaster) != 0;
        e.has_rom_patches = (rec.flags & kChtFlagHasRom) != 0;
        e.has_live_ops    = (rec.flags & kChtFlagHasLive) != 0;
        out.push_back(std::move(e));
    }
    return out.size();
}

bool CheatEngine::get_catalog_entry(size_t catalog_idx, CheatMenuEntry& out) const {
    out = {};
    if (idx_path_.empty() || catalog_idx >= catalog_count_) return false;

    ScopedFile f(std::fopen(idx_path_.c_str(), "rb"));
    if (!f) return false;
    const long off = static_cast<long>(sizeof(CheatCacheHeader) + catalog_idx * sizeof(CheatCatalogRecord));
    if (std::fseek(f.get(), off, SEEK_SET) != 0) {
        return false;
    }
    CheatCatalogRecord rec{};
    if (std::fread(&rec, sizeof(rec), 1, f.get()) != 1) return false;
    rec.tag[sizeof(rec.tag) - 1u]   = '\0';
    rec.desc[sizeof(rec.desc) - 1u] = '\0';

    out.catalog_index   = rec.catalog_index;
    out.desc            = rec.desc;
    std::strncpy(out.tag, rec.tag, sizeof(out.tag) - 1u);
    out.tag[sizeof(out.tag) - 1u] = '\0';
    out.enabled         = is_enabled(rec.catalog_index);
    out.is_master       = (rec.flags & kChtFlagMaster) != 0;
    out.has_rom_patches = (rec.flags & kChtFlagHasRom) != 0;
    out.has_live_ops    = (rec.flags & kChtFlagHasLive) != 0;
    return true;
}

bool CheatEngine::materialize_cheat(size_t catalog_idx, CheatItem& out, FILE* rom_fp_override) const {
    out = {};
    if (idx_path_.empty() || dat_path_.empty() || catalog_idx >= catalog_count_) return false;

    CheatCatalogRecord rec{};
    {
        ScopedFile idx_fp(std::fopen(idx_path_.c_str(), "rb"));
        if (!idx_fp) return false;
        const long off = static_cast<long>(sizeof(CheatCacheHeader) + catalog_idx * sizeof(CheatCatalogRecord));
        if (std::fseek(idx_fp.get(), off, SEEK_SET) != 0 ||
            std::fread(&rec, sizeof(rec), 1, idx_fp.get()) != 1) {
            return false;
        }
    }

    std::string code;
    if (rec.code_len > 0) {
        ScopedFile dat_fp(std::fopen(dat_path_.c_str(), "rb"));
        if (!dat_fp) return false;
        code.resize(rec.code_len);
        if (std::fseek(dat_fp.get(), static_cast<long>(rec.code_off), SEEK_SET) != 0 ||
            std::fread(code.data(), 1, rec.code_len, dat_fp.get()) != rec.code_len) {
            return false;
        }
    }

    ScopedFile local_rom_fp;
    FILE* rom_fp = rom_fp_override;
    if (!rom_fp && !rom_path_.empty()) {
        local_rom_fp.reset(std::fopen(rom_path_.c_str(), "rb"));
        rom_fp = local_rom_fp.get();
    }

    out.catalog_index = rec.catalog_index;
    out.enabled       = false;
    switch (sys_) {
        case SystemType::GB:
        case SystemType::GBC:
            resolve_gb_cheat(out, code, rom_fp, rom_sdram_base_, rom_size_,
                             cart_sram_size_, is_cgb_mode_, gb_hook_avail_);
            break;
        case SystemType::GBA:
            resolve_gba_cheat(out, code, rom_fp, rom_sdram_base_, rom_size_,
                              cart_sram_size_, gba_bios_.available);
            break;
        case SystemType::NES:
            resolve_nes_cheat(out, code, rom_fp, rom_sdram_base_, rom_size_);
            break;
        case SystemType::SNES:
            resolve_snes_cheat(out, code, rom_fp, rom_sdram_base_, rom_size_, snes_wram_direct_);
            break;
        case SystemType::MegaDrive:
            resolve_md_cheat(out, code, rom_fp, rom_sdram_base_, rom_size_, md_hook_avail_, md_is_smd_);
            break;
        default:
            break;
    }

    if (!out.supported) return false;
    if (rec.flags & kChtFlagMaster) {
        out.is_master = true;
        std::snprintf(out.tag, sizeof(out.tag), "MASTER");
    } else if (rec.tag[0]) {
        std::strncpy(out.tag, rec.tag, sizeof(out.tag) - 1u);
        out.tag[sizeof(out.tag) - 1u] = '\0';
    }
    // UI reads descriptions directly from the SD index — keep 0 B desc strings in RAM!
    out.desc.clear();
    out.desc.shrink_to_fit();
    return true;
}

std::vector<uint16_t> CheatEngine::enabled_indices() const {
    std::vector<uint16_t> out;
    for (const auto& c : cheats_) {
        if (c.enabled) out.push_back(c.catalog_index);
    }
    return out;
}

void CheatEngine::collect_enabled_file_patches(std::vector<std::pair<uint32_t, uint8_t>>& out) const {
    out.clear();
    for (const auto& c : cheats_) {
        if (!c.enabled || c.rom_patches.empty()) continue;
        for (const auto& p : c.rom_patches) {
            out.push_back({p.file_off, p.new_byte});
        }
    }

    if (sys_ == SystemType::MegaDrive) {
        std::vector<uint8_t> md_stub;
        if (md_hook_avail_ && build_md_wram_stub(md_stub, md_hook_cave_size_) && !md_stub.empty()) {
            for (size_t i = 0; i < md_stub.size(); ++i) {
                out.push_back({md_hook_cave_start_ + static_cast<uint32_t>(i), md_stub[i]});
            }
            out.push_back({0x0078u, static_cast<uint8_t>((md_hook_cave_start_ >> 24) & 0xFFu)});
            out.push_back({0x0079u, static_cast<uint8_t>((md_hook_cave_start_ >> 16) & 0xFFu)});
            out.push_back({0x007Au, static_cast<uint8_t>((md_hook_cave_start_ >> 8) & 0xFFu)});
            out.push_back({0x007Bu, static_cast<uint8_t>(md_hook_cave_start_ & 0xFFu)});
        }
        uint16_t new_csum = 0;
        if (compute_md_patched_checksum(md_hook_cave_start_, md_stub, new_csum)) {
            out.push_back({0x018Eu, static_cast<uint8_t>((new_csum >> 8) & 0xFFu)});
            out.push_back({0x018Fu, static_cast<uint8_t>(new_csum & 0xFFu)});
        }
    }

    if (out.size() <= 1) return;
    std::stable_sort(out.begin(), out.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    // Keep the last patch when multiple enabled cheats target the same ROM file offset
    size_t w = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        if (w > 0 && out[w - 1].first == out[i].first) {
            out[w - 1].second = out[i].second;
        } else {
            out[w++] = out[i];
        }
    }
    out.resize(w);
}

void CheatEngine::mark_enabled_rom_patches_applied() {
    for (auto& c : cheats_) {
        if (c.enabled && !c.rom_patches.empty()) {
            c.applied_rom = true;
        }
    }
    if (sys_ == SystemType::MegaDrive && md_hook_avail_) {
        std::vector<uint8_t> md_stub;
        if (build_md_wram_stub(md_stub, md_hook_cave_size_) && !md_stub.empty()) {
            md_hook_active_      = true;
            md_hook_slot_        = 0;
            md_hook_active_addr_ = md_hook_cave_start_;
            md_hook_active_len_  = static_cast<uint16_t>((md_stub.size() + 3u) & ~size_t{3});
        }
    }
}

void CheatEngine::recompute_active_live_count() {
    size_t n = 0;
    bool need_key = false;
    for (const auto& c : cheats_) {
        if (c.enabled && !c.live_ops.empty()) {
            ++n;
            for (const auto& op : c.live_ops) {
                if (op.kind == LiveCheatOpKind::CondKeypad) {
                    need_key = true;
                    break;
                }
            }
        }
    }
    active_live_count_  = n;
    active_live_keypad_ = need_key;
}

bool CheatEngine::flush_rom_word(hal::FpgaBus& fpga, const CheatRomPatch& ref) const {
    const uint32_t aligned = ref.sdram_addr & ~3u;
    alignas(4) uint8_t word[4]{};
    if (ref.has_orig_word) {
        std::memcpy(word, ref.orig_word, 4);
    } else {
        fpga.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
        if (fpga.read_block(4'000'000, hal::WordSize::Bits32, aligned, {word, 4}) != ESP_OK) {
            return false;
        }
        uint32_t irq_p = 0;
        if (fpga.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
            (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
            fpga.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            return false;
        }
    }
    for (const auto& c : cheats_) {
        if (!c.enabled || c.rom_patches.empty()) continue;
        for (const auto& p : c.rom_patches) {
            if ((p.sdram_addr & ~3u) == aligned) {
                word[p.sdram_addr & 3u] = p.new_byte;
            }
        }
    }
    return fpga.write_block(10'000'000, hal::WordSize::Bits32, aligned, {word, 4}) == ESP_OK;
}

bool CheatEngine::patch_sdram_byte(hal::FpgaBus& fpga, uint32_t sdram_addr, uint8_t value) {
    const uint32_t aligned = sdram_addr & ~3u;
    const uint32_t lane    = sdram_addr & 3u;
    alignas(4) uint8_t word[4]{};
    bool read_ok = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        fpga.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
        if (fpga.read_block(4'000'000, hal::WordSize::Bits32, aligned, {word, 4}) != ESP_OK) {
            continue;
        }
        uint32_t irq_p = 0;
        if (fpga.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
            (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
            fpga.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            continue;
        }
        read_ok = true;
        break;
    }
    if (!read_ok) return false;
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

bool CheatEngine::read_sram32(hal::FpgaBus& fpga, uint32_t fpga_addr, uint32_t& out_val) {
    alignas(4) uint8_t buf[4]{};
    fpga.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
    if (fpga.read_block(4'000'000, hal::WordSize::Bits32, fpga_addr & ~3u, {buf, 4}) != ESP_OK) {
        return false;
    }
    uint32_t irq_p = 0;
    if (fpga.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK &&
        (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
        fpga.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
        return false;
    }
    std::memcpy(&out_val, buf, 4);
    return true;
}

bool CheatEngine::write_sram32(hal::FpgaBus& fpga, uint32_t fpga_addr, uint32_t val) {
    alignas(4) uint8_t buf[4]{};
    std::memcpy(buf, &val, 4);
    return fpga.write_block(10'000'000, hal::WordSize::Bits32, fpga_addr & ~3u, {buf, 4}) == ESP_OK;
}

// --- GBA BIOS VBlank IRQ IWRAM Stub (Optimized ARM7TDMI Machine Codegen) ---
bool CheatEngine::build_gba_iwram_stub(std::vector<uint32_t>& out_words) const {
    out_words.clear();
    if (!gba_bios_.available) return false;

    bool any_iwram = false;
    for (const auto& c : cheats_) {
        if (c.enabled && !c.iwram_ops.empty()) { any_iwram = true; break; }
    }
    if (!any_iwram) return true; // Empty stub = disable hook

    // Prologue (7 words): save {r0-r4}, check REG_IF (0x04000202) bit 0 (VBlank IRQ only)
    out_words.reserve(gba_bios_.cave_words);
    out_words.push_back(0xE92D'001Fu); // 0: STMFD sp!, {r0-r4}
    out_words.push_back(0xE3A0'4301u); // 1: MOV   r4, #0x04000000 (IO base)
    out_words.push_back(0xE284'0C02u); // 2: ADD   r0, r4, #0x200
    out_words.push_back(0xE1D0'00B2u); // 3: LDRH  r0, [r0, #2]    (REG_IF)
    out_words.push_back(0xE310'0001u); // 4: TST   r0, #1          (VBlank?)
    const size_t beq_done_idx = out_words.size();
    out_words.push_back(0x0A00'0000u); // 5: BEQ   .done (patched below)
    out_words.push_back(0xE3A0'2403u); // 6: MOV   r2, #0x03000000 (IWRAM base)

    struct RegState {
        uint32_t cur_hi{0xFFFF'FFFFu}; // Cached base offset in r1 (0x0300_0000 + cur_hi)
        uint32_t cur_r0{0};            // Exact 32-bit value currently in r0
        bool     has_r0{false};
    };
    RegState rs{};

    auto get_base_for_byte = [](std::vector<uint32_t>& code, RegState& st,
                                uint32_t off, uint32_t& out_imm12) -> uint32_t {
        if (off < 0x1000u) {
            out_imm12 = off;
            return 2u; // r2 directly
        }
        if (st.cur_hi != 0xFFFF'FFFFu && off >= st.cur_hi && (off - st.cur_hi) < 0x1000u) {
            out_imm12 = off - st.cur_hi;
            return 1u; // reuse r1
        }
        const uint32_t page = off & 0x7000u;
        code.push_back(0xE282'1C00u | ((page >> 8) & 0xFFu)); // ADD r1, r2, #page
        st.cur_hi = page;
        out_imm12 = off - page;
        return 1u;
    };

    auto get_base_for_half = [](std::vector<uint32_t>& code, RegState& st,
                                uint32_t off, uint32_t& out_imm8) -> uint32_t {
        if (off < 0x100u) {
            out_imm8 = off;
            return 2u; // r2 directly
        }
        if (st.cur_hi != 0xFFFF'FFFFu && off >= st.cur_hi && (off - st.cur_hi) < 0x100u) {
            out_imm8 = off - st.cur_hi;
            return 1u; // reuse r1
        }
        const uint32_t blk = off & 0x7F00u;
        code.push_back(0xE282'1C00u | ((blk >> 8) & 0xFFu)); // ADD r1, r2, #blk
        st.cur_hi = blk;
        out_imm8 = off - blk;
        return 1u;
    };

    auto emit_simple_write = [&](std::vector<uint32_t>& code, RegState& st, const CheatLiveOp& op) {
        if (op.kind == LiveCheatOpKind::Write8) {
            const uint32_t off  = op.fpga_addr & 0x7FFFu;
            const uint32_t val8 = op.value & 0xFFu;
            uint32_t imm12 = 0;
            const uint32_t rb = get_base_for_byte(code, st, off, imm12);
            if (!st.has_r0 || (st.cur_r0 & 0xFFu) != val8) {
                code.push_back(0xE3A0'0000u | val8); // MOV r0, #val8
                st.cur_r0 = val8;
                st.has_r0 = true;
            }
            code.push_back(arm_strb(0u, rb, imm12));
        } else if (op.kind == LiveCheatOpKind::Write16) {
            const uint32_t off   = op.fpga_addr & 0x7FFEu;
            const uint16_t val16 = static_cast<uint16_t>(op.value & 0xFFFFu);
            uint32_t imm8 = 0;
            const uint32_t rb = get_base_for_half(code, st, off, imm8);
            if (!st.has_r0 || (st.cur_r0 & 0xFFFFu) != val16) {
                st.cur_r0 = emit_load_u16(code, 0u, val16, /*allow_mvn=*/true);
                st.has_r0 = true;
            }
            code.push_back(arm_strh(0u, rb, imm8));
        } else if (op.kind == LiveCheatOpKind::Write32) {
            const uint32_t off   = op.fpga_addr & 0x7FFCu;
            const uint32_t val32 = op.value;
            uint32_t imm12 = 0;
            const uint32_t rb = get_base_for_byte(code, st, off, imm12);
            if (!st.has_r0 || st.cur_r0 != val32) {
                emit_load_u32(code, 0u, val32);
                st.cur_r0 = val32;
                st.has_r0 = true;
            }
            code.push_back(arm_str(0u, rb, imm12));
        }
    };

    // Batch consecutive unconditional Write8/Write16/Write32 ops: deduplicate exact hits and
    // pick the shorter of spatial-locality vs value-grouped scheduling (reusing r1 and r0).
    std::vector<CheatLiveOp> write_batch;
    auto flush_write_batch = [&]() -> bool {
        if (write_batch.empty()) return true;

        auto norm_off = [](const CheatLiveOp& op) -> uint32_t {
            if (op.kind == LiveCheatOpKind::Write32) return op.fpga_addr & 0x7FFCu;
            if (op.kind == LiveCheatOpKind::Write16) return op.fpga_addr & 0x7FFEu;
            return op.fpga_addr & 0x7FFFu;
        };
        auto op_width = [](const CheatLiveOp& op) -> uint32_t {
            if (op.kind == LiveCheatOpKind::Write32) return 4u;
            if (op.kind == LiveCheatOpKind::Write16) return 2u;
            return 1u;
        };

        // Deduplicate exact same (kind, normalized_addr) keeping last enabled cheat's value
        std::vector<CheatLiveOp> dedup;
        dedup.reserve(write_batch.size());
        for (const auto& op : write_batch) {
            const uint32_t no = norm_off(op);
            bool replaced = false;
            for (auto& ex : dedup) {
                if (ex.kind == op.kind && norm_off(ex) == no) {
                    ex.value = op.value;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) dedup.push_back(op);
        }
        write_batch.clear();

        if (dedup.size() <= 1u) {
            for (const auto& op : dedup) emit_simple_write(out_words, rs, op);
            return out_words.size() + 2u <= gba_bios_.cave_words;
        }

        // Only reorder if no two distinct-width writes in the batch overlap in memory
        bool has_overlap = false;
        for (size_t i = 0; i < dedup.size() && !has_overlap; ++i) {
            const uint32_t a0 = norm_off(dedup[i]);
            const uint32_t a1 = a0 + op_width(dedup[i]);
            for (size_t j = i + 1; j < dedup.size(); ++j) {
                const uint32_t b0 = norm_off(dedup[j]);
                const uint32_t b1 = b0 + op_width(dedup[j]);
                if (a0 < b1 && b0 < a1) {
                    has_overlap = true;
                    break;
                }
            }
        }

        if (has_overlap) {
            for (const auto& op : dedup) emit_simple_write(out_words, rs, op);
            return out_words.size() + 2u <= gba_bios_.cave_words;
        }

        auto ord_spatial = dedup;
        std::stable_sort(ord_spatial.begin(), ord_spatial.end(),
                         [&](const CheatLiveOp& a, const CheatLiveOp& b) {
                             const uint32_t pa = norm_off(a) >> 8;
                             const uint32_t pb = norm_off(b) >> 8;
                             if (pa != pb) return pa < pb;
                             if (a.value != b.value) return a.value < b.value;
                             return norm_off(a) < norm_off(b);
                         });

        auto ord_value = dedup;
        std::stable_sort(ord_value.begin(), ord_value.end(),
                         [&](const CheatLiveOp& a, const CheatLiveOp& b) {
                             if (a.value != b.value) return a.value < b.value;
                             return norm_off(a) < norm_off(b);
                         });

        std::vector<uint32_t> code_a, code_b;
        RegState st_a = rs, st_b = rs;
        for (const auto& op : ord_spatial) emit_simple_write(code_a, st_a, op);
        for (const auto& op : ord_value)   emit_simple_write(code_b, st_b, op);

        if (code_b.size() < code_a.size()) {
            out_words.insert(out_words.end(), code_b.begin(), code_b.end());
            rs = st_b;
        } else {
            out_words.insert(out_words.end(), code_a.begin(), code_a.end());
            rs = st_a;
        }
        return out_words.size() + 2u <= gba_bios_.cave_words;
    };

    for (const auto& c : cheats_) {
        if (!c.enabled || c.iwram_ops.empty()) continue;

        struct BranchPatch { size_t idx; uint32_t cond; };
        std::vector<BranchPatch> pending_branches;

        for (size_t i = 0; i < c.iwram_ops.size(); ++i) {
            const auto& op = c.iwram_ops[i];
            const bool is_cond = (op.kind == LiveCheatOpKind::CondKeypad ||
                                  op.kind == LiveCheatOpKind::CondEq16 ||
                                  op.kind == LiveCheatOpKind::CondNe16);
            if (is_cond) {
                // Only emit conditional if a non-conditional action follows it
                bool has_action_ahead = false;
                for (size_t j = i + 1; j < c.iwram_ops.size(); ++j) {
                    auto k = c.iwram_ops[j].kind;
                    if (k != LiveCheatOpKind::CondKeypad && k != LiveCheatOpKind::CondEq16 &&
                        k != LiveCheatOpKind::CondNe16) {
                        has_action_ahead = true;
                        break;
                    }
                }
                if (!has_action_ahead) break;

                if (!flush_write_batch()) return false;

                if (op.kind == LiveCheatOpKind::CondKeypad) {
                    out_words.push_back(0xE284'0E13u); // ADD r0, r4, #0x130 (REG_KEYINPUT)
                    out_words.push_back(arm_ldrh(3u, 0u, 0u)); // LDRH r3, [r0, #0]
                    out_words.push_back(0xE3C3'3B3Fu); // BIC r3, r3, #0xFC00 (keep low 10 bits)
                    rs.cur_r0 = emit_load_u16(out_words, 0u, static_cast<uint16_t>(op.value & 0x03FFu), /*allow_mvn=*/false);
                    rs.has_r0 = true;
                    out_words.push_back(0xE153'0000u); // CMP r3, r0
                    pending_branches.push_back({out_words.size(), 0x1u}); // BNE .skip
                    out_words.push_back(0x1A00'0000u);
                } else {
                    uint32_t imm8 = 0;
                    const uint32_t rb = get_base_for_half(out_words, rs, op.fpga_addr & 0x7FFEu, imm8);
                    out_words.push_back(arm_ldrh(3u, rb, imm8)); // LDRH r3, [rb, #imm8]
                    const uint16_t cmp16 = static_cast<uint16_t>(op.value & 0xFFFFu);
                    if (!rs.has_r0 || rs.cur_r0 != cmp16) {
                        rs.cur_r0 = emit_load_u16(out_words, 0u, cmp16, /*allow_mvn=*/false);
                        rs.has_r0 = true;
                    }
                    out_words.push_back(0xE153'0000u); // CMP r3, r0
                    const uint32_t br_cond = (op.kind == LiveCheatOpKind::CondEq16) ? 0x1u : 0x0u; // BNE / BEQ
                    pending_branches.push_back({out_words.size(), br_cond});
                    out_words.push_back(br_cond << 28);
                }
                if (out_words.size() + 2u > gba_bios_.cave_words) return false;
                continue;
            }

            const bool is_simple_write = (op.kind == LiveCheatOpKind::Write8 ||
                                          op.kind == LiveCheatOpKind::Write16 ||
                                          op.kind == LiveCheatOpKind::Write32);
            if (is_simple_write && pending_branches.empty()) {
                write_batch.push_back(op);
                continue;
            }

            if (!flush_write_batch()) return false;

            if (is_simple_write) {
                emit_simple_write(out_words, rs, op);
            } else if (op.kind == LiveCheatOpKind::Or16 ||
                       op.kind == LiveCheatOpKind::And16 ||
                       op.kind == LiveCheatOpKind::Add16) {
                uint32_t imm8 = 0;
                const uint32_t rb = get_base_for_half(out_words, rs, op.fpga_addr & 0x7FFEu, imm8);
                out_words.push_back(arm_ldrh(3u, rb, imm8));
                const uint16_t v16 = static_cast<uint16_t>(op.value & 0xFFFFu);
                if (!rs.has_r0 || rs.cur_r0 != v16) {
                    emit_load_u16(out_words, 0u, v16, /*allow_mvn=*/false);
                }
                if (op.kind == LiveCheatOpKind::Or16)       out_words.push_back(0xE183'0000u); // ORR r0, r3, r0
                else if (op.kind == LiveCheatOpKind::And16) out_words.push_back(0xE003'0000u); // AND r0, r3, r0
                else                                        out_words.push_back(0xE083'0000u); // ADD r0, r3, r0
                out_words.push_back(arm_strh(0u, rb, imm8));
                rs.has_r0 = false;
            }

            if (!pending_branches.empty()) {
                const uint32_t target_addr = gba_bios_.cave_start + static_cast<uint32_t>(out_words.size()) * 4u;
                for (const auto& bp : pending_branches) {
                    const uint32_t pc_addr = gba_bios_.cave_start + static_cast<uint32_t>(bp.idx) * 4u;
                    out_words[bp.idx] = arm_branch(bp.cond, pc_addr, target_addr);
                }
                pending_branches.clear();
                // Always invalidate cached r1/r0 at a conditional merge point
                rs.cur_hi = 0xFFFF'FFFFu;
                rs.has_r0 = false;
            }

            if (out_words.size() + 2u > gba_bios_.cave_words) {
                return false; // Exceeds BIOS cave capacity
            }
        }
    }

    if (!flush_write_batch()) return false;

    // Epilogue (2 words): restore {r0-r4}, branch to original BIOS IRQ handler (e.g., 0x0128)
    const size_t done_idx      = out_words.size();
    const uint32_t done_addr   = gba_bios_.cave_start + static_cast<uint32_t>(done_idx) * 4u;
    const uint32_t beq_pc_addr = gba_bios_.cave_start + static_cast<uint32_t>(beq_done_idx) * 4u;
    out_words[beq_done_idx]    = arm_branch(0x0u, beq_pc_addr, done_addr); // BEQ .done

    out_words.push_back(0xE8BD'001Fu); // LDMFD sp!, {r0-r4}
    const uint32_t b_pc_addr = gba_bios_.cave_start + static_cast<uint32_t>(out_words.size()) * 4u;
    out_words.push_back(arm_branch(0xEu, b_pc_addr, gba_bios_.orig_irq_target)); // B orig_irq_target

    return out_words.size() <= gba_bios_.cave_words;
}

bool CheatEngine::flush_gba_iwram_hook(hal::FpgaBus& fpga) {
    if (sys_ != SystemType::GBA || !gba_bios_.available) return true;

    std::vector<uint32_t> stub;
    if (!build_gba_iwram_stub(stub)) return false;

    if (stub.empty()) {
        if (gba_bios_hook_active_) {
            alignas(4) uint32_t vec6 = gba_bios_.orig_vec6;
            fpga.write_block(10'000'000, hal::WordSize::Bits32, 0x1000'0018u,
                             {reinterpret_cast<const uint8_t*>(&vec6), 4});
            gba_bios_hook_active_ = false;
            ESP_LOGD(TAG, "GBA BIOS IWRAM VBlank hook disabled (restored vec6=0x%08lX)",
                     static_cast<unsigned long>(vec6));
        }
        return true;
    }

    // Write ARM7TDMI stub into unused BIOS tail first, then redirect IRQ vector 0x0018 -> cave_start
    const size_t byte_len = stub.size() * 4u;
    if (fpga.write_block(10'000'000, hal::WordSize::Bits32, 0x1000'0000u + gba_bios_.cave_start,
                         {reinterpret_cast<const uint8_t*>(stub.data()), byte_len}) != ESP_OK) {
        return false;
    }
    alignas(4) uint32_t jump_vec6 = arm_branch(0xEu, 0x0018u, gba_bios_.cave_start);
    if (fpga.write_block(10'000'000, hal::WordSize::Bits32, 0x1000'0018u,
                         {reinterpret_cast<const uint8_t*>(&jump_vec6), 4}) != ESP_OK) {
        return false;
    }
    gba_bios_hook_active_ = true;
    ESP_LOGD(TAG, "GBA BIOS IWRAM VBlank hook active (%u/%lu words @ 0x%04lX)",
             static_cast<unsigned>(stub.size()),
             static_cast<unsigned long>(gba_bios_.cave_words),
             static_cast<unsigned long>(gba_bios_.cave_start));
    return true;
}

// --- GB / GBC VBlank/IRQ WRAM+HRAM Hook (Run-Compressed + 3-Byte Table Fallback SM83 Codegen) ---
bool CheatEngine::build_gb_wram_stub(std::vector<GbPackedChunk>& out_chunks, uint16_t& out_entry) const {
    out_chunks.clear();
    out_entry = 0;
    if (!gb_hook_avail_ || gb_hook_epilogue_len_ == 0 || gb_hook_chunk_count_ == 0) return false;

    std::vector<GbWramOp> fixed_ops;
    std::array<std::vector<GbWramOp>, 8> banked_ops;
    bool any_banked = false;

    for (const auto& c : cheats_) {
        if (!c.enabled || c.gb_wram_ops.empty()) continue;
        for (const auto& op : c.gb_wram_ops) {
            if (!is_cgb_mode_ || op.addr < 0xD000u || op.addr >= 0xFF80u || op.wram_bank == 0) {
                fixed_ops.push_back(op);
            } else {
                banked_ops[op.wram_bank & 7u].push_back(op);
                any_banked = true;
            }
        }
    }

    if (fixed_ops.empty() && !any_banked) return true; // Empty stub = disable hook

    struct GbBankPlan {
        std::vector<std::vector<GbWramOp>> runs;     // Contiguous WRAM (0xC000..0xDFFF) runs of len >= 3
        std::vector<GbWramOp>              sc_wram;  // Scattered WRAM (0xC000..0xDFFF) ops (len 1..2)
        std::vector<GbWramOp>              sc_hram;  // HRAM (0xFF80..0xFFFE) ops (2B LDH)
        bool                               has_loop{false};
    };

    auto build_bank_plan = [](const std::vector<GbWramOp>& raw_ops) -> GbBankPlan {
        GbBankPlan plan{};
        // Deduplicate by address (last enabled cheat wins)
        std::vector<GbWramOp> dedup;
        dedup.reserve(raw_ops.size());
        for (const auto& op : raw_ops) {
            bool replaced = false;
            for (auto& ex : dedup) {
                if (ex.addr == op.addr) {
                    ex.value = op.value;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) dedup.push_back(op);
        }

        std::vector<GbWramOp> wram;
        wram.reserve(dedup.size());
        for (const auto& op : dedup) {
            if (op.addr >= 0xFF80u && op.addr <= 0xFFFEu) {
                plan.sc_hram.push_back(op);
            } else {
                wram.push_back(op);
            }
        }

        std::sort(wram.begin(), wram.end(),
                  [](const GbWramOp& a, const GbWramOp& b) { return a.addr < b.addr; });

        for (size_t i = 0; i < wram.size(); ) {
            size_t j = i + 1;
            while (j < wram.size() && wram[j].addr == static_cast<uint16_t>(wram[j - 1].addr + 1u)) {
                ++j;
            }
            const size_t run_len = j - i;
            if (run_len >= 3u) {
                std::vector<GbWramOp> run(wram.begin() + static_cast<ptrdiff_t>(i),
                                          wram.begin() + static_cast<ptrdiff_t>(j));
                for (size_t p = 0; p < run.size(); ) {
                    size_t q = p + 1;
                    while (q < run.size() && run[q].value == run[p].value) ++q;
                    if (q - p >= 7u) plan.has_loop = true;
                    p = q;
                }
                plan.runs.push_back(std::move(run));
            } else {
                for (size_t k = i; k < j; ++k) plan.sc_wram.push_back(wram[k]);
            }
            i = j;
        }

        std::stable_sort(plan.sc_wram.begin(), plan.sc_wram.end(),
                         [](const GbWramOp& a, const GbWramOp& b) { return a.value < b.value; });
        std::stable_sort(plan.sc_hram.begin(), plan.sc_hram.end(),
                         [](const GbWramOp& a, const GbWramOp& b) { return a.value < b.value; });
        return plan;
    };

    const GbBankPlan fixed_plan = build_bank_plan(fixed_ops);
    std::array<GbBankPlan, 8> banked_plans;
    bool any_hl_run = !fixed_plan.runs.empty();
    bool any_loop   = fixed_plan.has_loop;
    for (uint8_t b = 1; b <= 7; ++b) {
        if (!banked_ops[b].empty()) {
            banked_plans[b] = build_bank_plan(banked_ops[b]);
            if (!banked_plans[b].runs.empty()) any_hl_run = true;
            if (banked_plans[b].has_loop)      any_loop   = true;
        }
    }

    auto emit_load_a = [](std::vector<Sm83Insn>& insns, int& last_a, uint8_t val) {
        if (last_a == static_cast<int>(val)) return;
        if (val == 0u) {
            insns.push_back({{0xAFu}, 1}); // XOR A
        } else if (last_a >= 0 && static_cast<uint8_t>(last_a + 1) == val) {
            insns.push_back({{0x3Cu}, 1}); // INC A
        } else if (last_a >= 0 && static_cast<uint8_t>(last_a - 1) == val) {
            insns.push_back({{0x3Du}, 1}); // DEC A
        } else {
            insns.push_back({{0x3Eu, val}, 2}); // LD A, imm8
        }
        last_a = val;
    };

    // Emit contiguous WRAM runs using HL (uses B in fixed mode, C in CGB banked mode so B keeps SVBK)
    auto emit_bank_runs = [&](std::vector<Sm83Insn>& insns, int& last_a,
                              const std::vector<std::vector<GbWramOp>>& runs, bool use_c) {
        for (const auto& run : runs) {
            insns.push_back({{0x21u,
                              static_cast<uint8_t>(run[0].addr & 0xFFu),
                              static_cast<uint8_t>((run[0].addr >> 8) & 0xFFu)}, 3}); // LD HL, start
            for (size_t p = 0; p < run.size(); ) {
                size_t q = p + 1;
                while (q < run.size() && run[q].value == run[p].value) ++q;
                const size_t eq_len = q - p;
                const uint8_t v = run[p].value;

                if (eq_len >= 7u) {
                    emit_load_a(insns, last_a, v);
                    size_t rem_eq = eq_len;
                    while (rem_eq > 0) {
                        const uint8_t cnt = static_cast<uint8_t>(std::min<size_t>(rem_eq, 255u));
                        if (cnt >= 7u) {
                            if (!use_c) {
                                insns.push_back({{0x06u, cnt}, 2});                      // LD B, cnt
                                insns.push_back({{0x22u, 0x05u, 0x20u, 0xFCu}, 4});      // LD (HL+),A; DEC B; JR NZ,-4
                            } else {
                                insns.push_back({{0x0Eu, cnt}, 2});                      // LD C, cnt
                                insns.push_back({{0x22u, 0x0Du, 0x20u, 0xFCu}, 4});      // LD (HL+),A; DEC C; JR NZ,-4
                            }
                        } else {
                            for (uint8_t k = 0; k < cnt; ++k) insns.push_back({{0x22u}, 1}); // LD (HL+), A
                        }
                        rem_eq -= cnt;
                    }
                    p = q;
                } else if (eq_len >= 2u) {
                    emit_load_a(insns, last_a, v);
                    for (size_t k = 0; k < eq_len; ++k) {
                        insns.push_back({{0x22u}, 1}); // LD (HL+), A
                    }
                    p = q;
                } else {
                    if (last_a == static_cast<int>(v)) {
                        insns.push_back({{0x22u}, 1}); // LD (HL+), A (1B)
                    } else if (p + 1 < run.size() &&
                               (v == 0u || (last_a >= 0 && (static_cast<uint8_t>(last_a + 1) == v ||
                                                            static_cast<uint8_t>(last_a - 1) == v)))) {
                        emit_load_a(insns, last_a, v);
                        insns.push_back({{0x22u}, 1}); // 1B load A + 1B LD (HL+), A = 2B
                    } else {
                        insns.push_back({{0x36u, v}, 2}); // LD (HL), imm8 (preserves A)
                        if (p + 1 < run.size()) insns.push_back({{0x23u}, 1}); // INC HL
                    }
                    ++p;
                }
            }
        }
    };

    auto emit_scattered = [&](std::vector<Sm83Insn>& insns, int& last_a,
                              const std::vector<GbWramOp>& ops_a,
                              const std::vector<GbWramOp>& ops_b) {
        std::vector<GbWramOp> merged;
        merged.reserve(ops_a.size() + ops_b.size());
        merged.insert(merged.end(), ops_a.begin(), ops_a.end());
        merged.insert(merged.end(), ops_b.begin(), ops_b.end());
        std::stable_sort(merged.begin(), merged.end(),
                         [](const GbWramOp& a, const GbWramOp& b) { return a.value < b.value; });
        for (const auto& op : merged) {
            emit_load_a(insns, last_a, op.value);
            if (op.addr >= 0xFF80u && op.addr <= 0xFFFEu) {
                insns.push_back({{0xE0u, static_cast<uint8_t>(op.addr & 0xFFu)}, 2}); // LDH (a8), A
            } else {
                insns.push_back({{0xEAu,
                                  static_cast<uint8_t>(op.addr & 0xFFu),
                                  static_cast<uint8_t>((op.addr >> 8) & 0xFFu)}, 3}); // LD (nn), A
            }
        }
    };

    struct TableSeg {
        uint16_t              addr{0};
        std::vector<GbWramOp> ops; // 1..255 entries
    };

    auto build_insns = [&](const std::vector<TableSeg>& tbl_segs,
                           uint16_t tbl_helper_addr,
                           const std::vector<GbWramOp>& rem_fixed_sc_wram,
                           std::vector<Sm83Insn>& insns) -> bool {
        insns.clear();
        const bool use_tbl = !tbl_segs.empty();
        const bool need_bc = any_banked || any_loop || use_tbl;
        const bool need_de = use_tbl;
        const bool need_hl = any_hl_run || use_tbl;

        // Prologue: push registers on original WRAM bank before any SVBK change
        insns.push_back({{0xF5u}, 1});                 // PUSH AF
        if (need_bc) insns.push_back({{0xC5u}, 1});    // PUSH BC
        if (need_de) insns.push_back({{0xD5u}, 1});    // PUSH DE
        if (need_hl) insns.push_back({{0xE5u}, 1});    // PUSH HL

        int last_a = -1;
        if (!fixed_plan.runs.empty()) {
            emit_bank_runs(insns, last_a, fixed_plan.runs, /*use_c=*/false);
        }
        for (const auto& seg : tbl_segs) {
            if (seg.ops.empty() || seg.ops.size() > 255u) return false;
            insns.push_back({{0x21u,
                              static_cast<uint8_t>(seg.addr & 0xFFu),
                              static_cast<uint8_t>((seg.addr >> 8) & 0xFFu)}, 3}); // LD HL, tbl_addr
            insns.push_back({{0x06u, static_cast<uint8_t>(seg.ops.size())}, 2});   // LD B, count
            if (tbl_helper_addr != 0u) {
                insns.push_back({{0xCDu,
                                  static_cast<uint8_t>(tbl_helper_addr & 0xFFu),
                                  static_cast<uint8_t>((tbl_helper_addr >> 8) & 0xFFu)}, 3}); // CALL tbl_exec
            } else {
                // Inline atomic 9B 3-byte table loop:
                //   LD A,(HL+); LD E,A; LD A,(HL+); LD D,A; LD A,(HL+); LD (DE),A; DEC B; JR NZ,-9 (0xF7)
                insns.push_back({{0x2Au, 0x5Fu, 0x2Au, 0x57u, 0x2Au, 0x12u, 0x05u, 0x20u, 0xF7u}, 9});
            }
            last_a = -1;
        }
        if (!rem_fixed_sc_wram.empty() || !fixed_plan.sc_hram.empty()) {
            emit_scattered(insns, last_a, rem_fixed_sc_wram, fixed_plan.sc_hram);
        }

        if (any_banked) {
            // Save original SVBK in B (NOT on stack, as many CGB games place SP in 0xD000..0xDFFF)
            insns.push_back({{0xF0u, 0x70u}, 2}); // LDH A, (0x70) [SVBK]
            insns.push_back({{0x47u}, 1});        // LD B, A
            for (uint8_t b = 1; b <= 7; ++b) {
                if (banked_ops[b].empty()) continue;
                insns.push_back({{0x3Eu, b}, 2});     // LD A, bank
                insns.push_back({{0xE0u, 0x70u}, 2}); // LDH (0x70), A
                last_a = b;
                if (!banked_plans[b].runs.empty()) {
                    emit_bank_runs(insns, last_a, banked_plans[b].runs, /*use_c=*/true);
                }
                if (!banked_plans[b].sc_wram.empty() || !banked_plans[b].sc_hram.empty()) {
                    emit_scattered(insns, last_a, banked_plans[b].sc_wram, banked_plans[b].sc_hram);
                }
            }
            insns.push_back({{0x78u}, 1});        // LD A, B
            insns.push_back({{0xE0u, 0x70u}, 2}); // LDH (0x70), A (restore original SVBK before POPs)
        }

        // Epilogue: exact reverse POP order on original WRAM bank
        if (need_hl) insns.push_back({{0xE1u}, 1}); // POP HL
        if (need_de) insns.push_back({{0xD1u}, 1}); // POP DE
        if (need_bc) insns.push_back({{0xC1u}, 1}); // POP BC
        insns.push_back({{0xF1u}, 1});              // POP AF
        return append_sm83_epilogue_insns(gb_hook_epilogue_, gb_hook_epilogue_len_, insns);
    };

    auto serialize_table_seg = [](const TableSeg& seg) -> GbPackedChunk {
        GbPackedChunk tc{};
        tc.start = seg.addr;
        tc.bytes.reserve(seg.ops.size() * 3u);
        for (const auto& op : seg.ops) {
            tc.bytes.push_back(static_cast<uint8_t>(op.addr & 0xFFu));
            tc.bytes.push_back(static_cast<uint8_t>((op.addr >> 8) & 0xFFu));
            tc.bytes.push_back(op.value);
        }
        return tc;
    };

    auto try_pack_with_chunks = [&](const GbCaveChunk* chunks, uint8_t count) -> bool {
        if (count == 0) return false;

        // Pass 1: Compact inline run-compressed stub
        std::vector<Sm83Insn> insns;
        if (!build_insns({}, 0u, fixed_plan.sc_wram, insns)) return false;

        std::vector<Sm83PackedChunk> packed;
        uint16_t entry = 0;
        if (pack_sm83_insns_into_chunks(insns, chunks, count,
                                        gb_hook_vec_addr_, gb_hook_vec_patch_len_, packed, entry)) {
            out_chunks.clear();
            out_chunks.reserve(packed.size());
            for (auto& pc : packed) out_chunks.push_back({pc.start, std::move(pc.bytes)});
            out_entry = entry;
            return true;
        }

        // Pass 2: 3-byte data-table interpreter fallback when >= 8 scattered WRAM writes overflow inline
        if (fixed_plan.sc_wram.size() < 8u) return false;

        // Subcase 2a: Split the largest chunk into [code_part | table_part]
        {
            size_t best_ci = 0;
            for (size_t ci = 1; ci < count; ++ci) {
                if (chunks[ci].size > chunks[best_ci].size) best_ci = ci;
            }
            const uint16_t min_code_reserve = (count == 1u) ? 25u : 0u;
            if (chunks[best_ci].size >= static_cast<uint16_t>(min_code_reserve + 24u)) {
                const size_t max_entries = std::min<size_t>(
                    fixed_plan.sc_wram.size(),
                    static_cast<size_t>(chunks[best_ci].size - min_code_reserve) / 3u);
                if (max_entries >= 8u) {
                    const uint16_t tbl_bytes  = static_cast<uint16_t>(max_entries * 3u);
                    const uint16_t code_rem   = static_cast<uint16_t>(chunks[best_ci].size - tbl_bytes);
                    const uint16_t tbl_start  = static_cast<uint16_t>(chunks[best_ci].start + code_rem);

                    std::vector<TableSeg> segs;
                    size_t pos = 0;
                    uint16_t cur_addr = tbl_start;
                    while (pos < max_entries) {
                        const size_t cnt = std::min<size_t>(max_entries - pos, 255u);
                        segs.push_back({cur_addr, {fixed_plan.sc_wram.begin() + static_cast<ptrdiff_t>(pos),
                                                   fixed_plan.sc_wram.begin() + static_cast<ptrdiff_t>(pos + cnt)}});
                        cur_addr = static_cast<uint16_t>(cur_addr + cnt * 3u);
                        pos += cnt;
                    }
                    std::vector<GbWramOp> rem_sc(fixed_plan.sc_wram.begin() + static_cast<ptrdiff_t>(max_entries),
                                                 fixed_plan.sc_wram.end());

                    std::vector<GbCaveChunk> code_chunks;
                    code_chunks.reserve(count);
                    for (size_t ci = 0; ci < count; ++ci) {
                        if (ci == best_ci) {
                            if (code_rem >= 6u) code_chunks.push_back({chunks[ci].start, code_rem, chunks[ci].fill});
                        } else {
                            code_chunks.push_back(chunks[ci]);
                        }
                    }

                    std::vector<Sm83Insn> tbl_insns;
                    if (!code_chunks.empty() && build_insns(segs, 0u, rem_sc, tbl_insns) &&
                        pack_sm83_insns_into_chunks(tbl_insns, code_chunks.data(),
                                                    static_cast<uint8_t>(code_chunks.size()),
                                                    gb_hook_vec_addr_, gb_hook_vec_patch_len_, packed, entry)) {
                        out_chunks.clear();
                        out_chunks.reserve(packed.size() + segs.size());
                        for (auto& pc : packed) out_chunks.push_back({pc.start, std::move(pc.bytes)});
                        for (const auto& s : segs) out_chunks.push_back(serialize_table_seg(s));
                        out_entry = entry;
                        return true;
                    }
                }
            }
        }

        // Subcase 2b: Multi-chunk table allocation with shared 10-byte tbl_exec subroutine
        // (reclaims unused tail bytes of partially-filled table chunks back into code_chunks,
        //  and replaces 9B inline loops with 3B CALLs so even 5B/7B IRQ tails hold table calls!)
        if (count >= 2u) {
            static constexpr uint8_t kTblExecSub[10] = {
                0x2Au, 0x5Fu, 0x2Au, 0x57u, 0x2Au, 0x12u, 0x05u, 0x20u, 0xF7u, 0xC9u
            };
            std::vector<size_t> big_idxs;
            for (size_t ci = 0; ci < count; ++ci) {
                if (chunks[ci].size >= 24u) big_idxs.push_back(ci);
            }
            std::sort(big_idxs.begin(), big_idxs.end(),
                      [&](size_t a, size_t b) { return chunks[a].size > chunks[b].size; });

            const size_t max_t = std::min<size_t>(big_idxs.size(), 6u);
            for (size_t num_t = 1u; num_t <= max_t; ++num_t) {
                // Place 10B tbl_exec at start of first table chunk when num_t >= 2 (or whenever code chunks are tiny)
                for (int use_sub = 0; use_sub < 2; ++use_sub) {
                    if (use_sub == 0 && num_t >= 2u) continue; // Shared sub always wins for >=2 table chunks
                    const bool with_sub = (use_sub == 1);

                    uint16_t used_by_tbl[MAX_GB_CAVE_CHUNKS]{};
                    std::vector<TableSeg> segs;
                    uint16_t helper_addr = 0;
                    size_t pos = 0;

                    for (size_t k = 0; k < num_t && pos < fixed_plan.sc_wram.size(); ++k) {
                        const size_t ci = big_idxs[k];
                        const uint16_t hdr = (with_sub && k == 0) ? 10u : 0u;
                        if (chunks[ci].size < static_cast<uint16_t>(hdr + 18u)) break;
                        const size_t cap = std::min<size_t>(
                            static_cast<size_t>(chunks[ci].size - hdr) / 3u, 255u);
                        if (cap < 6u) break;
                        const size_t take = std::min<size_t>(cap, fixed_plan.sc_wram.size() - pos);
                        if (with_sub && k == 0) helper_addr = chunks[ci].start;
                        segs.push_back({static_cast<uint16_t>(chunks[ci].start + hdr),
                                        {fixed_plan.sc_wram.begin() + static_cast<ptrdiff_t>(pos),
                                         fixed_plan.sc_wram.begin() + static_cast<ptrdiff_t>(pos + take)}});
                        used_by_tbl[ci] = static_cast<uint16_t>(hdr + take * 3u);
                        pos += take;
                    }
                    if (segs.empty() || (with_sub && helper_addr == 0u)) continue;

                    std::vector<GbCaveChunk> code_chunks;
                    code_chunks.reserve(count);
                    for (size_t ci = 0; ci < count; ++ci) {
                        if (used_by_tbl[ci] == 0u) {
                            code_chunks.push_back(chunks[ci]);
                        } else if (chunks[ci].size > used_by_tbl[ci]) {
                            const uint16_t rem_sz = static_cast<uint16_t>(chunks[ci].size - used_by_tbl[ci]);
                            if (rem_sz >= 5u) {
                                code_chunks.push_back({
                                    static_cast<uint16_t>(chunks[ci].start + used_by_tbl[ci]),
                                    rem_sz, chunks[ci].fill});
                            }
                        }
                    }
                    if (code_chunks.empty()) continue;

                    std::vector<GbWramOp> rem_sc(fixed_plan.sc_wram.begin() + static_cast<ptrdiff_t>(pos),
                                                 fixed_plan.sc_wram.end());
                    std::vector<Sm83Insn> tbl_insns;
                    if (build_insns(segs, helper_addr, rem_sc, tbl_insns) &&
                        pack_sm83_insns_into_chunks(tbl_insns, code_chunks.data(),
                                                    static_cast<uint8_t>(code_chunks.size()),
                                                    gb_hook_vec_addr_, gb_hook_vec_patch_len_, packed, entry)) {
                        out_chunks.clear();
                        out_chunks.reserve(packed.size() + segs.size() + (with_sub ? 1u : 0u));
                        for (auto& pc : packed) out_chunks.push_back({pc.start, std::move(pc.bytes)});
                        for (size_t si = 0; si < segs.size(); ++si) {
                            GbPackedChunk tc = serialize_table_seg(segs[si]);
                            if (with_sub && si == 0) {
                                // Prepend 10-byte tbl_exec subroutine right before segment 0's data
                                GbPackedChunk combined{};
                                combined.start = helper_addr;
                                combined.bytes.reserve(10u + tc.bytes.size());
                                combined.bytes.insert(combined.bytes.end(), kTblExecSub, kTblExecSub + 10u);
                                combined.bytes.insert(combined.bytes.end(), tc.bytes.begin(), tc.bytes.end());
                                out_chunks.push_back(std::move(combined));
                            } else {
                                out_chunks.push_back(std::move(tc));
                            }
                        }
                        out_entry = entry;
                        return true;
                    }
                }
            }
        }

        return false;
    };

    // Prefer normal ROM caves first so the 0x0104..0x0133 boot splash stays untouched unless needed
    const bool has_logo_overflow = (gb_hook_chunk_count_ > 1u &&
                                    gb_hook_chunks_[gb_hook_chunk_count_ - 1u].start == 0x0104u &&
                                    gb_hook_chunks_[gb_hook_chunk_count_ - 1u].size == 48u);
    if (has_logo_overflow && try_pack_with_chunks(gb_hook_chunks_, static_cast<uint8_t>(gb_hook_chunk_count_ - 1u))) {
        return true;
    }
    return try_pack_with_chunks(gb_hook_chunks_, gb_hook_chunk_count_);
}

bool CheatEngine::flush_gb_wram_hook(hal::FpgaBus& fpga) {
    if ((sys_ != SystemType::GB && sys_ != SystemType::GBC) || !gb_hook_avail_) return true;

    std::vector<GbPackedChunk> packed;
    uint16_t entry_addr = 0;
    if (!build_gb_wram_stub(packed, entry_addr)) return false;

    auto write_hook_bytes = [&](uint16_t sm83_addr, const uint8_t* data, size_t len) -> bool {
        for (size_t i = 0; i < len; ++i) {
            if (!patch_sdram_byte(fpga, rom_sdram_base_ + sm83_addr + static_cast<uint32_t>(i), data[i])) {
                return false;
            }
        }
        return true;
    };

    const size_t patch_len = (gb_hook_vec_patch_len_ == 2u) ? 2u : 3u;

    if (packed.empty()) {
        if (gb_hook_active_) {
            write_hook_bytes(gb_hook_vec_addr_, gb_hook_orig_vec_, patch_len);
            gb_hook_active_ = false;
            ESP_LOGD(TAG, "GB/GBC IRQ WRAM hook disabled (restored 0x%04X: %02X %02X %02X)",
                     static_cast<unsigned>(gb_hook_vec_addr_),
                     gb_hook_orig_vec_[0], gb_hook_orig_vec_[1], gb_hook_orig_vec_[2]);
        }
        return true;
    }

    size_t total_written = 0;
    uint16_t dest_entry  = entry_addr;

    // Single large contiguous cave with 3-byte JP hook: ping-pong between two halves for zero-window atomic swap
    if (gb_hook_chunk_count_ == 1u && packed.size() == 1u && patch_len == 3u &&
        static_cast<size_t>(gb_hook_chunks_[0].size) >= packed[0].bytes.size() * 2u) {
        gb_hook_slot_ ^= 1u;
        const uint16_t half = static_cast<uint16_t>(gb_hook_chunks_[0].size / 2u);
        dest_entry = (gb_hook_slot_ == 0)
                         ? gb_hook_chunks_[0].start
                         : static_cast<uint16_t>(gb_hook_chunks_[0].start + half);
        if (!write_hook_bytes(dest_entry, packed[0].bytes.data(), packed[0].bytes.size())) {
            return false;
        }
        total_written = packed[0].bytes.size();
    } else {
        // Multi-chunk chained or tight single cave: briefly restore original vector while updating chunks atomically
        if (gb_hook_active_) {
            if (!write_hook_bytes(gb_hook_vec_addr_, gb_hook_orig_vec_, patch_len)) {
                return false;
            }
            esp_rom_delay_us(200); // Ensure any in-flight stub finishes before modifying cave chunks
        }
        for (const auto& pc : packed) {
            if (!write_hook_bytes(pc.start, pc.bytes.data(), pc.bytes.size())) {
                return false;
            }
            total_written += pc.bytes.size();
        }
    }

    uint8_t hook_jump[3]{};
    if (patch_len == 2u) {
        const int delta = static_cast<int>(dest_entry) - static_cast<int>(gb_hook_vec_addr_ + 2u);
        if (delta < -128 || delta > 127) return false;
        hook_jump[0] = 0x18u; // JR rel8
        hook_jump[1] = static_cast<uint8_t>(static_cast<int8_t>(delta));
    } else {
        hook_jump[0] = 0xC3u; // JP abs16
        hook_jump[1] = static_cast<uint8_t>(dest_entry & 0xFFu);
        hook_jump[2] = static_cast<uint8_t>((dest_entry >> 8) & 0xFFu);
    }
    if (!write_hook_bytes(gb_hook_vec_addr_, hook_jump, patch_len)) {
        return false;
    }

    gb_hook_active_ = true;
    ESP_LOGD(TAG, "GB/GBC IRQ WRAM hook active (vec=0x%04X -> 0x%04X, %u/%u B across %u/%u chunks)",
             static_cast<unsigned>(gb_hook_vec_addr_),
             static_cast<unsigned>(dest_entry),
             static_cast<unsigned>(total_written),
             static_cast<unsigned>(gb_hook_cave_size_),
             static_cast<unsigned>(packed.size()),
             static_cast<unsigned>(gb_hook_chunk_count_));
    return true;
}

// --- Sega Mega Drive / Genesis 68000 VBlank WRAM Hook (Zero-Register Inline MOVE Codegen) ---
bool CheatEngine::build_md_wram_stub(std::vector<uint8_t>& out_bytes, size_t max_bytes) const {
    out_bytes.clear();
    if (sys_ != SystemType::MegaDrive || !md_hook_avail_ || max_bytes < 12u) return false;

    // Collect enabled 68K WRAM ops, keeping the last enabled cheat at the end so overlapping
    // 8-bit/16-bit writes always preserve execution priority.
    std::vector<MdWramOp> ops;
    for (const auto& c : cheats_) {
        if (!c.enabled || c.md_wram_ops.empty()) continue;
        for (const auto& op : c.md_wram_ops) {
            for (auto it = ops.begin(); it != ops.end(); ++it) {
                if (it->addr == op.addr && it->is_16bit == op.is_16bit) {
                    ops.erase(it);
                    break;
                }
            }
            ops.push_back(op);
        }
    }
    if (ops.empty()) return true; // Empty stub = disable hook

    out_bytes.reserve(std::min<size_t>(max_bytes, ops.size() * 8u + 8u));
    auto emit_u16 = [&](uint16_t w) {
        out_bytes.push_back(static_cast<uint8_t>((w >> 8) & 0xFFu));
        out_bytes.push_back(static_cast<uint8_t>(w & 0xFFu));
    };

    for (const auto& op : ops) {
        // 68000 absolute short (xxx).W sign-extends $8000..$FFFF to $FFFF8000..$FFFFFFFF (68K WRAM),
        // saving 2 bytes per op; lower WRAM ($FF0000..$FF7FFF) uses absolute long (0x00FFxxxx).L.
        // Immediate MOVE instructions touch zero CPU registers and zero stack bytes!
        const bool   use_short = (op.addr >= 0x8000u);
        const size_t need      = (use_short ? 6u : 8u) + 6u; // +6 for trailing JMP (orig_vbl).L
        if (out_bytes.size() + need > max_bytes) {
            out_bytes.clear();
            return false;
        }
        if (op.is_16bit && (op.addr & 1u) == 0u) {
            if (use_short) {
                emit_u16(0x31FCu); // MOVE.W #imm16, (addr16).W
                emit_u16(op.value);
                emit_u16(op.addr);
            } else {
                emit_u16(0x33FCu); // MOVE.W #imm16, (0x00FFxxxx).L
                emit_u16(op.value);
                emit_u16(0x00FFu);
                emit_u16(op.addr);
            }
        } else {
            const uint16_t imm8 = static_cast<uint16_t>(op.value & 0xFFu);
            if (use_short) {
                emit_u16(0x11FCu); // MOVE.B #imm8, (addr16).W
                emit_u16(imm8);
                emit_u16(op.addr);
            } else {
                emit_u16(0x13FCu); // MOVE.B #imm8, (0x00FFxxxx).L
                emit_u16(imm8);
                emit_u16(0x00FFu);
                emit_u16(op.addr);
            }
        }
    }

    // Epilogue (6 bytes): JMP (md_hook_orig_vbl_).L
    emit_u16(0x4EF9u);
    emit_u16(static_cast<uint16_t>((md_hook_orig_vbl_ >> 16) & 0xFFFFu));
    emit_u16(static_cast<uint16_t>(md_hook_orig_vbl_ & 0xFFFFu));
    return out_bytes.size() <= max_bytes;
}

void CheatEngine::ensure_md_checksum_checked() const {
    if (md_csum_checked_) return;
    md_csum_checked_ = true;
    md_csum_valid_   = false;
    if (md_rom_path_.empty() || md_csum_end_ <= 0x0200u) return;

    ScopedFile fp(std::fopen(md_rom_path_.c_str(), "rb"));
    if (!fp || std::fseek(fp.get(), 0x0200, SEEK_SET) != 0) return;

    constexpr size_t kBufSz = 4096;
    std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[kBufSz]);
    if (!buf) return;

    uint32_t sum    = 0;
    uint32_t pos    = 0x0200u;
    uint32_t chunks = 0;
    while (pos < md_csum_end_) {
        const size_t want = std::min<size_t>(kBufSz, static_cast<size_t>(md_csum_end_ - pos));
        const size_t got  = std::fread(buf.get(), 1, want, fp.get());
        if (got < 2u) break;
        const size_t even_got = got & ~size_t{1};
        for (size_t i = 0; i < even_got; i += 2u) {
            sum += (static_cast<uint32_t>(buf[i]) << 8) | static_cast<uint32_t>(buf[i + 1u]);
        }
        pos += static_cast<uint32_t>(even_got);
        if (got < want) break;
        if ((++chunks & 15u) == 0u) {
            vTaskDelay(1);
        }
    }
    md_csum_valid_ = (pos == md_csum_end_) && ((sum & 0xFFFFu) == md_csum_orig_);
    ESP_LOGD(TAG, "MD ROM checksum check: calc=0x%04lX hdr=0x%04X end=0x%06lX valid=%d",
             static_cast<unsigned long>(sum & 0xFFFFu),
             static_cast<unsigned>(md_csum_orig_),
             static_cast<unsigned long>(md_csum_end_),
             md_csum_valid_ ? 1 : 0);
}

bool CheatEngine::compute_md_patched_checksum(uint32_t stub_addr, const std::vector<uint8_t>& stub_bytes,
                                              uint16_t& out_csum) const {
    if (sys_ != SystemType::MegaDrive || md_csum_end_ <= 0x0200u) return false;

    struct ByteDiff {
        uint32_t off;
        uint8_t  orig;
        uint8_t  val;
    };
    std::vector<ByteDiff> diffs;
    for (const auto& c : cheats_) {
        if (!c.enabled || c.rom_patches.empty()) continue;
        for (const auto& p : c.rom_patches) {
            if (p.file_off == 0x018Eu || p.file_off == 0x018Fu) {
                return false; // User cheat explicitly targets the checksum header itself
            }
            if (p.file_off >= 0x0200u && p.file_off < md_csum_end_) {
                diffs.push_back({p.file_off, p.orig_byte, p.new_byte});
            }
        }
    }
    if (!stub_bytes.empty() && !md_hook_uses_vec_table_) {
        for (size_t i = 0; i < stub_bytes.size(); ++i) {
            const uint32_t off = stub_addr + static_cast<uint32_t>(i);
            if (off >= 0x0200u && off < md_csum_end_) {
                diffs.push_back({off, md_hook_fill_, stub_bytes[i]});
            }
        }
    }

    if (diffs.empty()) {
        if (md_csum_checked_ && md_csum_valid_) {
            out_csum = md_csum_orig_;
            return true;
        }
        return false;
    }

    ensure_md_checksum_checked();
    if (!md_csum_valid_) return false;

    std::stable_sort(diffs.begin(), diffs.end(),
                     [](const ByteDiff& a, const ByteDiff& b) { return a.off < b.off; });
    size_t w = 0;
    for (size_t i = 0; i < diffs.size(); ++i) {
        if (w > 0 && diffs[w - 1].off == diffs[i].off) {
            diffs[w - 1].val = diffs[i].val;
        } else {
            diffs[w++] = diffs[i];
        }
    }
    diffs.resize(w);

    uint32_t delta = 0;
    for (const auto& d : diffs) {
        const uint32_t byte_diff = static_cast<uint32_t>(d.val) - static_cast<uint32_t>(d.orig);
        delta += ((d.off & 1u) == 0u) ? (byte_diff << 8) : byte_diff;
    }
    out_csum = static_cast<uint16_t>((static_cast<uint32_t>(md_csum_orig_) + delta) & 0xFFFFu);
    return true;
}

void CheatEngine::flush_md_checksum(hal::FpgaBus& fpga) {
    if (sys_ != SystemType::MegaDrive || md_csum_end_ <= 0x0200u) return;

    std::vector<uint8_t> active_stub;
    if (md_hook_active_ && md_hook_avail_) {
        build_md_wram_stub(active_stub, md_hook_cave_size_);
    }
    uint16_t new_csum = 0;
    if (!compute_md_patched_checksum(md_hook_active_addr_, active_stub, new_csum)) {
        return;
    }

    alignas(4) uint8_t word[4] = {
        md_csum_orig_word_[0],
        md_csum_orig_word_[1],
        static_cast<uint8_t>((new_csum >> 8) & 0xFFu),
        static_cast<uint8_t>(new_csum & 0xFFu),
    };
    // Preserve any enabled ROM patches targeting $018C or $018D in the same 32-bit word
    for (const auto& c : cheats_) {
        if (!c.enabled || c.rom_patches.empty()) continue;
        for (const auto& p : c.rom_patches) {
            if (p.file_off == 0x018Cu)      word[0] = p.new_byte;
            else if (p.file_off == 0x018Du) word[1] = p.new_byte;
        }
    }
    fpga.write_block(10'000'000, hal::WordSize::Bits32, rom_sdram_base_ + 0x018Cu, {word, 4});
}

bool CheatEngine::flush_md_wram_hook(hal::FpgaBus& fpga, bool core_halted) {
    if (sys_ != SystemType::MegaDrive || !md_hook_avail_) return true;

    std::vector<uint8_t> stub;
    if (!build_md_wram_stub(stub, md_hook_cave_size_)) return false;

    auto orig_cave_byte = [&](uint32_t off) -> uint8_t {
        if (md_hook_uses_vec_table_ && off >= 0x00C0u && off < 0x0100u) {
            return md_hook_orig_vec_cave_[off - 0x00C0u];
        }
        return md_hook_fill_;
    };

    auto write_cave_aligned = [&](uint32_t start_off, const uint8_t* data, size_t len) -> bool {
        const size_t padded = (len + 3u) & ~size_t{3};
        if (padded == 0) return true;
        std::vector<uint8_t> buf(padded);
        for (size_t i = 0; i < padded; ++i) {
            buf[i] = (i < len) ? data[i] : orig_cave_byte(start_off + static_cast<uint32_t>(i));
        }
        return fpga.write_block(10'000'000, hal::WordSize::Bits32,
                                rom_sdram_base_ + start_off, {buf.data(), buf.size()}) == ESP_OK;
    };

    auto restore_cave_aligned = [&](uint32_t start_off, size_t padded_len) -> bool {
        if (padded_len == 0) return true;
        std::vector<uint8_t> buf(padded_len);
        for (size_t i = 0; i < padded_len; ++i) {
            buf[i] = orig_cave_byte(start_off + static_cast<uint32_t>(i));
        }
        return fpga.write_block(10'000'000, hal::WordSize::Bits32,
                                rom_sdram_base_ + start_off, {buf.data(), buf.size()}) == ESP_OK;
    };

    auto write_vbl_vec = [&](uint32_t target_addr) -> bool {
        alignas(4) uint8_t vec[4] = {
            static_cast<uint8_t>((target_addr >> 24) & 0xFFu),
            static_cast<uint8_t>((target_addr >> 16) & 0xFFu),
            static_cast<uint8_t>((target_addr >> 8) & 0xFFu),
            static_cast<uint8_t>(target_addr & 0xFFu),
        };
        return fpga.write_block(10'000'000, hal::WordSize::Bits32,
                                rom_sdram_base_ + 0x0078u, {vec, 4}) == ESP_OK;
    };

    if (stub.empty()) {
        if (md_hook_active_) {
            write_vbl_vec(md_hook_orig_vbl_);
            // Only erase old cave bytes when 68000 is held in reset (CORE_HALT). While paused in-game,
            // leaving the old stub intact ensures a 68K paused mid-stub finishes its JMP orig_vbl cleanly on resume!
            if (core_halted) {
                restore_cave_aligned(md_hook_active_addr_, md_hook_active_len_);
            }
            md_hook_active_      = false;
            md_hook_active_addr_ = 0;
            md_hook_active_len_  = 0;
            ESP_LOGD(TAG, "MD 68K VBlank WRAM hook disabled (restored $000078=0x%08lX)",
                     static_cast<unsigned long>(md_hook_orig_vbl_));
        }
        return true;
    }

    const uint16_t padded_len = static_cast<uint16_t>((stub.size() + 3u) & ~size_t{3});
    const uint16_t half       = static_cast<uint16_t>((md_hook_cave_size_ / 2u) & ~3u);

    // Zero-window atomic ping-pong swap when cave >= 128 B and stub fits in one half
    if (!md_hook_uses_vec_table_ && md_hook_cave_size_ >= 128u && padded_len <= half) {
        const uint8_t  next_slot = (md_hook_active_ && !core_halted) ? static_cast<uint8_t>(md_hook_slot_ ^ 1u) : 0u;
        const uint32_t dest_addr = md_hook_cave_start_ + (next_slot ? half : 0u);
        const uint32_t prev_addr = md_hook_active_addr_;
        const uint16_t prev_len  = md_hook_active_len_;

        if (!write_cave_aligned(dest_addr, stub.data(), stub.size())) return false;
        if (!write_vbl_vec(dest_addr)) return false;
        // Defer erasing the previous ping-pong slot until CORE_HALT (restart) so a paused 68K PC inside
        // prev_addr cleanly exits via its trailing JMP orig_vbl on resume.
        if (core_halted && md_hook_active_ && prev_len > 0 && prev_addr != dest_addr) {
            restore_cave_aligned(prev_addr, prev_len);
        }
        md_hook_active_      = true;
        md_hook_slot_        = next_slot;
        md_hook_active_addr_ = dest_addr;
        md_hook_active_len_  = padded_len;
    } else {
        // Full-cave or 64 B vector-table fallback: briefly restore $000078 while rewriting cave
        if (md_hook_active_) {
            if (!write_vbl_vec(md_hook_orig_vbl_)) return false;
            const uint32_t prev_addr = md_hook_active_addr_;
            const uint16_t prev_len  = md_hook_active_len_;
            md_hook_active_      = false;
            md_hook_active_addr_ = 0;
            md_hook_active_len_  = 0;
            if (core_halted && (prev_len > padded_len || prev_addr != md_hook_cave_start_)) {
                restore_cave_aligned(prev_addr, prev_len);
            }
        }
        if (!write_cave_aligned(md_hook_cave_start_, stub.data(), stub.size())) return false;
        if (!write_vbl_vec(md_hook_cave_start_)) return false;
        md_hook_active_      = true;
        md_hook_slot_        = 0;
        md_hook_active_addr_ = md_hook_cave_start_;
        md_hook_active_len_  = padded_len;
    }

    ESP_LOGD(TAG, "MD 68K VBlank WRAM hook active ($000078 -> 0x%06lX, %u/%u B, orig=0x%08lX)",
             static_cast<unsigned long>(md_hook_active_addr_),
             static_cast<unsigned>(stub.size()),
             static_cast<unsigned>(md_hook_cave_size_),
             static_cast<unsigned long>(md_hook_orig_vbl_));
    return true;
}

void CheatEngine::sync_master_cheats(hal::FpgaBus* fpga) {
    bool any_non_master = false;
    for (const auto& c : cheats_) {
        if (c.supported && !c.is_master && c.enabled) {
            any_non_master = true;
            break;
        }
    }

    bool need_gba_flush   = false;
    bool need_gb_flush    = false;
    bool need_md_flush    = false;
    bool md_master_picked = false;
    std::vector<CheatRomPatch> to_flush;

    if (any_non_master) {
        ScopedFile shared_rom_fp;
        for (uint16_t midx : master_indices_) {
            if (sys_ == SystemType::MegaDrive && md_master_picked) break;
            if (is_enabled(midx)) {
                if (sys_ == SystemType::MegaDrive) md_master_picked = true;
                continue;
            }
            if (!shared_rom_fp && !rom_path_.empty()) {
                shared_rom_fp.reset(std::fopen(rom_path_.c_str(), "rb"));
            }
            CheatItem item{};
            if (!materialize_cheat(midx, item, shared_rom_fp.get()) || !item.supported) continue;
            item.enabled = true;
            cheats_.push_back(std::move(item));
            auto& c = cheats_.back();

            bool ok = true;
            if (!c.iwram_ops.empty()) {
                std::vector<uint32_t> test_stub;
                if (!build_gba_iwram_stub(test_stub)) ok = false;
                else need_gba_flush = true;
            }
            if (ok && !c.gb_wram_ops.empty()) {
                std::vector<GbPackedChunk> test_stub;
                uint16_t test_entry = 0;
                if (!build_gb_wram_stub(test_stub, test_entry)) ok = false;
                else need_gb_flush = true;
            }
            if (ok && !c.md_wram_ops.empty()) {
                std::vector<uint8_t> test_stub;
                if (!build_md_wram_stub(test_stub, md_hook_cave_size_)) ok = false;
                else need_md_flush = true;
            }
            if (!ok) {
                cheats_.pop_back();
                continue;
            }
            if (sys_ == SystemType::MegaDrive) md_master_picked = true;
            if (fpga && !c.rom_patches.empty()) {
                for (const auto& p : c.rom_patches) to_flush.push_back(p);
                c.applied_rom = true;
            }
        }
    } else {
        for (auto it = cheats_.begin(); it != cheats_.end();) {
            if (it->is_master) {
                if (!it->iwram_ops.empty())   need_gba_flush = true;
                if (!it->gb_wram_ops.empty()) need_gb_flush  = true;
                if (!it->md_wram_ops.empty()) need_md_flush  = true;
                if (fpga && !it->rom_patches.empty()) {
                    for (const auto& p : it->rom_patches) to_flush.push_back(p);
                }
                it = cheats_.erase(it);
            } else {
                ++it;
            }
        }
        if (cheats_.empty()) {
            std::vector<CheatItem>().swap(cheats_);
        }
    }

    if (fpga) {
        bool touched_md_vbl = false;
        for (size_t i = 0; i < to_flush.size(); ++i) {
            const uint32_t aligned = to_flush[i].sdram_addr & ~3u;
            if (sys_ == SystemType::MegaDrive && (to_flush[i].file_off & ~3u) == 0x0078u) {
                touched_md_vbl = true;
            }
            bool dup = false;
            for (size_t k = 0; k < i; ++k) {
                if ((to_flush[k].sdram_addr & ~3u) == aligned) { dup = true; break; }
            }
            if (!dup) flush_rom_word(*fpga, to_flush[i]);
        }
        if (need_gba_flush) flush_gba_iwram_hook(*fpga);
        if (need_gb_flush)  flush_gb_wram_hook(*fpga);
        if (need_md_flush || (touched_md_vbl && md_hook_active_)) {
            flush_md_wram_hook(*fpga);
        }
        if (sys_ == SystemType::MegaDrive && (!to_flush.empty() || need_md_flush)) {
            flush_md_checksum(*fpga);
        }
    }

    recompute_active_live_count();
}

bool CheatEngine::set_enabled(hal::FpgaBus* fpga, size_t idx, bool enable) {
    last_error_.clear();
    if (idx >= catalog_count_) {
        last_error_ = TRW("Invalid cheat", 35);
        return false;
    }

    if (!enable) {
        auto it = std::find_if(cheats_.begin(), cheats_.end(),
                               [idx](const CheatItem& c) { return c.catalog_index == idx; });
        if (it == cheats_.end()) return true;

        const bool was_master    = it->is_master;
        const bool had_iwram     = !it->iwram_ops.empty();
        const bool had_gb_wram   = !it->gb_wram_ops.empty();
        const bool had_md_wram   = !it->md_wram_ops.empty();
        const bool had_rom       = !it->rom_patches.empty();
        const bool need_md_csum  = (sys_ == SystemType::MegaDrive && (had_rom || had_md_wram));
        std::vector<CheatRomPatch> undo_patches = std::move(it->rom_patches);
        cheats_.erase(it);
        if (cheats_.empty()) {
            std::vector<CheatItem>().swap(cheats_);
        }

        if (fpga) {
            bool touched_md_vbl = false;
            for (size_t i = 0; i < undo_patches.size(); ++i) {
                const uint32_t aligned = undo_patches[i].sdram_addr & ~3u;
                if (sys_ == SystemType::MegaDrive && (undo_patches[i].file_off & ~3u) == 0x0078u) {
                    touched_md_vbl = true;
                }
                bool dup = false;
                for (size_t k = 0; k < i; ++k) {
                    if ((undo_patches[k].sdram_addr & ~3u) == aligned) { dup = true; break; }
                }
                if (!dup) flush_rom_word(*fpga, undo_patches[i]);
            }
            if (had_iwram)   flush_gba_iwram_hook(*fpga);
            if (had_gb_wram) flush_gb_wram_hook(*fpga);
            if (had_md_wram || (touched_md_vbl && md_hook_active_)) {
                flush_md_wram_hook(*fpga);
            }
        }

        if (!was_master) {
            sync_master_cheats(fpga);
        } else {
            recompute_active_live_count();
        }
        if (fpga && need_md_csum) {
            flush_md_checksum(*fpga);
        }
        if (active_live_count_ == 0) {
            std::vector<SnesWordPatch>().swap(snes_words_buf_);
        }
        return true;
    }

    if (is_enabled(idx)) return true;

    CheatItem item{};
    if (!materialize_cheat(idx, item) || !item.supported) {
        last_error_ = TRW("Cheat read failed", 35);
        return false;
    }
    item.enabled = true;
    const bool is_master    = item.is_master;
    const bool has_iwram    = !item.iwram_ops.empty();
    const bool has_gb_wram  = !item.gb_wram_ops.empty();
    const bool has_md_wram  = !item.md_wram_ops.empty();
    const bool has_rom      = !item.rom_patches.empty();
    const bool need_md_csum = (sys_ == SystemType::MegaDrive && (has_rom || has_md_wram));

    cheats_.push_back(std::move(item));

    // Validate VBlank hook capacity (both pre-game dry-run and live in-game!)
    if (has_iwram) {
        std::vector<uint32_t> test_stub;
        if (!build_gba_iwram_stub(test_stub)) {
            cheats_.pop_back();
            last_error_ = TRW("IWRAM cheat slot limit reached", 35);
            return false;
        }
    }
    if (has_gb_wram) {
        std::vector<GbPackedChunk> test_stub;
        uint16_t test_entry = 0;
        if (!build_gb_wram_stub(test_stub, test_entry)) {
            cheats_.pop_back();
            last_error_ = TRW("WRAM cheat slot limit reached", 35);
            return false;
        }
    }
    if (has_md_wram) {
        std::vector<uint8_t> test_stub;
        if (!build_md_wram_stub(test_stub, md_hook_cave_size_)) {
            cheats_.pop_back();
            last_error_ = TRW("WRAM cheat slot limit reached", 35);
            return false;
        }
    }

    if (fpga) {
        auto& c = cheats_.back();
        bool touched_md_vbl = false;
        if (!c.rom_patches.empty()) {
            for (size_t i = 0; i < c.rom_patches.size(); ++i) {
                const uint32_t aligned = c.rom_patches[i].sdram_addr & ~3u;
                if (sys_ == SystemType::MegaDrive && (c.rom_patches[i].file_off & ~3u) == 0x0078u) {
                    touched_md_vbl = true;
                }
                bool dup = false;
                for (size_t k = 0; k < i; ++k) {
                    if ((c.rom_patches[k].sdram_addr & ~3u) == aligned) { dup = true; break; }
                }
                if (!dup) flush_rom_word(*fpga, c.rom_patches[i]);
            }
            c.applied_rom = true;
        }
        if (has_iwram)   flush_gba_iwram_hook(*fpga);
        if (has_gb_wram) flush_gb_wram_hook(*fpga);
        if (has_md_wram || (touched_md_vbl && md_hook_active_)) {
            flush_md_wram_hook(*fpga);
        }
    }

    // Auto-manage MASTER codes: keep OFF by default, turn ON only while >=1 other cheat is enabled
    if (!is_master) {
        sync_master_cheats(fpga);
    } else {
        recompute_active_live_count();
    }
    if (fpga && need_md_csum) {
        flush_md_checksum(*fpga);
    }
    return true;
}

bool CheatEngine::toggle(hal::FpgaBus* fpga, size_t idx) {
    if (idx >= catalog_count_) return false;
    return set_enabled(fpga, idx, !is_enabled(idx));
}

void CheatEngine::disable_all(hal::FpgaBus* fpga) {
    bool had_iwram   = false;
    bool had_wram    = false;
    bool had_md_wram = false;
    const bool had_md_hook = md_hook_active_;
    std::vector<CheatRomPatch> to_restore;
    for (auto& c : cheats_) {
        if (!c.enabled) continue;
        if (!c.iwram_ops.empty())   had_iwram   = true;
        if (!c.gb_wram_ops.empty()) had_wram    = true;
        if (!c.md_wram_ops.empty()) had_md_wram = true;
        if (fpga && !c.rom_patches.empty()) {
            for (const auto& p : c.rom_patches) {
                to_restore.push_back(p);
            }
        }
    }
    std::vector<CheatItem>().swap(cheats_);
    std::vector<SnesWordPatch>().swap(snes_words_buf_);

    if (fpga) {
        for (size_t i = 0; i < to_restore.size(); ++i) {
            const uint32_t aligned = to_restore[i].sdram_addr & ~3u;
            bool dup = false;
            for (size_t k = 0; k < i; ++k) {
                if ((to_restore[k].sdram_addr & ~3u) == aligned) { dup = true; break; }
            }
            if (!dup) flush_rom_word(*fpga, to_restore[i]);
        }
        if (had_iwram   || gba_bios_hook_active_) flush_gba_iwram_hook(*fpga);
        if (had_wram    || gb_hook_active_)       flush_gb_wram_hook(*fpga);
        if (had_md_wram || had_md_hook)           flush_md_wram_hook(*fpga);
        if (sys_ == SystemType::MegaDrive && (!to_restore.empty() || had_md_wram || had_md_hook)) {
            flush_md_checksum(*fpga);
        }
    }
    active_live_count_  = 0;
    active_live_keypad_ = false;
    last_error_.clear();
}

size_t CheatEngine::apply_enabled_indices(hal::FpgaBus* fpga, const std::vector<uint16_t>& indices) {
    size_t applied = 0;
    bool need_gba_flush = false;
    bool need_gb_flush  = false;
    bool need_md_flush  = false;
    std::vector<CheatRomPatch> to_flush;

    ScopedFile shared_rom_fp;
    if (!indices.empty() && !rom_path_.empty()) {
        shared_rom_fp.reset(std::fopen(rom_path_.c_str(), "rb"));
    }

    for (uint16_t raw_idx : indices) {
        const size_t idx = raw_idx;
        if (idx >= catalog_count_ || is_enabled(idx)) continue;

        CheatItem item{};
        if (!materialize_cheat(idx, item, shared_rom_fp.get()) || !item.supported) continue;
        item.enabled = true;
        cheats_.push_back(std::move(item));
        auto& c = cheats_.back();

        bool ok = true;
        if (!c.iwram_ops.empty()) {
            std::vector<uint32_t> test_stub;
            if (!build_gba_iwram_stub(test_stub)) ok = false;
            else need_gba_flush = true;
        }
        if (ok && !c.gb_wram_ops.empty()) {
            std::vector<GbPackedChunk> test_stub;
            uint16_t test_entry = 0;
            if (!build_gb_wram_stub(test_stub, test_entry)) ok = false;
            else need_gb_flush = true;
        }
        if (ok && !c.md_wram_ops.empty()) {
            std::vector<uint8_t> test_stub;
            if (!build_md_wram_stub(test_stub, md_hook_cave_size_)) ok = false;
            else need_md_flush = true;
        }
        if (!ok) {
            cheats_.pop_back();
            continue;
        }
        if (fpga && !c.rom_patches.empty()) {
            for (const auto& p : c.rom_patches) {
                to_flush.push_back(p);
            }
            c.applied_rom = true;
        }
        ++applied;
    }

    if (fpga) {
        bool touched_md_vbl = false;
        for (size_t i = 0; i < to_flush.size(); ++i) {
            const uint32_t aligned = to_flush[i].sdram_addr & ~3u;
            if (sys_ == SystemType::MegaDrive && (to_flush[i].file_off & ~3u) == 0x0078u) {
                touched_md_vbl = true;
            }
            bool dup = false;
            for (size_t k = 0; k < i; ++k) {
                if ((to_flush[k].sdram_addr & ~3u) == aligned) { dup = true; break; }
            }
            if (!dup) flush_rom_word(*fpga, to_flush[i]);
        }
        if (need_gba_flush) flush_gba_iwram_hook(*fpga);
        if (need_gb_flush)  flush_gb_wram_hook(*fpga);
        if (need_md_flush || (touched_md_vbl && md_hook_active_)) {
            flush_md_wram_hook(*fpga);
        }
    }
    sync_master_cheats(fpga);
    if (fpga && sys_ == SystemType::MegaDrive && (!to_flush.empty() || need_md_flush)) {
        flush_md_checksum(*fpga);
    }
    return applied;
}

void CheatEngine::reapply_hardware_cheats(hal::FpgaBus& fpga) {
    std::vector<const CheatRomPatch*> to_flush;
    for (auto& c : cheats_) {
        if (c.enabled && !c.rom_patches.empty()) {
            for (const auto& p : c.rom_patches) {
                to_flush.push_back(&p);
            }
            c.applied_rom = true;
        }
    }
    for (size_t i = 0; i < to_flush.size(); ++i) {
        const uint32_t aligned = to_flush[i]->sdram_addr & ~3u;
        bool dup = false;
        for (size_t k = 0; k < i; ++k) {
            if ((to_flush[k]->sdram_addr & ~3u) == aligned) { dup = true; break; }
        }
        if (!dup) flush_rom_word(fpga, *to_flush[i]);
    }
    if (sys_ == SystemType::GBA && gba_bios_.available) {
        flush_gba_iwram_hook(fpga);
    }
    if ((sys_ == SystemType::GB || sys_ == SystemType::GBC) && gb_hook_avail_) {
        flush_gb_wram_hook(fpga);
    }
    if (sys_ == SystemType::MegaDrive) {
        if (md_hook_avail_) flush_md_wram_hook(fpga, /*core_halted=*/true);
        flush_md_checksum(fpga);
    }
}

void CheatEngine::tick_live_ram(hal::FpgaBus& fpga,
                                int32_t merged_gba_keyinput,
                                const std::function<void(bool)>& pause_core_cb) {
    if (active_live_count_ == 0) return;

    // jeremy.SNES exposes 128 KiB uncached WRAM at 0x4004_0000..0x4005_FFFF via a 32-bit-only
    // SramHostAdapter (writeStrobe = 0b1111). Group enabled byte writes by 4-byte aligned word,
    // verify unpaused first (0 us overhead when already matching), and only briefly pause the
    // 65816/APU (NOTIFY_FOCUS=0) for an atomic RMW on frames where at least one byte changed.
    if (sys_ == SystemType::SNES) {
        auto& words = snes_words_buf_;
        words.clear();
        for (const auto& c : cheats_) {
            if (!c.enabled || c.live_ops.empty()) continue;
            for (const auto& op : c.live_ops) {
                if (op.kind != LiveCheatOpKind::Write8) continue;
                const uint32_t aligned = op.fpga_addr & ~3u;
                const uint32_t lane    = op.fpga_addr & 3u;
                const uint8_t  byte_v  = static_cast<uint8_t>(op.value & 0xFFu);
                SnesWordPatch* wp = nullptr;
                for (auto& existing : words) {
                    if (existing.aligned == aligned) { wp = &existing; break; }
                }
                if (!wp) {
                    words.push_back({aligned, 0, {}, false});
                    wp = &words.back();
                }
                wp->mask |= static_cast<uint8_t>(1u << lane);
                wp->val[lane] = byte_v;
            }
        }
        if (words.empty()) return;

        bool any_dirty = false;
        for (auto& wp : words) {
            uint32_t cur = 0;
            if (!read_sram32(fpga, wp.aligned, cur)) continue;
            for (uint32_t b = 0; b < 4; ++b) {
                if ((wp.mask & (1u << b)) && (((cur >> (b * 8u)) & 0xFFu) != wp.val[b])) {
                    wp.dirty  = true;
                    any_dirty = true;
                    break;
                }
            }
        }
        if (!any_dirty) return;

        if (pause_core_cb) {
            pause_core_cb(true);
            esp_rom_delay_us(4); // Drain BytePortBridge posted WRAM queue
        }
        for (const auto& wp : words) {
            if (!wp.dirty) continue;
            uint32_t cur = 0;
            if (!read_sram32(fpga, wp.aligned, cur)) continue;
            for (uint32_t b = 0; b < 4; ++b) {
                if (wp.mask & (1u << b)) {
                    cur = (cur & ~(0xFFu << (b * 8u))) | (static_cast<uint32_t>(wp.val[b]) << (b * 8u));
                }
            }
            write_sram32(fpga, wp.aligned, cur);
        }
        if (pause_core_cb) {
            pause_core_cb(false);
        }
        return;
    }

    bool have_keypad = (merged_gba_keyinput >= 0);
    uint16_t gba_keyinput = have_keypad
                                ? static_cast<uint16_t>(merged_gba_keyinput & 0x03FF)
                                : 0x03FFu; // Active-low (1 = released)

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
