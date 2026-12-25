#include "net/wifi_mgr.hpp"
#include "core/raii.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <freertos/task.h>
#include <nvs.h>

namespace gamebub::net {

using core::ScopedMutex;

static constexpr const char* TAG = "wifi_mgr";
static constexpr const char* NVS_NS = "gb_wifi";

std::string WifiManager::current_ssid() const {
    if (!mtx_) return {};
    ScopedMutex lock(mtx_);
    return ssid_;
}

std::string WifiManager::ip_address() const {
    if (!mtx_) return {};
    ScopedMutex lock(mtx_);
    return ip_str_;
}

bool WifiManager::has_credentials() const {
    return has_creds_.load();
}

void WifiManager::notify_ui() {
    if (TaskHandle_t t = notify_task_.load(std::memory_order_acquire)) {
        xTaskNotifyGive(t);
    }
}

WifiState WifiManager::state() const {
    if (!enabled_.load()) return WifiState::Off;
    if (connected_.load() && !parked_.load()) return WifiState::Active;
    return WifiState::Idle;
}

bool WifiManager::load_from_nvs(bool& out_enabled, std::string& out_ssid, std::string& out_pass) {
    core::ScopedNvs nvs(NVS_NS, NVS_READONLY);
    if (!nvs) return false;

    uint8_t en = 1;
    if (nvs_get_u8(nvs.handle, "enabled", &en) == ESP_OK) out_enabled = (en != 0);

    size_t len = 0;
    if (nvs_get_str(nvs.handle, "ssid", nullptr, &len) == ESP_OK && len > 1) {
        out_ssid.resize(len - 1);
        if (nvs_get_str(nvs.handle, "ssid", out_ssid.data(), &len) != ESP_OK) {
            out_ssid.clear();
        }
    }
    len = 0;
    if (nvs_get_str(nvs.handle, "pass", nullptr, &len) == ESP_OK && len > 1) {
        out_pass.resize(len - 1);
        if (nvs_get_str(nvs.handle, "pass", out_pass.data(), &len) != ESP_OK) {
            out_pass.clear();
        }
    }
    return !out_ssid.empty();
}

void WifiManager::save_enabled_nvs(bool enabled) {
    core::ScopedNvs nvs(NVS_NS, NVS_READWRITE);
    if (!nvs) return;
    nvs_set_u8(nvs.handle, "enabled", enabled ? 1 : 0);
    nvs_commit(nvs.handle);
}

void WifiManager::save_creds_nvs(const std::string& ssid, const std::string& pass) {
    core::ScopedNvs nvs(NVS_NS, NVS_READWRITE);
    if (!nvs) return;
    nvs_set_str(nvs.handle, "ssid", ssid.c_str());
    nvs_set_str(nvs.handle, "pass", pass.c_str());
    nvs_set_u8(nvs.handle, "enabled", 1);
    nvs_commit(nvs.handle);
}

bool WifiManager::load_from_file(const char* cfg_path, std::string& out_ssid, std::string& out_pass) {
    core::ScopedFile f(std::fopen(cfg_path, "r"));
    if (!f) return false;
    char line[128];
    while (std::fgets(line, sizeof(line), f.get())) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (std::strncmp(line, "ssid=", 5) == 0) out_ssid = line + 5;
        else if (std::strncmp(line, "pass=", 5) == 0) out_pass = line + 5;
    }
    return !out_ssid.empty();
}

static WifiManager::TimeSyncCallback g_sntp_cb;
static std::atomic<bool>*            g_sntp_synced_flag = nullptr;

static void sntp_sync_cb(struct timeval* tv) {
    if (g_sntp_synced_flag) {
        g_sntp_synced_flag->store(true);
    }
    if (tv && g_sntp_cb) {
        g_sntp_cb(tv->tv_sec);
    }
}

void WifiManager::start_sntp() {
    if (sntp_synced_.load() || esp_sntp_enabled()) return;
    g_sntp_cb          = on_time_sync_;
    g_sntp_synced_flag = &sntp_synced_;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
}

void WifiManager::cancel_reconnect() {
    if (reconnect_timer_) {
        esp_timer_stop(reconnect_timer_);
    }
}

