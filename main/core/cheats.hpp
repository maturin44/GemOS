#pragma once

#include "core/rom_index.hpp"
#include "hal/fpga_bus.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gamebub::core {

// Volatile cartridge-bus override applied only in FPGA SDRAM (never modifies ROM files on SD)
struct CheatRomPatch {
    uint32_t file_off{0};    // Original ROM file byte offset (for pre-boot stream patching)
    uint32_t sdram_addr{0};  // Absolute FPGA SDRAM byte address (e.g., 0x3000_0000 + offset)
    uint8_t  orig_byte{0};
    uint8_t  new_byte{0};
    uint8_t  orig_word[4]{}; // Original 4-byte aligned word at (sdram_addr & ~3) from SD ROM
    bool     has_orig_word{false};
};

// Identified physical cartridge metadata read from cartridge ROM header
struct PhysicalCartInfo {
    SystemType  sys{SystemType::Unknown};
    std::string title; // Header title (trimmed ASCII)
    std::string code;  // 4-char GBA game code (e.g., "BPEE")
    uint8_t     rev{0};

    bool valid() const { return !code.empty() || !title.empty(); }
};

enum class LiveCheatOpKind : uint8_t {
    Write8 = 0,       // Write 8-bit value
    Write16,          // Write 16-bit value
    Write32,          // Write 32-bit value
    Or16,             // 16-bit bitwise OR
    And16,            // 16-bit bitwise AND
    Add16,            // 16-bit unsigned add
    CondEq16,         // Execute next op only if mem16 == val
    CondNe16,         // Execute next op only if mem16 != val
    CondKeypad,       // Execute next op only if GBA KEYINPUT matches val (active-low 10-bit mask)
};

struct CheatLiveOp {
    LiveCheatOpKind kind{LiveCheatOpKind::Write8};
    uint32_t        fpga_addr{0}; // FPGA SRAM addr (0x4000_0000..0x4007_FFFF) or IWRAM offset (0x0000..0x7FFF)
    uint32_t        value{0};
};

// GB / GBC internal WRAM (0xC000..0xDFFF) GameShark write executed via hardware VBlank stub
struct GbWramOp {
    uint16_t addr{0};      // 0xC000..0xDFFF
    uint8_t  value{0};
    uint8_t  wram_bank{0}; // 0 = fixed/DMG, 1..7 = CGB SVBK bank for 0xD000..0xDFFF
};

// Geometry of the loaded 16 KiB GBA BIOS free tail for the VBlank IRQ IWRAM cheat hook
struct GbaBiosHookInfo {
    bool     available{false};
    uint32_t orig_vec6{0};       // Original ARM B instruction at BIOS 0x0018
    uint32_t orig_irq_target{0}; // Original IRQ handler target (typically 0x0128)
    uint32_t cave_start{0};      // Byte offset of free word-aligned tail in BIOS (e.g., 0x3F5C)
    uint32_t cave_words{0};      // Number of free 32-bit words available at cave_start..0x3FFC
};

struct CheatItem {
    std::string                 desc;
    std::vector<CheatRomPatch>  rom_patches; // Volatile FPGA SDRAM Game Genie / Cart-bus codes
    std::vector<CheatLiveOp>    live_ops;    // Live ESP32-ticked GBA EWRAM / Cart SRAM / SNES WRAM ops
    std::vector<CheatLiveOp>    iwram_ops;   // Live GBA IWRAM ops (executed in GBA BIOS VBlank IRQ)
    std::vector<GbWramOp>       gb_wram_ops; // Live GB/GBC WRAM ops (executed in VBlank SDRAM stub)
    bool                        enabled{false};
    bool                        supported{false};
    bool                        applied_rom{false};
    char                        tag[16]{};   // Short badge: "RAM", "GENIE", "RAM+GG", "MASTER", "VAR N/A", etc.
};

struct CheatCandidate {
    std::string name;     // Libretro .cht basename (e.g., "Super Mario World (USA)")
    int         score{0}; // Ranking score (higher = stronger match)
};

