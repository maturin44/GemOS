#include "core/rom_overrides.hpp"
#include "core/raii.hpp"
#include "ui/i18n.hpp"

#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <esp_log.h>

namespace gamebub::core {

static constexpr const char* TAG = "rom_overrides";

void RomOverrides::load(const std::string& path) {
    path_   = path;
    loaded_ = true;
    rtc_overrides_.clear();

    ScopedFile f(std::fopen(path_.c_str(), "r"));
    if (!f) return;

    char line[384];
    while (std::fgets(line, sizeof(line), f.get())) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (std::strncmp(line, "rtc=on|", 7) == 0 && line[7] != '\0') {
            rtc_overrides_[line + 7] = RtcOverride::ForceOn;
        } else if (std::strncmp(line, "rtc=off|", 8) == 0 && line[8] != '\0') {
            rtc_overrides_[line + 8] = RtcOverride::ForceOff;
        }
    }
    ESP_LOGI(TAG, "Loaded %u per-ROM RTC overrides", static_cast<unsigned>(rtc_overrides_.size()));
}

void RomOverrides::ensure_loaded() {
    if (!loaded_) load(path_);
}

void RomOverrides::save() const {
    mkdir("/sdcard/system", 0755);
    const std::string tmp_path = path_ + ".tmp";
    bool ok = false;
    {
        ScopedFile f(std::fopen(tmp_path.c_str(), "w"));
        if (f) {
            ok = true;
            for (const auto& [rom_path, mode] : rtc_overrides_) {
                if (mode == RtcOverride::ForceOn) {
                    if (std::fprintf(f.get(), "rtc=on|%s\n", rom_path.c_str()) < 0) { ok = false; break; }
                } else if (mode == RtcOverride::ForceOff) {
                    if (std::fprintf(f.get(), "rtc=off|%s\n", rom_path.c_str()) < 0) { ok = false; break; }
                }
            }
            if (ok && std::fflush(f.get()) != 0) ok = false;
        }
    }
    if (!ok) {
        std::remove(tmp_path.c_str());
        ESP_LOGW(TAG, "Failed to write %s", path_.c_str());
        return;
    }
    std::remove(path_.c_str());
    if (std::rename(tmp_path.c_str(), path_.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        ESP_LOGW(TAG, "Failed to commit %s", path_.c_str());
    }
}

RtcOverride RomOverrides::get_rtc(const std::string& rom_path) const {
    auto it = rtc_overrides_.find(rom_path);
    return (it != rtc_overrides_.end()) ? it->second : RtcOverride::Auto;
}

void RomOverrides::set_rtc(const std::string& rom_path, RtcOverride mode) {
    if (rom_path.empty()) return;
    ensure_loaded();
    if (mode == RtcOverride::Auto) {
        if (rtc_overrides_.erase(rom_path) > 0) save();
    } else {
        auto it = rtc_overrides_.find(rom_path);
        if (it == rtc_overrides_.end() || it->second != mode) {
            rtc_overrides_[rom_path] = mode;
            save();
        }
    }
}

const char* RomOverrides::rtc_label(RtcOverride mode, bool auto_default_on) {
    switch (mode) {
        case RtcOverride::ForceOn:  return TRNW("Force On", 14);
        case RtcOverride::ForceOff: return TRNW("Force Off", 14);
        case RtcOverride::Auto:
        default:
            return auto_default_on ? TRNW("Auto (On)", 14) : TRNW("Auto (Off)", 14);
    }
}

} // namespace gamebub::core
