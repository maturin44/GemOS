#include "net/scraper.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"
#include "version.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sys/stat.h>
#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <png.h>

namespace gamebub::net {

static constexpr const char* TAG = "scraper";
static constexpr const char* TMP_PNG_PATH = "/sdcard/art/.tmp.png";

namespace {

struct ScopedLock {
    SemaphoreHandle_t mtx;
    explicit ScopedLock(SemaphoreHandle_t m) : mtx(m) {
        if (mtx) xSemaphoreTake(mtx, portMAX_DELAY);
    }
    ~ScopedLock() {
        if (mtx) xSemaphoreGive(mtx);
    }
    ScopedLock(const ScopedLock&) = delete;
    ScopedLock& operator=(const ScopedLock&) = delete;
};

// Streaming parser for GitHub git/trees JSON that extracts "path":"Named_Boxarts/*.png"
// and "path":"Named_Titles/*.png" using < 512 bytes of RAM.
struct TreeIndexCtx {
    FILE*  fp{nullptr};
    bool   write_ok{true};
    size_t count{0};

    enum class State { ScanKey, MatchPathKey, ScanColon, ScanQuote, CollectVal, Escape } state{State::ScanKey};
    char   key_buf[8]{};
    size_t key_pos{0};
    char   val_buf[240]{};
    size_t val_len{0};

