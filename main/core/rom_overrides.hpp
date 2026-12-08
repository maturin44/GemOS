#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

namespace gamebub::core {

enum class RtcOverride : uint8_t {
    Auto     = 0, // Use built-in DB (GBA) or cartridge header (GB/GBC)
    ForceOn  = 1, // Force RTC enabled (e.g., ROM hacks like Pokemon Unbound)
    ForceOff = 2, // Force RTC disabled
};

// Persists per-ROM hardware overrides (such as RTC availability) in /sdcard/system/rom_overrides.cfg.
class RomOverrides {
public:
    void load(const std::string& path = "/sdcard/system/rom_overrides.cfg");

    RtcOverride get_rtc(const std::string& rom_path) const;
    void set_rtc(const std::string& rom_path, RtcOverride mode);

    static const char* rtc_label(RtcOverride mode, bool auto_default_on);

private:
    std::string path_{"/sdcard/system/rom_overrides.cfg"};
    bool        loaded_{false};
    std::unordered_map<std::string, RtcOverride> rtc_overrides_;

    void ensure_loaded();
    void save() const;
};

} // namespace gamebub::core
