#include "hal/rtc.hpp"
#include "hal/board_rev4.hpp"

#include <sys/time.h>
#include <esp_log.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "rtc";

esp_err_t Pcf8563Rtc::init(i2c_master_bus_handle_t bus) {
    i2c_device_config_t cfg{};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address  = I2C_ADDR_RTC;
    cfg.scl_speed_hz    = 400'000;
    return i2c_master_bus_add_device(bus, &cfg, &dev_);
}

namespace {

// Howard Hinnant's civil-from-days inverse: days since 1970-01-01 (UTC).
int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? static_cast<unsigned>(-3) : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

} // namespace

esp_err_t Pcf8563Rtc::read_unix_time(time_t& out_ts) {
    if (!dev_) return ESP_ERR_INVALID_STATE;
    uint8_t reg = 0x02;
    uint8_t data[7]{};
    esp_err_t err = i2c_master_transmit_receive(dev_, &reg, 1, data, sizeof(data), 50);
    if (err != ESP_OK) return err;
    if (data[0] & 0x80) return ESP_ERR_INVALID_STATE;

    const int sec  = decode_bcd(data[0] & 0x7F);
    const int min  = decode_bcd(data[1] & 0x7F);
    const int hour = decode_bcd(data[2] & 0x3F);
    const int mday = decode_bcd(data[3] & 0x3F);
    const int mon  = decode_bcd(data[5] & 0x1F);
    const int year = 2000 + decode_bcd(data[6]) + ((data[5] & 0x80) ? 100 : 0);

    if (sec > 59 || min > 59 || hour > 23 || mday < 1 || mday > 31 || mon < 1 || mon > 12) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    const int64_t days = days_from_civil(year, static_cast<unsigned>(mon), static_cast<unsigned>(mday));
    out_ts = static_cast<time_t>(days * 86400LL + hour * 3600LL + min * 60LL + sec);
    return ESP_OK;
}

esp_err_t Pcf8563Rtc::write_unix_time(time_t ts) {
    if (!dev_) return ESP_ERR_INVALID_STATE;
    struct tm t{};
    gmtime_r(&ts, &t);
    int yr = (t.tm_year + 1900) - 2000;
    if (yr < 0) yr = 0;

    uint8_t buf[8] = {
        0x02,
        encode_bcd(static_cast<uint8_t>(t.tm_sec)),
        encode_bcd(static_cast<uint8_t>(t.tm_min)),
        encode_bcd(static_cast<uint8_t>(t.tm_hour)),
        encode_bcd(static_cast<uint8_t>(t.tm_mday)),
        encode_bcd(static_cast<uint8_t>(t.tm_wday)),
        static_cast<uint8_t>(encode_bcd(static_cast<uint8_t>(t.tm_mon + 1)) | (yr >= 100 ? 0x80 : 0x00)),
        encode_bcd(static_cast<uint8_t>(yr % 100)),
    };
    return i2c_master_transmit(dev_, buf, sizeof(buf), 50);
}

esp_err_t Pcf8563Rtc::sync_system_clock_from_rtc() {
    time_t ts = 0;
    esp_err_t err = read_unix_time(ts);
    if (err != ESP_OK) return err;
    struct timeval tv{ .tv_sec = ts, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
    ESP_LOGI(TAG, "Synced system clock from PCF8563 RTC");
    return ESP_OK;
}

} // namespace gamebub::hal
