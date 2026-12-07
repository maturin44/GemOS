#pragma once

#include "core/rom_index.hpp"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <unordered_set>
#include <esp_err.h>
#include <esp_http_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

namespace gamebub::net {

struct ArtHeader {
    char     magic[4];
    uint16_t width;
    uint16_t height;
};

struct ScrapeJob {
    core::SystemType system;
    char rom_stem[160];
};

class BoxArtScraper {
public:
    using DoneCallback = std::function<void(const std::string& art_path, bool ok)>;

    static constexpr uint16_t TARGET_W = 140;
    static constexpr uint16_t TARGET_H = 140;

    esp_err_t start(DoneCallback on_done = nullptr);
    bool enqueue(core::SystemType sys, const char* rom_stem, bool high_priority = false);
    void disconnect_now();
    bool is_cached(core::SystemType sys, const char* rom_stem) const;
    bool scrape_sync(core::SystemType sys, const char* rom_stem);

    static bool is_supported(core::SystemType sys) { return libretro_system_dir(sys) != nullptr; }
    static std::string art_path_for(core::SystemType sys, const char* rom_stem);
    static std::string strip_extension(const char* filename);

private:
    static constexpr size_t MAX_ATTEMPTED_CACHE = 512;

    QueueHandle_t            queue_{nullptr};
    SemaphoreHandle_t        state_mtx_{nullptr};
    SemaphoreHandle_t        scrape_mtx_{nullptr};
    DoneCallback             on_done_;
    std::unordered_set<std::string> attempted_;
    std::unordered_set<uint8_t>     index_failed_;
    esp_http_client_handle_t http_client_{nullptr};

    struct DownloadCtx {
        FILE*  fp{nullptr};
        size_t total{0};
        bool   write_ok{true};
    };
    DownloadCtx dl_ctx_{};

    static void worker_task(void* arg);
    static esp_err_t http_event_handler(esp_http_client_event_t* evt);

    bool ensure_http_client(const std::string& url);
    void reset_http_client();
    bool process_job(const ScrapeJob& job);
    bool download_to_file(const std::string& url, const char* tmp_path);
    bool ensure_system_index(core::SystemType sys, const std::string& gh_repo, std::string& out_index_path);
    bool find_best_index_match(const std::string& index_path, const char* rom_stem,
                               std::string& out_folder, std::string& out_name) const;
    bool stream_decode_resize_save(const char* tmp_png_path, const std::string& out_path);

    static const char* libretro_system_dir(core::SystemType sys);
    static const char* short_system_dir(core::SystemType sys);
    static std::string sanitize_libretro_name(const std::string& name);
    static std::string strip_tags(const std::string& name);
    static std::string shift_leading_article(const std::string& name);
    static std::string url_encode(const std::string& s);
};

} // namespace gamebub::net
