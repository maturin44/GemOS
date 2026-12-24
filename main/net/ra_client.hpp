#pragma once

#include "net/ra_mem.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#ifndef GEMOS_RA_HOST_TEST
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
namespace gamebub::net { class WifiManager; }
#endif

struct rc_client_t;
struct rc_client_event_t;
struct rc_api_request_t;
struct rc_api_server_response_t;

namespace gamebub::net {

enum class RaToastPosition : uint8_t {
    Top = 0,
    Bottom = 1,
};

enum class RaToastKind : uint8_t {
    Info = 0,       // Game identified / status banner
    Unlock,         // Achievement unlocked (softcore)
    Mastered,       // All achievements completed!
    Warning,        // Offline / unrecognized / bitstream needs update
};

struct RaConfig {
    bool            enabled{false};
    RaToastPosition toast_pos{RaToastPosition::Top};
    bool            progress_hud{true};
    bool            unlock_haptic{true};
    std::string     username;
    std::string     token; // Persisted RA login token (NEVER plaintext password)

    bool has_credentials() const { return !username.empty() && !token.empty(); }
};

struct RaToast {
    RaToastKind kind{RaToastKind::Info};
    std::string title;
    std::string subtitle;
    uint32_t    points{0};
    uint32_t    duration_ms{4000};
};

struct RaProgressState {
    bool        visible{false};
    uint32_t    achievement_id{0};
    std::string title;
    std::string progress_text; // e.g. "3/5" or "75%"
    float       percent{0.0f};
};

struct RaChallengeState {
    bool        visible{false};
    uint32_t    achievement_id{0};
    std::string title;
};

struct RaAchievementEntry {
    uint32_t    id{0};
    uint32_t    points{0};
    std::string title;
    std::string description;
    std::string measured_progress;
    bool        unlocked{false};
    bool        missable{false};
    bool        progression{false};
    bool        win_condition{false};
    bool        unsupported{false};
};

// Zero-copy view pointing directly into rcheevos's loaded game buffer (0 heap string allocations).
// Valid strictly while game_generation() is unchanged (invalidated on unload, reload, disc swap, or logout).
struct RaAchievementView {
    uint32_t    id{0};
    uint32_t    points{0};
    const char* title{""};
    const char* description{""};
    const char* measured_progress{""};
    bool        unlocked{false};
    bool        missable{false};
    bool        progression{false};
    bool        win_condition{false};
    bool        unsupported{false};
};

struct RaGameSummary {
    bool        active{false};
    bool        loading{false};
    bool        identified{false};
    bool        offline_pending{false};
    uint32_t    game_id{0};
    uint32_t    console_id{0};
    uint32_t    num_core{0};
    uint32_t    num_unlocked{0};
    uint32_t    points_core{0};
    uint32_t    points_unlocked{0};
    std::string game_title;
    std::string rom_hash;
    std::string rich_presence;
    std::string status_text;
    std::string core_name;
};

enum class RaAuthState : uint8_t {
    SignedOut = 0,
    SigningIn,
    SignedIn,
    Error,
};

// Compact a huge RA `dorequest.php?r=patch` JSON payload in place (streaming file -> file)
// for ESP32-S3's 512 KiB SRAM (no PSRAM): replaces Leaderboards with [], drops optional
// metadata fields (BadgeURL/BadgeLockedURL/Rarity/TrueRatio/AuthorULID/DisplayOrder),
// and drops unofficial (Flags != 3) achievements while preserving 100% of required fields.
bool compact_ra_patch_json(const std::string& input_json, std::string& output_json);
bool compact_ra_patch_file(const std::string& in_path, const std::string& out_path);

// Softcore-only RetroAchievements client built on official rcheevos v12.5.0 (MIT).
// Strict rules enforced:
//  - Hardcore mode is ALWAYS disabled (rc_client_set_hardcore_enabled(client, 0)).
//  - Unique, stable User-Agent: GemOS/<ver> (ESP32-S3) <core>/<ver> rcheevos/<ver>.
//  - Never stores passwords (username + token only in NVS).
//  - Single-threaded rc_client ownership on main loop; async HTTP runs on a separate worker.
class RetroAchievementsClient {
public:
    using LoginDoneCallback  = std::function<void(bool ok, const std::string& message)>;
    using HapticCallback     = std::function<void()>;
    using CustomHttpHandler  = std::function<void(const std::string& url,
                                                  const std::string& post_data,
                                                  const std::string& content_type,
                                                  const std::string& user_agent,
                                                  std::function<void(int http_status, std::string body)> done)>;

    RetroAchievementsClient() = default;
    ~RetroAchievementsClient();
    RetroAchievementsClient(const RetroAchievementsClient&) = delete;
    RetroAchievementsClient& operator=(const RetroAchievementsClient&) = delete;

#ifndef GEMOS_RA_HOST_TEST
    void init(WifiManager* wifi);
    void set_notify_task(TaskHandle_t t) { notify_task_.store(t, std::memory_order_release); }
#else
    void init_host(CustomHttpHandler http_handler);
#endif
    void shutdown();