    void feed(const char* data, size_t len) {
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
                        state = State::ScanKey;
                    } else if (key_pos < sizeof(key_buf)) {
                        key_buf[key_pos++] = c;
                    } else {
                        state = State::ScanKey;
                    }
                    break;
                case State::ScanColon:
                    if (c == ':') {
                        state = State::ScanQuote;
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
        if (!fp || !write_ok || val_len < 18) return;
        val_buf[val_len] = '\0';
        // Must end with ".png"
        if (std::strcmp(val_buf + val_len - 4, ".png") != 0) return;

        char kind = '\0';
        const char* name_start = nullptr;
        if (std::strncmp(val_buf, "Named_Boxarts/", 14) == 0) {
            kind = 'B';
            name_start = val_buf + 14;
        } else if (std::strncmp(val_buf, "Named_Titles/", 13) == 0) {
            kind = 'T';
            name_start = val_buf + 13;
        } else {
            return;
        }

        size_t name_len = (val_buf + val_len - 4) - name_start;
        if (name_len == 0 || std::memchr(name_start, '\n', name_len) != nullptr) return;
        if (std::fprintf(fp, "%c|%.*s\n", kind, static_cast<int>(name_len), name_start) < 0) {
            write_ok = false;
        } else {
            ++count;
        }
    }
};

esp_err_t tree_http_event_handler(esp_http_client_event_t* evt) {
    auto* ctx = static_cast<TreeIndexCtx*>(evt->user_data);
    if (!ctx) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if (esp_http_client_get_status_code(evt->client) == 200) {
            ctx->feed(static_cast<const char*>(evt->data), static_cast<size_t>(evt->data_len));
        }
    }
    return ESP_OK;
}

std::string normalize_roman_token(const std::string& tok) {
    if (tok == "ii")   return "2";
    if (tok == "iii")  return "3";
    if (tok == "iv")   return "4";
    if (tok == "v")    return "5";
    if (tok == "vi")   return "6";
    if (tok == "vii")  return "7";
    if (tok == "viii") return "8";
    if (tok == "ix")   return "9";
    if (tok == "x")    return "10";
    return tok;
}

// Tokenize title (already stripped of parenthetical/bracket tags) into normalized lowercase words.
std::vector<std::string> tokenize_title(const std::string& stripped) {
    std::vector<std::string> tokens;
    std::string cur;
    auto flush = [&]() {
        if (cur.empty()) return;
        if (cur != "the" && cur != "a" && cur != "an") {
            tokens.push_back(normalize_roman_token(cur));
        }
        cur.clear();
    };

    for (size_t i = 0; i < stripped.size(); ++i) {
        unsigned char uc = static_cast<unsigned char>(stripped[i]);
        if (std::isalnum(uc)) {
            cur.push_back(static_cast<char>(std::tolower(uc)));
        } else if (uc == '\'' || uc == '\xE2') {
            // Join apostrophes (e.g. "Link's" -> "links") instead of splitting
            continue;
        } else if (uc == '&') {
            flush();
            tokens.emplace_back("and");
        } else {
            flush();
        }
    }
    flush();

    // If stripping articles removed everything (e.g. a title that is literally "A"), keep raw alnum
    if (tokens.empty()) {
        std::string fallback;
        for (unsigned char uc : stripped) {
            if (std::isalnum(uc)) fallback.push_back(static_cast<char>(std::tolower(uc)));
        }
        if (!fallback.empty()) tokens.push_back(std::move(fallback));
    }
    return tokens;
}

std::string join_tokens_compact(const std::vector<std::string>& toks) {
    std::string out;
    for (const auto& t : toks) out += t;
    return out;
}

bool contains_ci(const std::string& haystack, const char* needle) {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || haystack.size() < nlen) return false;
    for (size_t i = 0; i + nlen <= haystack.size(); ++i) {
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
    // Replace underscores with spaces and collapse repeated spaces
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
    // Convert "The Legend of Zelda - Link's Awakening" -> "Legend of Zelda, The - Link's Awakening"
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

esp_err_t BoxArtScraper::start(DoneCallback on_done) {
    on_done_ = std::move(on_done);
    esp_log_level_set("esp-x509-crt-bundle", ESP_LOG_WARN);
    if (!state_mtx_)  state_mtx_  = xSemaphoreCreateMutex();
    if (!scrape_mtx_) scrape_mtx_ = xSemaphoreCreateMutex();
    if (!state_mtx_ || !scrape_mtx_) return ESP_ERR_NO_MEM;
    queue_ = xQueueCreate(24, sizeof(ScrapeJob));
    if (!queue_) return ESP_ERR_NO_MEM;
    BaseType_t ok = xTaskCreatePinnedToCore(&worker_task, "art_scraper", 12 * 1024, this, 4, nullptr, 0);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

bool BoxArtScraper::enqueue(core::SystemType sys, const char* rom_stem, bool high_priority) {
    if (!queue_ || !libretro_system_dir(sys) || !rom_stem || !rom_stem[0]) return false;
    std::string path = art_path_for(sys, rom_stem);
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) return false;

    {
        ScopedLock lock(state_mtx_);
        if (attempted_.count(path)) return false;
        if (attempted_.size() >= MAX_ATTEMPTED_CACHE) attempted_.clear();
        attempted_.insert(path);
    }

    ScrapeJob job{};
    job.system = sys;
    std::strncpy(job.rom_stem, rom_stem, sizeof(job.rom_stem) - 1);
    if (high_priority) {
        return xQueueSendToFront(queue_, &job, 0) == pdTRUE;
    }
    return xQueueSendToBack(queue_, &job, 0) == pdTRUE;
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

    bool ok = false;
    {
        ScopedLock lock(scrape_mtx_);
        ok = process_job(job);
    }
    {
        ScopedLock lock(state_mtx_);
        if (attempted_.size() >= MAX_ATTEMPTED_CACHE) attempted_.clear();
        attempted_.insert(art_path_for(sys, rom_stem));
    }
    return ok;
}

void BoxArtScraper::disconnect_now() {
    if (!queue_) return;
    ScrapeJob sentinel{};
    sentinel.system = core::SystemType::Unknown;
    xQueueSendToFront(queue_, &sentinel, 0);
}

void BoxArtScraper::worker_task(void* arg) {
    auto* self = static_cast<BoxArtScraper*>(arg);
    ScrapeJob job{};
    while (true) {
        // If TLS keep-alive is open, auto-close after 15s of no uncached fetches
        TickType_t wait_ticks = self->http_client_ ? pdMS_TO_TICKS(15000) : portMAX_DELAY;
        if (xQueueReceive(self->queue_, &job, wait_ticks) == pdTRUE) {
            if (job.system == core::SystemType::Unknown) {
                ScopedLock lock(self->scrape_mtx_);
                if (self->http_client_) {
                    ESP_LOGI(TAG, "Closing TLS keep-alive on sleep/launch");
                    self->reset_http_client();
                }
                continue;
            }
            bool ok = false;
            {
                ScopedLock lock(self->scrape_mtx_);
                ok = self->process_job(job);
            }
            if (self->on_done_) self->on_done_(art_path_for(job.system, job.rom_stem), ok);
        } else {
            ScopedLock lock(self->scrape_mtx_);
            if (self->http_client_) {
                ESP_LOGI(TAG, "Scraper idle 15s (or cached hits only), closing TLS keep-alive");
                self->reset_http_client();
            }
        }
    }
}

esp_err_t BoxArtScraper::http_event_handler(esp_http_client_event_t* evt) {
    auto* self = static_cast<BoxArtScraper*>(evt->user_data);
    if (!self) return ESP_OK;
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
    cfg.timeout_ms            = 8000;
    cfg.buffer_size           = 8192;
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

bool BoxArtScraper::download_to_file(const std::string& url, const char* tmp_path) {
    mkdir("/sdcard/art", 0755);

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!ensure_http_client(url)) return false;

        dl_ctx_.fp       = std::fopen(tmp_path, "wb");
        dl_ctx_.total    = 0;
        dl_ctx_.write_ok = true;
        if (!dl_ctx_.fp) return false;

        esp_err_t err = esp_http_client_perform(http_client_);
        int status    = esp_http_client_get_status_code(http_client_);
        std::fclose(dl_ctx_.fp);
        dl_ctx_.fp = nullptr;

        if (err == ESP_OK && status == 200 && dl_ctx_.write_ok && dl_ctx_.total > 64) {
            ESP_LOGI(TAG, "HTTP 200 (%u bytes): %s", static_cast<unsigned>(dl_ctx_.total), url.c_str());
            return true;
        }

        std::remove(tmp_path);

        // If the server returned a clean HTTP error (e.g. 404), keep the TLS connection alive
        if (err == ESP_OK && status > 0) {
            ESP_LOGD(TAG, "HTTP %d: %s", status, url.c_str());
            return false;
        }

        // Transport/socket dropped: reset persistent handle and retry once
        ESP_LOGW(TAG, "Transport err (%s), resetting keep-alive client", esp_err_to_name(err));
        reset_http_client();
    }
    return false;
}

bool BoxArtScraper::ensure_system_index(core::SystemType sys, const std::string& gh_repo, std::string& out_index_path) {
    const std::string sys_dir = std::string("/sdcard/art/") + short_system_dir(sys);
    out_index_path = sys_dir + "/.index.txt";

    struct stat st{};
    if (stat(out_index_path.c_str(), &st) == 0 && st.st_size > 128) {
        return true;
    }

    {
        ScopedLock lock(state_mtx_);
        if (index_failed_.count(static_cast<uint8_t>(sys))) return false;
    }

    mkdir("/sdcard/art", 0755);
    mkdir(sys_dir.c_str(), 0755);

    const std::string tmp_idx = out_index_path + ".tmp";
    const std::string api_url = "https://api.github.com/repos/libretro-thumbnails/" + gh_repo +
                                "/git/trees/master?recursive=1";

    TreeIndexCtx ctx{};
    ctx.fp = std::fopen(tmp_idx.c_str(), "wb");
    if (!ctx.fp) return false;

    esp_http_client_config_t cfg{};
    cfg.url                   = api_url.c_str();
    cfg.event_handler         = &tree_http_event_handler;
    cfg.user_data             = &ctx;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.timeout_ms            = 12000;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 1024;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 3;
    cfg.user_agent            = "GemOS/" GEM_OS_VERSION;

    ESP_LOGI(TAG, "Fetching thumbnail index for %s...", gh_repo.c_str());
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    bool ok = false;
    if (client) {
        esp_err_t err = esp_http_client_perform(client);
        int status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        ok = (err == ESP_OK && status == 200 && ctx.write_ok && ctx.count > 0);
        if (!ok) {
            ESP_LOGW(TAG, "Index fetch failed for %s (err=%s, status=%d, count=%u)",
                     gh_repo.c_str(), esp_err_to_name(err), status, static_cast<unsigned>(ctx.count));
        }
    }
    std::fclose(ctx.fp);

    if (ok) {
        std::remove(out_index_path.c_str());
        if (std::rename(tmp_idx.c_str(), out_index_path.c_str()) == 0) {
            ESP_LOGI(TAG, "Cached %u thumbnail entries for %s", static_cast<unsigned>(ctx.count), gh_repo.c_str());
            return true;
        }
    }
    std::remove(tmp_idx.c_str());
    {
        ScopedLock lock(state_mtx_);
        index_failed_.insert(static_cast<uint8_t>(sys));
    }
    return false;
}

bool BoxArtScraper::find_best_index_match(const std::string& index_path, const char* rom_stem,
                                          std::string& out_folder, std::string& out_name) const {
    core::ScopedFile f(std::fopen(index_path.c_str(), "rb"));
    if (!f) return false;

    const std::string query_raw(rom_stem ? rom_stem : "");
    const std::string query_stripped = strip_tags(query_raw);
    const std::vector<std::string> q_toks = tokenize_title(query_stripped);
    if (q_toks.empty()) return false;
    const std::string q_compact = join_tokens_compact(q_toks);

    const bool q_wants_beta  = contains_ci(query_raw, "beta");
    const bool q_wants_proto = contains_ci(query_raw, "proto");
    const bool q_wants_demo  = contains_ci(query_raw, "demo");
    const bool q_wants_unl   = contains_ci(query_raw, "unl") || contains_ci(query_raw, "pirate");

    int best_score = 0;
    char best_kind = '\0';
    std::string best_name;

    char line[256];
    while (std::fgets(line, sizeof(line), f.get())) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len < 3 || line[1] != '|') continue;

