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
#include <freertos/task.h>

namespace gamebub::net {

enum class WifiState : uint8_t {
    Off = 0, // Radio disabled in settings (red NET-OFF)
    Idle,    // Enabled in settings, parked / standby for battery life (yellow NET-IDLE)
    Active,  // Connected with IP and actively in use (green NET)
};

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

    void      set_notify_task(TaskHandle_t task) { notify_task_.store(task, std::memory_order_release); }
    esp_err_t set_enabled(bool enabled);
    void      set_power_save(bool enabled);
    bool      is_enabled() const { return enabled_.load(); }
    bool      is_connected() const { return connected_.load(); }
    bool      is_parked() const { return parked_.load(); }
    bool      is_connecting() const {
        return enabled_.load() && has_creds_.load() && !parked_.load() &&
               !connected_.load() && !scanning_.load();
    }
    bool      is_radio_awake() const {
        return enabled_.load() && (!parked_.load() || sta_started_.load() || start_issued_.load());
    }
    bool      has_credentials() const;
    WifiState state() const;

    // On-demand Wi-Fi radio management (auto-parks radio to 0 mA when idle/in-game)
    void      acquire_network();
    void      release_network();
    void      touch_activity();
    void      park_now();
    void      poll_idle_park(bool allow_park = true);
    void      clear_auto_wake_cooldown() { auto_wake_blocked_until_us_.store(0); }
    bool      wake_async();
    bool      wake_and_wait(uint32_t timeout_ms, const std::function<bool()>& cancel_cb = {});
    esp_err_t last_wake_error() const { return last_wake_err_.load(std::memory_order_acquire); }

    std::string current_ssid() const;
    std::string ip_address() const;

    esp_err_t scan_networks(std::vector<WifiNetwork>& out);
    esp_err_t connect_and_save(const std::string& ssid, const std::string& pass);
    bool fetch_auto_tz_offset_min(int& out_offset_min);

private:
    static constexpr int64_t kModemSleepDelayUs  =   3'000'000LL; // 3s idle -> WIFI_PS_MAX_MODEM
    static constexpr int64_t kIdleParkDelayUs    =  20'000'000LL; // 20s idle -> stop radio (NET-IDLE)
    static constexpr int64_t kUnavailParkDelayUs =  20'000'000LL; // 20s unreachable AP -> stop radio
    static constexpr int64_t kAutoWakeCooldownUs =  45'000'000LL; // 45s cooldown after AP unreachable

    SemaphoreHandle_t mtx_{nullptr};
    SemaphoreHandle_t ctrl_mtx_{nullptr};
    esp_timer_handle_t reconnect_timer_{nullptr};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> enabled_{false};
    std::atomic<bool> has_creds_{false};
    std::atomic<bool> parked_{false};
    std::atomic<bool> start_issued_{false};
    std::atomic<bool> sta_started_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> scanning_{false};
    std::atomic<bool> modem_ps_active_{false};
    std::atomic<bool> sntp_synced_{false};
    std::atomic<int>  active_leases_{0};
    std::atomic<int64_t> last_activity_us_{0};
    std::atomic<int64_t> auto_wake_blocked_until_us_{0};
    std::atomic<uint8_t> reconnect_attempt_{0};
    std::atomic<uint32_t> stop_done_seq_{0};
    std::atomic<esp_err_t> last_wake_err_{ESP_OK};
    std::atomic<TaskHandle_t> notify_task_{nullptr};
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
    void notify_ui();

    static void reconnect_timer_cb(void* arg);
    static void event_handler(void* arg, esp_event_base_t base, int32_t id, void* data);
};

// RAII guard that holds an active Wi-Fi lease so idle-parking does not stop the radio mid-transfer.
class ScopedWifiLease {
public:
    explicit ScopedWifiLease(WifiManager& mgr) : mgr_(&mgr) { mgr_->acquire_network(); }
    ~ScopedWifiLease() { if (mgr_) mgr_->release_network(); }
    ScopedWifiLease(const ScopedWifiLease&) = delete;
    ScopedWifiLease& operator=(const ScopedWifiLease&) = delete;
private:
    WifiManager* mgr_{nullptr};
};

} // namespace gamebub::net
