#include "net/scraper.hpp"
#include "hal/board_rev4.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>
#include <sys/stat.h>
#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <png.h>

namespace gamebub::net {

static constexpr const char* TAG = "scraper";
static constexpr const char* TMP_PNG_PATH = "/sdcard/art/.tmp.png";

const char* BoxArtScraper::libretro_system_dir(core::SystemType sys) {
    switch (sys) {
        case core::SystemType::GB:   return "Nintendo - Game Boy";
        case core::SystemType::GBC:  return "Nintendo - Game Boy Color";
        case core::SystemType::GBA:  return "Nintendo - Game Boy Advance";
        case core::SystemType::NES:  return "Nintendo - Nintendo Entertainment System";
        case core::SystemType::SNES: return "Nintendo - Super Nintendo Entertainment System";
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
        default: return "other";
    }
}

std::string BoxArtScraper::strip_extension(const char* filename) {
    std::string s(filename);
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
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front()))) out.erase(out.begin());
    return out;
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
    queue_ = xQueueCreate(24, sizeof(ScrapeJob));
    if (!queue_) return ESP_ERR_NO_MEM;
    BaseType_t ok = xTaskCreatePinnedToCore(&worker_task, "art_scraper", 12 * 1024, this, 4, nullptr, 0);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

bool BoxArtScraper::enqueue(core::SystemType sys, const char* rom_stem, bool high_priority) {
    if (!queue_ || !libretro_system_dir(sys)) return false;
    std::string path = art_path_for(sys, rom_stem);
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) return false;
    if (attempted_.count(path)) return false;
    attempted_.insert(path);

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
    if (!libretro_system_dir(sys)) return false;
    if (is_cached(sys, rom_stem)) return true;
    ScrapeJob job{};
    job.system = sys;
    std::strncpy(job.rom_stem, rom_stem, sizeof(job.rom_stem) - 1);
    bool ok = process_job(job);
    attempted_.insert(art_path_for(sys, rom_stem));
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
                if (self->http_client_) {
                    ESP_LOGI(TAG, "Closing TLS keep-alive on sleep/launch");
                    self->reset_http_client();
                }
                continue;
            }
            bool ok = self->process_job(job);
            if (self->on_done_) self->on_done_(art_path_for(job.system, job.rom_stem), ok);
        } else if (self->http_client_) {
            ESP_LOGI(TAG, "Scraper idle 15s (or cached hits only), closing TLS keep-alive");
            self->reset_http_client();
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
    cfg.user_agent            = "GameBubOS/1.0";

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

bool BoxArtScraper::stream_decode_resize_save(const char* tmp_png_path, const std::string& out_path) {
    FILE* fp = std::fopen(tmp_png_path, "rb");
    if (!fp) return false;

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) { std::fclose(fp); return false; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, nullptr, nullptr); std::fclose(fp); return false; }
    if (setjmp(png_jmpbuf(png))) {
        ESP_LOGW(TAG, "libpng decode error for %s", out_path.c_str());
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(fp);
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
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(fp);
        return false;
    }

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    png_read_update_info(png, info);

    float scale = std::min(static_cast<float>(TARGET_W) / src_w, static_cast<float>(TARGET_H) / src_h);
    uint16_t dst_w = std::max<uint16_t>(1, static_cast<uint16_t>(src_w * scale));
    uint16_t dst_h = std::max<uint16_t>(1, static_cast<uint16_t>(src_h * scale));

    std::vector<uint8_t> row_buf(png_get_rowbytes(png, info));
    std::vector<uint16_t> out_row(dst_w);

    size_t slash = out_path.find_last_of('/');
    if (slash != std::string::npos) mkdir(out_path.substr(0, slash).c_str(), 0755);

    FILE* out = std::fopen(out_path.c_str(), "wb");
    if (!out) { png_destroy_read_struct(&png, &info, nullptr); std::fclose(fp); return false; }

    ArtHeader hdr{ {'G','B','A','R'}, dst_w, dst_h };
    std::fwrite(&hdr, sizeof(hdr), 1, out);

    uint16_t next_dst_y = 0;
    for (uint32_t sy = 0; sy < src_h; ++sy) {
        png_read_row(png, row_buf.data(), nullptr);
        while (next_dst_y < dst_h && ((static_cast<uint32_t>(next_dst_y) * src_h) / dst_h) == sy) {
            for (uint16_t dx = 0; dx < dst_w; ++dx) {
                uint32_t sx = (static_cast<uint32_t>(dx) * src_w) / dst_w;
                const uint8_t* p = row_buf.data() + sx * 3;
                out_row[dx] = rev4::rgb888_to_argb1555(p[0], p[1], p[2], true);
            }
            std::fwrite(out_row.data(), sizeof(uint16_t), dst_w, out);
            ++next_dst_y;
        }
    }

    std::fclose(out);
    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(fp);
    ESP_LOGI(TAG, "Cached box art: %s (%ux%u)", out_path.c_str(), dst_w, dst_h);
    return true;
}

bool BoxArtScraper::process_job(const ScrapeJob& job) {
    const char* sys_dir = libretro_system_dir(job.system);
    if (!sys_dir) return false;

    std::string exact = sanitize_libretro_name(job.rom_stem);
    std::string base  = sanitize_libretro_name(strip_tags(job.rom_stem));

    std::vector<std::string> candidates;
    auto add_unique = [&](const std::string& s) {
        if (!s.empty() && std::find(candidates.begin(), candidates.end(), s) == candidates.end()) {
            candidates.push_back(s);
        }
    };
    add_unique(exact);
    if (!base.empty()) {
        add_unique(base + " (USA)");
        add_unique(base + " (USA, Europe)");
        add_unique(base + " (World)");
        add_unique(base + " (Europe)");
        add_unique(base);
    }

    std::string gh_repo = sys_dir;
    for (char& c : gh_repo) if (c == ' ') c = '_';

    const char* folders[2] = { "Named_Boxarts", "Named_Titles" };
    bool got = false;
    for (const char* folder : folders) {
        for (const auto& cand : candidates) {
            std::string url = "https://raw.githubusercontent.com/libretro-thumbnails/" + gh_repo +
                              "/master/" + folder + "/" + url_encode(cand) + ".png";
            if (download_to_file(url, TMP_PNG_PATH)) {
                got = true;
                break;
            }
        }
        if (got) break;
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