        char kind = line[0];
        const char* cname_cstr = line + 2;
        std::string cname(cname_cstr, len - 2);
        std::string cstripped = strip_tags(cname);
        std::vector<std::string> c_toks = tokenize_title(cstripped);
        if (c_toks.empty()) continue;

        // Compute token overlap (each query token matched at most once)
        int matched = 0;
        uint32_t used_mask = 0;
        for (const auto& qt : q_toks) {
            for (size_t ci = 0; ci < c_toks.size() && ci < 32; ++ci) {
                if (used_mask & (1u << ci)) continue;
                if (qt == c_toks[ci]) {
                    used_mask |= (1u << ci);
                    ++matched;
                    break;
                }
            }
        }
        if (matched == 0) continue;

        // Base Dice/F1 similarity scaled 0..1000
        int score = (2000 * matched) / static_cast<int>(q_toks.size() + c_toks.size());

        // Exact normalized title match gets a strong boost
        const std::string c_compact = join_tokens_compact(c_toks);
        if (q_compact == c_compact) {
            score += 300;
        } else if (matched == static_cast<int>(q_toks.size()) && q_toks.size() >= 2) {
            // All query words are present in candidate (e.g. "Pokemon Red" -> "Pokemon - Red Version")
            score += 180;
            // Prefer candidates with fewer extraneous words
            int extra = static_cast<int>(c_toks.size()) - matched;
            score -= std::min(extra * 25, 150);
        } else if (c_compact.size() >= 6 && q_compact.size() >= 6 &&
                   (c_compact.find(q_compact) != std::string::npos ||
                    q_compact.find(c_compact) != std::string::npos)) {
            score += 100;
        }

