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

// Identified physical cartridge metadata read from physical GB, GBC, or GBA cartridge
struct PhysicalCartInfo {
    SystemType  sys{SystemType::Unknown}; // GB, GBC, or GBA
    std::string title;                    // Header title (trimmed ASCII)
    std::string code;                     // 4-char GBA game code (e.g., "BPEE"); empty for GB/GBC
    uint8_t     rev{0};                   // Header mask ROM revision (GBA 0xBC / GB 0x014C)
    uint8_t     cgb_flag{0};              // GB/GBC header 0x0143 (0x00=DMG, 0x80=Dual, 0xC0=CGB-only)
    uint32_t    crc32{0};                 // Full physical ROM IEEE 802.3 CRC32
    uint32_t    crc32_fallback{0};        // Optional trimmed power-of-2 CRC32 (for padded GBA flashcarts)
    uint32_t    rom_size{0};              // Detected ROM size in bytes
    bool        has_crc32{false};
    bool        has_crc32_fallback{false};
    std::string ra_md5;                   // Full physical ROM RFC 1321 MD5 (32 hex chars) for RA
    std::string ra_md5_fallback;          // Optional trimmed power-of-2 MD5 (for padded GBA flashcarts)

    bool has_ra_md5() const { return ra_md5.size() == 32; }

    bool valid() const {
        return (sys == SystemType::GB || sys == SystemType::GBC || sys == SystemType::GBA) &&
               (has_crc32 || has_ra_md5() || !code.empty() || !title.empty());
    }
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

// Sega Mega Drive / Genesis 68K WRAM (0xFF0000..0xFFFFFF) Action Replay write executed via 68K VBlank stub
struct MdWramOp {
    uint16_t addr{0};      // Low 16-bit WRAM offset (0x0000..0xFFFF -> 68K $FF0000..$FFFFFF)
    uint16_t value{0};     // 8-bit value (0x00..0xFF) or big-endian 16-bit value (when is_16bit == true)
    bool     is_16bit{false};
};

// Geometry of the loaded 16 KiB GBA BIOS free tail for the VBlank IRQ IWRAM cheat hook
struct GbaBiosHookInfo {
    bool     available{false};
    uint32_t orig_vec6{0};       // Original ARM B instruction at BIOS 0x0018
    uint32_t orig_irq_target{0}; // Original IRQ handler target (typically 0x0128)
    uint32_t cave_start{0};      // Byte offset of free word-aligned tail in BIOS (e.g., 0x3F5C)
    uint32_t cave_words{0};      // Number of free 32-bit words available at cave_start..0x3FFC
};

static constexpr size_t MAX_GB_CAVE_CHUNKS = 32;

struct GbCaveChunk {
    uint16_t start{0};
    uint16_t size{0};
    uint8_t  fill{0};
};

struct CheatItem {
    std::string                 desc;
    std::vector<CheatRomPatch>  rom_patches; // Volatile FPGA SDRAM Game Genie / Cart-bus codes
    std::vector<CheatLiveOp>    live_ops;    // Live ESP32-ticked GBA EWRAM / Cart SRAM / SNES WRAM ops
    std::vector<CheatLiveOp>    iwram_ops;   // Live GBA IWRAM ops (executed in GBA BIOS VBlank IRQ)
    std::vector<GbWramOp>       gb_wram_ops; // Live GB/GBC WRAM/HRAM ops (executed in VBlank SDRAM stub)
    std::vector<MdWramOp>       md_wram_ops; // Live Mega Drive 68K WRAM ops (executed in 68K VBlank stub)
    bool                        enabled{false};
    bool                        supported{false};
    bool                        is_master{false};
    bool                        applied_rom{false};
    uint16_t                    catalog_index{0}; // Stable index in full .cht catalog across gameplay compaction
    char                        tag[16]{};   // Short badge: "RAM", "GENIE", "RAM+GG", "MASTER"
};

struct CheatMenuEntry {
    uint16_t    catalog_index{0};
    std::string desc;
    char        tag[16]{};
    bool        enabled{false};
    bool        is_master{false};
    bool        has_rom_patches{false};
    bool        has_live_ops{false};
};

struct CheatCandidate {
    std::string name;     // Libretro .cht basename (e.g., "Super Mario World (USA)")
    int         score{0}; // Ranking score (higher = stronger match)
};

struct CheatSearchResult {
    bool                        ok{false};                  // Catalog lookup succeeded
    bool                        crc_matched{false};         // ROM CRC32 or cart serial matched No-Intro DAT
    bool                        exact_match{false};         // Top candidate matches exact identified ROM version
    SystemType                  catalog_sys{SystemType::Unknown}; // Libretro catalog system containing candidates
    std::string                 identified_name;            // No-Intro DAT name or ROM stem used for lookup
    std::string                 error_msg;
    std::vector<CheatCandidate> candidates;                 // Ranked descending by score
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
// Uses an SD-paged flat binary catalog index so ONLY enabled cheats live in internal SRAM
// (0 B when 0 enabled, ~1.5 KiB transient window when browsing the Cheats menu).
class CheatEngine {
public:
    static constexpr size_t MAX_CHEATS     = 512;
    static constexpr size_t MAX_CANDIDATES = 24;

