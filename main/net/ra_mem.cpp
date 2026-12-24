#include "net/ra_mem.hpp"

#include "rc_consoles.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gamebub::net {

namespace {

std::string to_lower_copy(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string sanitize_ua_token(const std::string& raw, const char* fallback) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '/' || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '(' || c == ')') {
            out.push_back('-');
        } else if (static_cast<unsigned char>(c) >= 0x21 && static_cast<unsigned char>(c) <= 0x7E) {
            out.push_back(c);
        }
    }
    if (out.empty()) return fallback ? std::string(fallback) : std::string("unknown");
    return out;
}

bool read_file_to_string(const std::string& path, std::string& out, size_t max_bytes = 32768) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    long sz = std::ftell(f);
    if (sz <= 0 || static_cast<size_t>(sz) > max_bytes) {
        std::fclose(f);
        return false;
    }
    std::rewind(f);
    out.resize(static_cast<size_t>(sz));
    size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    out.resize(got);
    return got > 0;
}

// Lightweight dependency-free JSON parser (mirrors core_registry.cpp so ra_mem stays host-testable).
class MiniJson {
public:
    explicit MiniJson(const char* src) : p_(src ? src : "") {}

    struct Value {
        enum class Kind { Null, Bool, Number, String, Array, Object };
        Kind kind{Kind::Null};
        bool bval{false};
        double nval{0.0};
        std::string sval;
        std::vector<Value> arr;
        std::vector<std::pair<std::string, Value>> obj;

        const Value* get(const char* key) const {
            if (kind != Kind::Object || !key) return nullptr;
            for (const auto& kv : obj) {
                if (kv.first == key) return &kv.second;
            }
            return nullptr;
        }
        bool as_u32(uint32_t& out) const {
            if (kind == Kind::Number) {
                if (nval < 0.0 || nval > 4294967295.0) return false;
                out = static_cast<uint32_t>(nval);
                return true;
            }
            if (kind == Kind::String && !sval.empty()) {
                char* end = nullptr;
                unsigned long v = std::strtoul(sval.c_str(), &end, 0);
                if (end && *end == '\0') {
                    out = static_cast<uint32_t>(v);
                    return true;
                }
            }
            return false;
        }
        std::string as_str(const char* def = "") const {
            return (kind == Kind::String) ? sval : std::string(def);
        }
        bool as_bool(bool def = false) const {
            return (kind == Kind::Bool) ? bval : def;
        }
    };

    bool parse(Value& out) {
        skip_ws();
        if (!parse_value(out)) return false;
        skip_ws();
        return *p_ == '\0';
    }

private:
    const char* p_{""};

    void skip_ws() {
        while (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n') ++p_;
    }

    bool parse_value(Value& out) {
        skip_ws();
        if (*p_ == '{') return parse_object(out);
        if (*p_ == '[') return parse_array(out);
        if (*p_ == '"') {
            out.kind = Value::Kind::String;
            return parse_string(out.sval);
        }
        if (std::strncmp(p_, "true", 4) == 0) {
            p_ += 4;
            out.kind = Value::Kind::Bool;
            out.bval = true;
            return true;
        }
        if (std::strncmp(p_, "false", 5) == 0) {
            p_ += 5;
            out.kind = Value::Kind::Bool;
            out.bval = false;
            return true;
        }
        if (std::strncmp(p_, "null", 4) == 0) {
            p_ += 4;
            out.kind = Value::Kind::Null;
            return true;
        }
        if (*p_ == '-' || (*p_ >= '0' && *p_ <= '9')) {
            char* end = nullptr;
            double v = std::strtod(p_, &end);
            if (!end || end == p_) return false;
            p_ = end;
            out.kind = Value::Kind::Number;
            out.nval = v;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        if (*p_ != '"') return false;
        ++p_;
        out.clear();
        while (*p_ && *p_ != '"') {
            if (*p_ == '\\') {
                ++p_;
                if (!*p_) return false;
                switch (*p_) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    default:   out.push_back(*p_); break;
                }
                ++p_;
            } else {
                out.push_back(*p_++);
            }
        }
        if (*p_ != '"') return false;
        ++p_;
        return true;
    }

    bool parse_array(Value& out) {
        if (*p_ != '[') return false;
        ++p_;
        out.kind = Value::Kind::Array;
        out.arr.clear();
        skip_ws();
        if (*p_ == ']') { ++p_; return true; }
        while (true) {
            Value elem;
            if (!parse_value(elem)) return false;
            out.arr.push_back(std::move(elem));
            skip_ws();
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == ']') { ++p_; return true; }
            return false;
        }
    }