struct CheatSearchResult {
    bool                        ok{false};          // Catalog lookup succeeded
    bool                        crc_matched{false}; // ROM CRC32 or cart serial matched No-Intro DAT
    bool                        exact_match{false}; // Top candidate matches exact identified ROM version
    std::string                 identified_name;    // No-Intro DAT name or ROM stem used for lookup
    std::string                 error_msg;
    std::vector<CheatCandidate> candidates;         // Ranked descending by score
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

// Unified GameShark / Action Replay / CodeBreaker / Game Genie cheat engine backed by
// libretro/libretro-database (.cht). Original ROM files on the SD card are NEVER modified.
// Works identically whether cheats are enabled before gameplay (ROM Options) or during gameplay.
class CheatEngine {
public:
    static constexpr size_t MAX_CHEATS     = 128;
    static constexpr size_t MAX_CANDIDATES = 24;

    // Infer cheat-capable system from SystemType + ROM filename extension (handles External NES/SNES cores)
    static SystemType infer_system(SystemType sys, const std::string& rom_path);
    static bool       is_system_supported(SystemType sys, const std::string& rom_path = {});

    // Inspect a 16 KiB GBA BIOS file (read-only) to locate trailing zero space for IWRAM VBlank cheats
    static GbaBiosHookInfo inspect_gba_bios(const std::string& bios_path);

    // Canonical path (/sdcard/cheats/<sys>/<stem>.cht) and lookup (also checks sidecar <rom_dir>/<stem>.cht)
    static std::string canonical_cheat_path(SystemType sys, const std::string& rom_path);
    static std::string physical_cart_cheat_path(const PhysicalCartInfo& cart);
    static std::string resolve_cheat_file(SystemType sys, const std::string& rom_path);
    static bool        has_cheat_file(SystemType sys, const std::string& rom_path);
    static bool        delete_cheat_file(SystemType sys, const std::string& rom_path);
    static size_t      count_cheats_in_file(const std::string& cht_path);

    // Search libretro-database for ranked matching .cht files (via CRC32/header rev/fuzzy title).
    static CheatSearchResult search_for_rom(
        SystemType sys,
        const std::string& rom_path,
        const std::function<void(const char*)>& progress_cb = {},
        bool prefer_snes_wram = true);

    // Search libretro-database for ranked matching .cht files for an identified physical GBA cart.
    static CheatSearchResult search_for_physical_cart(
        const PhysicalCartInfo& cart,
        const std::function<void(const char*)>& progress_cb = {});

    // Download a specific candidate .cht file chosen from search_for_rom / search_for_physical_cart.
    static CheatDownloadResult download_candidate_for_rom(
        SystemType sys,
        const std::string& rom_path,
        const std::string& candidate_name,
        const std::function<void(const char*)>& progress_cb = {},
        const GbaBiosHookInfo* gba_bios = nullptr,
        bool prefer_snes_wram = true);

    static CheatDownloadResult download_candidate_for_physical_cart(
        const PhysicalCartInfo& cart,
        const std::string& candidate_name,
        const std::function<void(const char*)>& progress_cb = {},
        const GbaBiosHookInfo* gba_bios = nullptr);

    // Convenience wrappers: search + immediately download top-ranked candidate.
    static CheatDownloadResult download_for_rom(
        SystemType sys,
        const std::string& rom_path,
        const std::function<void(const char*)>& progress_cb = {},
        const GbaBiosHookInfo* gba_bios = nullptr,
        bool prefer_snes_wram = true);

    static CheatDownloadResult download_for_physical_cart(
        const PhysicalCartInfo& cart,
        const std::function<void(const char*)>& progress_cb = {},
        const GbaBiosHookInfo* gba_bios = nullptr);

    // Load matching .cht for a ROM (opens ROM strictly read-only) or an explicit .cht path (physical GBA cart).
    // Works both pre-game (fpga=nullptr) and during active gameplay. All cheats start OFF until enabled.
    bool load_for_rom(SystemType sys,
                      const std::string& rom_path,
                      uint32_t rom_sdram_base,
                      uint32_t rom_size,
                      uint32_t cart_sram_size = 0,
                      bool is_cgb_mode = false,
                      const GbaBiosHookInfo* gba_bios = nullptr,
                      bool snes_wram_direct = false,
                      const std::string& explicit_cht_path = {});

    void clear();

