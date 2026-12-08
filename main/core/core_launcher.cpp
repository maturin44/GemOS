#include "core/core_launcher.hpp"
#include "core/raii.hpp"
#include "hal/board_rev4.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace gamebub::core {

using namespace gamebub::rev4;
static constexpr const char* TAG = "core_launcher";

namespace cmd {
    constexpr uint32_t GET_STATUS       = 0x0000;
    constexpr uint32_t CORE_RUN         = 0x0100;
    constexpr uint32_t CORE_HALT        = 0x0101;
    constexpr uint32_t SETUP_COMPLETE   = 0x0102;
    constexpr uint32_t NOTIFY_FOCUS     = 0x0200;
    constexpr uint32_t FILE_WRITE_START = 0x0300;
    constexpr uint32_t FILE_WRITE_END   = 0x0301;
    constexpr uint32_t FILE_READ_START  = 0x0302;
    constexpr uint32_t FILE_READ_END    = 0x0303;

    constexpr uint32_t STATUS_SETUP     = 2;
    constexpr uint32_t STATUS_CORE_HALT = 3;
}


static uint8_t enc_bcd(int v) {
    v = std::clamp(v, 0, 99);
    return static_cast<uint8_t>(((v / 10) << 4) | (v % 10));
}

struct GbRtcState {
    uint8_t  sec{0}, min{0}, hour{0};
    uint16_t days{0};
    bool     overflow{false}, halt{false};

    static GbRtcState from_fpga(uint32_t d) {
        return {
            static_cast<uint8_t>((d >> 0) & 0x3F),
            static_cast<uint8_t>((d >> 6) & 0x3F),
            static_cast<uint8_t>((d >> 12) & 0x1F),
            static_cast<uint16_t>((d >> 17) & 0x1FF),
            ((d >> 26) & 1) != 0,
            ((d >> 27) & 1) != 0
        };
    }
    uint32_t to_fpga() const {
        return (static_cast<uint32_t>(sec & 0x3F) << 0)
             | (static_cast<uint32_t>(min & 0x3F) << 6)
             | (static_cast<uint32_t>(hour & 0x1F) << 12)
             | (static_cast<uint32_t>(days & 0x1FF) << 17)
             | (overflow ? (1u << 26) : 0u)
             | (halt ? (1u << 27) : 0u);
    }
    static GbRtcState from_disk(const uint8_t* p) {
        auto r32 = [&](int off) {
            uint32_t v = 0;
            std::memcpy(&v, p + off, 4);
            return v;
        };
        uint32_t w0 = r32(0), w1 = r32(4), w2 = r32(8), w3 = r32(12), w4 = r32(16);
        return {
            static_cast<uint8_t>(w0 & 0x3F),
            static_cast<uint8_t>(w1 & 0x3F),
            static_cast<uint8_t>(w2 & 0x1F),
            static_cast<uint16_t>((w3 & 0xFF) | ((w4 & 1) << 8)),
            ((w4 >> 7) & 1) != 0,
            ((w4 >> 6) & 1) != 0
        };
    }
    void to_disk(uint8_t* p) const {
        uint32_t w[5] = {
            sec, min, hour, static_cast<uint32_t>(days & 0xFF),
            static_cast<uint32_t>(((days & 0x100) >> 8) | (halt ? (1u << 6) : 0u) | (overflow ? (1u << 7) : 0u))
        };
        std::memcpy(p, w, 20);
    }
    void advance(uint64_t secs) {
        if (halt) return;
        uint64_t t = secs + sec; sec = static_cast<uint8_t>(t % 60); t /= 60;
        t += min;  min  = static_cast<uint8_t>(t % 60); t /= 60;
        t += hour; hour = static_cast<uint8_t>(t % 24); t /= 24;
        t += days;
        if (t >= 512) overflow = true;
        days = static_cast<uint16_t>(t % 512);
    }
};

struct GbaDbEntry {
    char     code[5];
    uint32_t save_code;
    uint32_t save_size;
    bool     has_rtc;
    bool     has_rumble;
    bool     has_accel;
    bool     has_gyro;
};

static const GbaDbEntry GBA_DB[] = {
    {"AXPJ", 0b0110, 128*1024, true, false, false, false}, {"AXPE", 0b0110, 128*1024, true, false, false, false},
    {"AXPP", 0b0110, 128*1024, true, false, false, false}, {"AXPI", 0b0110, 128*1024, true, false, false, false},
    {"AXPS", 0b0110, 128*1024, true, false, false, false}, {"AXPD", 0b0110, 128*1024, true, false, false, false},
    {"AXPF", 0b0110, 128*1024, true, false, false, false},
    {"AXVJ", 0b0110, 128*1024, true, false, false, false}, {"AXVP", 0b0110, 128*1024, true, false, false, false},
    {"AXVE", 0b0110, 128*1024, true, false, false, false}, {"AXVI", 0b0110, 128*1024, true, false, false, false},
    {"AXVS", 0b0110, 128*1024, true, false, false, false}, {"AXVD", 0b0110, 128*1024, true, false, false, false},
    {"AXVF", 0b0110, 128*1024, true, false, false, false},
    {"BPEJ", 0b0110, 128*1024, true, false, false, false}, {"BPEE", 0b0110, 128*1024, true, false, false, false},
    {"BPEP", 0b0110, 128*1024, true, false, false, false}, {"BPEI", 0b0110, 128*1024, true, false, false, false},
    {"BPES", 0b0110, 128*1024, true, false, false, false}, {"BPED", 0b0110, 128*1024, true, false, false, false},
    {"BPEF", 0b0110, 128*1024, true, false, false, false},
    {"BKAJ", 0b0110, 128*1024, true, false, false, false},
    {"BLJJ", 0b0010,  64*1024, true, false, false, false}, {"BLJK", 0b0010,  64*1024, true, false, false, false},
    {"BLVJ", 0b0010,  64*1024, true, false, false, false}, {"BR4J", 0b0010,  64*1024, true, false, false, false},
    {"U3IJ", 0b1011,   8*1024, true, false, false, false}, {"U3IE", 0b1011,   8*1024, true, false, false, false},
    {"U3IP", 0b1011,   8*1024, true, false, false, false}, {"U32J", 0b1011,   8*1024, true, false, false, false},
    {"U32E", 0b1011,   8*1024, true, false, false, false}, {"U32P", 0b1011,   8*1024, true, false, false, false},
    {"U33J", 0b1011,   8*1024, true, false, false, false},
    {"KHPJ", 0b1011,   8*1024, false, false, true,  false},
    {"KYGJ", 0b1011,   8*1024, false, false, true,  false}, {"KYGE", 0b1011,   8*1024, false, false, true,  false},
    {"KYGP", 0b1011,   8*1024, false, false, true,  false},
    {"RZWJ", 0b0001,  32*1024, false, true,  false, true }, {"RZWE", 0b0001,  32*1024, false, true,  false, true },
    {"V49J", 0b0001,  32*1024, false, true,  false, false}, {"V49E", 0b0001,  32*1024, false, true,  false, false},
    {"V49P", 0b0001,  32*1024, false, true,  false, false},
    {"2GBP", 0b0001,  32*1024, false, true,  false, false}, {"2ATE", 0b0001,  32*1024, false, true,  false, false},
};

static const GbaDbEntry* lookup_gba_db(const uint8_t* code4) {
    for (const auto& e : GBA_DB) {
        if (std::memcmp(e.code, code4, 4) == 0) return &e;
    }
    return nullptr;
}

static void write_gba_rtc_from_localtime(hal::FpgaBus& fpga) {
    time_t now = std::time(nullptr);
    struct tm lt{};
    localtime_r(&now, &lt);
    int yr = (lt.tm_year + 1900) % 100;
    uint32_t lo = (static_cast<uint32_t>(enc_bcd(yr)) << 0)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_mon + 1)) << 8)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_mday)) << 16)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_wday)) << 24); // Sunday = 0
    uint32_t hi = (static_cast<uint32_t>(enc_bcd(lt.tm_hour)) << 0)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_min)) << 8)
                | (static_cast<uint32_t>(enc_bcd(lt.tm_sec)) << 16)
                | (0x40u << 24); // STATUS_24H
    fpga.write_u32(0x0000'0200, lo);
    fpga.write_u32(0x0000'0204, hi);
}

static bool file_exists(const std::string& p) {
    struct stat st{};
    return (stat(p.c_str(), &st) == 0) && S_ISREG(st.st_mode);
}

static std::string make_ext_path(const std::string& rom_path, const char* new_ext) {
    size_t dot = rom_path.find_last_of('.');
    size_t slash = rom_path.find_last_of('/');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        return rom_path.substr(0, dot) + new_ext;
    }
    return rom_path + new_ext;
}

static std::string make_sav_path(const std::string& rom_path) {
    return make_ext_path(rom_path, ".sav");
}

static std::string make_rom_title(const std::string& rom_path) {
    size_t slash = rom_path.find_last_of('/');
    const char* base = (slash != std::string::npos) ? (rom_path.c_str() + slash + 1) : rom_path.c_str();
    char clean[88]{};
    RomIndex::make_display_name(base, clean, sizeof(clean));
    return clean[0] ? std::string(clean) : std::string(base);
}

CoreLauncher::CoreLauncher(hal::FpgaBus& fpga, hal::LcdIli9806e& lcd, hal::Backlight& bl)
    : fpga_(fpga), lcd_(lcd), bl_(bl) {
    overrides_.load();
}

std::string CoreLauncher::resolve_system_file(const char* filename) {
    std::string sd = std::string("/sdcard/system/") + filename;
    if (file_exists(sd)) return sd;
    return std::string("/system/") + filename;
}