    CheatEngine();
    ~CheatEngine();
    CheatEngine(const CheatEngine&) = delete;
    CheatEngine& operator=(const CheatEngine&) = delete;

    // Infer cheat-capable system from SystemType + ROM filename extension (handles External NES/SNES cores)
    static SystemType infer_system(SystemType sys, const std::string& rom_path);
    static bool       is_system_supported(SystemType sys, const std::string& rom_path = {});

    // Inspect a 16 KiB GBA BIOS file (read-only) to locate trailing zero space for IWRAM VBlank cheats
    static GbaBiosHookInfo inspect_gba_bios(const std::string& bios_path);

    // Canonical path (/sdcard/cheats/<sys>/<stem>.cht) and lookup (also checks sidecar <rom_dir>/<stem>.cht)
    static std::string canonical_cheat_path(SystemType sys, const std::string& rom_path);
    static std::string physical_cart_cheat_path(const PhysicalCartInfo& cart);
    static std::string resolve_physical_cart_cheat_path(const PhysicalCartInfo& cart);
    static bool        delete_physical_cart_cheat_file(const PhysicalCartInfo& cart);
    static std::string resolve_cheat_file(SystemType sys, const std::string& rom_path);
    static bool        has_cheat_file(SystemType sys, const std::string& rom_path);
    // True when a .cht exists for this ROM but its persistent SD catalog cache is absent/stale, i.e. the next
    // load_for_rom() would take the RAM-hungry cold build path. Cheap: two stat() calls + one header read.
    static bool        catalog_cache_cold(SystemType sys, const std::string& rom_path,
                                          const std::string& explicit_cht_path = {});
    static bool        delete_cheat_file(SystemType sys, const std::string& rom_path);
    static size_t      count_cheats_in_file(const std::string& cht_path);

    // Search libretro-database for ranked matching .cht files (via CRC32/header rev/fuzzy title).
    static CheatSearchResult search_for_rom(
        SystemType sys,
        const std::string& rom_path,
        const std::function<void(const char*)>& progress_cb = {},
        bool prefer_snes_wram = true);

    // Check whether the No-Intro DAT cache for sys (and GB/GBC companion) is already on SD.
    static bool has_cached_dat_for(SystemType sys);

    // Resolve canonical No-Intro game name & system for a physical cart via CRC32 / GBA serial.
    // When allow_online is false, strictly checks local SD DAT caches without touching Wi-Fi.
    static bool identify_physical_cart_nointro(
        const PhysicalCartInfo& cart,
        bool allow_online,
        std::string& out_name,
        SystemType& out_matched_sys,
        const std::function<void(const char*)>& progress_cb = {});

    // Search libretro-database for ranked matching .cht files for an identified physical GB/GBC/GBA cart.
    static CheatSearchResult search_for_physical_cart(
        const PhysicalCartInfo& cart,
        const std::function<void(const char*)>& progress_cb = {});

    // Search libretro-database cheat catalog manually using a user-entered query (fuzzy + substring fallback).
    static CheatSearchResult search_catalog_by_query(
        SystemType sys,
        const std::string& custom_query,
        const std::function<void(const char*)>& progress_cb = {},
        bool prefer_snes_wram = true);

    // Download a specific candidate .cht file chosen from search_for_rom / search_for_physical_cart.
    static CheatDownloadResult download_candidate_for_rom(
        SystemType sys,
        const std::string& rom_path,
        const std::string& candidate_name,
        const std::function<void(const char*)>& progress_cb = {},
        const GbaBiosHookInfo* gba_bios = nullptr,
        bool prefer_snes_wram = true,
        SystemType catalog_sys = SystemType::Unknown,
        bool skip_probe = false);