        // Must meet a high base similarity before applying region/folder tie-breakers
        if (score < 760) continue;

        // Prefer Named_Boxarts over Named_Titles
        if (kind == 'B') score += 40;

        // Region preference tie-breakers
        if (contains_ci(cname, "(USA)"))             score += 30;
        else if (contains_ci(cname, "(USA, Europe)")) score += 28;
        else if (contains_ci(cname, "(World)"))       score += 24;
        else if (contains_ci(cname, "(Europe)"))      score += 16;
        else if (contains_ci(cname, "(Japan, USA)"))  score += 18;
        else if (contains_ci(cname, "(Japan)"))       score += 8;

        // Penalize prototypes/betas/demos/unlicensed unless requested by the ROM filename
        if (!q_wants_beta  && contains_ci(cname, "(Beta"))   score -= 60;
        if (!q_wants_proto && contains_ci(cname, "(Proto"))  score -= 60;
        if (!q_wants_demo  && contains_ci(cname, "(Demo"))   score -= 60;
        if (!q_wants_unl   && (contains_ci(cname, "(Unl)") || contains_ci(cname, "(Pirate)"))) score -= 50;
        if (contains_ci(cname, "(Virtual Console)")) score -= 20;

        if (score > best_score) {
            best_score = score;
            best_kind  = kind;
            best_name  = std::move(cname);
        }
    }

    if (best_score < 760 || best_name.empty()) return false;
    out_folder = (best_kind == 'B') ? "Named_Boxarts" : "Named_Titles";
    out_name   = std::move(best_name);
    ESP_LOGI(TAG, "Fuzzy match '%s' -> %s/%s (score=%d)",
             query_raw.c_str(), out_folder.c_str(), out_name.c_str(), best_score);
    return true;
}

