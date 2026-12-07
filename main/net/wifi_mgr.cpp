#include "net/wifi_mgr.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <nvs.h>

namespace gamebub::net {

static constexpr const char* TAG = "wifi_mgr";
static constexpr const char* NVS_NS = "gb_wifi";

bool WifiManager::load_from_nvs(bool& out_enabled, std::string& out_ssid, std::string& out_pass) {
    nvs_handle_t h{};
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;

    uint8_t en = 1;
    if (nvs_get_u8(h, "enabled", &en) == ESP_OK) out_enabled = (en != 0);

    size_t len = 0;
    if (nvs_get_str(h, "ssid", nullptr, &len) == ESP_OK && len > 1) {
        out_ssid.resize(len - 1);
        nvs_get_str(h, "ssid", out_ssid.data(), &len);
    }
    len = 0;
    if (nvs_get_str(h, "pass", nullptr, &len) == ESP_OK && len > 1) {
        out_pass.resize(len - 1);
        nvs_get_str(h, "pass", out_pass.data(), &len);
    }
    nvs_close(h);
    return !out_ssid.empty();
}

void WifiManager::save_enabled_nvs(bool enabled) {
    nvs_handle_t h{};
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "enabled", enabled ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

void WifiManager::save_creds_nvs(const std::string& ssid, const std::string& pass) {
    nvs_handle_t h{};
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ssid", ssid.c_str());
    nvs_set_str(h, "pass", pass.c_str());
    nvs_set_u8(h, "enabled", 1);
    nvs_commit(h);
    nvs_close(h);
}

bool WifiManager::load_from_file(const char* cfg_path, std::string& out_ssid, std::string& out_pass) {
    FILE* f = std::fopen(cfg_path, "r");
    if (!f) return false;
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (std::strncmp(line, "ssid=", 5) == 0) out_ssid = line + 5;
        else if (std::strncmp(line, "pass=", 5) == 0) out_pass = line + 5;
    }
    std::fclose(f);
    return !out_ssid.empty();
}

static WifiManager::TimeSyncCallback g_sntp_cb;

static void sntp_sync_cb(struct timeval* tv) {
    if (tv && g_sntp_cb) {
        g_sntp_cb(tv->tv_sec);
    }
}

void WifiManager::start_sntp() {
    if (esp_sntp_enabled()) return;
    g_sntp_cb = on_time_sync_;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
}

bool WifiManager::fetch_auto_tz_offset_min(int& out_offset_min) {
    if (!connected_.load()) return false;
    esp_http_client_config_t cfg{};
    cfg.url        = "http://ip-api.com/line/?fields=offset";
    cfg.timeout_ms = 5000;
    cfg.buffer_size = 256;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            char buf[32]{};
            int r = esp_http_client_read(client, buf, sizeof(buf) - 1);
            if (r > 0) {
                buf[r] = '\0';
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
        if (self->enabled_.load() && !self->scanning_.load() && !self->ssid_.empty()) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        self->connected_.store(false);
        self->ip_str_.clear();
        if (self->enabled_.load() && !self->scanning_.load() && !self->ssid_.empty()) {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto* ev = static_cast<ip_event_got_ip_t*>(data);
        char ip_buf[32];
        std::snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&ev->ip_info.ip));
        self->ip_str_ = ip_buf;
        self->connected_.store(true);
        ESP_LOGI(TAG, "Connected to '%s' (%s)", self->ssid_.c_str(), self->ip_str_.c_str());
        self->start_sntp();
    }
}

esp_err_t WifiManager::init(const char* fallback_cfg_path, TimeSyncCallback on_time_sync) {
    on_time_sync_ = std::move(on_time_sync);
    if (initialized_.load()) return ESP_OK;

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
    if (!load_from_nvs(saved_enabled, ssid_, pass_)) {
        if (fallback_cfg_path && load_from_file(fallback_cfg_path, ssid_, pass_)) {
            save_creds_nvs(ssid_, pass_);
        }
    }

    if (!ssid_.empty()) {
        wifi_config_t wcfg{};
        std::strncpy(reinterpret_cast<char*>(wcfg.sta.ssid), ssid_.c_str(), sizeof(wcfg.sta.ssid) - 1);
        std::strncpy(reinterpret_cast<char*>(wcfg.sta.password), pass_.c_str(), sizeof(wcfg.sta.password) - 1);
        esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    }

    enabled_.store(saved_enabled);
    if (saved_enabled) {
        ESP_LOGI(TAG, "Starting Wi-Fi (SSID='%s')", ssid_.c_str());
        esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    } else {
        ESP_LOGI(TAG, "Wi-Fi disabled in settings (power-save mode)");
    }
    return ESP_OK;
}

esp_err_t WifiManager::set_enabled(bool enabled) {
    if (!initialized_.load()) return ESP_ERR_INVALID_STATE;
    if (enabled_.load() == enabled) return ESP_OK;

    enabled_.store(enabled);
    save_enabled_nvs(enabled);

    if (enabled) {
        ESP_LOGI(TAG, "Enabling Wi-Fi");
        esp_err_t err = esp_wifi_start();
    if (err == ESP_OK) esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    return err;
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    } else {
        ESP_LOGI(TAG, "Disabling Wi-Fi");
        connected_.store(false);
        ip_str_.clear();
        esp_wifi_disconnect();
        return esp_wifi_stop();
    }
}

esp_err_t WifiManager::scan_networks(std::vector<WifiNetwork>& out) {
    out.clear();
    if (!initialized_.load()) return ESP_ERR_INVALID_STATE;

    if (!enabled_.load()) {
        set_enabled(true);
    }

    scanning_.store(true);
    esp_wifi_disconnect();

    wifi_scan_config_t scfg{};
    scfg.show_hidden = false;
    esp_err_t err = esp_wifi_scan_start(&scfg, true);
    if (err != ESP_OK) {
        scanning_.store(false);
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
            out.push_back({s, recs[i].rssi, recs[i].authmode != WIFI_AUTH_OPEN});
        }
    }

    std::sort(out.begin(), out.end(), [](const WifiNetwork& a, const WifiNetwork& b) {
        return a.rssi > b.rssi;
    });

    scanning_.store(false);
    if (enabled_.load() && !ssid_.empty() && !connected_.load()) {
        esp_wifi_connect();
    }
    return ESP_OK;
}

esp_err_t WifiManager::connect_and_save(const std::string& ssid, const std::string& pass) {
    if (!initialized_.load()) return ESP_ERR_INVALID_STATE;
    ssid_ = ssid;
    pass_ = pass;
    save_creds_nvs(ssid_, pass_);

    if (!enabled_.load()) {
        enabled_.store(true);
        esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }

    connected_.store(false);
    ip_str_.clear();
    esp_wifi_disconnect();

    wifi_config_t wcfg{};
    std::strncpy(reinterpret_cast<char*>(wcfg.sta.ssid), ssid_.c_str(), sizeof(wcfg.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(wcfg.sta.password), pass_.c_str(), sizeof(wcfg.sta.password) - 1);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG, "Connecting to '%s'...", ssid_.c_str());
    return esp_wifi_connect();
}

void WifiManager::set_power_save(bool enabled) {
    if (!initialized_.load() || !enabled_.load()) return;
    esp_wifi_set_ps(enabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
}

} // namespace gamebub::net
