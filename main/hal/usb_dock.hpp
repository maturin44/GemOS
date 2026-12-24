#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::hal {

enum class UsbMode : uint8_t {
    Off = 0,
    DockAndConsole,
    MassStorage,
    SerialJtag,
    FlashGbx,
};

// Optional extended dock HID marker bits (sent only by custom dock firmware such as
// apolkosnik/dock-firmware; stock dock firmware leaves bits 29..31 == 0).
constexpr uint32_t DOCK_BTN_KEYBOARD = (1u << 29);
constexpr uint32_t DOCK_BTN_MOUSE    = (1u << 30);
constexpr uint32_t DOCK_BTN_LIGHTGUN = (1u << 31);

enum class DockDeviceKind : uint8_t {
    Gamepad = 0,
    Mouse,
    Keyboard,
    LightGun,
};

struct GamepadInput {
    uint32_t raw_buttons{0};
    bool a{false};
    bool b{false};
    bool x{false};
    bool y{false};
    bool up{false};
    bool down{false};
    bool right{false};
    bool left{false};
    bool system{false};  // Home / Guide button
    bool select{false};
    bool start{false};
    bool capture{false};
    bool l1{false};
    bool r1{false};
    bool l2{false};
    bool r2{false};
    bool l3{false};
    bool r3{false};
    int16_t axis_lx{0};
    int16_t axis_ly{0};
    int16_t axis_lz{0};
    int16_t axis_rx{0};
    int16_t axis_ry{0};
    int16_t axis_rz{0};
};

struct DockGamepad {
    uint32_t       id{0};
    bool           connected{false};
    bool           has_analog{false};
    DockDeviceKind kind{DockDeviceKind::Gamepad};
    char           model[33]{};
    GamepadInput   state{};
};

struct DockMouseDelta {
    int32_t dx{0};
    int32_t dy{0};
    int32_t wheel{0};
    uint8_t buttons{0}; // bit 0: left, bit 1: right, bit 2: middle
    bool    connected{false};
};

struct DockInfo {
    bool     docked{false};
    uint32_t serial{0};
    uint32_t hardware_version{0};
    char     firmware_version[24]{};
};

struct DockSnapshot {
    static constexpr size_t MAX_GAMEPADS = 8;
    static constexpr size_t MAX_SLOTS    = 4;

    DockInfo                              dock{};
    std::array<DockGamepad, MAX_GAMEPADS> gamepads{};
    std::array<uint32_t, MAX_SLOTS>       slot_ids{};       // 0 = unassigned (real Gamepads only)
    std::array<uint32_t, 2>               mouse_slot_ids{}; // 0 = unassigned (persistent Mouse ports 0..1)
    uint32_t                              gamepad_count{0};
    uint32_t                              mouse_count{0};
    uint32_t                              keyboard_count{0};
    uint32_t                              lightgun_count{0};
    uint32_t                              input_seq{0};
};

struct PendingUsbActions {
    bool    dock_changed{false};
    bool    now_docked{false};
    bool    gamepad_toast_valid{false};
    char    gamepad_toast[128]{};
    bool    request_screenshot{false};
    bool    request_reboot{false};
    bool    request_reboot_dfu{false};
    bool    request_enable_debug{false};
    bool    has_lcd_debug{false};
    uint8_t lcd_debug_cmd{0};
    uint8_t lcd_debug_params[15]{};
    uint8_t lcd_debug_param_len{0};
};

class UsbDock {
public:
    // Install ESP_LOG vprintf hook + ring buffer early in app_main() before any boot logs.
    static void install_log_hook();

    esp_err_t init();
    void      set_notify_task(TaskHandle_t task);
    esp_err_t set_mode(UsbMode mode);
    UsbMode   mode() const { return mode_.load(std::memory_order_acquire); }
    bool      is_usb_connected() const;
    bool      is_usb_mounted() const;

    // Hardware power/VBUS pins (Rev 4: VBUS_PGOOD active-low, BATT_CHG active-high)
    static bool is_vbus_present();
    static bool is_battery_charging();

    // Hardware info read from ESP32-S3 eFuse USER_DATA block
    uint32_t    serial_number() const { return efuse_serial_; }
    uint32_t    hardware_version() const { return efuse_hw_ver_; }
    const char* serial_string() const { return serial_str_; }
    // One-line note (e.g. last reset reason + crash breadcrumb) printed in every console banner so it
    // survives the small boot-log ring being flushed by later Wi-Fi/driver messages.
    static void set_boot_note(const char* note);

    // Called from ui_task to check physical VBUS loss and fetch latest dock/gamepad state
    void              poll_vbus_undock();
    void              get_snapshot(DockSnapshot& out) const;
    void              consume_mouse_deltas(std::array<DockMouseDelta, 2>& out);
    void              clear_mouse_deltas();
    PendingUsbActions consume_pending_actions();
    bool              is_docked() const;

    // FlashGBX secondary USB CDC ACM 1 stream helpers (valid when mode() == UsbMode::FlashGbx)
    void   set_flashgbx_rx_task(TaskHandle_t task);
    bool   is_flashgbx_usb_ready() const;
    bool   is_flashgbx_connected() const;
    size_t flashgbx_read(uint8_t* dst, size_t max_len);
    size_t flashgbx_write(const uint8_t* src, size_t len, bool flush = true);

    // Internal hooks invoked by TinyUSB C callbacks (do not call directly)
    bool on_vendor_control_xfer(uint8_t rhport, uint8_t stage, const void* raw_request);
    void on_vendor_bulk_rx(uint8_t itf, const uint8_t* data, size_t len);
    void on_usb_attached();
    void on_usb_detached();
    void on_cdc_state_changed();
    void on_vbus_lost_isr();

    static UsbDock* instance();

private:
    bool handle_control_in(uint8_t req, uint8_t* buf, uint16_t max_len, uint16_t& out_len);
    bool handle_control_out(uint8_t req, uint16_t wValue, const uint8_t* data, size_t len);
    void handle_control_ack(uint8_t req, uint16_t wValue);
    void handle_dock_end_locked();
    void notify_ui();
    void build_descriptors(UsbMode mode);

    std::atomic<UsbMode>      mode_{UsbMode::Off};
    uint32_t                  efuse_serial_{0};
    uint32_t                  efuse_hw_ver_{0};
    char                      serial_str_[12]{"00000000"};
    std::atomic<TaskHandle_t> notify_task_{nullptr};
    bool                      cdc_initialized_{false};
    std::atomic<bool>         cdc1_initialized_{false};
};

} // namespace gamebub::hal