    bool parse_object(Value& out) {
        if (*p_ != '{') return false;
        ++p_;
        out.kind = Value::Kind::Object;
        out.obj.clear();
        skip_ws();
        if (*p_ == '}') { ++p_; return true; }
        while (true) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (*p_ != ':') return false;
            ++p_;
            Value val;
            if (!parse_value(val)) return false;
            out.obj.emplace_back(std::move(key), std::move(val));
            skip_ws();
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == '}') { ++p_; return true; }
            return false;
        }
    }
};

uint32_t console_id_from_name(const std::string& name) {
    const std::string k = to_lower_copy(name);
    if (k == "megadrive" || k == "mega_drive" || k == "genesis" || k == "md") return RC_CONSOLE_MEGA_DRIVE;
    if (k == "n64" || k == "nintendo64" || k == "nintendo_64") return RC_CONSOLE_NINTENDO_64;
    if (k == "snes" || k == "super_nintendo" || k == "sfc") return RC_CONSOLE_SUPER_NINTENDO;
    if (k == "gb" || k == "gameboy" || k == "dmg") return RC_CONSOLE_GAMEBOY;
    if (k == "gba" || k == "gameboy_advance") return RC_CONSOLE_GAMEBOY_ADVANCE;
    if (k == "gbc" || k == "gameboy_color" || k == "cgb") return RC_CONSOLE_GAMEBOY_COLOR;
    if (k == "nes" || k == "famicom" || k == "fds") return RC_CONSOLE_NINTENDO;
    if (k == "pce" || k == "pc_engine" || k == "tg16") return RC_CONSOLE_PC_ENGINE;
    if (k == "segacd" || k == "sega_cd" || k == "megacd") return RC_CONSOLE_SEGA_CD;
    if (k == "32x" || k == "sega_32x") return RC_CONSOLE_SEGA_32X;
    if (k == "sms" || k == "master_system") return RC_CONSOLE_MASTER_SYSTEM;
    if (k == "psx" || k == "ps1" || k == "playstation") return RC_CONSOLE_PLAYSTATION;
    if (k == "lynx" || k == "atari_lynx") return RC_CONSOLE_ATARI_LYNX;
    if (k == "ngp" || k == "neogeo_pocket") return RC_CONSOLE_NEOGEO_POCKET;
    if (k == "gg" || k == "game_gear" || k == "gamegear") return RC_CONSOLE_GAME_GEAR;
    if (k == "atari2600" || k == "2600") return RC_CONSOLE_ATARI_2600;
    if (k == "atari7800" || k == "7800") return RC_CONSOLE_ATARI_7800;
    if (k == "colecovision" || k == "coleco") return RC_CONSOLE_COLECOVISION;
    if (k == "neogeo" || k == "neo_geo" || k == "mvs" || k == "aes") return RC_CONSOLE_NEO_GEO_CD;
    if (k == "arcade" || k == "fbneo" || k == "mame") return RC_CONSOLE_ARCADE;
    if (k == "saturn") return RC_CONSOLE_SATURN;
    if (k == "3do") return RC_CONSOLE_3DO;
    if (k == "jaguar") return RC_CONSOLE_ATARI_JAGUAR;
    if (k == "wonderswan" || k == "ws") return RC_CONSOLE_WONDERSWAN;
    if (k == "msx") return RC_CONSOLE_MSX;
    return 0;
}