void WifiManager::schedule_reconnect() {
    static constexpr uint64_t kBackoffUs[] = {
        1'000'000ULL,
        2'000'000ULL,
        5'000'000ULL,
        15'000'000ULL,
        30'000'000ULL,
    };
    uint8_t idx = reconnect_attempt_.load();
    if (idx < 4) reconnect_attempt_.store(static_cast<uint8_t>(idx + 1));
    const uint64_t delay_us = kBackoffUs[std::min<size_t>(idx, 4)];
    if (reconnect_timer_) {
        esp_timer_stop(reconnect_timer_);
        esp_timer_start_once(reconnect_timer_, delay_us);
    } else {
        esp_wifi_connect();
    }
}

void WifiManager::reconnect_timer_cb(void* arg) {
    auto* self = static_cast<WifiManager*>(arg);
    if (!self->enabled_.load() || self->parked_.load() ||
        self->scanning_.load() || self->connected_.load() || !self->sta_started_.load()) {
        return;
    }
    bool has_ssid = false;
    { ScopedMutex lock(self->mtx_); has_ssid = !self->ssid_.empty(); }
    if (has_ssid) {
        esp_wifi_connect();
    }
}

bool WifiManager::fetch_auto_tz_offset_min(int& out_offset_min) {
    if (!connected_.load()) return false;
    ScopedWifiLease lease(*this);
    esp_http_client_config_t cfg{};
    cfg.url         = "http://ip-api.com/line/?fields=offset";
    cfg.timeout_ms  = 5000;
    cfg.buffer_size = 256;
    cfg.addr_type   = HTTP_ADDR_TYPE_INET;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        if (esp_http_client_fetch_headers(client) >= 0 &&
            esp_http_client_get_status_code(client) == 200) {
            char buf[32]{};
            int total = 0;
            while (total < static_cast<int>(sizeof(buf) - 1)) {
                int r = esp_http_client_read(client, buf + total, static_cast<int>(sizeof(buf) - 1) - total);
                if (r <= 0) break;
                total += r;
            }
            if (total > 0) {
                buf[total] = '\0';
                char* endp = nullptr;
                long secs = std::strtol(buf, &endp, 10);
                if (endp != buf && secs >= -43200 && secs <= 50400) {
                    out_offset_min = static_cast<int>(secs / 60);
                    ESP_LOGI(TAG, "Auto-detected timezone offset: %+d min", out_offset_min);
                    ok = true;
                }
            }
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok;
}

void WifiManager::event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    auto* self = static_cast<WifiManager*>(arg);
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        self->sta_started_.store(true);
        self->start_issued_.store(true);
        self->reconnect_attempt_.store(0);
        self->last_activity_us_.store(esp_timer_get_time());
        bool has_ssid = false;
        { ScopedMutex lock(self->mtx_); has_ssid = !self->ssid_.empty(); }
        if (self->enabled_.load() && !self->parked_.load() && !self->scanning_.load() && has_ssid) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
        self->sta_started_.store(false);
        self->start_issued_.store(false);
        self->connected_.store(false);
        self->modem_ps_active_.store(false);
        self->cancel_reconnect();
        self->stop_done_seq_.fetch_add(1, std::memory_order_release);
        self->notify_ui();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        self->connected_.store(false);
        bool has_ssid = false;
        {
            ScopedMutex lock(self->mtx_);
            self->ip_str_.clear();
            has_ssid = !self->ssid_.empty();
        }
        if (self->enabled_.load() && !self->parked_.load() && !self->scanning_.load() && has_ssid) {
            self->schedule_reconnect();
        }
        self->notify_ui();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto* ev = static_cast<ip_event_got_ip_t*>(data);
        char ip_buf[32];
        std::snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&ev->ip_info.ip));
        std::string log_ssid;
        {
            ScopedMutex lock(self->mtx_);
            self->ip_str_ = ip_buf;
            log_ssid = self->ssid_;
        }
        self->cancel_reconnect();
        self->reconnect_attempt_.store(0);
        self->auto_wake_blocked_until_us_.store(0);
        self->last_activity_us_.store(esp_timer_get_time());
        self->modem_ps_active_.store(false);
        self->connected_.store(true);
        ESP_LOGI(TAG, "Connected to '%s' (%s)", log_ssid.c_str(), ip_buf);
        self->start_sntp();
        self->notify_ui();
    }
}

