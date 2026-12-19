#pragma once

#include "core/rom_index.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gamebub::net {

// Well-known read-only RA RAM tap capability register & per-core magic values.
// Built-in upgraded bitstreams (GB/GBC, GBA) and MegaDrive expose a zero-stall
// read-only BRAM window at 0x6000_0000 with magic at 0x600F_FFFC.
namespace ra_tap {
    constexpr uint32_t BASE        = 0x6000'0000u;
    constexpr uint32_t HAPTIC_ADDR = 0x600F'FFF8u;
    constexpr uint32_t MAGIC_ADDR  = 0x600F'FFFCu;
    constexpr uint32_t MAGIC_GB    = 0x5241'4742u; // "RAGB"
    constexpr uint32_t MAGIC_GBA   = 0x5241'4741u; // "RAGA"
    constexpr uint32_t MAGIC_MD    = 0x5241'4D44u; // "RAMD"
} // namespace ra_tap

enum class RaSwapMode : uint8_t {
    None = 0, // Linear byte order matching rcheevos directly
    Xor1 = 1, // Swap byte pairs within 16-bit halfwords (addr ^ 1)
    Xor3 = 2, // Swap bytes within 32-bit words (addr ^ 3, e.g. N64 RDRAM)
};

enum class RaRegionSource : uint8_t {
    FpgaBus = 0, // Read from FPGA HostV0 address space
    Mirror  = 1, // Alias another RA address range (e.g. NES $0800-$1FFF, GB Echo RAM)
};

struct RaMemRegion {
    uint32_t       ra_start{0};
    uint32_t       ra_size{0};
    uint32_t       fpga_addr{0};   // FPGA HostV0 base address (or mirror target RA start)
    uint32_t       mirror_mask{0}; // If non-zero and Mirror, offsets wrap by & mirror_mask
    RaSwapMode     swap{RaSwapMode::None};
    RaRegionSource source{RaRegionSource::FpgaBus};
};

struct RaCoreMemoryProfile {
    uint32_t                 console_id{0}; // RC_CONSOLE_* (0 = unknown/unsupported)
    std::string              core_name;     // Sanitized client segment C (no '/')
    std::string              core_version;  // Semver/numeric version for User-Agent
    uint32_t                 probe_addr{0}; // Optional read-only capability register
    uint32_t                 probe_magic{0};
    bool                     prefetch_full_small_ram{false}; // Prefetch <= 4 KiB region in 1 burst (NES)
    std::vector<RaMemRegion> regions;

    bool valid() const { return console_id != 0 && !regions.empty(); }
};

// Callback reading `len` bytes (always 4-byte aligned addr & len) from FPGA HostV0 bus.
using RaBusReadFn = std::function<bool(uint32_t fpga_addr, uint8_t* out, size_t len)>;
// Optional yield callback invoked between QSPI bursts so on-demand core file IRQs never stall.
using RaYieldFn   = std::function<void()>;

// Resolve the RetroAchievements console + FPGA RAM map for an active core.
// Lookup order:
//   1. <ext_core_dir>/ra_map.json (explicit sidecar descriptor for any existing/future core)
//   2. "retroachievements" block inside <ext_core_dir>/core.json
//   3. Built-in profiles for GB, GBC, GBA, jeremy.NES, jeremy.SNES, jeremy.PSX,
//      elipsitz.N64, and Mega Drive cores.
bool resolve_ra_memory_profile(core::SystemType sys,
                               const std::string& ext_core_id,
                               const std::string& ext_core_dir,
                               const std::string& ext_core_version,
                               bool is_physical_cart,
                               RaCoreMemoryProfile& out_profile);

// Parse a standalone ra_map.json (or embedded JSON object text) into a profile.
bool parse_ra_map_json(const std::string& json_text,
                       const std::string& default_core_name,
                       const std::string& default_core_version,
                       RaCoreMemoryProfile& out_profile);

// Verify the profile's optional capability probe (e.g. 0x600F_FFFC == "RAGB"/"RAGA"/"RAMD").
// Returns true if no probe is configured or the probe matches; sets out_reason on mismatch.
bool probe_ra_memory_profile(const RaCoreMemoryProfile& profile,
                             const RaBusReadFn& bus_read,
                             std::string& out_reason);

// Compact (~5 KiB) per-frame 32-byte direct-mapped line cache backed by FPGA QSPI reads.
// Handles unaligned reads, multi-region spans, mirror aliases, endian swizzles (Xor1/Xor3),
// dynamic AddAddress pointer chains, and periodic yields to keep on-demand core I/O smooth.
class RaFrameReader {
public:
    static constexpr size_t LINE_SIZE  = 32;
    static constexpr size_t LINE_SHIFT = 5;
    static constexpr size_t NUM_LINES  = 128; // 128 x 32 B = 4096 B payload

    void configure(const RaCoreMemoryProfile& profile,
                   RaBusReadFn bus_read,
                   RaYieldFn yield_fn = {});
    bool attach_bus_reader(RaBusReadFn bus_read, RaYieldFn yield_fn = {});
    bool has_bus_reader() const { return static_cast<bool>(bus_read_) && static_cast<bool>(lines_); }
    void reset();

    // Call once at the start of each frame before rc_client_do_frame().
    void begin_frame();

    // rcheevos read_memory callback entry point.
    uint32_t read_memory(uint32_t ra_addr, uint8_t* buffer, uint32_t num_bytes);

    uint32_t last_frame_bus_reads() const { return frame_bus_reads_; }

private:
    struct CacheLine {
        uint32_t fpga_tag{0};
        uint16_t gen{0};
        uint8_t  valid{0};
        uint8_t  reserved{0};
        uint8_t  data[LINE_SIZE]{};
    };

    RaCoreMemoryProfile          profile_{};
    RaBusReadFn                  bus_read_{};
    RaYieldFn                    yield_fn_{};
    std::unique_ptr<CacheLine[]> lines_{};
    uint16_t                     gen_{1};
    uint32_t                     frame_bus_reads_{0};
    bool                         configured_{false};

    const RaMemRegion* find_region(uint32_t ra_addr) const;
    bool               is_addr_mapped(uint32_t ra_addr, int depth = 0) const;
    bool               read_byte_mapped(uint32_t ra_addr, uint8_t& out_byte, int depth = 0);
    const uint8_t*     fetch_line(uint32_t fpga_line_addr);
    void               prefetch_region(const RaMemRegion& r);
};

} // namespace gamebub::net