esp_err_t CoreLauncher::reprogram_with_lcd_guard(const std::string& bit_path, uint32_t sysclk_hz,
                                                 bool defer_backlight) {
    if (lcd_awake_) {
        bl_.set_enabled(false);
        lcd_.enter_sleep();
        lcd_awake_ = false;
        backlight_deferred_ = false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_err_t err = fpga_.program_from_file(bit_path.c_str());
    if (err != ESP_OK) {
        return err;
    }

    fpga_.set_system_clock_hz(sysclk_hz);
    fpga_.set_internal_display_mode();
    fpga_.write_u32(reg::CTRL_IRQ_ENABLE, reg::irq::BUTTON);
    if (bit_path.find("boot.bit") != std::string::npos) {
        // Push stock GameBub logo off-screen before LCD wakes
        fpga_.write_u32(0x0000'0000, 0u);   // REG_LOGO_ANIM = 0
        fpga_.write_u32(0x0000'0004, 480u); // REG_LOGO_Y = 480 (hidden)
    }

    lcd_.exit_sleep();
    lcd_awake_ = true;
    lcd_wake_us_ = esp_timer_get_time();
    drew_progress_ = false;

    if (defer_backlight) {
        // Overlap the 200 ms panel wake settle time with ROM loading; backlight turns on
        // automatically once either loading finishes or the progress bar appears.
        backlight_deferred_ = true;
    } else {
        vTaskDelay(pdMS_TO_TICKS(200)); // Stock empirical LCD stabilize delay
        bl_.set_enabled(true);
        backlight_deferred_ = false;
    }
    return ESP_OK;
}

void CoreLauncher::ensure_lcd_backlight_ready() {
    if (!backlight_deferred_) return;
    const int64_t elapsed_us = esp_timer_get_time() - lcd_wake_us_;
    if (elapsed_us < 200'000) {
        const int64_t rem_ms = (200'000 - elapsed_us + 999) / 1000;
        vTaskDelay(pdMS_TO_TICKS(rem_ms));
    }
    bl_.set_enabled(true);
    backlight_deferred_ = false;
}

void CoreLauncher::clear_overlay_fast() {
    constexpr uint32_t TOTAL_PIXELS = 360u * 240u; // ARGB1555 360x240 overlay
    size_t chunk_px = 4096; // 8 KiB
    auto* zeros = static_cast<uint16_t*>(
        heap_caps_calloc(chunk_px, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!zeros) {
        chunk_px = 2048;
        zeros = static_cast<uint16_t*>(
            heap_caps_calloc(chunk_px, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
    if (!zeros) return;

    uint32_t px = 0;
    while (px < TOTAL_PIXELS) {
        size_t n = std::min<size_t>(chunk_px, TOTAL_PIXELS - px);
        fpga_.write_overlay(px * sizeof(uint16_t), {zeros, n});
        px += static_cast<uint32_t>(n);
    }
    heap_caps_free(zeros);
}

esp_err_t CoreLauncher::load_boot_menu() {
    if (imu_) {
        if (active_has_accel_) imu_->enable_accel(false);
        if (active_has_gyro_)  imu_->enable_gyro(false);
    }
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    active_has_rumble_ = false;
    active_default_rtc_ = false;
    active_rtc_override_ = RtcOverride::Auto;
    active_cart_cfg_base_ = 0;
    active_is_physical_cart_ = false;
    active_rom_path_.clear();
    active_rom_title_.clear();
    running_ = false;
    active_sys_ = SystemType::Unknown;
    return reprogram_with_lcd_guard(resolve_system_file("boot.bit.hs"), 8 * 1024 * 1024, false);
}

esp_err_t CoreLauncher::run_cmd(std::span<const uint32_t> req, std::span<uint32_t> resp, uint32_t timeout_ms) {
    // Wait for any previous command handshake to finish clearing
    int64_t wait_t0 = esp_timer_get_time();
    uint32_t pre_status = 0;
    int pre_polls = 0;
    while ((esp_timer_get_time() - wait_t0) < 50'000) {
        fpga_.read_u32(reg::CTRL_CMD_HOST, pre_status);
        if ((pre_status & 0b0011) == 0) break;
        if (pre_polls++ < 10) esp_rom_delay_us(100);
        else vTaskDelay(pdMS_TO_TICKS(1));
    }

    for (size_t i = 0; i < req.size(); ++i) {
        fpga_.write_u32(reg::CMD_HOST_BASE + static_cast<uint32_t>(i * 4), req[i]);
    }
    fpga_.write_u32(reg::CTRL_CMD_HOST, 0b1000);

    int64_t t0 = esp_timer_get_time();
    uint32_t status = 0;
    int polls = 0;
    while (true) {
        if ((esp_timer_get_time() - t0) > static_cast<int64_t>(timeout_ms) * 1000) {
            ESP_LOGE(TAG, "Core cmd 0x%04lX timed out (CTRL_CMD_HOST=0x%08lX)",
                     static_cast<unsigned long>(req[0]), static_cast<unsigned long>(status));
            fpga_.write_u32(reg::CTRL_CMD_HOST, 0);
            return ESP_ERR_TIMEOUT;
        }
        fpga_.read_u32(reg::CTRL_CMD_HOST, status);
        if (status & 0b0011) break;
        if (polls++ < 10) esp_rom_delay_us(100);
        else vTaskDelay(pdMS_TO_TICKS(1));
    }

    for (size_t i = 0; i < resp.size(); ++i) {
        fpga_.read_u32(reg::CMD_HOST_BASE + static_cast<uint32_t>(i * 4), resp[i]);
    }
    fpga_.write_u32(reg::CTRL_CMD_HOST, 0);
    for (int i = 0; i < 20; ++i) {
        uint32_t clr = 0;
        fpga_.read_u32(reg::CTRL_CMD_HOST, clr);
        if ((clr & 0b0011) == 0) break;
        esp_rom_delay_us(100);
    }
    if (status & 0b0001) {
        ESP_LOGW(TAG, "Core cmd 0x%04lX failed (CTRL_CMD_HOST=0x%08lX)",
                 static_cast<unsigned long>(req[0]), static_cast<unsigned long>(status));
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t CoreLauncher::poll_status(uint32_t expected, uint32_t timeout_ms) {
    int64_t t0 = esp_timer_get_time();
    uint32_t last_st = 0xFFFFFFFFu;
    while ((esp_timer_get_time() - t0) <= static_cast<int64_t>(timeout_ms) * 1000) {
        uint32_t req[1] = {cmd::GET_STATUS};
        uint32_t st[1]  = {0};
        esp_err_t rc = run_cmd(req, st, 250);
        if (rc == ESP_OK) {
            last_st = st[0];
            if (st[0] == expected) return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_LOGW(TAG, "poll_status timeout waiting for %lu (last status=%lu)",
             static_cast<unsigned long>(expected), static_cast<unsigned long>(last_st));
    return ESP_ERR_TIMEOUT;
}

esp_err_t CoreLauncher::start_core_execution(uint32_t setup_timeout_ms) {
    uint32_t setup_done[1] = {cmd::SETUP_COMPLETE};
    esp_err_t err = run_cmd(setup_done, {}, setup_timeout_ms);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_CORE_HALT, setup_timeout_ms)) != ESP_OK) return err;

    // Clear the overlay cleanly before the core begins rendering frames
    clear_overlay_fast();
    drew_progress_ = false;

    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);
    fpga_.write_u32(reg::CTRL_VIBRATE, 1);

    uint32_t run_req[1] = {cmd::CORE_RUN};
    if ((err = run_cmd(run_req, {}, 500)) != ESP_OK) return err;
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    if ((err = run_cmd(focus_req, {}, 500)) != ESP_OK) return err;

    ensure_lcd_backlight_ready();
    return ESP_OK;
}

namespace {

struct ScopedFd {
    int fd{-1};
    explicit ScopedFd(int f) : fd(f) {}
    ~ScopedFd() { if (fd >= 0) ::close(fd); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
};

struct AsyncReadState {
    int               fd{-1};
    uint8_t*          buf[2]{nullptr, nullptr};
    size_t            chunk_sz{0};
    uint32_t          max_bytes{0};
    size_t            filled_len[2]{0, 0};
    bool              eof[2]{false, false};
    bool              io_err[2]{false, false};
    std::atomic<bool> abort{false};
    SemaphoreHandle_t empty_sem[2]{nullptr, nullptr};
    SemaphoreHandle_t full_sem[2]{nullptr, nullptr};
    SemaphoreHandle_t done_sem{nullptr};
};

void async_reader_task(void* arg) {
    auto* st = static_cast<AsyncReadState*>(arg);
    int slot = 0;
    uint32_t read_total = 0;

    while (!st->abort.load(std::memory_order_acquire)) {
        xSemaphoreTake(st->empty_sem[slot], portMAX_DELAY);
        if (st->abort.load(std::memory_order_acquire)) break;

        size_t to_read = st->chunk_sz;
        if (st->max_bytes > 0) {
            if (read_total >= st->max_bytes) {
                st->filled_len[slot] = 0;
                st->eof[slot]        = true;
                st->io_err[slot]     = false;
                xSemaphoreGive(st->full_sem[slot]);
                break;
            }
            to_read = std::min<size_t>(to_read, st->max_bytes - read_total);
        }

        size_t got = 0;
        bool err = false;
        while (got < to_read) {
            ssize_t r = ::read(st->fd, st->buf[slot] + got, to_read - got);
            if (r < 0) { err = true; break; }
            if (r == 0) break;
            got += static_cast<size_t>(r);
        }

        st->filled_len[slot] = got;
        st->eof[slot]        = (got == 0 && !err);
        st->io_err[slot]     = err;
        read_total += static_cast<uint32_t>(got);
        xSemaphoreGive(st->full_sem[slot]);

        if (got == 0 || err) break;
        slot ^= 1;
    }

    xSemaphoreGive(st->done_sem);
    vTaskDelete(nullptr);
}

} // namespace

esp_err_t CoreLauncher::load_file_to_fpga(uint16_t file_id, const std::string& path,
                                          uint32_t addr, uint32_t max_hz, hal::WordSize ws,
                                          uint32_t* out_size,
                                          void (*chunk_cb)(void*, const uint8_t*, size_t),
                                          void* cb_ctx,
                                          uint32_t max_bytes,
                                          bool show_progress) {
    ScopedFd fd(::open(path.c_str(), O_RDONLY));
    if (fd.fd < 0) return ESP_ERR_NOT_FOUND;

    struct stat st_buf{};
    uint32_t file_size = 0;
    if (::fstat(fd.fd, &st_buf) == 0 && st_buf.st_size > 0) {
        file_size = static_cast<uint32_t>(st_buf.st_size);
    }
    const uint32_t expected_total = (max_bytes > 0 && (file_size == 0 || file_size > max_bytes))
                                        ? max_bytes
                                        : file_size;

    uint32_t cur_hz = max_hz;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            if (::lseek(fd.fd, 0, SEEK_SET) < 0) return ESP_FAIL;
            cur_hz = std::max<uint32_t>(4'000'000u, cur_hz / 2u);
            ESP_LOGW(TAG, "Retrying file %u load at %lu Hz", file_id, static_cast<unsigned long>(cur_hz));
        }

        // Clear any stale FPGA SPI FIFO overflow/underflow flag before streaming
        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW | reg::irq::SPI_RESP_UNDERFLOW);

        uint32_t start_req[2] = {cmd::FILE_WRITE_START, file_id};
        esp_err_t err = run_cmd(start_req, {}, 1000);
        if (err != ESP_OK) return err;

        int64_t t_start = esp_timer_get_time();
        int64_t last_prog_us = 0;
        uint8_t last_pct = 255;
        auto* active_cb = (attempt == 0) ? chunk_cb : nullptr;

        auto maybe_progress = [&](uint32_t loaded) {
            if (!show_progress || !progress_cb_ || expected_total == 0) return;
            const int64_t now = esp_timer_get_time();
            // Keep backlight off for fast ROMs (<200 ms) so they boot straight into the game;
            // once the LCD panel is awake (>200 ms) and loading continues, show live progress.
            if (!drew_progress_ && (now - lcd_wake_us_) < 200'000) return;
            const uint8_t pct = static_cast<uint8_t>(std::min<uint64_t>(
                100u, (static_cast<uint64_t>(loaded) * 100u) / expected_total));
            if (!drew_progress_) {
                progress_cb_(pct, false);
                if (backlight_deferred_) {
                    bl_.set_enabled(true);
                    backlight_deferred_ = false;
                }
                drew_progress_ = true;
                last_prog_us = now;
                last_pct = pct;
            } else if ((pct != last_pct && (now - last_prog_us) >= 100'000) ||
                       (pct == 100 && last_pct != 100)) {
                progress_cb_(pct, true);
                last_prog_us = now;
                last_pct = pct;
            }
        };

        uint32_t total = 0;
        uint32_t next_yield_bytes = 4 * 1024 * 1024;
        bool used_async = false;

        // For large files (>= 128 KiB), overlap Core 0 SDMMC reads with Core 1 QSPI writes
        // via a double-buffered ping-pong DMA pipeline (matching stock background_io).
        if (expected_total >= 128 * 1024) {
            const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
            size_t chunk_sz = (largest >= 96 * 1024) ? (32 * 1024) : (16 * 1024);

            AsyncReadState ast{};
            ast.fd        = fd.fd;
            ast.chunk_sz  = chunk_sz;
            ast.max_bytes = max_bytes;
            ast.buf[0]    = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            ast.buf[1]    = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (!ast.buf[0] || !ast.buf[1]) {
                heap_caps_free(ast.buf[0]);
                heap_caps_free(ast.buf[1]);
                ast.buf[0] = ast.buf[1] = nullptr;
                if (chunk_sz > 16 * 1024) {
                    chunk_sz = 16 * 1024;
                    ast.chunk_sz = chunk_sz;
                    ast.buf[0] = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                    ast.buf[1] = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                }
            }

            if (ast.buf[0] && ast.buf[1]) {
                ast.empty_sem[0] = xSemaphoreCreateBinary();
                ast.empty_sem[1] = xSemaphoreCreateBinary();
                ast.full_sem[0]  = xSemaphoreCreateBinary();
                ast.full_sem[1]  = xSemaphoreCreateBinary();
                ast.done_sem     = xSemaphoreCreateBinary();

                if (ast.empty_sem[0] && ast.empty_sem[1] &&
                    ast.full_sem[0]  && ast.full_sem[1]  && ast.done_sem) {
                    xSemaphoreGive(ast.empty_sem[0]);
                    xSemaphoreGive(ast.empty_sem[1]);

                    if (xTaskCreatePinnedToCore(&async_reader_task, "rom_io", 4096, &ast, 4, nullptr, 0) == pdPASS) {
                        used_async = true;
                        int slot = 0;
                        while (true) {
                            xSemaphoreTake(ast.full_sem[slot], portMAX_DELAY);
                            if (ast.io_err[slot]) { err = ESP_FAIL; break; }
                            size_t n = ast.filled_len[slot];
                            if (n == 0 || ast.eof[slot]) break;

                            err = fpga_.write_block(cur_hz, ws, addr + total, {ast.buf[slot], n});
                            if (err == ESP_OK && active_cb) active_cb(cb_ctx, ast.buf[slot], n);
                            total += static_cast<uint32_t>(n);

                            xSemaphoreGive(ast.empty_sem[slot]);
                            if (err != ESP_OK) break;

                            maybe_progress(total);
                            if (total >= next_yield_bytes) {
                                next_yield_bytes += 4 * 1024 * 1024;
                                vTaskDelay(1); // Keep IDLE1 WDT fed on fast SD cards
                            }
                            slot ^= 1;
                        }

                        ast.abort.store(true, std::memory_order_release);
                        xSemaphoreGive(ast.empty_sem[0]);
                        xSemaphoreGive(ast.empty_sem[1]);
                        xSemaphoreTake(ast.done_sem, portMAX_DELAY);
                    }
                }

                if (ast.empty_sem[0]) vSemaphoreDelete(ast.empty_sem[0]);
                if (ast.empty_sem[1]) vSemaphoreDelete(ast.empty_sem[1]);
                if (ast.full_sem[0])  vSemaphoreDelete(ast.full_sem[0]);
                if (ast.full_sem[1])  vSemaphoreDelete(ast.full_sem[1]);
                if (ast.done_sem)     vSemaphoreDelete(ast.done_sem);
            }
            heap_caps_free(ast.buf[0]);
            heap_caps_free(ast.buf[1]);
        }

        if (!used_async) {
            size_t chunk_sz = (expected_total >= 32 * 1024) ? (32 * 1024) : (16 * 1024);
            auto* buf = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (!buf && chunk_sz > 16 * 1024) {
                chunk_sz = 16 * 1024;
                buf = static_cast<uint8_t*>(heap_caps_malloc(chunk_sz, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            }
            if (!buf) return ESP_ERR_NO_MEM;

            while (true) {
                size_t to_read = chunk_sz;
                if (max_bytes > 0) {
                    if (total >= max_bytes) break;
                    to_read = std::min<size_t>(chunk_sz, max_bytes - total);
                }
                size_t got = 0;
                while (got < to_read) {
                    ssize_t r = ::read(fd.fd, buf + got, to_read - got);
                    if (r < 0) { err = ESP_FAIL; break; }
                    if (r == 0) break;
                    got += static_cast<size_t>(r);
                }
                if (err != ESP_OK || got == 0) break;

                err = fpga_.write_block(cur_hz, ws, addr + total, {buf, got});
                if (err != ESP_OK) break;
                if (active_cb) active_cb(cb_ctx, buf, got);
                total += static_cast<uint32_t>(got);
                maybe_progress(total);
                if (total >= next_yield_bytes) {
                    next_yield_bytes += 4 * 1024 * 1024;
                    vTaskDelay(1);
                }
            }
            heap_caps_free(buf);
        }

        if (err != ESP_OK) return err;

        uint32_t end_req[4] = {cmd::FILE_WRITE_END, file_id, total, 0};
        err = run_cmd(end_req, {}, 1000);
        if (err != ESP_OK) return err;

        uint32_t irq_pending = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
            (irq_pending & reg::irq::SPI_REQ_OVERFLOW)) {
            ESP_LOGE(TAG, "FPGA SPI request FIFO overflow on file %u @ %lu Hz (IRQ=0x%08lX)",
                     file_id, static_cast<unsigned long>(cur_hz), static_cast<unsigned long>(irq_pending));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
            if (attempt == 0) continue;
            return ESP_FAIL;
        }

        if (out_size) *out_size = total;
        const int64_t ms = std::max<int64_t>(1, (esp_timer_get_time() - t_start) / 1000);
        const float mbps = (static_cast<float>(total) / (1024.0f * 1024.0f)) / (static_cast<float>(ms) / 1000.0f);
        ESP_LOGI(TAG, "Loaded file %u (%lu bytes) from %s in %lld ms (%.1f MB/s%s)",
                 file_id, static_cast<unsigned long>(total), path.c_str(),
                 static_cast<long long>(ms), mbps, used_async ? ", async" : "");
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t CoreLauncher::clear_file_slot(uint16_t file_id, uint32_t addr, uint32_t len,
                                        uint32_t max_hz, hal::WordSize ws) {
    constexpr size_t CHUNK = 8 * 1024;
    auto* buf = static_cast<uint8_t*>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!buf) return ESP_ERR_NO_MEM;
    std::memset(buf, 0xFF, CHUNK);

    uint32_t cur_hz = max_hz;
    esp_err_t final_err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            cur_hz = std::max<uint32_t>(4'000'000u, cur_hz / 2u);
        }
        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);

        uint32_t start_req[2] = {cmd::FILE_WRITE_START, file_id};
        esp_err_t err = run_cmd(start_req, {}, 1000);
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t pos = 0;
        while (pos < len) {
            size_t n = std::min<size_t>(CHUNK, len - pos);
            err = fpga_.write_block(cur_hz, ws, addr + pos, {buf, n});
            if (err != ESP_OK) break;
            pos += static_cast<uint32_t>(n);
        }
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t end_req[4] = {cmd::FILE_WRITE_END, file_id, len, 0};
        err = run_cmd(end_req, {}, 1000);
        if (err != ESP_OK) { final_err = err; break; }

        uint32_t irq_pending = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
            (irq_pending & reg::irq::SPI_REQ_OVERFLOW)) {
            ESP_LOGE(TAG, "FPGA SPI FIFO overflow clearing slot %u @ %lu Hz",
                     file_id, static_cast<unsigned long>(cur_hz));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_REQ_OVERFLOW);
            final_err = ESP_FAIL;
            continue;
        }
        final_err = ESP_OK;
        break;
    }
    heap_caps_free(buf);
    return final_err;
}

void CoreLauncher::sync_hw_sysclk() {
    uint32_t hw_clk = 0;
    if (fpga_.read_u32(reg::INFO_SYSCLK_HZ, hw_clk) == ESP_OK &&
        hw_clk >= 1'000'000u && hw_clk <= 100'000'000u) {
        fpga_.set_system_clock_hz(hw_clk);
    }
}

esp_err_t CoreLauncher::verify_rom_in_sdram(const std::string& rom_path, uint32_t rom_size) {
    if (rom_size < 64) return ESP_OK;

    // Sample header (0x00), midpoint, and tail of ROM in SDRAM (< 0.5 ms total)
    struct CheckSpan { uint32_t off; uint32_t len; };
    CheckSpan spans[3] = {
        { 0u, std::min<uint32_t>(192u, rom_size & ~3u) },
        { (rom_size / 2u) & ~3u, 64u },
        { (rom_size - 64u) & ~3u, 64u },
    };

    ScopedFile f(std::fopen(rom_path.c_str(), "rb"));
    if (!f) return ESP_OK;

    uint8_t expect[192]{};
    auto* actual = static_cast<uint8_t*>(
        heap_caps_malloc(192, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!actual) return ESP_OK;

    esp_err_t res = ESP_OK;
    for (const auto& sp : spans) {
        if (sp.len < 4 || sp.off + sp.len > rom_size) continue;
        if (std::fseek(f.get(), static_cast<long>(sp.off), SEEK_SET) != 0 ||
            std::fread(expect, 1, sp.len, f.get()) != sp.len) {
            continue;
        }
        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
        if (fpga_.read_block(4'000'000, hal::WordSize::Bits32, 0x3000'0000u + sp.off, {actual, sp.len}) != ESP_OK) {
            ESP_LOGE(TAG, "SDRAM readback error at 0x%08lX", static_cast<unsigned long>(sp.off));
            res = ESP_FAIL;
            break;
        }
        uint32_t irq_p = 0;
        if (fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_p) == ESP_OK && (irq_p & reg::irq::SPI_RESP_UNDERFLOW)) {
            ESP_LOGW(TAG, "SPI response underflow verifying SDRAM at 0x%08lX", static_cast<unsigned long>(sp.off));
            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
            continue;
        }
        if (std::memcmp(expect, actual, sp.len) != 0) {
            size_t bad = 0;
            while (bad < sp.len && expect[bad] == actual[bad]) ++bad;
            const size_t w = bad & ~size_t(3);
            ESP_LOGE(TAG, "SDRAM ROM mismatch at 0x%08lX: expect %02X %02X %02X %02X, got %02X %02X %02X %02X",
                     static_cast<unsigned long>(sp.off + bad),
                     expect[w], expect[w + 1], expect[w + 2], expect[w + 3],
                     actual[w], actual[w + 1], actual[w + 2], actual[w + 3]);
            res = ESP_FAIL;
            break;
        }
    }
    heap_caps_free(actual);
    return res;
}

void CoreLauncher::write_gb_rtc_from_save_or_localtime() {
    GbRtcState st{}, latched{};
    bool loaded_rtc = false;
    if (!active_sav_path_.empty()) {
        if (ScopedFile rf(std::fopen(active_sav_path_.c_str(), "rb")); rf) {
            if (std::fseek(rf.get(), static_cast<long>(active_sav_size_), SEEK_SET) == 0) {
                uint8_t rbuf[48]{};
                if (std::fread(rbuf, 1, 48, rf.get()) == 48) {
                    st = GbRtcState::from_disk(rbuf);
                    latched = GbRtcState::from_disk(rbuf + 20);
                    uint64_t saved_ts = 0;
                    std::memcpy(&saved_ts, rbuf + 40, 8);
                    time_t now = std::time(nullptr);
                    if (now > static_cast<time_t>(saved_ts)) {
                        st.advance(static_cast<uint64_t>(now - static_cast<time_t>(saved_ts)));
                    }
                    loaded_rtc = true;
                }
            }
        }
    }
    if (!loaded_rtc) {
        time_t now = std::time(nullptr);
        struct tm lt{};
        localtime_r(&now, &lt);
        st.sec  = static_cast<uint8_t>(lt.tm_sec);
        st.min  = static_cast<uint8_t>(lt.tm_min);
        st.hour = static_cast<uint8_t>(lt.tm_hour);
        st.days = static_cast<uint16_t>(lt.tm_yday);
        latched = st;
    }
    fpga_.write_u32(0x0000'0018, st.to_fpga());
    fpga_.write_u32(0x0000'001C, latched.to_fpga());
}

void CoreLauncher::apply_active_cart_cfg_and_rtc(bool init_rtc) {
    if (active_is_physical_cart_) return;
    if (active_sys_ == SystemType::GBA) {
        const bool has_gpio = active_has_rtc_ || active_has_rumble_ || active_has_gyro_;
        const uint32_t cart_cfg = active_cart_cfg_base_
                                | ((has_gpio       ? 1u : 0u) << 5)
                                | ((active_has_rtc_ ? 1u : 0u) << 7);
        fpga_.write_u32(0x0000'0000, cart_cfg);
        if (init_rtc) {
            write_gba_rtc_from_localtime(fpga_);
        }
    } else if (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) {
        if (init_rtc && active_has_rtc_) {
            write_gb_rtc_from_save_or_localtime();
        }
        const uint32_t cart_cfg = active_cart_cfg_base_
                                | ((active_has_rtc_ ? 1u : 0u) << 5);
        fpga_.write_u32(0x0000'0004, cart_cfg);
    }
}

esp_err_t CoreLauncher::write_dmg_palette(int palette_idx) {
    // Stock mGBA DMG palettes from dmg_palette.rs
    static constexpr uint16_t kPalettes[3][4] = {
        { 0x0000, 0x294A, 0x56B5, 0x7FFF }, // Grayscale
        { 0x0CA1, 0x1504, 0x25A6, 0x4689 }, // DMG Green
        { 0x0CA4, 0x258A, 0x4270, 0x52D4 }, // GB Pocket
    };
    const int idx = std::clamp(palette_idx, 0, 2);
    auto* pal = static_cast<uint16_t*>(
        heap_caps_malloc(16 * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!pal) return ESP_ERR_NO_MEM;
    for (int i = 0; i < 16; ++i) pal[i] = kPalettes[idx][i & 3];

    esp_err_t err = fpga_.write_block(10'000'000, hal::WordSize::Bits16, 0x2000'0000,
                                      {reinterpret_cast<const uint8_t*>(pal), 16 * sizeof(uint16_t)});
    heap_caps_free(pal);
    if (err != ESP_OK) return err;
    return fpga_.write_u32(0x0000'0030, static_cast<uint32_t>(kPalettes[idx][3]));
}

esp_err_t CoreLauncher::write_color_correction(uint32_t base_addr, int profile_idx) {
    // Stock Pokefan531 / hunterk presets from color_correction.rs
    struct ColorProfile {
        float in_gamma;
        float out_gamma;
        float luminance;
        float matrix[9];
    };
    static constexpr ColorProfile kProfiles[6] = {
        { 1.0f, 1.0f, 1.0f,   { 1.0f, 0.0f, 0.0f,     0.0f, 1.0f, 0.0f,      0.0f, 0.0f, 1.0f } },
        { 2.2f, 2.2f, 0.91f,  { 0.905f, 0.195f, -0.1f, 0.1f, 0.65f, 0.25f,   0.1575f, 0.1425f, 0.7f } },
        { 2.2f, 2.2f, 0.935f, { 0.96f, 0.11f, -0.07f,  0.0325f, 0.89f, 0.0775f, 0.001f, -0.03f, 1.029f } },
        { 2.2f, 2.2f, 0.905f, { 0.835f, 0.27f, -0.105f, 0.10f, 0.6375f, 0.2625f, 0.105f, 0.175f, 0.72f } },
        { 2.2f, 2.2f, 0.935f, { 0.93f, 0.14f, -0.07f,  0.025f, 0.90f, 0.075f, 0.008f, -0.03f, 1.022f } },
        { 3.0f, 2.2f, 1.0f,   { 0.865f, 0.1225f, 0.0125f, 0.0575f, 0.925f, 0.0125f, 0.0575f, 0.1225f, 0.82f } },
    };

    const auto& p = kProfiles[std::clamp(profile_idx, 0, 5)];
    constexpr size_t CHUNK_ELEMS = 64;
    auto* dma_chunk = static_cast<uint16_t*>(
        heap_caps_malloc(CHUNK_ELEMS * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!dma_chunk) return ESP_ERR_NO_MEM;

    auto send_chunk = [&](uint32_t reg_off, size_t count) -> esp_err_t {
        esp_err_t err = fpga_.write_block(
            10'000'000,
            hal::WordSize::Bits16,
            base_addr | reg_off,
            {reinterpret_cast<const uint8_t*>(dma_chunk), count * sizeof(uint16_t)});
        if (err == ESP_OK) {
            // Color-correction LUT crosses into clockDisplay; keep stock 1 ms pacing
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        return err;
    };

    esp_err_t err = ESP_OK;

    // 1. 3x3 color matrix @ +0x0000
    for (size_t i = 0; i < 9; ++i) {
        dma_chunk[i] = static_cast<uint16_t>(static_cast<int16_t>(p.matrix[i] * 4096.0f));
    }
    if ((err = send_chunk(0x0000, 9)) != ESP_OK) { heap_caps_free(dma_chunk); return err; }

    // 2. 32-entry input gamma LUT @ +0x4000
    for (size_t i = 0; i < 32; ++i) {
        float normal = static_cast<float>(i) / 31.0f;
        float screen = std::pow(normal, p.in_gamma) * p.luminance;
        int v = static_cast<int>(screen * 4096.0f);
        dma_chunk[i] = static_cast<uint16_t>(std::clamp(v, 0, 4095));
    }
    if ((err = send_chunk(0x4000, 32)) != ESP_OK) { heap_caps_free(dma_chunk); return err; }

    // 3. 1024-entry output gamma LUT @ +0x8000 (streamed in 64-entry DMA chunks, zero 2 KiB stack array)
    const float inv_out = 1.0f / p.out_gamma;
    for (size_t base_i = 0; base_i < 1024; base_i += CHUNK_ELEMS) {
        for (size_t j = 0; j < CHUNK_ELEMS; ++j) {
            float normal = static_cast<float>(base_i + j) / 1023.0f;
            float screen = std::pow(normal, inv_out);
            int v = static_cast<int>(screen * 256.0f);
            dma_chunk[j] = static_cast<uint16_t>(std::clamp(v, 0, 255));
        }
        if ((err = send_chunk(0x8000u + static_cast<uint32_t>(base_i * sizeof(uint16_t)), CHUNK_ELEMS)) != ESP_OK) {
            heap_caps_free(dma_chunk);
            return err;
        }
    }

    heap_caps_free(dma_chunk);
    return ESP_OK;
}

esp_err_t CoreLauncher::launch_gb(const std::string& rom_path, bool is_dmg) {
    uint8_t hdr[0x150]{};
    {
        ScopedFile f(std::fopen(rom_path.c_str(), "rb"));
        if (!f) return ESP_ERR_NOT_FOUND;
        if (std::fread(hdr, 1, sizeof(hdr), f.get()) < sizeof(hdr)) return ESP_ERR_INVALID_SIZE;
    }

    uint8_t ct = hdr[0x147];
    uint32_t mbc = 0;
    bool has_ram = false, has_rtc = false, has_rumble = false;
    switch (ct) {
        case 0x00: mbc = 0; break;
        case 0x01: mbc = 1; break;
        case 0x02: case 0x03: mbc = 1; has_ram = true; break;
        case 0x05: case 0x06: mbc = 2; has_ram = true; break;
        case 0x08: case 0x09: mbc = 0; has_ram = true; break;
        case 0x0F: mbc = 3; has_rtc = true; break;
        case 0x10: mbc = 3; has_rtc = true; has_ram = true; break;
        case 0x11: mbc = 3; break;
        case 0x12: case 0x13: mbc = 3; has_ram = true; break;
        case 0x19: mbc = 4; break;
        case 0x1A: case 0x1B: mbc = 4; has_ram = true; break;
        case 0x1C: mbc = 4; has_rumble = true; break;
        case 0x1D: case 0x1E: mbc = 4; has_rumble = true; has_ram = true; break;
        case 0x22: mbc = 6; has_ram = true; break; // MBC7 tilt
        default: mbc = 4; has_ram = true; break;
    }

    uint32_t rom_size = (32u * 1024u) << std::min<uint8_t>(hdr[0x148], 8);
    uint32_t ram_size = 0;
    if (mbc == 2) ram_size = 512;
    else {
        switch (hdr[0x149]) {
            case 2: ram_size = 8 * 1024; break;
            case 3: ram_size = 32 * 1024; break;
            case 4: ram_size = 128 * 1024; break;
            case 5: ram_size = 64 * 1024; break;
            default: ram_size = 0; break;
        }
    }

    esp_err_t err = reprogram_with_lcd_guard(resolve_system_file("gameboy.bit.hs"), 8 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 500)) != ESP_OK) return err;
    sync_hw_sysclk();

    uint32_t loaded_rom_size = 0;
    if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 20'000'000, hal::WordSize::Bits32,
                                 &loaded_rom_size, nullptr, nullptr, 0, true)) != ESP_OK) return err;
    if (verify_rom_in_sdram(rom_path, loaded_rom_size) != ESP_OK) {
        ESP_LOGW(TAG, "GB SDRAM verify failed @ 20 MHz, reloading ROM @ 10 MHz");
        if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 10'000'000, hal::WordSize::Bits32,
                                     &loaded_rom_size, nullptr, nullptr, 0, true)) != ESP_OK) return err;
        if ((err = verify_rom_in_sdram(rom_path, loaded_rom_size)) != ESP_OK) return err;
    }

    active_sav_path_      = make_sav_path(rom_path);
    active_sav_size_      = ram_size;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits16;
    active_sav_max_hz_    = 10'000'000;
    if (ram_size > 0) {
        if (file_exists(active_sav_path_)) {
            if ((err = load_file_to_fpga(1, active_sav_path_, 0x4000'0000, 10'000'000,
                                         hal::WordSize::Bits16, nullptr, nullptr, nullptr, ram_size)) != ESP_OK) return err;
        } else {
            if ((err = clear_file_slot(1, 0x4000'0000, ram_size, 10'000'000, hal::WordSize::Bits16)) != ESP_OK) return err;
        }
    }

    if ((err = load_file_to_fpga(2, resolve_system_file("gameboy.bios-cgb.bin"), 0x1000'0100, 10'000'000, hal::WordSize::Bits8)) != ESP_OK) return err;
    if ((err = load_file_to_fpga(3, resolve_system_file("gameboy.bios-dmg.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits8)) != ESP_OK) return err;

    const bool default_rtc   = has_rtc;
    const RtcOverride rtc_ov = overrides_.get_rtc(rom_path);
    const bool eff_has_rtc   = (rtc_ov == RtcOverride::ForceOn)  ? true
                             : (rtc_ov == RtcOverride::ForceOff) ? false
                             : default_rtc;

    active_sys_              = is_dmg ? SystemType::GB : SystemType::GBC;
    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_has_rumble_       = has_rumble;
    active_default_rtc_      = default_rtc;
    active_rtc_override_     = rtc_ov;
    active_has_rtc_          = eff_has_rtc;
    active_cart_cfg_base_    = 1u | (mbc << 1) | ((has_ram ? 1u : 0u) << 4)
                             | ((has_rumble ? 1u : 0u) << 6);

    // Load MBC3 RTC state & emulated cartridge config BEFORE core execution starts
    fpga_.write_u32(0x0000'0000, is_dmg ? 0u : 1u);
    apply_active_cart_cfg_and_rtc(/*init_rtc=*/true);
    fpga_.write_u32(0x0000'0008, 0);
    fpga_.write_u32(0x0000'000C, rom_size - 1);
    fpga_.write_u32(0x0000'0010, 0);
    fpga_.write_u32(0x0000'0014, ram_size ? (ram_size - 1) : 0);

    if (is_dmg) {
        write_dmg_palette(dmg_palette_);
    }
    // Use identity color correction in DMG mode by default so DMG palettes are not double-filtered;
    // users can still adjust color correction live via the in-game Home menu.
    active_color_profile_ = is_dmg ? 0 : color_profile_;
    write_color_correction(0x5000'0000, active_color_profile_);

    if ((err = start_core_execution(500)) != ESP_OK) return err;

    active_has_accel_ = (ct == 0x22);
    active_has_gyro_  = false;
    if (active_has_accel_ && imu_) imu_->enable_accel(true);
    running_ = true;
    return ESP_OK;
}

struct GbaSaveDetect {
    static constexpr size_t OVERLAP = 16;
    uint32_t save_code{0};
    uint32_t save_size{0};
    uint8_t  tail[OVERLAP]{};
    size_t   tail_len{0};
};

static bool gba_scan_buffer(const uint8_t* data, size_t len, GbaSaveDetect* d) {
    constexpr uint32_t TAG_FLAS = 0x53414C46u; // "FLAS"
    constexpr uint32_t TAG_SRAM = 0x4D415253u; // "SRAM"
    constexpr uint32_t TAG_EEPR = 0x52504545u; // "EEPR"
    for (size_t i = 0; i + 4 <= len; i += 4) {
        uint32_t w = 0;
        std::memcpy(&w, data + i, 4);
        const size_t rem = len - (i + 4);
        if (w == TAG_FLAS) {
            if (rem >= 5 && std::memcmp(data + i + 4, "H1M_V", 5) == 0)  { d->save_code = 0b0110; d->save_size = 128 * 1024; return true; }
            if ((rem >= 6 && std::memcmp(data + i + 4, "H512_V", 6) == 0) ||
                (rem >= 3 && std::memcmp(data + i + 4, "H_V", 3) == 0))  { d->save_code = 0b0010; d->save_size = 64 * 1024; return true; }
        } else if (w == TAG_SRAM) {
            if ((rem >= 4 && std::memcmp(data + i + 4, "_F_V", 4) == 0) ||
                (rem >= 2 && std::memcmp(data + i + 4, "_V", 2) == 0))   { d->save_code = 0b0001; d->save_size = 32 * 1024; return true; }
        } else if (w == TAG_EEPR) {
            if (rem >= 4 && std::memcmp(data + i + 4, "OM_V", 4) == 0)   { d->save_code = 0b1011; d->save_size = 8 * 1024; return true; }
        }
    }
    return false;
}

static void gba_scan_chunk(void* ctx, const uint8_t* data, size_t len) {
    auto* d = static_cast<GbaSaveDetect*>(ctx);
    if (d->save_code != 0 || len == 0) return;

    // Check cross-chunk boundary seam (up to 16 B from previous chunk + 16 B from current chunk)
    if (d->tail_len > 0) {
        uint8_t seam[GbaSaveDetect::OVERLAP * 2];
        const size_t prefix = std::min<size_t>(len, GbaSaveDetect::OVERLAP);
        std::memcpy(seam, d->tail, d->tail_len);
        std::memcpy(seam + d->tail_len, data, prefix);
        if (gba_scan_buffer(seam, d->tail_len + prefix, d)) return;
    }

    if (gba_scan_buffer(data, len, d)) return;

    // Preserve 4-byte-aligned trailing overlap bytes for the next chunk
    const size_t start = (len > GbaSaveDetect::OVERLAP)
                             ? ((len - GbaSaveDetect::OVERLAP) & ~size_t(3))
                             : 0;
    d->tail_len = std::min<size_t>(len - start, GbaSaveDetect::OVERLAP);
    std::memcpy(d->tail, data + start, d->tail_len);
}

esp_err_t CoreLauncher::launch_gba(const std::string& rom_path) {
    // Read GBA header first so DB overrides (save size/type, RTC, gyro, accel) apply before loading .sav
    uint8_t gba_hdr[0xC0]{};
    if (ScopedFile hf(std::fopen(rom_path.c_str(), "rb")); hf) {
        std::fread(gba_hdr, 1, sizeof(gba_hdr), hf.get());
    }
    const GbaDbEntry* db = lookup_gba_db(gba_hdr + 0xAC);

    esp_err_t err = reprogram_with_lcd_guard(resolve_system_file("gba.bit.hs"), 16 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 500)) != ESP_OK) return err;
    sync_hw_sysclk();

    GbaSaveDetect det{};
    uint32_t rom_size = 0;
    // Load GBA ROM at 20 MHz QSPI (10 MB/s, clean 50% duty cycle on GPIO matrix,
    // well below GBA SDRAM's ~22 MB/s drain rate so fifoRequest never backs up).
    if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 20'000'000, hal::WordSize::Bits32,
                                 &rom_size, db ? nullptr : &gba_scan_chunk, &det, 0, true)) != ESP_OK) return err;
    if (verify_rom_in_sdram(rom_path, rom_size) != ESP_OK) {
        ESP_LOGW(TAG, "GBA SDRAM verify failed @ 20 MHz, reloading ROM @ 10 MHz");
        if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 10'000'000, hal::WordSize::Bits32,
                                     &rom_size, nullptr, nullptr, 0, true)) != ESP_OK) return err;
        if ((err = verify_rom_in_sdram(rom_path, rom_size)) != ESP_OK) return err;
    }

    const uint32_t save_code = db ? db->save_code : det.save_code;
    const uint32_t save_size = db ? db->save_size : det.save_size;
    active_sav_path_      = make_sav_path(rom_path);
    active_sav_size_      = save_size;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits16;
    active_sav_max_hz_    = 10'000'000;
    if (save_size > 0) {
        if (file_exists(active_sav_path_)) {
            if ((err = load_file_to_fpga(1, active_sav_path_, 0x4000'0000, 10'000'000,
                                         hal::WordSize::Bits16, nullptr, nullptr, nullptr, save_size)) != ESP_OK) return err;
        } else {
            if ((err = clear_file_slot(1, 0x4000'0000, save_size, 10'000'000, hal::WordSize::Bits16)) != ESP_OK) return err;
        }
    }

    // 16 KiB BIOS at 10 MHz takes ~3 ms with huge timing margin
    if ((err = load_file_to_fpga(2, resolve_system_file("gba.bios.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits32)) != ESP_OK) return err;

    const bool default_rtc   = db ? db->has_rtc : false;
    const RtcOverride rtc_ov = overrides_.get_rtc(rom_path);
    const bool has_rtc       = (rtc_ov == RtcOverride::ForceOn)  ? true
                             : (rtc_ov == RtcOverride::ForceOff) ? false
                             : default_rtc;
    const bool has_rumble    = db ? db->has_rumble : false;
    const bool has_accel     = db ? db->has_accel  : false;
    const bool has_gyro      = db ? db->has_gyro   : false;

    active_sys_              = SystemType::GBA;
    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_has_rumble_       = has_rumble;
    active_default_rtc_      = default_rtc;
    active_rtc_override_     = rtc_ov;
    active_has_rtc_          = has_rtc;
    active_has_accel_        = has_accel;
    active_has_gyro_         = has_gyro;
    active_cart_cfg_base_    = 1u | (save_code << 1)
                             | ((has_rumble ? 1u : 0u) << 6)
                             | ((has_accel  ? 1u : 0u) << 8)
                             | ((has_gyro   ? 1u : 0u) << 9);

    apply_active_cart_cfg_and_rtc(/*init_rtc=*/true);
    const uint32_t rom_mask = rom_size ? (rom_size - 1) : 0;
    fpga_.write_u32(0x0000'0004, rom_mask);
    fpga_.write_u32(0x0000'0008, 0);

    // Verify cartridge config & ROM size mask latched cleanly in FPGA registers
    const uint32_t expected_cfg = active_cart_cfg_base_
                                | (((has_rtc || has_rumble || has_gyro) ? 1u : 0u) << 5)
                                | ((has_rtc ? 1u : 0u) << 7);
    uint32_t rb_cfg = 0, rb_mask = 0;
    if (fpga_.read_u32(0x0000'0000, rb_cfg) != ESP_OK || rb_cfg != expected_cfg) {
        ESP_LOGW(TAG, "GBA cart_cfg mismatch (wrote 0x%08lX, read 0x%08lX), rewriting",
                 static_cast<unsigned long>(expected_cfg), static_cast<unsigned long>(rb_cfg));
        fpga_.write_u32(0x0000'0000, expected_cfg);
    }
    if (fpga_.read_u32(0x0000'0004, rb_mask) != ESP_OK || rb_mask != rom_mask) {
        ESP_LOGW(TAG, "GBA rom_mask mismatch (wrote 0x%08lX, read 0x%08lX), rewriting",
                 static_cast<unsigned long>(rom_mask), static_cast<unsigned long>(rb_mask));
        fpga_.write_u32(0x0000'0004, rom_mask);
    }

    char code_str[5]{};
    for (int i = 0; i < 4; ++i) {
        uint8_t c = gba_hdr[0xAC + i];
        code_str[i] = (c >= 32 && c <= 126) ? static_cast<char>(c) : '?';
    }
    ESP_LOGI(TAG, "GBA ready: code=%s rom=%luB save=%luB(code=%lu) rtc=%d(ov=%d) cfg=0x%08lX",
             code_str, static_cast<unsigned long>(rom_size),
             static_cast<unsigned long>(save_size), static_cast<unsigned long>(save_code),
             has_rtc ? 1 : 0, static_cast<int>(rtc_ov), static_cast<unsigned long>(expected_cfg));

    active_color_profile_ = color_profile_;
    write_color_correction(0x5000'0000, active_color_profile_);
    if (imu_) {
        if (has_accel) imu_->enable_accel(true);
        if (has_gyro)  imu_->enable_gyro(true);
    }

    if ((err = start_core_execution(500)) != ESP_OK) return err;

    running_ = true;
    return ESP_OK;
}


static std::string resolve_core_bitstream(const char* core_dir, const char* filename) {
    const std::string candidates[] = {
        std::string("/sdcard/cores/") + core_dir + "/" + filename,
        std::string("/sdcard/cores/") + core_dir + "/" + filename + ".hs",
        std::string("/sdcard/cores/") + filename,
        std::string("/sdcard/cores/") + filename + ".hs",
        std::string("/sdcard/system/") + filename,
        std::string("/sdcard/system/") + filename + ".hs",
        std::string("/system/") + filename,
    };
    for (const auto& p : candidates) {
        if (file_exists(p)) return p;
    }
    return {};
}

esp_err_t CoreLauncher::launch_nes(const std::string& rom_path) {
    esp_err_t err = ESP_OK;
    std::string bit = resolve_core_bitstream("jeremy.NES", "nes_rev4.bit");
    if (bit.empty()) {
        ESP_LOGE(TAG, "NES core not found in /sdcard/cores/");
        return ESP_ERR_NOT_FOUND;
    }
    err = reprogram_with_lcd_guard(bit, 10 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 2000)) != ESP_OK) return err;
    sync_hw_sysclk();

    // File 0: ROM @ 0x30400000
    if ((err = load_file_to_fpga(0, rom_path, 0x3040'0000, 20'000'000, hal::WordSize::Bits32,
                                 nullptr, nullptr, nullptr, 0, true)) != ESP_OK) return err;

    // File 1: Optional FDS BIOS @ 0x303B0000
    std::string fds_bios = resolve_core_bitstream("jeremy.NES", "fds_bios.bin");
    if (file_exists(fds_bios)) {
        load_file_to_fpga(1, fds_bios, 0x303B'0000, 10'000'000, hal::WordSize::Bits32);
    }

    // File 2: Save (.sav) @ 0x303C0000 (max 256 KB)
    active_sav_path_      = make_ext_path(rom_path, ".sav");
    active_sav_size_      = 0x40000;
    active_sav_file_id_   = 2;
    active_sav_addr_      = 0x303C'0000;
    active_sav_word_size_ = hal::WordSize::Bits32;
    active_sav_max_hz_    = 10'000'000;
    if (file_exists(active_sav_path_)) {
        if ((err = load_file_to_fpga(2, active_sav_path_, 0x303C'0000, 10'000'000,
                                     hal::WordSize::Bits32, nullptr, nullptr, nullptr, active_sav_size_)) != ESP_OK) return err;
    } else {
        if ((err = clear_file_slot(2, 0x303C'0000, active_sav_size_, 10'000'000, hal::WordSize::Bits32)) != ESP_OK) return err;
    }

    // Apply jeremy.NES defaults (Mask Edges Auto=0xC0, CRT defaults=0x26, Aspect 4:3=0)
    fpga_.write_u32(0x0000'0000, 0x0000'00C0u);
    fpga_.write_u32(0x0000'0018, 0u);
    fpga_.write_u32(0x0000'0028, 0x0000'0026u);
    fpga_.write_u32(0x0000'002C, 0u);

    if ((err = start_core_execution(1000)) != ESP_OK) return err;

    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_cart_cfg_base_    = 0;
    active_has_rumble_       = false;
    active_default_rtc_      = false;
    active_rtc_override_     = RtcOverride::Auto;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    running_ = true;
    active_sys_ = SystemType::NES;
    return ESP_OK;
}

esp_err_t CoreLauncher::launch_snes(const std::string& rom_path) {
    esp_err_t err = ESP_OK;
    std::string bit = resolve_core_bitstream("jeremy.SNES", "snes_rev4.bit");
    if (bit.empty()) {
        ESP_LOGE(TAG, "SNES core not found in /sdcard/cores/");
        return ESP_ERR_NOT_FOUND;
    }
    err = reprogram_with_lcd_guard(bit, 10 * 1024 * 1024, true);
    if (err != ESP_OK) return err;
    if ((err = poll_status(cmd::STATUS_SETUP, 2000)) != ESP_OK) return err;
    sync_hw_sysclk();

    // File 0: ROM @ 0x30000000
    if ((err = load_file_to_fpga(0, rom_path, 0x3000'0000, 20'000'000, hal::WordSize::Bits32,
                                 nullptr, nullptr, nullptr, 0, true)) != ESP_OK) return err;

    // File 1: Save (.srm) @ 0x40000000 (max 256 KB)
    active_sav_path_      = make_ext_path(rom_path, ".srm");
    active_sav_size_      = 0x40000;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits32;
    active_sav_max_hz_    = 10'000'000;
    if (file_exists(active_sav_path_)) {
        if ((err = load_file_to_fpga(1, active_sav_path_, 0x4000'0000, 10'000'000,
                                     hal::WordSize::Bits32, nullptr, nullptr, nullptr, active_sav_size_)) != ESP_OK) return err;
    } else {
        if ((err = clear_file_slot(1, 0x4000'0000, active_sav_size_, 10'000'000, hal::WordSize::Bits32)) != ESP_OK) return err;
    }

    // Apply jeremy.SNES defaults (Region Auto=0x8000, CRT defaults=0x26, Aspect 4:3=0)
    fpga_.write_u32(0x0000'0000, 0x0000'8000u);
    fpga_.write_u32(0x0000'0018, 0u);
    fpga_.write_u32(0x0000'0028, 0x0000'0026u);
    fpga_.write_u32(0x0000'002C, 0u);

    if ((err = start_core_execution(1000)) != ESP_OK) return err;

    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_cart_cfg_base_    = 0;
    active_has_rumble_       = false;
    active_default_rtc_      = false;
    active_rtc_override_     = RtcOverride::Auto;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    running_ = true;
    active_sys_ = SystemType::SNES;
    return ESP_OK;
}


esp_err_t CoreLauncher::launch_external_core(const ExternalCoreInfo& core, const std::string& rom_path) {
    if (running_) exit_game();
    if (core.bitstream_path.empty() || !file_exists(core.bitstream_path)) {
        ESP_LOGE(TAG, "Bitstream missing for core %s", core.id.c_str());
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = reprogram_with_lcd_guard(core.bitstream_path, 10 * 1024 * 1024, true);
    if (err != ESP_OK) { load_boot_menu(); return err; }
    if ((err = poll_status(cmd::STATUS_SETUP, 2000)) != ESP_OK) { load_boot_menu(); return err; }
    sync_hw_sysclk();

    active_sav_path_.clear();
    active_sav_size_      = 0;
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0;
    active_sav_word_size_ = hal::WordSize::Bits32;
    active_sav_max_hz_    = 10'000'000;

    for (const auto& slot : core.files) {
        // files.json max_transfer_speed is in KB/s; QSPI transfers 4 bits/clk -> clock = KB/s * 2000 Hz
        uint64_t hz64 = static_cast<uint64_t>(slot.max_transfer_khz) * 2000ULL;
        uint32_t max_hz = static_cast<uint32_t>(std::clamp<uint64_t>(hz64, 1'000'000ULL, 20'000'000ULL));
        if (slot.id == 0) {
            if ((err = load_file_to_fpga(0, rom_path, slot.address, max_hz, slot.word_size,
                                         nullptr, nullptr, nullptr, 0, true)) != ESP_OK) {
                load_boot_menu();
                return err;
            }
        } else if (slot.dependent_on_0 && !slot.extensions.empty()) {
            std::string dep_path = make_ext_path(rom_path, slot.extensions[0].c_str());
            uint32_t slot_len = slot.max_size ? slot.max_size : slot.exact_size;
            if (!slot.read_only) {
                active_sav_path_      = dep_path;
                active_sav_size_      = slot_len;
                active_sav_file_id_   = slot.id;
                active_sav_addr_      = slot.address;
                active_sav_word_size_ = slot.word_size;
                active_sav_max_hz_    = max_hz;
            }
            if (file_exists(dep_path)) {
                if ((err = load_file_to_fpga(slot.id, dep_path, slot.address, max_hz,
                                             slot.word_size, nullptr, nullptr, nullptr, slot_len)) != ESP_OK) {
                    load_boot_menu();
                    return err;
                }
            } else if (slot.initialize && slot_len > 0) {
                if ((err = clear_file_slot(slot.id, slot.address, slot_len, max_hz, slot.word_size)) != ESP_OK) {
                    load_boot_menu();
                    return err;
                }
            }
        } else if (slot.optional && !slot.label.empty()) {
            std::string p1 = core.dir_path + "/" + slot.label;
            if (file_exists(p1)) {
                load_file_to_fpga(slot.id, p1, slot.address, max_hz, slot.word_size);
            }
        }
    }

    if (core.id == "jeremy.NES") {
        fpga_.write_u32(0x0000'0000, 0x0000'00C0u);
        fpga_.write_u32(0x0000'0018, 0u);
        fpga_.write_u32(0x0000'0028, 0x0000'0026u);
        fpga_.write_u32(0x0000'002C, 0u);
    } else if (core.id == "jeremy.SNES") {
        fpga_.write_u32(0x0000'0000, 0x0000'8000u);
        fpga_.write_u32(0x0000'0018, 0u);
        fpga_.write_u32(0x0000'0028, 0x0000'0026u);
        fpga_.write_u32(0x0000'002C, 0u);
    }

    if ((err = start_core_execution(1000)) != ESP_OK) { load_boot_menu(); return err; }

    active_rom_path_         = rom_path;
    active_rom_title_        = make_rom_title(rom_path);
    active_is_physical_cart_ = false;
    active_cart_cfg_base_    = 0;
    active_has_rumble_       = false;
    active_default_rtc_      = false;
    active_rtc_override_     = RtcOverride::Auto;
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    running_ = true;
    active_sys_ = SystemType::External;
    return ESP_OK;
}

esp_err_t CoreLauncher::launch_rom(SystemType sys, const std::string& rom_path) {
    if (running_) exit_game();
    ESP_LOGI(TAG, "Launching ROM: %s", rom_path.c_str());
    active_sav_file_id_   = 1;
    active_sav_addr_      = 0x4000'0000;
    active_sav_word_size_ = hal::WordSize::Bits16;
    active_sav_max_hz_    = 10'000'000;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    if (sys == SystemType::GB)        err = launch_gb(rom_path, true);
    else if (sys == SystemType::GBC)  err = launch_gb(rom_path, false);
    else if (sys == SystemType::GBA)  err = launch_gba(rom_path);
    else if (sys == SystemType::NES)  err = launch_nes(rom_path);
    else if (sys == SystemType::SNES) err = launch_snes(rom_path);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Launch failed (%s), returning to boot menu", esp_err_to_name(err));
        load_boot_menu();
    }
    return err;
}


esp_err_t CoreLauncher::launch_physical_cart(bool is_gb_cart) {
    if (running_) exit_game();
    ESP_LOGI(TAG, "Launching physical cartridge (%s)", is_gb_cart ? "GB/GBC" : "GBA");

    // Ensure cartridge slot power stays off while FPGA bitstream loads
    gpio_set_level(PIN_CART_POWER, 0);

    esp_err_t err = ESP_OK;
    if (is_gb_cart) {
        err = reprogram_with_lcd_guard(resolve_system_file("gameboy.bit.hs"), 8 * 1024 * 1024, true);
        if (err == ESP_OK) {
            err = poll_status(cmd::STATUS_SETUP, 2000);
            if (err != ESP_OK) {
                uint32_t req[1] = {cmd::GET_STATUS};
                uint32_t st[1]  = {0};
                if (run_cmd(req, st, 250) == ESP_OK) {
                    ESP_LOGI(TAG, "Post-program status=%lu", static_cast<unsigned long>(st[0]));
                    if (st[0] == cmd::STATUS_CORE_HALT || st[0] == cmd::STATUS_SETUP) err = ESP_OK;
                }
            }
        }
        if (err == ESP_OK) {
            sync_hw_sysclk();
            gpio_set_level(PIN_CART_POWER, 1);
            vTaskDelay(pdMS_TO_TICKS(50));
            err = load_file_to_fpga(2, resolve_system_file("gameboy.bios-cgb.bin"), 0x1000'0100, 10'000'000, hal::WordSize::Bits8);
        }
        if (err == ESP_OK) err = load_file_to_fpga(3, resolve_system_file("gameboy.bios-dmg.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits8);
        if (err == ESP_OK) {
            fpga_.write_u32(0x0000'0000, 1u);
            fpga_.write_u32(0x0000'0004, 0u);
            write_dmg_palette(dmg_palette_);
            active_color_profile_ = color_profile_;
            write_color_correction(0x5000'0000, active_color_profile_);
        }
    } else {
        err = reprogram_with_lcd_guard(resolve_system_file("gba.bit.hs"), 16 * 1024 * 1024, true);
        if (err == ESP_OK) {
            err = poll_status(cmd::STATUS_SETUP, 2000);
            if (err != ESP_OK) {
                uint32_t req[1] = {cmd::GET_STATUS};
                uint32_t st[1]  = {0};
                if (run_cmd(req, st, 250) == ESP_OK) {
                    ESP_LOGI(TAG, "Post-program status=%lu", static_cast<unsigned long>(st[0]));
                    if (st[0] == cmd::STATUS_CORE_HALT || st[0] == cmd::STATUS_SETUP) err = ESP_OK;
                }
            }
        }
        if (err == ESP_OK) {
            sync_hw_sysclk();
            gpio_set_level(PIN_CART_POWER, 1);
            vTaskDelay(pdMS_TO_TICKS(50));
            err = load_file_to_fpga(2, resolve_system_file("gba.bios.bin"), 0x1000'0000, 10'000'000, hal::WordSize::Bits32);
        }
        if (err == ESP_OK) {
            fpga_.write_u32(0x0000'0000, 0u);
            fpga_.write_u32(0x0000'0008, 0u);
            active_color_profile_ = color_profile_;
            write_color_correction(0x5000'0000, active_color_profile_);
        }
    }

    if (err == ESP_OK) err = start_core_execution(1000);

    if (err == ESP_OK) {
        active_rom_path_.clear();
        active_rom_title_        = is_gb_cart ? "GB / GBC Cartridge" : "GBA Cartridge";
        active_is_physical_cart_ = true;
        active_cart_cfg_base_    = 0;
        active_has_rumble_       = false;
        active_default_rtc_      = false;
        active_rtc_override_     = RtcOverride::Auto;
        active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
        active_sav_path_.clear();
        active_sav_size_ = 0;
        running_ = true;
        active_sys_ = is_gb_cart ? SystemType::GBC : SystemType::GBA;
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Physical cart launch failed (%s), returning to boot menu", esp_err_to_name(err));
    gpio_set_level(PIN_CART_POWER, 0);
    load_boot_menu();
    return err;
}

esp_err_t CoreLauncher::exit_game() {
    if (!running_) return ESP_OK;

    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);

    uint32_t halt_req[1] = {cmd::CORE_HALT};
    run_cmd(halt_req, {}, 500);

    if (active_sav_size_ > 0 && !active_sav_path_.empty()) {
        uint32_t rstart[2] = {cmd::FILE_READ_START, active_sav_file_id_};
        uint32_t reported_sz[1] = {0};
        if (run_cmd(rstart, reported_sz, 1000) == ESP_OK) {
            uint32_t save_len = active_sav_size_;
            if (active_sys_ != SystemType::GB &&
                active_sys_ != SystemType::GBC &&
                active_sys_ != SystemType::GBA &&
                reported_sz[0] > 0 && reported_sz[0] <= active_sav_size_) {
                save_len = reported_sz[0];
            }

            fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);

            const std::string tmp_sav = active_sav_path_ + ".tmp";
            bool save_ok = false;
            {
                ScopedFile f(std::fopen(tmp_sav.c_str(), "wb"));
                if (f) {
                    constexpr size_t CHUNK = 8 * 1024;
                    auto* buf = static_cast<uint8_t*>(heap_caps_malloc(CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                    if (buf) {
                        save_ok = true;
                        uint32_t pos = 0;
                        while (pos < save_len) {
                            size_t n = std::min<size_t>(CHUNK, save_len - pos);
                            if (fpga_.read_block(active_sav_max_hz_, active_sav_word_size_, active_sav_addr_ + pos, {buf, n}) != ESP_OK ||
                                std::fwrite(buf, 1, n, f.get()) != n) {
                                save_ok = false;
                                break;
                            }
                            pos += static_cast<uint32_t>(n);
                        }
                        heap_caps_free(buf);
                    }
                    uint32_t irq_pending = 0;
                    if (save_ok &&
                        fpga_.read_u32(reg::CTRL_IRQ_PENDING, irq_pending) == ESP_OK &&
                        (irq_pending & reg::irq::SPI_RESP_UNDERFLOW)) {
                        ESP_LOGE(TAG, "FPGA SPI response underflow while saving %s", active_sav_path_.c_str());
                        fpga_.write_u32(reg::CTRL_IRQ_PENDING, reg::irq::SPI_RESP_UNDERFLOW);
                        save_ok = false;
                    }
                    if (save_ok && active_has_rtc_) {
                        if (active_sys_ == SystemType::GBA) {
                            uint32_t lo = 0, hi = 0;
                            fpga_.read_u32(0x0000'0200, lo);
                            fpga_.read_u32(0x0000'0204, hi);
                            uint8_t rbuf[16]{};
                            std::memcpy(rbuf, &lo, 4);
                            std::memcpy(rbuf + 4, &hi, 4);
                            uint64_t ts = static_cast<uint64_t>(std::time(nullptr));
                            std::memcpy(rbuf + 8, &ts, 8);
                            if (std::fwrite(rbuf, 1, 16, f.get()) != 16) save_ok = false;
                        } else if (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) {
                            uint32_t s = 0, l = 0;
                            fpga_.read_u32(0x0000'0018, s);
                            fpga_.read_u32(0x0000'001C, l);
                            uint8_t rbuf[48]{};
                            GbRtcState::from_fpga(s).to_disk(rbuf);
                            GbRtcState::from_fpga(l).to_disk(rbuf + 20);
                            uint64_t ts = static_cast<uint64_t>(std::time(nullptr));
                            std::memcpy(rbuf + 40, &ts, 8);
                            if (std::fwrite(rbuf, 1, 48, f.get()) != 48) save_ok = false;
                        }
                    }
                    if (save_ok && std::fflush(f.get()) != 0) save_ok = false;
                }
            }
            if (save_ok) {
                std::remove(active_sav_path_.c_str());
                if (std::rename(tmp_sav.c_str(), active_sav_path_.c_str()) == 0) {
                    ESP_LOGI(TAG, "Saved %lu bytes to %s",
                             static_cast<unsigned long>(save_len), active_sav_path_.c_str());
                } else {
                    ESP_LOGE(TAG, "Failed to finalize save %s", active_sav_path_.c_str());
                    std::remove(tmp_sav.c_str());
                }
            } else {
                ESP_LOGE(TAG, "Save read/write error for %s (preserved previous save)", active_sav_path_.c_str());
                std::remove(tmp_sav.c_str());
            }
            uint32_t rend[2] = {cmd::FILE_READ_END, active_sav_file_id_};
            run_cmd(rend, {}, 500);
        }
    }

    if (imu_) {
        imu_->enable_accel(false);
        imu_->enable_gyro(false);
    }
    active_has_rtc_ = active_has_accel_ = active_has_gyro_ = false;
    gpio_set_level(PIN_CART_POWER, 0);
    return load_boot_menu();
}

void CoreLauncher::poll_imu() {
    if (!running_ || !imu_ || !imu_->is_ready()) return;
    if (active_sys_ == SystemType::GB || active_sys_ == SystemType::GBC) {
        if (active_has_accel_) {
            float ax = 0, ay = 0, az = 0;
            if (imu_->read_accel(ax, ay, az) == ESP_OK) {
                uint16_t rx = static_cast<uint16_t>(33232.0f + (112.0f * -ax));
                uint16_t ry = static_cast<uint16_t>(33232.0f + (112.0f * -ay));
                fpga_.write_u32(0x0000'0020, rx);
                fpga_.write_u32(0x0000'0024, ry);
            }
        }
    } else if (active_sys_ == SystemType::GBA) {
        if (active_has_gyro_) {
            float gx = 0, gy = 0, gz = 0;
            if (imu_->read_gyro(gx, gy, gz) == ESP_OK) {
                uint16_t rz = static_cast<uint16_t>(1792.0f - gz);
                fpga_.write_u32(0x0000'0100, rz);
            }
        }
        if (active_has_accel_) {
            float ax = 0, ay = 0, az = 0;
            if (imu_->read_accel(ax, ay, az) == ESP_OK) {
                uint16_t rx = static_cast<uint16_t>(928.0f + (464.0f * -ax));
                uint16_t ry = static_cast<uint16_t>(928.0f + (464.0f * -ay));
                fpga_.write_u32(0x0000'0104, rx);
                fpga_.write_u32(0x0000'0108, ry);
            }
        }
    }
}


esp_err_t CoreLauncher::pause_game(bool darken_video) {
    if (!running_) return ESP_OK;
    // Pause via focus loss (freezes core.io.enable WITHOUT asserting core.reset,
    // unlike CORE_HALT which resets CPU/RAM and wipes unsaved progress!)
    fpga_.write_u32(reg::CTRL_FOCUS, 0);
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, darken_video ? 1u : 0u);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 0};
    return run_cmd(focus_req, {}, 500);
}

esp_err_t CoreLauncher::resume_game() {
    if (!running_) return ESP_OK;
    clear_overlay_fast();
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    return run_cmd(focus_req, {}, 500);
}

esp_err_t CoreLauncher::restart_core() {
    if (!running_) return ESP_OK;
    ESP_LOGI(TAG, "Restarting active core in-place");
    clear_overlay_fast();
    fpga_.write_u32(reg::CTRL_VIDEO_FILTER, 0);
    fpga_.write_u32(reg::CTRL_FOCUS, 0);
    uint32_t unfocus_req[2] = {cmd::NOTIFY_FOCUS, 0};
    run_cmd(unfocus_req, {}, 500);

    uint32_t halt_req[1] = {cmd::CORE_HALT};
    esp_err_t err = run_cmd(halt_req, {}, 500);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(5));

    // Re-apply cartridge config & RTC while core is held in reset (takes effect from cycle 0)
    apply_active_cart_cfg_and_rtc(/*init_rtc=*/active_sys_ == SystemType::GBA);

    uint32_t run_req[1] = {cmd::CORE_RUN};
    err = run_cmd(run_req, {}, 500);
    if (err != ESP_OK) return err;

    fpga_.write_u32(reg::CTRL_VIBRATE, 1);
    fpga_.write_u32(reg::CTRL_FOCUS, 1);
    uint32_t focus_req[2] = {cmd::NOTIFY_FOCUS, 1};
    return run_cmd(focus_req, {}, 500);
}

esp_err_t CoreLauncher::apply_color_profile_live(int profile_idx) {
    if (!running_ || !supports_color_correction()) return ESP_ERR_NOT_SUPPORTED;
    const int clamped = std::clamp(profile_idx, 0, 5);
    active_color_profile_ = clamped;
    return write_color_correction(0x5000'0000, clamped);
}

esp_err_t CoreLauncher::apply_dmg_palette_live(int palette_idx) {
    if (!running_ || !supports_dmg_palette()) return ESP_ERR_NOT_SUPPORTED;
    const int clamped = std::clamp(palette_idx, 0, 2);
    dmg_palette_ = clamped;
    return write_dmg_palette(clamped);
}

esp_err_t CoreLauncher::set_active_rtc_override(RtcOverride mode) {
    if (!running_ || !supports_rtc_override()) return ESP_ERR_NOT_SUPPORTED;
    const bool prev_has_rtc = active_has_rtc_;
    active_rtc_override_ = mode;
    overrides_.set_rtc(active_rom_path_, mode);
    active_has_rtc_ = (mode == RtcOverride::ForceOn)  ? true
                    : (mode == RtcOverride::ForceOff) ? false
                    : active_default_rtc_;
    apply_active_cart_cfg_and_rtc(/*init_rtc=*/active_has_rtc_ && !prev_has_rtc);
    ESP_LOGI(TAG, "RTC override for %s -> %s (effective=%d)",
             active_rom_path_.c_str(),
             RomOverrides::rtc_label(mode, active_default_rtc_),
             active_has_rtc_ ? 1 : 0);
    return ESP_OK;
}

} // namespace gamebub::core