    static CheatDownloadResult download_candidate_for_physical_cart(
        const PhysicalCartInfo& cart,
        const std::string& candidate_name,
        const std::function<void(const char*)>& progress_cb = {},
        const GbaBiosHookInfo* gba_bios = nullptr,
        SystemType catalog_sys = SystemType::Unknown,
        const std::string& shadow_rom_path = {},
        bool skip_probe = false);

    // Load matching .cht for a ROM (opens ROM strictly read-only) or an explicit .cht path (physical cart).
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

    // Compatibility shims: cheats_ now ALWAYS holds ONLY enabled entries (~150 B/active cheat,
    // 0 B when 0 enabled) while the full working catalog stays paged on SD.
    void compact_for_gameplay();
    bool expand_from_disk(SystemType sys,
                          const std::string& rom_path,
                          uint32_t rom_sdram_base,
                          uint32_t rom_size,
                          uint32_t cart_sram_size = 0,
                          bool is_cgb_mode = false,
                          const GbaBiosHookInfo* gba_bios = nullptr,
                          bool snes_wram_direct = false,
                          const std::string& explicit_cht_path = {});
    bool is_compacted() const { return false; }
    bool loaded_from_cache() const { return loaded_from_cache_; }
    static std::string cache_index_path_for(const std::string& cht_path);
    static void        invalidate_cache_for_file(const std::string& cht_path);

    SystemType system() const { return sys_; }
    bool   snes_wram_direct() const { return snes_wram_direct_; }
    bool   has_cheats() const { return catalog_count_ > 0; }
    size_t count() const { return catalog_count_; }
    size_t raw_parsed_count() const { return raw_parsed_count_; }
    size_t enabled_count() const;
    size_t supported_count() const { return catalog_count_; }
    bool   is_enabled(size_t catalog_idx) const;
    bool   has_active_live_ram() const { return active_live_count_ > 0; }
    bool   needs_live_keypad() const { return active_live_keypad_; }
    const std::string& last_error() const { return last_error_; }

    // Stream ONLY the requested visible slice [start, start + max_count) directly from the persistent
    // SD catalog cache (O(1) fseek, ~1.5 KiB transient RAM, 0 SD writes on cache hit).
    size_t read_catalog_window(size_t start, size_t max_count, std::vector<CheatMenuEntry>& out) const;
    bool   get_catalog_entry(size_t catalog_idx, CheatMenuEntry& out) const;

