#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "hal/dac.hpp"
#include "hal/fpga_bus.hpp"

namespace gamebub::ui {

enum class BootScreenKind : uint8_t {
    BuiltinDefault = 0, // Active theme's built-in boot (Pip-Boy CRT or GEM OS splash)
    BuiltinAdvance = 1, // Built-in "GemOS Advance" GBA-style startup animation + chime
    BuiltinSega    = 2, // Built-in "Mega Drive (Game Bub!)" Sega-style chrome logo + spoken choir chant
    BuiltinDmg     = 3, // Built-in "Game Boy Classic" DMG dot-matrix drop + ba-DING! chime
    BuiltinPsx     = 4, // Built-in "PlayStation Prism" 3D diamond prism + lush synth swell
    BuiltinNone    = 5, // Skip boot animation completely (Fast Boot)
    CustomGbs      = 6, // /sdcard/bootscreens/<name>.gbs (animated RLE/RAW + optional PCM audio)
    CustomDir      = 7, // /sdcard/bootscreens/<name>/ (boot.gbs or PNG frame(s) + optional boot.wav + boot.cfg)
    CustomPng      = 8, // /sdcard/bootscreens/<name>.png (+ optional matching <name>.wav sidecar)
};

struct BootScreenEntry {
    std::string    id;        // Persistent NVS identifier ("default", "gemos_advance", "gemos_sega", "gemos_dmg", "gemos_psx", "none", or "sd:<name>")
    std::string    name;      // Display label shown in Settings > Boot Screen
    std::string    path;      // Full SD path for custom entries (empty for built-ins)
    std::string    audio_path;// Companion WAV path if detected (empty for GBS embedded audio or silent)
    BootScreenKind kind{BootScreenKind::BuiltinDefault};
    bool           has_audio{false};
    bool           is_animated{false};
};

// Runtime callbacks invoked during boot screen playback so USB dock hot-plug,
// reboot requests, and A/START skip remain responsive at 60 FPS.
struct BootPlayCallbacks {
    // Returns true if user pressed A or START to skip.
    std::function<bool()> poll_skip;
    // Polls USB dock state; returns true if display mode changed (forces full redraw).
    std::function<bool()> poll_dock;
};

// Directory scanned for user-droppable custom boot screens.
inline constexpr const char* kBootScreensDir = "/sdcard/bootscreens";

// Scans built-ins + /sdcard/bootscreens/ (creating the folder if create_dir_if_missing=true).
std::vector<BootScreenEntry> scan_boot_screens(bool create_dir_if_missing = false);

// Resolves an NVS boot screen ID to a concrete BootScreenEntry (falls back to BuiltinDefault).
BootScreenEntry resolve_boot_screen(const std::string& id,
                                    const std::vector<BootScreenEntry>& entries);

// Plays a selected boot screen (BuiltinAdvance, CustomGbs, CustomDir, or CustomPng).
// Uses the unified launcher bitstream's PCM1 hardware FIFO when pcm_audio_ready is true.
// Returns true if playback ran (caller handles BuiltinDefault and BuiltinNone directly).
bool play_boot_screen(const BootScreenEntry& entry,
                      hal::FpgaBus& fpga,
                      hal::DacTlv320& dac,
                      bool pcm_audio_ready,
                      bool audio_muted,
                      const BootPlayCallbacks& cbs);

} // namespace gamebub::ui