    // NVS-backed configuration & credentials
    const RaConfig& config() const { return cfg_; }
    void set_enabled(bool enabled);
    void set_toast_position(RaToastPosition pos);
    void set_progress_hud(bool enabled);
    void set_unlock_haptic(bool enabled);
    using ReclaimRamCallback = std::function<void()>;
    void set_haptic_callback(HapticCallback cb) { haptic_cb_ = std::move(cb); }
    void set_reclaim_ram_callback(ReclaimRamCallback cb) { reclaim_ram_cb_ = std::move(cb); }

    // On-console account linking
    void begin_login_with_password(const std::string& username,
                                   const std::string& password,
                                   LoginDoneCallback cb = {});
    void begin_login_with_saved_token(LoginDoneCallback cb = {});
    // Imports line 1 (username) + line 2 (password) from /sdcard/ra_login.txt and deletes the file!
    bool begin_login_from_sd_file(const std::string& path,
                                  std::string& out_err,
                                  LoginDoneCallback cb = {});
    void logout();

    RaAuthState        auth_state() const { return auth_state_; }
    const std::string& auth_message() const { return auth_msg_; }
    uint32_t           user_softcore_score() const { return user_score_softcore_; }
    std::string        user_display_name() const;
    size_t             pending_offline_unlocks() const { return pending_queue_count_; }

    // Game session lifecycle (call from main loop).
    // When precomputed_hash (32 hex chars) is provided (e.g. physical GB/GBC/GBA cartridges),
    // skips file-based rc_hash_generate and optionally retries fallback_hash if unrecognized.
    bool begin_game_session(core::SystemType sys,
                            const std::string& ext_core_id,
                            const std::string& ext_core_dir,
                            const std::string& ext_core_version,
                            const std::string& rom_path,
                            bool is_physical_cart,
                            RaBusReadFn bus_read,
                            RaYieldFn yield_fn = {},
                            const std::string& precomputed_hash = {},
                            const std::string& fallback_hash = {});
    // Attach live FPGA bus reader after a pre-launch begin_game_session(..., bus_read=nullptr).
    // Probes optional RA RAM tap magic, allocates the 4 KiB line cache, and resets triggers for frame 0.
    bool attach_bus_reader(RaBusReadFn bus_read, RaYieldFn yield_fn = {});
    void change_disc(const std::string& new_disc_path);
    void reset_game();
    void end_game_session();

    // Flush any in-flight or queued softcore unlocks before exiting, sleeping, or powering off.
    // Returns immediately (0 ms) when nothing needs syncing.
    using SyncStatusCallback = std::function<void(const char* title, const char* subtitle)>;
    using SyncCancelCallback = std::function<bool()>;
    bool sync_pending_unlocks(uint32_t timeout_ms,
                              bool unload_game_first,
                              SyncStatusCallback status_cb = {},
                              SyncCancelCallback cancel_cb = {});

    // Per-frame & periodic ticks (always invoke from main loop)
    void poll_responses();
    void do_frame();
    void idle();

    // Live UI state queries
    bool                    pop_toast(RaToast& out_toast);
    bool                    has_pending_toasts() const { return !toast_queue_.empty(); }
    const RaProgressState&  progress_state() const { return progress_state_; }
    const RaChallengeState& challenge_state() const { return challenge_state_; }
    RaGameSummary           game_summary() const;
    size_t                  achievement_count() const;
    std::vector<RaAchievementEntry> read_achievements_window(size_t start, size_t max_count) const;
    std::vector<RaAchievementEntry> list_achievements() const;
    std::vector<RaAchievementView>  list_achievements_view() const;
    uint32_t                game_generation() const { return game_gen_; }
    std::string             build_user_agent() const;

    // Flush any queued offline softcore unlocks when Wi-Fi is available
    void flush_offline_queue();
    // Reclaim the 10 KiB ra_http worker stack when no RA HTTP request is in flight
    // (automatically respawns on next unlock/ping). Safe to call from Core 1.
    void release_idle_worker();

    // Large achievement sets are downloaded to SD and then parsed into ~100+ KiB of internal
    // SRAM that stays resident for the whole session. While `hold` is true the downloaded
    // set is parked on SD (RAM untouched) instead of being parsed, so the FPGA core / ROM
    // can be loaded with the maximum free heap. Clearing the hold parses the parked set on
    // the next poll_responses(). Ending the session discards it.
    void set_hold_game_set(bool hold) { hold_game_set_ = hold; }
    bool has_held_game_set() const { return held_set_ != nullptr; }

    // Direct access for unit testing / diagnostics
    bool     is_session_active() const { return session_active_; }
    bool     is_loading() const { return game_loading_; }
    uint32_t in_flight_http() const { return in_flight_http_; }
    bool     has_unsynced_unlocks() const { return in_flight_awards_ > 0 || pending_queue_count_ > 0; }
    bool     needs_live_network() const;
    bool     active_profile_has_ra_tap() const { return session_active_ && active_profile_.probe_magic != 0; }
    uint32_t last_frame_bus_reads() const { return reader_.last_frame_bus_reads(); }

private:
    struct PendingHttpReq {
        std::string url;
        std::string post_data;
        std::string content_type;
        std::string user_agent;
        void*       rc_callback{nullptr};
        void*       rc_callback_data{nullptr};
        bool        is_award{false};
        bool        is_game_sets{false};
        bool        is_offline_replay{false};
        uint32_t    generation{0};
    };