bool BoxArtScraper::stream_decode_resize_save(const char* tmp_png_path, const std::string& out_path) {
    FILE* volatile fp = std::fopen(tmp_png_path, "rb");
    if (!fp) return false;

    const std::string tmp_out = out_path + ".tmp";
    FILE* volatile out = nullptr;
    uint8_t* volatile row_buf = nullptr;
    uint16_t* volatile out_row = nullptr;

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) { std::fclose(fp); return false; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, nullptr, nullptr); std::fclose(fp); return false; }

    auto cleanup = [&](bool remove_tmp) {
        if (row_buf) { std::free(row_buf); row_buf = nullptr; }
        if (out_row) { std::free(out_row); out_row = nullptr; }
        if (out)     { std::fclose(out); out = nullptr; }
        png_destroy_read_struct(&png, &info, nullptr);
        if (fp)      { std::fclose(fp); fp = nullptr; }
        if (remove_tmp) std::remove(tmp_out.c_str());
    };

    if (setjmp(png_jmpbuf(png))) {
        ESP_LOGW(TAG, "libpng decode error for %s", out_path.c_str());
        cleanup(true);
        return false;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    uint32_t src_w = png_get_image_width(png, info);
    uint32_t src_h = png_get_image_height(png, info);
    int color_type = png_get_color_type(png, info);
    int bit_depth  = png_get_bit_depth(png, info);
    if (src_w == 0 || src_h == 0 || src_w > 2048 || png_get_interlace_type(png, info) != PNG_INTERLACE_NONE) {
        ESP_LOGW(TAG, "Unsupported PNG (%lux%lu, interlace=%d)",
                 static_cast<unsigned long>(src_w), static_cast<unsigned long>(src_h),
                 png_get_interlace_type(png, info));
        cleanup(true);
        return false;
    }

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    png_read_update_info(png, info);

    if (png_get_channels(png, info) != 3) {
        cleanup(true);
        return false;
    }

    float scale = std::min(static_cast<float>(TARGET_W) / src_w, static_cast<float>(TARGET_H) / src_h);
    uint16_t dst_w = std::max<uint16_t>(1, static_cast<uint16_t>(src_w * scale));
    uint16_t dst_h = std::max<uint16_t>(1, static_cast<uint16_t>(src_h * scale));

    row_buf = static_cast<uint8_t*>(std::malloc(png_get_rowbytes(png, info)));
    out_row = static_cast<uint16_t*>(std::malloc(static_cast<size_t>(dst_w) * sizeof(uint16_t)));
    if (!row_buf || !out_row) {
        cleanup(true);
        return false;
    }

    size_t slash = out_path.find_last_of('/');
    if (slash != std::string::npos) mkdir(out_path.substr(0, slash).c_str(), 0755);

    out = std::fopen(tmp_out.c_str(), "wb");
    if (!out) {
        cleanup(true);
        return false;
    }

    ArtHeader hdr{ {'G','B','A','R'}, dst_w, dst_h };
    bool write_ok = (std::fwrite(&hdr, sizeof(hdr), 1, out) == 1);

    uint16_t next_dst_y = 0;
    for (uint32_t sy = 0; sy < src_h && write_ok; ++sy) {
        png_read_row(png, row_buf, nullptr);
        while (next_dst_y < dst_h && ((static_cast<uint32_t>(next_dst_y) * src_h) / dst_h) == sy) {
            for (uint16_t dx = 0; dx < dst_w; ++dx) {
                uint32_t sx = (static_cast<uint32_t>(dx) * src_w) / dst_w;
                const uint8_t* p = row_buf + sx * 3;
                out_row[dx] = rev4::rgb888_to_argb1555(p[0], p[1], p[2], true);
            }
            if (std::fwrite(out_row, sizeof(uint16_t), dst_w, out) != dst_w) {
                write_ok = false;
                break;
            }
            ++next_dst_y;
        }
    }

    cleanup(!write_ok);
    if (!write_ok) return false;

    std::remove(out_path.c_str());
    if (std::rename(tmp_out.c_str(), out_path.c_str()) != 0) {
        std::remove(tmp_out.c_str());
        return false;
    }
    ESP_LOGI(TAG, "Cached box art: %s (%ux%u)", out_path.c_str(), dst_w, dst_h);
    return true;
}

