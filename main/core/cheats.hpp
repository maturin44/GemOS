#pragma once

#include "core/rom_index.hpp"
#include "hal/fpga_bus.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gamebub::core {

struct CheatRomPatch {
    uint32_t sdram_addr{0}; // Absolute FPGA SDRAM byte address (e.g., 0x3000_0000 + offset)
    uint8_t  orig_byte{0};
    uint8_t  new_byte{0};
};

enum class LiveCheatOpKind : uint8_t {
    Write8 = 0,       // Write 8-bit value to FPGA SRAM space (GBA EWRAM 0x4004_0000+ or Cart SRAM 0x4000_0000+)
    Write16,          // Write 16-bit value
    Write32,          // Write 32-bit value
    Or16,             // 16-bit bitwise OR
    And16,            // 16-bit bitwise AND
    Add16,            // 16-bit unsigned add
    CondEq16,         // Execute next op only if mem16 == val
    CondNe16,         // Execute next op only if mem16 != val
    CondKeypad,       // Execute next op only if GBA KEYINPUT matches val (active-low bits)
};

struct CheatLiveOp {
    LiveCheatOpKind kind{LiveCheatOpKind::Write8};
    uint32_t        fpga_addr{0}; // FPGA byte address in 0x4000_0000..0x4007_FFFF
    uint32_t        value{0};
};

struct CheatItem {
    std::string                 desc;
    std::vector<CheatRomPatch>  rom_patches;
    std::vector<CheatLiveOp>    live_ops;
    bool                        enabled{false};
    bool                        supported{false};
    bool                        applied_rom{false};
    char                        tag[16]{}; // Short badge e.g. "ROM", "RAM", "WRAM N/A", "IWRAM N/A"
};

struct CheatDownloadResult {
    bool        ok{false};
    bool        not_found{false};
    std::string matched_name;
    std::string saved_path;
    std::string error_msg;
    size_t      total_cheats{0};
    size_t      supported_cheats{0};
};

// Manages per-ROM RetroArch .cht cheat files, FPGA SDRAM ROM patching, live GBA EWRAM /
// Cart SRAM cheat ticks, and smart fuzzy cheat downloading from libretro-database.
class CheatEngine {
public:
    static constexpr size_t MAX_CHEATS = 128;

    // Infer cheat-capable system from SystemType + ROM filename extension (handles External NES/SNES cores)
    static SystemType infer_system(SystemType sys, const std::string& rom_path);
    static bool       is_system_supported(SystemType sys, const std::string& rom_path = {});

    // Canonical path (/sdcard/cheats/<sys>/<stem>.cht) and lookup (also checks sidecar <rom_dir>/<stem>.cht)
    static std::string canonical_cheat_path(SystemType sys, const std::string& rom_path);
    static std::string resolve_cheat_file(SystemType sys, const std::string& rom_path);
    static bool        has_cheat_file(SystemType sys, const std::string& rom_path);
    static bool        delete_cheat_file(SystemType sys, const std::string& rom_path);
    static size_t      count_cheats_in_file(const std::string& cht_path);

    // Download & save best fuzzy-matched .cht file from libretro/libretro-database over Wi-Fi.
    // progress_cb(status_line) is invoked on major phases (index fetch, matching, downloading).
    static CheatDownloadResult download_for_rom(
        SystemType sys,
        const std::string& rom_path,
        const std::function<void(const char*)>& progress_cb = {});

    // Load matching .cht for an active ROM. All cheats start disabled for the new session.
    bool load_for_rom(SystemType sys,
                      const std::string& rom_path,
                      uint32_t rom_sdram_base,
                      uint32_t rom_size,
                      uint32_t cart_sram_size = 0);

    void clear();

    bool   has_cheats() const { return !cheats_.empty(); }
    size_t count() const { return cheats_.size(); }
    size_t enabled_count() const;
    size_t supported_count() const;
    bool   has_active_live_ram() const { return active_live_count_ > 0; }

    const std::vector<CheatItem>& items() const { return cheats_; }

    // Toggle a single cheat on/off for the active session (applies/restores SDRAM patches immediately)
    bool set_enabled(hal::FpgaBus& fpga, size_t idx, bool enable);
    bool toggle(hal::FpgaBus& fpga, size_t idx);
    void disable_all(hal::FpgaBus& fpga);

    // Re-apply currently enabled ROM patches (e.g. after in-place core restart)
    void reapply_enabled_rom_patches(hal::FpgaBus& fpga);

    // Periodic tick (~30-60 Hz) during active gameplay to write enabled live GBA EWRAM / SRAM cheats
    void tick_live_ram(hal::FpgaBus& fpga);

private:
    SystemType             sys_{SystemType::Unknown};
    std::string            cht_path_;
    std::vector<CheatItem> cheats_;
    size_t                 active_live_count_{0};

    static bool patch_sdram_byte(hal::FpgaBus& fpga, uint32_t sdram_addr, uint8_t value);
    static bool read_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t& out_val);
    static bool write_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t val);
    static bool write_sram8(hal::FpgaBus& fpga, uint32_t fpga_addr, uint8_t val);

    void recompute_active_live_count();
};

} // namespace gamebub::core