bool parse_ra_object(const MiniJson::Value& root,
                     const std::string& default_core_name,
                     const std::string& default_core_version,
                     RaCoreMemoryProfile& out) {
    if (root.kind != MiniJson::Value::Kind::Object) return false;

    uint32_t cid = 0;
    if (const auto* v = root.get("console_id")) {
        if (!v->as_u32(cid) && v->kind == MiniJson::Value::Kind::String) {
            cid = console_id_from_name(v->sval);
        }
    } else if (const auto* v = root.get("console")) {
        cid = console_id_from_name(v->as_str());
    }
    if (cid == 0) return false;

    const auto* regs = root.get("regions");
    if (!regs || regs->kind != MiniJson::Value::Kind::Array || regs->arr.empty()) return false;

    RaCoreMemoryProfile prof{};
    prof.console_id   = cid;
    prof.core_name    = sanitize_ua_token(
        root.get("core_name") ? root.get("core_name")->as_str(default_core_name.c_str()) : default_core_name,
        "core");
    prof.core_version = sanitize_ua_token(
        root.get("core_version") ? root.get("core_version")->as_str(default_core_version.c_str()) : default_core_version,
        "1.0.0");
    if (const auto* v = root.get("probe_addr"))  v->as_u32(prof.probe_addr);
    if (const auto* v = root.get("probe_magic")) v->as_u32(prof.probe_magic);
    if (const auto* v = root.get("prefetch_small_ram")) prof.prefetch_full_small_ram = v->as_bool(false);

    for (const auto& item : regs->arr) {
        if (item.kind != MiniJson::Value::Kind::Object) continue;
        RaMemRegion r{};
        const auto* v_ra   = item.get("ra_addr");
        const auto* v_sz   = item.get("size");
        if (!v_ra || !v_sz || !v_ra->as_u32(r.ra_start) || !v_sz->as_u32(r.ra_size) || r.ra_size == 0) {
            continue;
        }
        if (const auto* v_mir = item.get("mirror_to")) {
            if (!v_mir->as_u32(r.fpga_addr)) continue;
            r.source = RaRegionSource::Mirror;
            if (const auto* v_mask = item.get("mirror_mask")) v_mask->as_u32(r.mirror_mask);
        } else {
            const auto* v_fpga = item.get("fpga_addr");
            if (!v_fpga || !v_fpga->as_u32(r.fpga_addr)) continue;
            r.source = RaRegionSource::FpgaBus;
        }
        if (const auto* v_sw = item.get("swap")) {
            const std::string sw = to_lower_copy(v_sw->as_str());
            if (sw == "xor1" || sw == "swap16")      r.swap = RaSwapMode::Xor1;
            else if (sw == "xor3" || sw == "swap32") r.swap = RaSwapMode::Xor3;
            else                                     r.swap = RaSwapMode::None;
        }
        prof.regions.push_back(r);
    }

    if (prof.regions.empty()) return false;
    out = std::move(prof);
    return true;
}

} // namespace

bool parse_ra_map_json(const std::string& json_text,
                       const std::string& default_core_name,
                       const std::string& default_core_version,
                       RaCoreMemoryProfile& out_profile) {
    MiniJson parser(json_text.c_str());
    MiniJson::Value root;
    if (!parser.parse(root)) return false;
    if (const auto* nested = root.get("retroachievements")) {
        return parse_ra_object(*nested, default_core_name, default_core_version, out_profile);
    }
    return parse_ra_object(root, default_core_name, default_core_version, out_profile);
}