    struct CompletedHttpResp {
        int         http_status{0};
        std::string body;
        std::string tmp_file; // If non-empty, body stored on SD to avoid TLS+body RAM overlap
        std::string url;
        std::string post_data;
        std::string content_type;
        std::string user_agent;
        void*       rc_callback{nullptr};
        void*       rc_callback_data{nullptr};
        bool        is_award{false};
        bool        is_game_sets{false};
        bool        is_offline_replay{false};
        uint32_t    generation{0};
    };

    RaConfig            cfg_{};
    rc_client_t*        client_{nullptr};
    RaFrameReader       reader_{};
    RaCoreMemoryProfile active_profile_{};
    RaAuthState         auth_state_{RaAuthState::SignedOut};
    std::string         auth_msg_;
    uint32_t            user_score_softcore_{0};
    std::string         user_display_name_;
    LoginDoneCallback   login_cb_{};
    HapticCallback      haptic_cb_{};
    ReclaimRamCallback  reclaim_ram_cb_{};

    bool                session_active_{false};
    bool                game_loading_{false};
    bool                game_identified_{false};
    bool                waiting_login_for_game_{false};
    bool                pending_fallback_load_{false};
    bool                defer_http_dispatch_{false};
    bool                hold_game_set_{false};
    std::string         pending_game_hash_;
    std::string         active_rom_hash_;
    std::string         fallback_rom_hash_;
    std::string         session_status_;
    uint32_t            http_gen_{1};
    uint32_t            game_gen_{1};
    size_t              pending_queue_count_{0};
    int64_t             last_idle_ms_{0};
    int64_t             last_queue_flush_ms_{0};
    int64_t             last_http_done_ms_{0};
    std::atomic<uint32_t> in_flight_http_{0};
    std::atomic<uint32_t> in_flight_awards_{0};
    std::vector<PendingHttpReq*> deferred_reqs_;
    CompletedHttpResp*  held_set_{nullptr}; // spilled r=achievementsets parked while hold_game_set_
    void                discard_held_game_set();
    void                dec_in_flight(bool track_award);

    std::deque<RaToast> toast_queue_;
    RaProgressState     progress_state_{};
    RaChallengeState    challenge_state_{};

#ifndef GEMOS_RA_HOST_TEST
    WifiManager*              wifi_{nullptr};
    std::atomic<TaskHandle_t> http_task_{nullptr};
    std::atomic<TaskHandle_t> notify_task_{nullptr};
    QueueHandle_t             req_queue_{nullptr};
    QueueHandle_t             resp_queue_{nullptr};
    std::atomic<bool>         stop_worker_{false};
    std::atomic<bool>         ram_reclaim_requested_{false};
    static void               http_worker_entry(void* arg);
    void                      http_worker_loop();
    void                      perform_esp_http(const PendingHttpReq& req, CompletedHttpResp& out);
#else
    CustomHttpHandler   host_http_{};
    std::deque<CompletedHttpResp> host_resp_queue_;
#endif

    void load_config_nvs();
    void save_config_nvs() const;
    bool ensure_client();
    bool ensure_http_worker();
    void stop_http_worker(bool wait_forever = false);
    void enqueue_http_request(PendingHttpReq* req);
    void push_toast(RaToastKind kind, const std::string& title, const std::string& sub,
                    uint32_t points = 0, uint32_t duration_ms = 4200);
    void start_pending_game_load();

    // Offline unlock queue persistence (/sdcard/system/ra_queue.dat)
    void append_offline_unlock(const std::string& url,
                               const std::string& post_data,
                               const std::string& content_type,
                               const std::string& user_agent);
    void refresh_offline_queue_count();

    // rcheevos static callbacks
    static uint32_t rc_read_memory_cb(uint32_t address, uint8_t* buffer, uint32_t num_bytes, rc_client_t* client);
    static void     rc_server_call_cb(const rc_api_request_t* request,
                                      void (*callback)(const rc_api_server_response_t*, void*),
                                      void* callback_data,
                                      rc_client_t* client);
    static void     rc_event_handler_cb(const rc_client_event_t* event, rc_client_t* client);
    static void     rc_log_message_cb(const char* message, const rc_client_t* client);
    static uint64_t rc_get_time_ms_cb(const rc_client_t* client);
    static void     rc_login_cb(int result, const char* error_message, rc_client_t* client, void* userdata);
    static void     rc_load_game_cb(int result, const char* error_message, rc_client_t* client, void* userdata);
    static void     rc_change_media_cb(int result, const char* error_message, rc_client_t* client, void* userdata);

    void handle_event(const rc_client_event_t* event);
    void handle_login_result(int result, const char* error_message);
    void handle_load_game_result(int result, const char* error_message);
};

} // namespace gamebub::net
