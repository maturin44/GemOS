#pragma once

#include "core/rom_index.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <string>
#include <esp_err.h>
#include <esp_http_client.h>
#include <freertos/FreeRTOS.h>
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
    using BusyCallback = std::function<void(bool active)>;

    static constexpr uint16_t TARGET_W = 140;
    static constexpr uint16_t TARGET_H = 140;

    esp_err_t start(DoneCallback on_done = nullptr, BusyCallback on_busy = nullptr);
    bool enqueue(core::SystemType sys, const char* rom_stem, bool high_priority = false);
    void disconnect_now();
    void disconnect_and_wait(uint32_t timeout_ms = 2500);
    void clear_attempted_cache();
    bool is_cached(core::SystemType sys, const char* rom_stem) const;
    bool needs_scrape(core::SystemType sys, const char* rom_stem) const;
    bool is_pending_or_active(core::SystemType sys, const char* rom_stem) const;
    bool is_busy() const { return busy_.load(std::memory_order_acquire); }
    bool scrape_sync(core::SystemType sys, const char* rom_stem);
    std::string last_error() const;
    bool last_was_low_memory() const { return last_low_mem_.load(std::memory_order_acquire); }

    static bool is_supported(core::SystemType sys) { return libretro_system_dir(sys) != nullptr; }
    static std::string art_path_for(core::SystemType sys, const char* rom_stem);
    static std::string strip_extension(const char* filename);
    static void log_sram_regions(const char* phase);

private:
    enum class DownloadStatus { Ok, NotFound, TransportError, LowMemory };
    enum class DecodeStatus   { Ok, LowMemory, InvalidImage };
    enum class IndexStatus    { Ready, TransientError, LowMemory, Unavailable };
    enum class ScrapeOutcome  { Found, NotFound, NetworkError, LowMemory };

    static constexpr size_t  MAX_ATTEMPTED_CACHE      = 256;
    static constexpr size_t  MAX_RETRY_SLOTS          = 16;
    static constexpr size_t  MAX_PREFETCH_QUEUE       = 4;
    static constexpr int64_t INDEX_RETRY_COOLDOWN_US  = 30LL * 1000000LL; // 30s backoff on network/rate-limit error

    SemaphoreHandle_t        work_sem_{nullptr};
    SemaphoreHandle_t        state_mtx_{nullptr};
    SemaphoreHandle_t        scrape_mtx_{nullptr};
    std::atomic<TaskHandle_t> worker_task_{nullptr};
    DoneCallback             on_done_;
    BusyCallback             on_busy_;

    bool                     has_priority_job_{false};
    ScrapeJob                priority_job_{};
    std::deque<ScrapeJob>    prefetch_queue_;
    bool                     disconnect_req_{false};
    std::atomic<bool>        abort_active_{false};
    std::atomic<bool>        busy_{false};
    std::atomic<bool>        last_low_mem_{false};
    std::string              active_path_;
    std::string              last_error_;

    // Zero-allocation circular cache of 64-bit FNV-1a path hashes (avoids heap fragmentation)
    uint64_t                 attempted_hashes_[MAX_ATTEMPTED_CACHE]{};
    size_t                   attempted_count_{0};
    size_t                   attempted_next_{0};
    int64_t                  index_retry_after_us_[MAX_RETRY_SLOTS]{};
    int64_t                  lb_retry_after_us_[MAX_RETRY_SLOTS]{};
    esp_http_client_handle_t http_client_{nullptr};
    std::string              http_host_;
    void set_last_error(const std::string& msg);
    static uint64_t hash_path64(const std::string& path);
    bool has_attempted_locked(uint64_t h) const;
    void mark_attempted_locked(uint64_t h);
    static size_t retry_slot_for(core::SystemType sys);

    struct DownloadCtx {
        FILE*  fp{nullptr};
        size_t total{0};
        bool   write_ok{true};
    };
    DownloadCtx dl_ctx_{};

    static void worker_task(void* arg);
    static esp_err_t http_event_handler(esp_http_client_event_t* evt);

    bool wait_for_sram(size_t min_free, size_t min_largest, uint32_t max_wait_ms = 240) const;
    bool ensure_http_client(const std::string& url);
    void reset_http_client();
    ScrapeOutcome process_job(const ScrapeJob& job);
    DownloadStatus download_to_file(const std::string& url, const char* tmp_path);
    IndexStatus ensure_system_index(core::SystemType sys, const std::string& gh_repo, std::string& out_index_path);
    IndexStatus ensure_launchbox_index(core::SystemType sys, std::string& out_index_path);
    bool find_best_index_match(const std::string& index_path, const char* rom_stem,
                               std::string& out_name) const;
    bool find_best_launchbox_match(const std::string& index_path, const char* rom_stem,
                                   std::string& out_primary, std::string& out_fallback,
                                   std::string& out_matched_title) const;
    DecodeStatus stream_decode_resize_save(const char* tmp_img_path, const std::string& out_path);

    static const char* libretro_system_dir(core::SystemType sys);
    static const char* short_system_dir(core::SystemType sys);
    static std::string index_path_for(core::SystemType sys);
    static std::string launchbox_index_path_for(core::SystemType sys);
    static std::string sanitize_libretro_name(const std::string& name);
    static std::string strip_tags(const std::string& name);
    static std::string shift_leading_article(const std::string& name);
    static std::string url_encode(const std::string& s);
};

} // namespace gamebub::net
