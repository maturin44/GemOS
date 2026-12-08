#pragma once

#include <atomic>
#include <cstdint>
#include <esp_blockdev.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <tinyusb_msc.h>

namespace gamebub::hal {

// Built-in hands-free UF2 flasher for Game Bub Rev 4.
// Exposes a virtual FAT16 "GAME BUB" USB drive over TinyUSB MSC without needing
// to hold VOL- or reboot into stock handheld-dfu. Incoming UF2 payloads targeting
// [0x100000, 0x800000) (factory + system_data) are staged into unused upper flash
// [0x800000, 0xF00000), verified, and committed from an IRAM-resident routine
// before rebooting. [0x000000, 0x100000) (bootloader, partition table, NVS, and
// stock handheld-dfu) is never touched so the Power + VOL- failsafe stays intact.
class Uf2Flasher {
public:
    enum class State : uint8_t {
        Idle = 0,
        Waiting,
        Receiving,
        ReadyToCommit,
        Applying,
        Error,
    };

    struct Status {
        State    state{State::Idle};
        uint32_t blocks_received{0};
        uint32_t total_blocks{0};
        int64_t  completed_us{0};
        char     error_msg[48]{};
    };

    // Mount the virtual FAT16 "GAME BUB" UF2 drive over USB OTG.
    esp_err_t begin();

    // Clear staged state / error so the user can drag-and-drop another .uf2 file.
    void reset_transfer();

    // Unmount USB MSC, turn status LED off, and restore USB Serial/JTAG PHY.
    void cancel();

    // Update the GPIO42 purple status LED pattern (call periodically from UI loop).
    void update_led();

    // Thread-safe snapshot of current transfer progress/status.
    Status status() const;

    // Validate the staged firmware image (ESP32-S3 header + app descriptor when
    // factory 0x100000 was written), then detach USB cleanly and compute the
    // pre-flight FNV-1a readback checksum for the IRAM commit stage.
    // On failure, leaves USB mounted in State::Error so the user can retry or exit.
    esp_err_t prepare_and_validate();

    // Execute the IRAM-resident verified copy from staging [0x800000, 0xF00000)
    // to target [0x100000, 0x800000) and reset the ESP32-S3 into the new firmware.
    // Caller must stop Wi-Fi, unmount SD, hold DAC reset, and paint LCD first.
    [[noreturn]] void commit_and_reboot();

private:
    static constexpr uint32_t TARGET_BASE      = 0x100000u;
    static constexpr uint32_t TARGET_END       = 0x800000u;
    static constexpr uint32_t TARGET_SIZE      = TARGET_END - TARGET_BASE; // 7 MiB
    static constexpr uint32_t STAGE_BASE       = 0x800000u;
    static constexpr uint32_t ERASE_BLOCK_SIZE = 0x10000u;                 // 64 KiB
    static constexpr uint32_t NUM_ERASE_BLOCKS = TARGET_SIZE / ERASE_BLOCK_SIZE; // 112
    static constexpr uint32_t UF2_PAYLOAD_SIZE = 256u;
    static constexpr uint32_t MAX_UF2_BLOCKS   = TARGET_SIZE / UF2_PAYLOAD_SIZE; // 28,672
    static constexpr uint32_t BLOCK_MAP_BYTES  = (MAX_UF2_BLOCKS + 7u) / 8u;     // 3,584
    static constexpr uint32_t SECTOR_MAP_BYTES = (NUM_ERASE_BLOCKS + 7u) / 8u;   // 14
    static constexpr uint32_t COALESCE_BYTES   = 4096u;

    esp_blockdev_t               blockdev_{};
    tinyusb_msc_storage_handle_t msc_hdl_{nullptr};
    bool                         usb_active_{false};
    bool                         led_configured_{false};
    int64_t                      led_epoch_us_{0};

    SemaphoreHandle_t            mtx_{nullptr};
    uint8_t*                     block_map_{nullptr};
    uint8_t*                     coalesce_buf_{nullptr};
    uint8_t                      sector_map_[SECTOR_MAP_BYTES]{};

    std::atomic<State>           state_{State::Idle};
    std::atomic<uint32_t>        blocks_received_{0};
    std::atomic<uint32_t>        total_blocks_{0};
    std::atomic<int64_t>         completed_us_{0};
    std::atomic<uint32_t>        in_write_{0};
    char                         error_msg_[48]{};

    // Prepared commit metadata (populated by prepare_and_validate())
    uint32_t                     first_stage_addr_{0};
    uint32_t                     first_sector_fnv1a_{0};
    uint32_t*                    commit_buf_{nullptr};
    uint32_t*                    verify_buf_{nullptr};

    void      set_error(const char* msg);
    void      clear_staging_state_locked();
    void      stop_usb_only();
    void      restore_usb_serial_jtag();
    esp_err_t flush_coalesced(uint32_t& run_stage_addr, uint32_t& run_len);
    esp_err_t handle_disk_read(uint8_t* dst, uint64_t src_addr, size_t len);
    esp_err_t handle_disk_write(const uint8_t* src, uint64_t dst_addr, size_t len);

    static esp_err_t bdl_read(esp_blockdev_handle_t dev, uint8_t* dst, size_t dst_size,
                              uint64_t src_addr, size_t len);
    static esp_err_t bdl_write(esp_blockdev_handle_t dev, const uint8_t* src,
                               uint64_t dst_addr, size_t len);
    static esp_err_t bdl_sync(esp_blockdev_handle_t dev);
    static esp_err_t bdl_ioctl(esp_blockdev_handle_t dev, const uint8_t cmd, void* args);
    static esp_err_t bdl_release(esp_blockdev_handle_t dev);
};

} // namespace gamebub::hal