esp_err_t WifiManager::init(const char* fallback_cfg_path, TimeSyncCallback on_time_sync) {
    on_time_sync_ = std::move(on_time_sync);
    if (initialized_.load()) return ESP_OK;

    if (!mtx_) mtx_ = xSemaphoreCreateMutex();
    if (!ctrl_mtx_) ctrl_mtx_ = xSemaphoreCreateMutex();
    if (!mtx_ || !ctrl_mtx_) return ESP_ERR_NO_MEM;

    if (!reconnect_timer_) {
        esp_timer_create_args_t targs{};
        targs.callback = &WifiManager::reconnect_timer_cb;
        targs.arg      = this;
        targs.name     = "wifi_reconn";
        ESP_ERROR_CHECK(esp_timer_create(&targs, &reconnect_timer_));
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, this));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, this));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    initialized_.store(true);

    bool saved_enabled = true;
    std::string loaded_ssid, loaded_pass;
    if (!load_from_nvs(saved_enabled, loaded_ssid, loaded_pass)) {
        if (fallback_cfg_path && load_from_file(fallback_cfg_path, loaded_ssid, loaded_pass)) {
            save_creds_nvs(loaded_ssid, loaded_pass);
        }
    }
    {
        ScopedMutex lock(mtx_);
        ssid_ = loaded_ssid;
        pass_ = loaded_pass;
    }
    has_creds_.store(!loaded_ssid.empty());

    if (!loaded_ssid.empty()) {
        wifi_config_t wcfg{};
        std::strncpy(reinterpret_cast<char*>(wcfg.sta.ssid), loaded_ssid.c_str(), sizeof(wcfg.sta.ssid) - 1);
        std::strncpy(reinterpret_cast<char*>(wcfg.sta.password), loaded_pass.c_str(), sizeof(wcfg.sta.password) - 1);
        wcfg.sta.pmf_cfg.capable  = true;
        wcfg.sta.pmf_cfg.required = false;
        esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    }

    enabled_.store(saved_enabled);
    last_activity_us_.store(esp_timer_get_time());
    if (saved_enabled) {
        if (!loaded_ssid.empty()) {
            // Brief startup sync (SNTP + auto-TZ); auto-parks into NET-IDLE after 20s idle
            parked_.store(false);
            ESP_LOGI(TAG, "Starting Wi-Fi for startup sync (SSID='%s')", loaded_ssid.c_str());
            if (esp_wifi_start() == ESP_OK) {
                start_issued_.store(true);
                esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
            } else {
                parked_.store(true);
            }
        } else {
            // Enabled but unconfigured: keep radio parked (0 mA) until user sets up a network
            parked_.store(true);
            ESP_LOGI(TAG, "Wi-Fi enabled but unconfigured -> parked in NET-IDLE (0 mA)");
        }
    } else {
        parked_.store(false);
        ESP_LOGI(TAG, "Wi-Fi disabled in settings (NET-OFF)");
    }
    return ESP_OK;
}

esp_err_t WifiManager::set_enabled(bool enabled) {
    if (!initialized_.load()) return ESP_ERR_INVALID_STATE;
    ScopedMutex ctrl(ctrl_mtx_);
    if (enabled_.load() == enabled) return ESP_OK;

    enabled_.store(enabled);
    save_enabled_nvs(enabled);

    if (enabled) {
        reconnect_attempt_.store(0);
        auto_wake_blocked_until_us_.store(0);
        last_activity_us_.store(esp_timer_get_time());
        if (has_credentials()) {
            parked_.store(false);
            ESP_LOGI(TAG, "Enabling Wi-Fi (connecting to saved network)");
            esp_err_t err = esp_wifi_start();
            if (err == ESP_OK) {
                start_issued_.store(true);
                esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
                modem_ps_active_.store(false);
            } else {
                parked_.store(true);
            }
            return err;
        }
        // No saved SSID yet: enter NET-IDLE without powering radio until user scans
        parked_.store(true);
        ESP_LOGI(TAG, "Wi-Fi enabled (no credentials yet -> NET-IDLE)");
        return ESP_OK;
    } else {
        ESP_LOGI(TAG, "Disabling Wi-Fi (NET-OFF)");
        parked_.store(false);
        cancel_reconnect();
        if (esp_sntp_enabled()) esp_sntp_stop();
        connected_.store(false);
        modem_ps_active_.store(false);
        { ScopedMutex lock(mtx_); ip_str_.clear(); }
        if (sta_started_.load() || start_issued_.load()) {
            const uint32_t seq_before = stop_done_seq_.load(std::memory_order_acquire);
            const bool wait_stop = sta_started_.load();
            esp_wifi_disconnect();
            esp_err_t err = esp_wifi_stop();
            if (err == ESP_OK && wait_stop) {
                for (int i = 0; i < 12 && stop_done_seq_.load(std::memory_order_acquire) == seq_before; ++i) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }
            sta_started_.store(false);
            start_issued_.store(false);
            return err;
        }
        return ESP_OK;
    }
}