bool BoxArtScraper::process_job(const ScrapeJob& job) {
    const char* sys_dir = libretro_system_dir(job.system);
    if (!sys_dir) return false;

    std::string exact   = sanitize_libretro_name(job.rom_stem);
    std::string base    = sanitize_libretro_name(strip_tags(job.rom_stem));
    std::string shifted = sanitize_libretro_name(shift_leading_article(strip_tags(job.rom_stem)));

    std::vector<std::string> fast_candidates;
    auto add_unique = [&](std::vector<std::string>& list, const std::string& s) {
        if (!s.empty() && std::find(list.begin(), list.end(), s) == list.end()) {
            list.push_back(s);
        }
    };

    // Stage 1: Fast direct hits (exact No-Intro name & top canonical region suffixes)
    add_unique(fast_candidates, exact);
    if (!base.empty()) {
        add_unique(fast_candidates, base + " (USA)");
        add_unique(fast_candidates, base + " (USA, Europe)");
        add_unique(fast_candidates, base + " (World)");
    }
    if (!shifted.empty()) {
        add_unique(fast_candidates, shifted + " (USA)");
        add_unique(fast_candidates, shifted + " (USA, Europe)");
        add_unique(fast_candidates, shifted + " (World)");
    }

    std::string gh_repo = sys_dir;
    for (char& c : gh_repo) if (c == ' ') c = '_';

    auto try_download = [&](const char* folder, const std::string& name) {
        std::string url = "https://raw.githubusercontent.com/libretro-thumbnails/" + gh_repo +
                          "/master/" + folder + "/" + url_encode(name) + ".png";
        return download_to_file(url, TMP_PNG_PATH);
    };

    bool got = false;
    for (const auto& cand : fast_candidates) {
        if (try_download("Named_Boxarts", cand)) {
            got = true;
            break;
        }
    }

    // Stage 2: Smart fuzzy match against cached per-system Libretro index
    if (!got) {
        std::string index_path;
        if (ensure_system_index(job.system, gh_repo, index_path)) {
            std::string match_folder, match_name;
            if (find_best_index_match(index_path, job.rom_stem, match_folder, match_name)) {
                got = try_download(match_folder.c_str(), match_name);
            }
        } else {
            // Fallback when offline/rate-limited for index API: try broader direct variants
            std::vector<std::string> fallback;
            if (!base.empty()) {
                add_unique(fallback, base + " (Europe)");
                add_unique(fallback, base + " (Japan)");
                add_unique(fallback, base);
            }
            if (!shifted.empty()) {
                add_unique(fallback, shifted + " (Europe)");
                add_unique(fallback, shifted);
            }
            for (const auto& cand : fallback) {
                if (try_download("Named_Boxarts", cand)) { got = true; break; }
            }
            if (!got) {
                for (const auto& cand : fast_candidates) {
                    if (try_download("Named_Titles", cand)) { got = true; break; }
                }
            }
        }
    }

    bool saved = false;
    if (got) {
        saved = stream_decode_resize_save(TMP_PNG_PATH, art_path_for(job.system, job.rom_stem));
        std::remove(TMP_PNG_PATH);
    } else {
        ESP_LOGI(TAG, "No box art match found for '%s'", job.rom_stem);
    }
    return saved;
}

} // namespace gamebub::net