bool resolve_ra_memory_profile(core::SystemType sys,
                               const std::string& ext_core_id,
                               const std::string& ext_core_dir,
                               const std::string& ext_core_version,
                               bool is_physical_cart,
                               RaCoreMemoryProfile& out_profile) {
    out_profile = {};
    const std::string ver = ext_core_version.empty() ? "1.0.0" : ext_core_version;

    // 1. Optional sidecar <core_dir>/ra_map.json (future-proof for any existing/future core)
    if (!ext_core_dir.empty()) {
        std::string txt;
        if (read_file_to_string(ext_core_dir + "/ra_map.json", txt)) {
            if (parse_ra_map_json(txt, ext_core_id, ver, out_profile)) return true;
        }
        // 2. Optional embedded "retroachievements" object inside <core_dir>/core.json
        if (read_file_to_string(ext_core_dir + "/core.json", txt)) {
            MiniJson p(txt.c_str());
            MiniJson::Value root;
            if (p.parse(root)) {
                if (const auto* ra_obj = root.get("retroachievements")) {
                    if (parse_ra_object(*ra_obj, ext_core_id, ver, out_profile)) return true;
                }
            }
        }
    }

    const std::string cid_low = to_lower_copy(ext_core_id);

    // 3. Built-in verified presets for Game Bub's core lineup
    if (sys == core::SystemType::GB || sys == core::SystemType::GBC) {
        const bool is_gbc = (sys == core::SystemType::GBC);
        out_profile.console_id   = is_gbc ? RC_CONSOLE_GAMEBOY_COLOR : RC_CONSOLE_GAMEBOY;
        out_profile.core_name    = is_gbc ? "gamebub-gbc" : "gamebub-gb";
        out_profile.core_version = "1.1.0";
        out_profile.probe_addr   = ra_tap::MAGIC_ADDR;
        out_profile.probe_magic  = ra_tap::MAGIC_GB;
        if (!is_physical_cart) {
            // Fixed ROM bank 0 ($0000-$3FFF) in FPGA SDRAM at 0x3000_0000
            out_profile.regions.push_back({0x000000u, 0x004000u, 0x3000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        }
        // VRAM ($8000-$9FFF, 8 KiB bank 0)
        out_profile.regions.push_back({0x008000u, 0x002000u, ra_tap::BASE + 0x0000'A000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        if (!is_physical_cart) {
            // Cartridge RAM bank 0 ($A000-$BFFF, 8 KiB) in external SRAM 0x4000_0000
            // (On direct physical carts, Cart RAM lives on the cartridge PCB, not FPGA SRAM)
            out_profile.regions.push_back({0x00A000u, 0x002000u, 0x4000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        }
        // System WRAM banks 0-1 ($C000-$DFFF, 8 KiB) via RA BRAM tap 0x6000_0000
        out_profile.regions.push_back({0x00C000u, 0x002000u, ra_tap::BASE + 0x0000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        // Echo RAM ($E000-$FDFF -> $C000-$DDFF)
        out_profile.regions.push_back({0x00E000u, 0x001E00u, 0x00C000u, 0x1FFFu, RaSwapMode::None, RaRegionSource::Mirror});
        // OAM ($FE00-$FE9F, 160 B)
        out_profile.regions.push_back({0x00FE00u, 0x0000A0u, ra_tap::BASE + 0x0000'E000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        // HRAM / Quick RAM ($FF80-$FFFE, 127 B)
        out_profile.regions.push_back({0x00FF80u, 0x00007Fu, ra_tap::BASE + 0x0000'8000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        if (is_gbc) {
            // CGB WRAM banks 2-7 ($10000-$15FFF, 24 KiB)
            out_profile.regions.push_back({0x010000u, 0x006000u, ra_tap::BASE + 0x0000'2000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
            if (!is_physical_cart) {
                // CGB Cartridge RAM banks 1-15 ($16000-$33FFF, 120 KiB)
                out_profile.regions.push_back({0x016000u, 0x01E000u, 0x4000'2000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
            }
        }
        return true;
    }

    if (sys == core::SystemType::GBA) {
        out_profile.console_id   = RC_CONSOLE_GAMEBOY_ADVANCE;
        out_profile.core_name    = "gamebub-gba";
        out_profile.core_version = "1.1.0";
        out_profile.probe_addr   = ra_tap::MAGIC_ADDR;
        out_profile.probe_magic  = ra_tap::MAGIC_GBA;
        // 32 KiB IWRAM (0x000000-0x007FFF -> GBA 0x0300_0000) via RA BRAM tap 0x6000_0000
        out_profile.regions.push_back({0x000000u, 0x008000u, ra_tap::BASE + 0x0000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        // 256 KiB EWRAM (0x008000-0x047FFF -> GBA 0x0200_0000) in external SRAM 0x4004_0000
        out_profile.regions.push_back({0x008000u, 0x040000u, 0x4004'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        if (!is_physical_cart) {
            // 64 KiB Game Pak Save RAM (0x048000-0x057FFF -> GBA 0x0E00_0000) in external SRAM 0x4000_0000
            out_profile.regions.push_back({0x048000u, 0x010000u, 0x4000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        }
        return true;
    }

    if (sys == core::SystemType::NES || cid_low == "jeremy.nes") {
        // Stock jeremy.NES already exposes 2 KiB CPU-RAM BRAM at 0x3038_0000 and Cart RAM at 0x303C_0000!
        out_profile.console_id   = RC_CONSOLE_NINTENDO;
        out_profile.core_name    = sanitize_ua_token(ext_core_id.empty() ? "jeremy.NES" : ext_core_id, "jeremy.NES");
        out_profile.core_version = sanitize_ua_token(ver, "1.0.0");
        out_profile.prefetch_full_small_ram = true;
        out_profile.regions.push_back({0x0000u, 0x0800u, 0x3038'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        out_profile.regions.push_back({0x0800u, 0x1800u, 0x0000u, 0x07FFu, RaSwapMode::None, RaRegionSource::Mirror});
        out_profile.regions.push_back({0x6000u, 0x2000u, 0x303C'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        return true;
    }

    if (sys == core::SystemType::SNES || cid_low == "jeremy.snes") {
        // Stock jeremy.SNES exposes uncached 128 KiB WRAM at 0x4004_0000 and up to 256 KiB BSRAM at 0x4000_0000!
        out_profile.console_id   = RC_CONSOLE_SUPER_NINTENDO;
        out_profile.core_name    = sanitize_ua_token(ext_core_id.empty() ? "jeremy.SNES" : ext_core_id, "jeremy.SNES");
        out_profile.core_version = sanitize_ua_token(ver, "1.0.0");
        out_profile.regions.push_back({0x000000u, 0x020000u, 0x4004'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        out_profile.regions.push_back({0x020000u, 0x040000u, 0x4000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        return true;
    }

    if (cid_low == "jeremy.psx" || cid_low.find(".psx") != std::string::npos) {
        // Stock jeremy.PSX exposes all 2 MiB Main RAM directly in SDRAM Chip 0 at 0x3000_0000!
        out_profile.console_id   = RC_CONSOLE_PLAYSTATION;
        out_profile.core_name    = sanitize_ua_token(ext_core_id, "jeremy.PSX");
        out_profile.core_version = sanitize_ua_token(ver, "1.0.0");
        out_profile.regions.push_back({0x000000u, 0x200000u, 0x3000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        return true;
    }

    if (sys == core::SystemType::N64 || cid_low == "elipsitz.n64" || cid_low.find(".n64") != std::string::npos) {
        // Stock elipsitz.N64 (MIRLO64) exposes 8 MiB RDRAM at 0x0380_0000 in big-endian N64 order;
        // rcheevos N64 convention expects host-LE 32-bit word swizzling (addr ^ 3).
        out_profile.console_id   = RC_CONSOLE_NINTENDO_64;
        out_profile.core_name    = sanitize_ua_token(ext_core_id.empty() ? "elipsitz.N64" : ext_core_id, "elipsitz.N64");
        out_profile.core_version = sanitize_ua_token(ver, "0.3.0");
        out_profile.regions.push_back({0x000000u, 0x800000u, 0x0380'0000u, 0, RaSwapMode::Xor3, RaRegionSource::FpgaBus});
        return true;
    }

    if (sys == core::SystemType::MegaDrive ||
        cid_low.find("megadrive") != std::string::npos ||
        cid_low.find("genesis") != std::string::npos) {
        // Gamebub-MegaDrive-Core with Port B BRAM tap (A14 un-inverted, RA-ordered words at 0x6000_0000)
        out_profile.console_id   = RC_CONSOLE_MEGA_DRIVE;
        out_profile.core_name    = sanitize_ua_token(ext_core_id.empty() ? "Maturin44.MegaDrive" : ext_core_id, "Maturin44.MegaDrive");
        out_profile.core_version = sanitize_ua_token(ver, "1.0.0");
        out_profile.probe_addr   = ra_tap::MAGIC_ADDR;
        out_profile.probe_magic  = ra_tap::MAGIC_MD;
        out_profile.regions.push_back({0x000000u, 0x010000u, ra_tap::BASE + 0x0000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        out_profile.regions.push_back({0x010000u, 0x010000u, 0x4000'0000u, 0, RaSwapMode::None, RaRegionSource::FpgaBus});
        return true;
    }

    return false;
}

bool probe_ra_memory_profile(const RaCoreMemoryProfile& profile,
                             const RaBusReadFn& bus_read,
                             std::string& out_reason) {
    out_reason.clear();
    if (!profile.valid()) {
        out_reason = "No RA memory map for this core";
        return false;
    }
    if (profile.probe_addr == 0) return true;
    if (!bus_read) {
        out_reason = "FPGA bus unavailable";
        return false;
    }
    uint8_t buf[4]{};
    if (!bus_read(profile.probe_addr, buf, 4)) {
        out_reason = "RA RAM probe read failed";
        return false;
    }
    uint32_t got = 0;
    std::memcpy(&got, buf, 4);
    if (got != profile.probe_magic) {
        out_reason = "Core bitstream needs RA update";
        return false;
    }
    return true;
}

void RaFrameReader::configure(const RaCoreMemoryProfile& profile,
                              RaBusReadFn bus_read,
                              RaYieldFn yield_fn) {
    profile_         = profile;
    bus_read_        = std::move(bus_read);
    yield_fn_        = std::move(yield_fn);
    frame_bus_reads_ = 0;
    gen_             = 1;

    if (!profile_.valid()) {
        lines_.reset();
        configured_ = false;
        return;
    }

    if (bus_read_) {
        if (!lines_) {
            lines_.reset(new (std::nothrow) CacheLine[NUM_LINES]);
        }
        if (lines_) {
            for (size_t i = 0; i < NUM_LINES; ++i) lines_[i] = {};
            configured_ = true;
        } else {
            configured_ = false;
        }
    } else {
        // Pre-launch mode: defer the 4 KiB line cache allocation until FPGA core boots
        // and attach_bus_reader() is called. read_memory() validates addresses against
        // profile_.regions so rc_client_validate_memory_addresses() succeeds pre-launch!
        lines_.reset();
        configured_ = true;
    }
}

bool RaFrameReader::attach_bus_reader(RaBusReadFn bus_read, RaYieldFn yield_fn) {
    if (!profile_.valid() || !bus_read) return false;
    bus_read_        = std::move(bus_read);
    yield_fn_        = std::move(yield_fn);
    frame_bus_reads_ = 0;
    gen_             = 1;
    if (!lines_) {
        lines_.reset(new (std::nothrow) CacheLine[NUM_LINES]);
    }
    if (!lines_) {
        configured_ = false;
        return false;
    }
    for (size_t i = 0; i < NUM_LINES; ++i) lines_[i] = {};
    configured_ = true;
    return true;
}

void RaFrameReader::reset() {
    configured_      = false;
    bus_read_        = {};
    yield_fn_        = {};
    profile_         = {};
    lines_.reset();
    frame_bus_reads_ = 0;
    gen_             = 1;
}

void RaFrameReader::begin_frame() {
    frame_bus_reads_ = 0;
    ++gen_;
    if (gen_ == 0) {
        gen_ = 1;
        if (lines_) {
            for (size_t i = 0; i < NUM_LINES; ++i) lines_[i].valid = 0;
        }
    }
    if (!configured_ || !bus_read_ || !lines_ || !profile_.prefetch_full_small_ram) return;

    // One-burst prefetch for tiny main RAM regions (e.g. NES 2 KiB CPU RAM -> 64 lines in ~0.5 ms)
    for (const auto& r : profile_.regions) {
        if (r.source == RaRegionSource::FpgaBus &&
            r.ra_size <= 4096u &&
            (r.fpga_addr & (LINE_SIZE - 1u)) == 0 &&
            (r.ra_size & (LINE_SIZE - 1u)) == 0) {
            prefetch_region(r);
            break;
        }
    }
}

void RaFrameReader::prefetch_region(const RaMemRegion& r) {
    if (!bus_read_ || !lines_ || r.ra_size > NUM_LINES * LINE_SIZE) return;
    // Read directly in 256-byte chunks into cache lines (zero heap allocation)
    uint8_t chunk[256];
    for (uint32_t off = 0; off < r.ra_size; off += sizeof(chunk)) {
        const uint32_t len = std::min<uint32_t>(sizeof(chunk), r.ra_size - off);
        if (!bus_read_(r.fpga_addr + off, chunk, len)) return;
        ++frame_bus_reads_;
        for (uint32_t sub = 0; sub < len; sub += LINE_SIZE) {
            const uint32_t line_addr = r.fpga_addr + off + sub;
            const size_t idx = (line_addr >> LINE_SHIFT) & (NUM_LINES - 1u);
            auto& line = lines_[idx];
            line.fpga_tag = line_addr;
            line.gen      = gen_;
            line.valid    = 1;
            std::memcpy(line.data, chunk + sub, LINE_SIZE);
        }
        if (yield_fn_) yield_fn_();
    }
}

const RaMemRegion* RaFrameReader::find_region(uint32_t ra_addr) const {
    for (const auto& r : profile_.regions) {
        if (ra_addr >= r.ra_start && (ra_addr - r.ra_start) < r.ra_size) {
            return &r;
        }
    }
    return nullptr;
}

bool RaFrameReader::is_addr_mapped(uint32_t ra_addr, int depth) const {
    if (depth > 2) return false;
    const RaMemRegion* r = find_region(ra_addr);
    if (!r) return false;
    if (r->source == RaRegionSource::Mirror) {
        const uint32_t rel = ra_addr - r->ra_start;
        const uint32_t target_off = (r->mirror_mask != 0) ? (rel & r->mirror_mask) : rel;
        return is_addr_mapped(r->fpga_addr + target_off, depth + 1);
    }
    return true;
}

const uint8_t* RaFrameReader::fetch_line(uint32_t fpga_line_addr) {
    if (!bus_read_ || !lines_) return nullptr;
    const size_t idx = (fpga_line_addr >> LINE_SHIFT) & (NUM_LINES - 1u);
    auto& line = lines_[idx];
    if (line.valid && line.gen == gen_ && line.fpga_tag == fpga_line_addr) {
        return line.data;
    }
    if (yield_fn_ && (frame_bus_reads_ & 3u) == 3u) {
        yield_fn_();
    }
    if (!bus_read_(fpga_line_addr, line.data, LINE_SIZE)) {
        line.valid = 0;
        return nullptr;
    }
    line.fpga_tag = fpga_line_addr;
    line.gen      = gen_;
    line.valid    = 1;
    ++frame_bus_reads_;
    return line.data;
}

bool RaFrameReader::read_byte_mapped(uint32_t ra_addr, uint8_t& out_byte, int depth) {
    if (depth > 2) return false;
    const RaMemRegion* r = find_region(ra_addr);
    if (!r) return false;

    const uint32_t rel = ra_addr - r->ra_start;
    if (r->source == RaRegionSource::Mirror) {
        const uint32_t target_off = (r->mirror_mask != 0) ? (rel & r->mirror_mask) : rel;
        return read_byte_mapped(r->fpga_addr + target_off, out_byte, depth + 1);
    }

    uint32_t fpga_byte = r->fpga_addr + rel;
    if (r->swap == RaSwapMode::Xor1)      fpga_byte ^= 1u;
    else if (r->swap == RaSwapMode::Xor3) fpga_byte ^= 3u;

    const uint32_t line_addr = fpga_byte & ~(static_cast<uint32_t>(LINE_SIZE) - 1u);
    const uint8_t* line = fetch_line(line_addr);
    if (!line) return false;
    out_byte = line[fpga_byte & (LINE_SIZE - 1u)];
    return true;
}

uint32_t RaFrameReader::read_memory(uint32_t ra_addr, uint8_t* buffer, uint32_t num_bytes) {
    if (!configured_ || !buffer || num_bytes == 0) return 0;

    // Pre-launch address validation path (FPGA core not booted yet):
    // Validate against profile_.regions without touching FPGA bus, zero-filling mapped addresses.
    if (!bus_read_) {
        if (!is_addr_mapped(ra_addr, 0)) return 0;
        std::memset(buffer, 0, num_bytes);
        return num_bytes;
    }

    // Fast path: contiguous aligned/unaligned span within a single non-swapped FpgaBus region
    const RaMemRegion* r = find_region(ra_addr);
    if (r && r->source == RaRegionSource::FpgaBus && r->swap == RaSwapMode::None &&
        num_bytes <= r->ra_size - (ra_addr - r->ra_start)) {
        uint32_t rem = num_bytes;
        uint32_t fpga_cur = r->fpga_addr + (ra_addr - r->ra_start);
        uint8_t* dst = buffer;
        while (rem > 0) {
            const uint32_t line_addr = fpga_cur & ~(static_cast<uint32_t>(LINE_SIZE) - 1u);
            const uint32_t in_line   = fpga_cur & (LINE_SIZE - 1u);
            const uint32_t take      = std::min<uint32_t>(rem, LINE_SIZE - in_line);
            const uint8_t* line = fetch_line(line_addr);
            if (!line) return static_cast<uint32_t>(dst - buffer);
            std::memcpy(dst, line + in_line, take);
            dst      += take;
            fpga_cur += take;
            rem      -= take;
        }
        return num_bytes;
    }

    // General path (handles Mirror, Xor1, Xor3, and cross-region reads)
    for (uint32_t i = 0; i < num_bytes; ++i) {
        uint8_t b = 0;
        if (!read_byte_mapped(ra_addr + i, b, 0)) {
            // Unmapped bytes zero-fill cleanly if partial; return 0 only if start is unmapped
            if (i == 0) return 0;
            std::memset(buffer + i, 0, num_bytes - i);
            return num_bytes;
        }
        buffer[i] = b;
    }
    return num_bytes;
}

} // namespace gamebub::net