void WifiManager::acquire_network() {
    active_leases_.fetch_add(1);
    last_activity_us_.store(esp_timer_get_time());
    if (initialized_.load() && sta_started_.load() && modem_ps_active_.exchange(false)) {
        esp_wifi_set_ps(WIFI_PS_NONE);
    }
}

void WifiManager::release_network() {
    int cur = active_leases_.load(std::memory_order_relaxed);
    while (cur > 0 && !active_leases_.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {}
    last_activity_us_.store(esp_timer_get_time());
}

void WifiManager::touch_activity() {
    last_activity_us_.store(esp_timer_get_time());
}

void WifiManager::park_now() {
    if (!initialized_.load() || !enabled_.load()) return;
    ScopedMutex ctrl(ctrl_mtx_);
    if (!enabled_.load() || scanning_.load()) return;

    const bool was_sta     = sta_started_.load();
    const bool was_started = was_sta || start_issued_.load();
    const bool was_parked  = parked_.load();
    parked_.store(true);
    cancel_reconnect();
    if (esp_sntp_enabled()) esp_sntp_stop();
    connected_.store(false);
    modem_ps_active_.store(false);
    { ScopedMutex lock(mtx_); ip_str_.clear(); }

    if (was_started) {
        ESP_LOGI(TAG, "Parking Wi-Fi radio into NET-IDLE (0 mA power save)");
        const uint32_t seq_before = stop_done_seq_.load(std::memory_order_acquire);
        esp_wifi_disconnect();
        esp_err_t serr = esp_wifi_stop();
        // Wait briefly for sys_evt to finish dispatching WIFI_EVENT_STA_STOP while we still
        // hold ctrl_mtx_, preventing a stale STA_STOP from racing with an immediate wake_and_wait().
        if (serr == ESP_OK && was_sta) {
            for (int i = 0; i < 12 && stop_done_seq_.load(std::memory_order_acquire) == seq_before; ++i) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
        sta_started_.store(false);
        start_issued_.store(false);
    }
    if (!was_parked || was_started) {
        notify_ui();
    }
}

void WifiManager::poll_idle_park(bool allow_park) {
    if (!initialized_.load() || !enabled_.load() || parked_.load() ||
        scanning_.load() || active_leases_.load() > 0) {
        return;
    }
    if (!sta_started_.load() && !start_issued_.load()) {
        // Take ctrl_mtx_ non-blockingly so we never race with wake_async() inside esp_wifi_start().
        if (xSemaphoreTake(ctrl_mtx_, 0) != pdTRUE) return;
        const bool still_idle = !parked_.load() && !scanning_.load() &&
                                active_leases_.load() == 0 &&
                                !sta_started_.load() && !start_issued_.load();
        if (still_idle) parked_.store(true);
        xSemaphoreGive(ctrl_mtx_);
        if (still_idle) notify_ui();
        return;
    }

    const int64_t idle_us = esp_timer_get_time() - last_activity_us_.load();
    if (connected_.load()) {
        if (allow_park && idle_us >= kIdleParkDelayUs) {
            park_now();
        } else if (idle_us >= kModemSleepDelayUs && !modem_ps_active_.exchange(true)) {
            esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
        }
    } else {
        const int64_t limit = has_credentials() ? kUnavailParkDelayUs : kIdleParkDelayUs;
        if (idle_us >= limit) {
            if (has_credentials()) {
                auto_wake_blocked_until_us_.store(esp_timer_get_time() + kAutoWakeCooldownUs);
            }
            ESP_LOGI(TAG, "Wi-Fi AP unreachable for %llds -> parking in NET-IDLE",
                     static_cast<long long>(idle_us / 1'000'000LL));
            park_now();
        }
    }
}

bool WifiManager::wake_async() {
    if (!initialized_.load() || !enabled_.load() || scanning_.load() || !has_creds_.load()) {
        return false;
    }
    if (connected_.load() && !parked_.load()) {
        touch_activity();
        return true;
    }
    if (!parked_.load() && (sta_started_.load() || start_issued_.load())) {
        return true; // Already waking/connecting; keep existing unreachable timeout intact
    }
    if (esp_timer_get_time() < auto_wake_blocked_until_us_.load()) {
        return false; // Saved AP was recently unreachable; wait out battery-saving cooldown
    }

    ScopedMutex ctrl(ctrl_mtx_);
    if (!enabled_.load() || scanning_.load()) return false;
    if (connected_.load() && !parked_.load()) {
        touch_activity();
        return true;
    }
    if (!parked_.load() && (sta_started_.load() || start_issued_.load())) return true;

    std::string saved_ssid, saved_pass;
    {
        ScopedMutex lock(mtx_);
        saved_ssid = ssid_;
        saved_pass = pass_;
    }
    if (saved_ssid.empty()) return false;

    parked_.store(false);
    reconnect_attempt_.store(0);
    last_activity_us_.store(esp_timer_get_time());
    modem_ps_active_.store(false);

    wifi_config_t wcfg{};
    const size_t sn = std::min(saved_ssid.size(), sizeof(wcfg.sta.ssid));
    const size_t pn = std::min(saved_pass.size(), sizeof(wcfg.sta.password));
    std::memcpy(wcfg.sta.ssid, saved_ssid.data(), sn);
    std::memcpy(wcfg.sta.password, saved_pass.data(), pn);
    wcfg.sta.pmf_cfg.capable  = true;
    wcfg.sta.pmf_cfg.required = false;
    esp_wifi_set_config(WIFI_IF_STA, &wcfg);

    if (!sta_started_.load() && !start_issued_.load()) {
        ESP_LOGI(TAG, "Auto-waking Wi-Fi radio (SSID='%s')", saved_ssid.c_str());
        start_issued_.store(true);
        if (esp_wifi_start() != ESP_OK) {
            start_issued_.store(false);
            parked_.store(true);
            return false;
        }
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    } else if (sta_started_.load() && !connected_.load()) {
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        if (esp_wifi_connect() == ESP_ERR_WIFI_NOT_STARTED) {
            sta_started_.store(false);
            start_issued_.store(true);
            if (esp_wifi_start() != ESP_OK) {
                start_issued_.store(false);
                parked_.store(true);
                return false;
            }
            esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        }
    }
    return true;
}

bool WifiManager::wake_and_wait(uint32_t timeout_ms, const std::function<bool()>& cancel_cb) {
    last_wake_err_.store(ESP_OK, std::memory_order_release);
    if (!initialized_.load() || !enabled_.load() || !has_credentials()) {
        last_wake_err_.store(ESP_ERR_INVALID_STATE, std::memory_order_release);
        return false;
    }
    ScopedWifiLease lease(*this);
    auto_wake_blocked_until_us_.store(0);
    if (connected_.load() && !parked_.load()) {
        touch_activity();
        set_power_save(false);
        return true;
    }

    auto kick_radio_locked = [&](bool apply_cfg) -> esp_err_t {
        if (!enabled_.load()) return ESP_ERR_INVALID_STATE;
        std::string saved_ssid, saved_pass;
        {
            ScopedMutex lock(mtx_);
            saved_ssid = ssid_;
            saved_pass = pass_;
        }
        if (saved_ssid.empty()) return ESP_ERR_INVALID_STATE;

        const bool was_parked = parked_.load();
        parked_.store(false);
        reconnect_attempt_.store(0);
        last_activity_us_.store(esp_timer_get_time());
        modem_ps_active_.store(false);

        if (apply_cfg || was_parked || !sta_started_.load()) {
            wifi_config_t wcfg{};
            std::strncpy(reinterpret_cast<char*>(wcfg.sta.ssid), saved_ssid.c_str(), sizeof(wcfg.sta.ssid) - 1);
            std::strncpy(reinterpret_cast<char*>(wcfg.sta.password), saved_pass.c_str(), sizeof(wcfg.sta.password) - 1);
            wcfg.sta.pmf_cfg.capable  = true;
            wcfg.sta.pmf_cfg.required = false;
            esp_wifi_set_config(WIFI_IF_STA, &wcfg);
        }

        if (!sta_started_.load() && !start_issued_.load()) {
            ESP_LOGI(TAG, "Waking parked Wi-Fi radio (SSID='%s')", saved_ssid.c_str());
            esp_err_t serr = esp_wifi_start();
            if (serr != ESP_OK) {
                ESP_LOGW(TAG, "esp_wifi_start failed: %s (free=%u, largest=%u)",
                         esp_err_to_name(serr),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                parked_.store(true);
                return serr;
            }
            start_issued_.store(true);
            esp_wifi_set_ps(WIFI_PS_NONE);
        } else if (sta_started_.load() && !connected_.load()) {
            esp_wifi_set_ps(WIFI_PS_NONE);
            esp_err_t cerr = esp_wifi_connect();
            if (cerr == ESP_ERR_WIFI_NOT_STARTED) {
                sta_started_.store(false);
                esp_err_t serr = esp_wifi_start();
                if (serr != ESP_OK) {
                    ESP_LOGW(TAG, "esp_wifi_start recovery failed: %s (free=%u, largest=%u)",
                             esp_err_to_name(serr),
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                    parked_.store(true);
                    start_issued_.store(false);
                    return serr;
                }
                start_issued_.store(true);
                esp_wifi_set_ps(WIFI_PS_NONE);
            }
        }
        return ESP_OK;
    };

    {
        ScopedMutex ctrl(ctrl_mtx_);
        esp_err_t kerr = kick_radio_locked(/*apply_cfg=*/false);
        if (kerr != ESP_OK) {
            last_wake_err_.store(kerr, std::memory_order_release);
            return false;
        }
    }

    const int64_t start_us    = esp_timer_get_time();
    const int64_t deadline_us = start_us + static_cast<int64_t>(timeout_ms) * 1000LL;
    int64_t last_kick_us      = start_us;
    bool    recovered_start   = false;
    while (esp_timer_get_time() < deadline_us) {
        if (connected_.load()) {
            touch_activity();
            esp_wifi_set_ps(WIFI_PS_NONE);
            modem_ps_active_.store(false);
            return true;
        }
        if (cancel_cb && cancel_cb()) {
            last_wake_err_.store(ESP_ERR_INVALID_STATE, std::memory_order_release);
            if (active_leases_.load() <= 1) {
                park_now();
            }
            return false;
        }
        const int64_t now = esp_timer_get_time();
        if (!sta_started_.load() && start_issued_.load() && !recovered_start &&
            (now - start_us) >= 1'500'000LL) {
            // Recover if an earlier start event was lost or dropped
            recovered_start = true;
            ScopedMutex ctrl(ctrl_mtx_);
            if (!sta_started_.load() && !connected_.load()) {
                ESP_LOGW(TAG, "STA_START not received after 1.5s; retrying esp_wifi_start");
                start_issued_.store(false);
                esp_err_t kerr = kick_radio_locked(/*apply_cfg=*/true);
                if (kerr != ESP_OK) {
                    last_wake_err_.store(kerr, std::memory_order_release);
                    return false;
                }
            }
            last_kick_us = now;
        } else if (sta_started_.load() && !connected_.load() &&
                   (now - last_kick_us) >= 3'500'000LL) {
            // Re-kick association if the first connect stalled or a stale disconnect arrived
            esp_wifi_set_ps(WIFI_PS_NONE);
            esp_err_t cerr = esp_wifi_connect();
            if (cerr == ESP_ERR_WIFI_NOT_STARTED) {
                ScopedMutex ctrl(ctrl_mtx_);
                sta_started_.store(false);
                start_issued_.store(false);
                (void)kick_radio_locked(/*apply_cfg=*/true);
            }
            last_kick_us = now;
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }

    if (connected_.load()) {
        touch_activity();
        esp_wifi_set_ps(WIFI_PS_NONE);
        modem_ps_active_.store(false);
        return true;
    }
    last_wake_err_.store(ESP_ERR_TIMEOUT, std::memory_order_release);
    return false;
}

esp_err_t WifiManager::scan_networks(std::vector<WifiNetwork>& out) {
    out.clear();
    if (!initialized_.load()) return ESP_ERR_INVALID_STATE;

    ScopedMutex ctrl(ctrl_mtx_);
    scanning_.store(true);
    parked_.store(false);
    auto_wake_blocked_until_us_.store(0);
    cancel_reconnect();
    last_activity_us_.store(esp_timer_get_time());

    if (!enabled_.load()) {
        enabled_.store(true);
        save_enabled_nvs(true);
    }
    if (!sta_started_.load() && !start_issued_.load()) {
        esp_err_t serr = esp_wifi_start();
        if (serr != ESP_OK) {
            scanning_.store(false);
            return serr;
        }
        start_issued_.store(true);
        esp_wifi_set_ps(WIFI_PS_NONE);
        modem_ps_active_.store(false);
    }
    // Wait briefly for WIFI_EVENT_STA_START when radio was just powered on
    for (int i = 0; i < 60 && !sta_started_.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    esp_wifi_disconnect();

    wifi_scan_config_t scfg{};
    scfg.show_hidden = false;
    esp_err_t err = esp_wifi_scan_start(&scfg, true);
    if (err != ESP_OK) {
        scanning_.store(false);
        if (has_creds_.load() && !parked_.load()) {
            esp_wifi_connect();
        }
        return err;
    }

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    count = std::min<uint16_t>(count, 24);
    std::vector<wifi_ap_record_t> recs(count);
    if (count > 0) {
        esp_wifi_scan_get_ap_records(&count, recs.data());
    }

    for (uint16_t i = 0; i < count; ++i) {
        std::string s(reinterpret_cast<const char*>(recs[i].ssid));
        if (s.empty()) continue;
        bool dup = false;
        for (auto& existing : out) {
            if (existing.ssid == s) {
                if (recs[i].rssi > existing.rssi) existing.rssi = recs[i].rssi;
                dup = true;
                break;
            }
        }
        if (!dup) {
            out.push_back({std::move(s), recs[i].rssi, recs[i].authmode != WIFI_AUTH_OPEN});
        }
    }

    std::sort(out.begin(), out.end(), [](const WifiNetwork& a, const WifiNetwork& b) {
        return a.rssi > b.rssi;
    });

    scanning_.store(false);
    reconnect_attempt_.store(0);
    last_activity_us_.store(esp_timer_get_time());
    bool has_ssid = false;
    { ScopedMutex lock(mtx_); has_ssid = !ssid_.empty(); }
    if (enabled_.load() && !parked_.load() && has_ssid && !connected_.load()) {
        esp_wifi_connect();
    }
    return ESP_OK;
}

esp_err_t WifiManager::connect_and_save(const std::string& ssid, const std::string& pass) {
    if (!initialized_.load()) return ESP_ERR_INVALID_STATE;
    ScopedMutex ctrl(ctrl_mtx_);
    cancel_reconnect();
    reconnect_attempt_.store(0);
    auto_wake_blocked_until_us_.store(0);
    parked_.store(false);
    last_activity_us_.store(esp_timer_get_time());
    {
        ScopedMutex lock(mtx_);
        ssid_ = ssid;
        pass_ = pass;
        ip_str_.clear();
    }
    has_creds_.store(!ssid.empty());
    save_creds_nvs(ssid, pass);

    enabled_.store(true);
    connected_.store(false);
    modem_ps_active_.store(false);

    wifi_config_t wcfg{};
    std::strncpy(reinterpret_cast<char*>(wcfg.sta.ssid), ssid.c_str(), sizeof(wcfg.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(wcfg.sta.password), pass.c_str(), sizeof(wcfg.sta.password) - 1);
    wcfg.sta.pmf_cfg.capable  = true;
    wcfg.sta.pmf_cfg.required = false;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG, "Connecting to '%s'...", ssid.c_str());
    if (!sta_started_.load() && !start_issued_.load()) {
        err = esp_wifi_start();
        if (err == ESP_OK) {
            start_issued_.store(true);
            esp_wifi_set_ps(WIFI_PS_NONE);
        } else {
            parked_.store(true);
        }
        return err; // WIFI_EVENT_STA_START calls esp_wifi_connect()
    }
    esp_wifi_set_ps(WIFI_PS_NONE);
    if (sta_started_.load()) {
        esp_wifi_disconnect();
        return esp_wifi_connect();
    }
    return ESP_OK;
}

void WifiManager::set_power_save(bool enabled) {
    if (!initialized_.load() || !enabled_.load() || !sta_started_.load()) return;
    if (!enabled) {
        last_activity_us_.store(esp_timer_get_time());
        modem_ps_active_.store(false);
        esp_wifi_set_ps(WIFI_PS_NONE);
    } else {
        modem_ps_active_.store(true);
        esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
    }
}

} // namespace gamebub::net
