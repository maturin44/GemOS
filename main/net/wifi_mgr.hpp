#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace gamebub::net {

struct WifiNetwork {
    std::string ssid;
    int8_t      rssi{0};
    bool        secured{true};
};

class WifiManager {
public:
    using TimeSyncCallback = std::function<void(time_t)>;

    esp_err_t init(const char* fallback_cfg_path = "/sdcard/wifi.cfg",
                   TimeSyncCallback on_time_sync = nullptr);

    esp_err_t set_enabled(bool enabled);
    void      set_power_save(bool enabled);
    bool      is_enabled() const { return enabled_.load(); }
    bool      is_connected() const { return connected_.load(); }

    std::string current_ssid() const;
    std::string ip_address() const;

    esp_err_t scan_networks(std::vector<WifiNetwork>& out);
    esp_err_t connect_and_save(const std::string& ssid, const std::string& pass);
    bool fetch_auto_tz_offset_min(int& out_offset_min);

private:
    SemaphoreHandle_t mtx_{nullptr};
    esp_timer_handle_t reconnect_timer_{nullptr};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> enabled_{false};
    std::atomic<bool> sta_started_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> scanning_{false};
    std::atomic<uint8_t> reconnect_attempt_{0};
    std::string ssid_;
    std::string pass_;
    std::string ip_str_;
    TimeSyncCallback on_time_sync_;

    bool load_from_nvs(bool& out_enabled, std::string& out_ssid, std::string& out_pass);
    void save_enabled_nvs(bool enabled);
    void save_creds_nvs(const std::string& ssid, const std::string& pass);
    bool load_from_file(const char* cfg_path, std::string& out_ssid, std::string& out_pass);
    void start_sntp();
    void schedule_reconnect();
    void cancel_reconnect();

    static void reconnect_timer_cb(void* arg);
    static void event_handler(void* arg, esp_event_base_t base, int32_t id, void* data);
};

} // namespace gamebub::net