    SystemType system() const { return sys_; }
    bool   snes_wram_direct() const { return snes_wram_direct_; }
    bool   has_cheats() const { return !cheats_.empty(); }
    size_t count() const { return cheats_.size(); }
    size_t enabled_count() const;
    size_t supported_count() const;
    bool   has_active_live_ram() const { return active_live_count_ > 0; }
    bool   needs_live_keypad() const { return active_live_keypad_; }
    const std::string& last_error() const { return last_error_; }

    const std::vector<CheatItem>& items() const { return cheats_; }
    std::vector<uint16_t>         enabled_indices() const;

    // Collect sorted (file_off, new_byte) overrides for all currently enabled ROM patches
    // so CoreLauncher can stream-patch ROM bytes in RAM during FPGA upload without touching SD files.
    void collect_enabled_file_patches(std::vector<std::pair<uint32_t, uint8_t>>& out) const;
    void mark_enabled_rom_patches_applied();

    // Enable/disable cheats identically pre-game (fpga == nullptr) or live in-game (fpga != nullptr).
    // Returns false and populates last_error() if unsupported or hardware VBlank stub capacity is full.
    bool   set_enabled(hal::FpgaBus* fpga, size_t idx, bool enable);
    bool   toggle(hal::FpgaBus* fpga, size_t idx);
    void   disable_all(hal::FpgaBus* fpga);
    size_t apply_enabled_indices(hal::FpgaBus* fpga, const std::vector<uint16_t>& indices);

    // Re-apply all currently enabled volatile SDRAM & BIOS VBlank hardware hooks (e.g. after restart_core)
    void reapply_hardware_cheats(hal::FpgaBus& fpga);

    // Periodic tick (~60 Hz) during active gameplay to write enabled live RAM cheats
    // (GBA EWRAM / Cart SRAM, or jeremy.SNES uncached 128 KiB WRAM with optional atomic micro-pause).
    // merged_gba_keyinput >= 0 supplies pre-merged handheld + docked active-low 10-bit GBA KEYINPUT.
    void tick_live_ram(hal::FpgaBus& fpga,
                       int32_t merged_gba_keyinput = -1,
                       const std::function<void(bool)>& pause_core_cb = {});

private:
    SystemType             sys_{SystemType::Unknown};
    bool                   is_cgb_mode_{false};
    bool                   snes_wram_direct_{false};
    uint32_t               rom_sdram_base_{0x3000'0000u};
    std::string            cht_path_;
    std::string            last_error_;
    std::vector<CheatItem> cheats_;
    size_t                 active_live_count_{0};
    bool                   active_live_keypad_{false};

    // GBA BIOS VBlank IRQ IWRAM hook state
    GbaBiosHookInfo        gba_bios_{};
    bool                   gba_bios_hook_active_{false};

    // GB / GBC volatile SDRAM Bank 0 VBlank WRAM hook state
    bool                   gb_hook_avail_{false};
    uint16_t               gb_hook_orig_vblank_{0};
    uint16_t               gb_hook_cave_start_{0};
    uint16_t               gb_hook_cave_size_{0};
    uint8_t                gb_hook_fill_{0xFF};
    bool                   gb_hook_active_{false};
    uint8_t                gb_hook_slot_{0}; // Ping-pong slot when cave >= 2 * stub size

    bool        flush_rom_word(hal::FpgaBus& fpga, const CheatRomPatch& ref) const;
    static bool patch_sdram_byte(hal::FpgaBus& fpga, uint32_t sdram_addr, uint8_t value);
    static bool read_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t& out_val);
    static bool write_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t val);
    static bool write_sram8(hal::FpgaBus& fpga, uint32_t fpga_addr, uint8_t val);
    static bool read_sram32(hal::FpgaBus& fpga, uint32_t fpga_addr, uint32_t& out_val);
    static bool write_sram32(hal::FpgaBus& fpga, uint32_t fpga_addr, uint32_t val);

    bool build_gba_iwram_stub(std::vector<uint32_t>& out_words) const;
    bool flush_gba_iwram_hook(hal::FpgaBus& fpga);

    bool build_gb_wram_stub(std::vector<uint8_t>& out_bytes) const;
    bool flush_gb_wram_hook(hal::FpgaBus& fpga);

    void recompute_active_live_count();
};

} // namespace gamebub::core