    const std::vector<CheatItem>& active_items() const { return cheats_; }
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
    bool                   loaded_from_cache_{false};
    SystemType             sys_{SystemType::Unknown};
    bool                   is_cgb_mode_{false};
    bool                   snes_wram_direct_{false};
    bool                   md_is_smd_{false};
    uint32_t               rom_sdram_base_{0x3000'0000u};
    uint32_t               rom_size_{0};
    uint32_t               cart_sram_size_{0};
    size_t                 catalog_count_{0};
    std::string            rom_path_;
    std::string            cht_path_;
    std::string            idx_path_;
    std::string            dat_path_;
    std::string            last_error_;
    std::vector<CheatItem> cheats_;          // Holds ONLY currently enabled cheats!
    std::vector<uint16_t>  master_indices_;  // Catalog indices of MASTER entries (0-2 entries)
    size_t                 raw_parsed_count_{0};
    size_t                 active_live_count_{0};
    bool                   active_live_keypad_{false};

    // GBA BIOS VBlank IRQ IWRAM hook state
    GbaBiosHookInfo        gba_bios_{};
    bool                   gba_bios_hook_active_{false};

    // Reusable scratch buffer for 60 Hz SNES WRAM word batching (avoids per-frame heap churn)
    struct SnesWordPatch {
        uint32_t aligned{0};
        uint8_t  mask{0};
        uint8_t  val[4]{};
        bool     dirty{false};
    };
    std::vector<SnesWordPatch> snes_words_buf_;

    // GB / GBC VBlank/IRQ WRAM+HRAM hook state (volatile SDRAM Bank 0 on SD ROMs)
    struct GbPackedChunk {
        uint16_t             start{0};
        std::vector<uint8_t> bytes;
    };

    bool                   gb_hook_avail_{false};
    uint16_t               gb_hook_vec_addr_{0x0040u};
    uint8_t                gb_hook_vec_patch_len_{3};
    uint8_t                gb_hook_orig_vec_[3]{};
    uint8_t                gb_hook_epilogue_[16]{};
    uint8_t                gb_hook_epilogue_len_{0};
    uint16_t               gb_hook_cave_start_{0};
    uint16_t               gb_hook_cave_size_{0};
    uint8_t                gb_hook_fill_{0xFF};
    GbCaveChunk            gb_hook_chunks_[MAX_GB_CAVE_CHUNKS]{};
    uint8_t                gb_hook_chunk_count_{0};
    bool                   gb_hook_active_{false};
    uint8_t                gb_hook_slot_{0}; // Ping-pong slot when single cave >= 2 * stub size

    // Sega Mega Drive / Genesis 68K VBlank WRAM hook & auto-checksum state (volatile SDRAM)
    bool                   md_hook_avail_{false};
    uint32_t               md_hook_orig_vbl_{0};           // Original 32-bit VBlank vector at ROM 0x000078
    uint32_t               md_hook_cave_start_{0};         // 4-byte-aligned ROM cave offset (< 2 MiB / < 512 KiB SSF2)
    uint16_t               md_hook_cave_size_{0};          // Usable cave bytes (4-byte aligned, up to 1024 B)
    uint8_t                md_hook_fill_{0xFF};            // Original uniform pad byte in cave
    bool                   md_hook_uses_vec_table_{false}; // True only if fallback 0x0000C0..0x0000FF is used
    uint8_t                md_hook_orig_vec_cave_[64]{};   // Saved original bytes when fallback 0x0000C0..0x0000FF is used
    bool                   md_hook_active_{false};
    uint8_t                md_hook_slot_{0};               // Ping-pong slot (0 or 1) for zero-window atomic swap
    uint32_t               md_hook_active_addr_{0};        // Currently written stub start offset in ROM
    uint16_t               md_hook_active_len_{0};         // Currently written stub byte length (4-byte aligned)

    mutable bool           md_csum_checked_{false};        // Lazy full-ROM checksum verification done
    mutable bool           md_csum_valid_{false};          // True if unmodified ROM matches header $018E..$018F
    uint16_t               md_csum_orig_{0};               // Original 16-bit big-endian checksum at $018E..$018F
    uint8_t                md_csum_orig_word_[4]{};        // Original 4-byte aligned word at $018C..$018F
    uint32_t               md_csum_end_{0};                // Exclusive even end of checksum range [0x0200..md_csum_end_)
    std::string            md_rom_path_;                   // Read-only ROM path for lazy checksum check

    bool        flush_rom_word(hal::FpgaBus& fpga, const CheatRomPatch& ref) const;
    static bool patch_sdram_byte(hal::FpgaBus& fpga, uint32_t sdram_addr, uint8_t value);
    static bool read_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t& out_val);
    static bool write_sram16(hal::FpgaBus& fpga, uint32_t fpga_addr, uint16_t val);
    static bool write_sram8(hal::FpgaBus& fpga, uint32_t fpga_addr, uint8_t val);
    static bool read_sram32(hal::FpgaBus& fpga, uint32_t fpga_addr, uint32_t& out_val);
    static bool write_sram32(hal::FpgaBus& fpga, uint32_t fpga_addr, uint32_t val);

    bool build_gba_iwram_stub(std::vector<uint32_t>& out_words) const;
    bool flush_gba_iwram_hook(hal::FpgaBus& fpga);

    bool build_gb_wram_stub(std::vector<GbPackedChunk>& out_chunks, uint16_t& out_entry) const;
    bool flush_gb_wram_hook(hal::FpgaBus& fpga);

    bool build_md_wram_stub(std::vector<uint8_t>& out_bytes, size_t max_bytes) const;
    bool flush_md_wram_hook(hal::FpgaBus& fpga, bool core_halted = false);
    void ensure_md_checksum_checked() const;
    bool compute_md_patched_checksum(uint32_t stub_addr, const std::vector<uint8_t>& stub_bytes,
                                     uint16_t& out_csum) const;
    void flush_md_checksum(hal::FpgaBus& fpga);

    bool        materialize_cheat(size_t catalog_idx, CheatItem& out, FILE* rom_fp_override = nullptr) const;
    void        detach_cache_paths();

    void sync_master_cheats(hal::FpgaBus* fpga);
    void recompute_active_live_count();
};

} // namespace gamebub::core
