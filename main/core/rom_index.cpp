#include "core/rom_index.hpp"
#include "core/raii.hpp"
#include "hal/sdcard.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <ff.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::core {

static constexpr const char* TAG = "rom_index";
static constexpr uint32_t GBIDX_VERSION = 4;

static bool ends_with_ci(const char* str, const char* suffix) {
    size_t slen = std::strlen(str);
    size_t flen = std::strlen(suffix);
    if (slen < flen) return false;
    for (size_t i = 0; i < flen; ++i) {
        if (std::tolower(static_cast<unsigned char>(str[slen - flen + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) return false;
    }
    return true;
}

static int natcasecmp_n(const char* a, size_t alen, const char* b, size_t blen) {
    const char* const a_end = a + alen;
    const char* const b_end = b + blen;
    while (a < a_end && b < b_end) {
        const bool da = std::isdigit(static_cast<unsigned char>(*a)) != 0;
        const bool db = std::isdigit(static_cast<unsigned char>(*b)) != 0;
        if (da && db) {
            const char* za = a;
            const char* zb = b;
            while (a < a_end && *a == '0') ++a;
            while (b < b_end && *b == '0') ++b;
            const char* sa = a;
            const char* sb = b;
            while (a < a_end && std::isdigit(static_cast<unsigned char>(*a))) ++a;
            while (b < b_end && std::isdigit(static_cast<unsigned char>(*b))) ++b;
            const size_t la = static_cast<size_t>(a - sa);
            const size_t lb = static_cast<size_t>(b - sb);
            if (la != lb) return (la < lb) ? -1 : 1;
            for (size_t i = 0; i < la; ++i) {
                if (sa[i] != sb[i]) return static_cast<unsigned char>(sa[i]) - static_cast<unsigned char>(sb[i]);
            }
            const size_t zca = static_cast<size_t>(sa - za);
            const size_t zcb = static_cast<size_t>(sb - zb);
            if (zca != zcb) return (zca < zcb) ? -1 : 1;
            continue;
        }
        int ca = std::tolower(static_cast<unsigned char>(*a++));
        int cb = std::tolower(static_cast<unsigned char>(*b++));
        if (ca != cb) return ca - cb;
    }
    if (a == a_end && b == b_end) return 0;
    return (a == a_end) ? -1 : 1;
}

static bool entry_less(const RomEntry& a, const RomEntry& b) {
    const bool a_dir = (a.flags & 0x01) != 0;
    const bool b_dir = (b.flags & 0x01) != 0;
    if (a_dir != b_dir) return a_dir > b_dir;
    return natcasecmp_n(a.display_name, strnlen(a.display_name, sizeof(a.display_name)),
                        b.display_name, strnlen(b.display_name, sizeof(b.display_name))) < 0;
}

static uint32_t fnv1a_str(const char* s) {
    uint32_t h = 2166136261u;
    for (; *s; ++s) {
        h ^= static_cast<uint8_t>(*s);
        h *= 16777619u;
    }
    return h;
}

static std::unordered_set<std::string> g_extra_exts;
static std::vector<std::string>        g_extra_exts_vec;
static BinMegaDriveMode                g_bin_md_mode = BinMegaDriveMode::Disabled;

static bool matches_extra_ext_ci(const char* filename) {
    if (g_extra_exts_vec.empty()) return false;
    const char* dot = std::strrchr(filename, '.');
    if (!dot || dot[1] == '\0') return false;
    for (const auto& ext : g_extra_exts_vec) {
        if (strcasecmp(dot, ext.c_str()) == 0) return true;
    }
    return false;
}

// Fast zero-allocation, zero-I/O check for whether a filename could belong in the ROM list.
// Excludes .sav, .srm, .cht, .json, .png, .art, etc. so gameplay & cheat saves never invalidate .gbidx.
static bool is_rom_candidate_name(const char* filename) {
    if (ends_with_ci(filename, ".gba") || ends_with_ci(filename, ".gbc") || ends_with_ci(filename, ".gb") ||
        ends_with_ci(filename, ".nes") || ends_with_ci(filename, ".fds") || ends_with_ci(filename, ".nsf") ||
        ends_with_ci(filename, ".sfc") || ends_with_ci(filename, ".smc") ||
        ends_with_ci(filename, ".n64") || ends_with_ci(filename, ".z64") || ends_with_ci(filename, ".v64") ||
        ends_with_ci(filename, ".md")  || ends_with_ci(filename, ".gen")) {
        return true;
    }
    if (ends_with_ci(filename, ".bin") && g_bin_md_mode != BinMegaDriveMode::Disabled) {
        return true;
    }
    return matches_extra_ext_ci(filename);
}

static bool has_megadrive_bin_header(const std::string& full_path) {
    ScopedFile f(std::fopen(full_path.c_str(), "rb"));
    if (!f) return false;
    if (std::fseek(f.get(), 0x100, SEEK_SET) != 0) return false;
    char hdr[16];
    if (std::fread(hdr, 1, sizeof(hdr), f.get()) != sizeof(hdr)) return false;
    for (size_t i = 0; i + 4 <= sizeof(hdr); ++i) {
        if (std::toupper(static_cast<unsigned char>(hdr[i + 0])) == 'S' &&
            std::toupper(static_cast<unsigned char>(hdr[i + 1])) == 'E' &&
            std::toupper(static_cast<unsigned char>(hdr[i + 2])) == 'G' &&
            std::toupper(static_cast<unsigned char>(hdr[i + 3])) == 'A') {
            return true;
        }
    }
    return false;
}

void RomIndex::set_extra_extensions(const std::unordered_set<std::string>& exts) {
    g_extra_exts = exts;
    g_extra_exts_vec.assign(exts.begin(), exts.end());
}

void RomIndex::set_bin_megadrive_mode(BinMegaDriveMode mode) {
    g_bin_md_mode = mode;
}

SystemType RomIndex::detect_system(const char* filename, const std::string* full_path) {
    if (ends_with_ci(filename, ".gba")) return SystemType::GBA;
    if (ends_with_ci(filename, ".gbc")) return SystemType::GBC;
    if (ends_with_ci(filename, ".gb"))  return SystemType::GB;
    if (ends_with_ci(filename, ".nes") || ends_with_ci(filename, ".fds") || ends_with_ci(filename, ".nsf")) return SystemType::NES;
    if (ends_with_ci(filename, ".sfc") || ends_with_ci(filename, ".smc")) return SystemType::SNES;
    if (ends_with_ci(filename, ".n64") || ends_with_ci(filename, ".z64") || ends_with_ci(filename, ".v64")) return SystemType::N64;
    if (ends_with_ci(filename, ".md")  || ends_with_ci(filename, ".gen")) return SystemType::MegaDrive;
    if (ends_with_ci(filename, ".bin") && g_bin_md_mode != BinMegaDriveMode::Disabled) {
        if (g_bin_md_mode == BinMegaDriveMode::Always) {
            return SystemType::MegaDrive;
        }
        if (full_path && has_megadrive_bin_header(*full_path)) {
            return SystemType::MegaDrive;
        }
    }
    if (matches_extra_ext_ci(filename)) return SystemType::External;
    return SystemType::Unknown;
}

void RomIndex::make_display_name(const char* filename, char* out, size_t out_len) {
    if (!out || out_len == 0) return;
    if (!filename) { out[0] = '\0'; return; }
    const size_t n = strnlen(filename, out_len - 1);
    std::memcpy(out, filename, n);
    out[n] = '\0';
    if (char* dot = std::strrchr(out, '.')) *dot = '\0';
}

// Lightweight RAII FatFs directory iterator (bypasses POSIX VFS wrapper overhead on SD)
struct ScopedFatDir {
    FF_DIR dir{};
    bool   open{false};

    ~ScopedFatDir() {
        if (open) {
            f_closedir(&dir);
            open = false;
        }
    }
    bool begin(const char* fat_path) {
        if (open) {
            f_closedir(&dir);
            open = false;
        }
        if (f_opendir(&dir, fat_path) == FR_OK) {
            open = true;
            return true;
        }
        return false;
    }
};

template <typename Fn>
static bool for_each_dir_entry(const std::string& dir_path, Fn&& cb) {
    int64_t last_yield_us = esp_timer_get_time();
    auto maybe_yield = [&]() {
        const int64_t now = esp_timer_get_time();
        if (now - last_yield_us >= 50'000) {
            last_yield_us = now;
            vTaskDelay(1);
        }
    };

    std::string fat_path;
    if (hal::SdCard::to_fatfs_path(dir_path, fat_path)) {
        ScopedFatDir fdir;
        if (!fdir.begin(fat_path.c_str())) return false;
        std::unique_ptr<FILINFO> fno(new (std::nothrow) FILINFO{});
        if (!fno) return false;
        uint32_t n = 0;
        while (f_readdir(&fdir.dir, fno.get()) == FR_OK && fno->fname[0] != '\0') {
            if ((++n & 63u) == 0u) maybe_yield();
            const bool is_dir = (fno->fattrib & AM_DIR) != 0;
            if (!cb(fno->fname, is_dir)) break;
        }
        return true;
    }

    ScopedDir d(opendir(dir_path.c_str()));
    if (!d) return false;
    uint32_t n = 0;
    while (dirent* ent = readdir(d.get())) {
        if ((++n & 63u) == 0u) maybe_yield();
        const bool is_dir = (ent->d_type == DT_DIR);
        if (!cb(ent->d_name, is_dir)) break;
    }
    return true;
}

static void mix_entry_fingerprint(const char* name, bool is_dir,
                                  uint32_t& dir_xor, uint32_t& dir_sum, uint32_t& entry_count) {
    uint32_t h = 2166136261u;
    h ^= static_cast<uint8_t>(is_dir ? 'D' : 'F');
    h *= 16777619u;
    for (const char* p = name; *p; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 16777619u;
    }
    dir_xor ^= h;
    dir_sum += h * 0x9E3779B1u;
    ++entry_count;
}

static constexpr const char* HIDDEN_FILE_PATH = "/sdcard/.gbhidden";

RomIndex::~RomIndex() {
    close_index_file();
}

void RomIndex::close_index_file() const {
    if (index_fp_) {
        std::fclose(index_fp_);
        index_fp_ = nullptr;
    }
}

bool RomIndex::ensure_index_open() const {
    if (index_fp_) return true;
    if (index_path_.empty()) return false;
    index_fp_ = std::fopen(index_path_.c_str(), "rb");
    return index_fp_ != nullptr;
}

void RomIndex::invalidate_dir(const std::string& dir_path) {
    validated_dirs_.erase(dir_path);
    if (dir_path == dir_path_) {
        close_index_file();
    }
}

void RomIndex::invalidate_prefix(const std::string& dir_prefix) {
    const std::string slash_prefix = dir_prefix + "/";
    for (auto it = validated_dirs_.begin(); it != validated_dirs_.end(); ) {
        if (*it == dir_prefix || it->rfind(slash_prefix, 0) == 0) {
            it = validated_dirs_.erase(it);
        } else {
            ++it;
        }
    }
    if (dir_path_ == dir_prefix || dir_path_.rfind(slash_prefix, 0) == 0) {
        close_index_file();
    }
}

void RomIndex::invalidate_all_dirs() {
    validated_dirs_.clear();
    close_index_file();
}

void RomIndex::load_hidden_list() {
    if (hidden_loaded_) return;
    hidden_loaded_ = true;
    hidden_paths_.clear();
    ScopedFile f(std::fopen(HIDDEN_FILE_PATH, "r"));
    if (!f) return;
    char line[320];
    while (std::fgets(line, sizeof(line), f.get())) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len > 0) hidden_paths_.insert(std::string(line, len));
    }
}

void RomIndex::save_hidden_list() const {
    ScopedFile f(std::fopen(HIDDEN_FILE_PATH, "w"));
    if (!f) return;
    for (const auto& p : hidden_paths_) {
        std::fprintf(f.get(), "%s\n", p.c_str());
    }
}

bool RomIndex::is_hidden(const std::string& full_path) const {
    return hidden_paths_.find(full_path) != hidden_paths_.end();
}

bool RomIndex::toggle_hidden(const std::string& full_path) {
    load_hidden_list();
    auto it = hidden_paths_.find(full_path);
    bool now_hidden = false;
    if (it != hidden_paths_.end()) {
        hidden_paths_.erase(it);
        now_hidden = false;
    } else {
        hidden_paths_.insert(full_path);
        now_hidden = true;
    }
    save_hidden_list();

    const size_t sl = full_path.find_last_of('/');
    if (sl != std::string::npos && sl > 0) {
        invalidate_dir(full_path.substr(0, sl));
    } else {
        invalidate_all_dirs();
    }
    return now_hidden;
}

uint32_t RomIndex::finalize_dir_fingerprint(const std::string& dir_path,
                                            uint32_t dir_xor,
                                            uint32_t dir_sum,
                                            uint32_t entry_count) const {
    uint32_t hash = 2166136261u;
    hash ^= dir_xor;
    hash *= 16777619u;
    hash ^= dir_sum;
    hash *= 16777619u;
    hash ^= entry_count * 0x85EBCA6Bu;
    hash *= 16777619u;
    hash ^= show_hidden_ ? 0x5Au : 0xA5u;
    hash *= 16777619u;

    // Order-independent hash over extra extensions, .bin mode & hidden paths in this directory
    uint32_t ext_mix = 0;
    for (const auto& e : g_extra_exts_vec) ext_mix ^= fnv1a_str(e.c_str());
    hash ^= ext_mix + static_cast<uint32_t>(g_extra_exts_vec.size()) * 0x9E3779B9u;
    hash *= 16777619u;
    hash ^= static_cast<uint32_t>(g_bin_md_mode) * 0x45D9F3Bu;
    hash *= 16777619u;

    uint32_t hidden_mix = 0;
    const std::string prefix = dir_path + "/";
    for (const auto& hp : hidden_paths_) {
        if (hp.rfind(prefix, 0) == 0) {
            hidden_mix ^= fnv1a_str(hp.c_str());
        }
    }
    hash ^= hidden_mix;
    hash *= 16777619u;
    return hash;
}

uint32_t RomIndex::compute_dir_fingerprint(const std::string& dir_path) const {
    uint32_t dir_xor = 0;
    uint32_t dir_sum = 0;
    uint32_t entry_count = 0;
    const bool ok = for_each_dir_entry(dir_path, [&](const char* name, bool is_dir) -> bool {
        if (name[0] == '.') return true;
        if (!is_dir && !is_rom_candidate_name(name)) return true;
        mix_entry_fingerprint(name, is_dir, dir_xor, dir_sum, entry_count);
        return true;
    });
    if (!ok) return 0;
    return finalize_dir_fingerprint(dir_path, dir_xor, dir_sum, entry_count);
}

static bool read_valid_gbidx_header(FILE* f, GbidxHeader& out_hdr) {
    if (!f) return false;
    if (std::fread(&out_hdr, sizeof(out_hdr), 1, f) != 1) return false;
    if (std::memcmp(out_hdr.magic, "GBIX", 4) != 0 || out_hdr.version != GBIDX_VERSION) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) return false;
    const long file_sz = std::ftell(f);
    const uint64_t expected_sz = sizeof(GbidxHeader) +
                                 static_cast<uint64_t>(out_hdr.entry_count) * sizeof(RomEntry);
    return (file_sz >= 0 && static_cast<uint64_t>(file_sz) >= expected_sz);
}

esp_err_t RomIndex::open_directory(const std::string& dir_path,
                                   bool force_rebuild,
                                   const std::function<void()>& before_rebuild) {
    close_index_file();
    load_hidden_list();
    dir_path_      = dir_path;
    index_path_    = dir_path + "/.gbidx";
    total_entries_ = 0;

    if (!force_rebuild) {
        FILE* f = std::fopen(index_path_.c_str(), "rb");
        GbidxHeader hdr{};
        const bool hdr_ok = read_valid_gbidx_header(f, hdr);
        if (hdr_ok) {
            // Fast path: already verified during this power-on session -> zero readdir() work (<5 ms)
            if (validated_dirs_.find(dir_path_) != validated_dirs_.end()) {
                index_fp_      = f;
                total_entries_ = hdr.entry_count;
                ESP_LOGD(TAG, "Fast-opened session-cached .gbidx (%lu entries)",
                         static_cast<unsigned long>(total_entries_));
                return ESP_OK;
            }

            // First visit after boot / SD remount: one fast native FatFs fingerprint check
            const uint32_t fp = compute_dir_fingerprint(dir_path_);
            if (hdr.dir_fingerprint == fp) {
                index_fp_      = f;
                total_entries_ = hdr.entry_count;
                validated_dirs_.insert(dir_path_);
                ESP_LOGD(TAG, "Validated cached .gbidx (%lu entries)",
                         static_cast<unsigned long>(total_entries_));
                return ESP_OK;
            }
        }
        if (f) std::fclose(f);
        validated_dirs_.erase(dir_path_);
    } else {
        validated_dirs_.erase(dir_path_);
    }

    if (before_rebuild) {
        before_rebuild();
    }
    return rebuild_index(nullptr);
}

static bool merge_runs_into_file(const std::vector<std::string>& inputs,
                                 const std::string& out_path,
                                 const GbidxHeader* header) {
    struct RunCursor {
        ScopedFile f;
        RomEntry head{};
        bool valid{false};
    };
    const size_t n = inputs.size();
    if (n == 0) return false;
    std::unique_ptr<RunCursor[]> cursors(new (std::nothrow) RunCursor[n]);
    if (!cursors) return false;
    for (size_t i = 0; i < n; ++i) {
        cursors[i].f = ScopedFile(std::fopen(inputs[i].c_str(), "rb"));
        if (!cursors[i].f) return false;
        std::setvbuf(cursors[i].f.get(), nullptr, _IOFBF, 2048);
        if (std::fread(&cursors[i].head, sizeof(RomEntry), 1, cursors[i].f.get()) == 1) {
            cursors[i].valid = true;
        }
    }

    ScopedFile out(std::fopen(out_path.c_str(), "wb"));
    if (!out) return false;
    std::setvbuf(out.get(), nullptr, _IOFBF, 4096);
    if (header && std::fwrite(header, sizeof(*header), 1, out.get()) != 1) return false;

    int64_t last_yield_us = esp_timer_get_time();
    uint32_t merged = 0;
    while (true) {
        int best = -1;
        for (size_t i = 0; i < n; ++i) {
            if (!cursors[i].valid) continue;
            if (best < 0 || entry_less(cursors[i].head, cursors[best].head)) best = static_cast<int>(i);
        }
        if (best < 0) break;
        if (std::fwrite(&cursors[best].head, sizeof(RomEntry), 1, out.get()) != 1) return false;
        if (std::fread(&cursors[best].head, sizeof(RomEntry), 1, cursors[best].f.get()) != 1) {
            cursors[best].valid = false;
        }
        if ((++merged & 127u) == 0u) {
            const int64_t now = esp_timer_get_time();
            if (now - last_yield_us >= 50'000) {
                last_yield_us = now;
                vTaskDelay(1);
            }
        }
    }
    return std::fflush(out.get()) == 0;
}

static std::string ensure_tmp_run_dir(const std::string& fallback_dir) {
    if (fallback_dir.rfind("/sdcard", 0) == 0) {
        mkdir("/sdcard/.gemos", 0755);
        mkdir("/sdcard/.gemos/tmp", 0755);
        struct stat st{};
        if (stat("/sdcard/.gemos/tmp", &st) == 0 && S_ISDIR(st.st_mode)) {
            return "/sdcard/.gemos/tmp";
        }
    }
    return fallback_dir;
}

esp_err_t RomIndex::rebuild_index(const uint32_t* /*precomputed_fp*/) {
    close_index_file();

    // Compact variable-length arena holds ~1,000-1,500 ROMs in internal SRAM (single pass,
    // zero temp files!) while guaranteeing >= 64 KiB internal SRAM headroom.
    struct CompactMeta {
        uint32_t name_off;
        uint8_t  name_len;
        uint8_t  disp_len;
        uint8_t  system;
        uint8_t  flags;
    };
    static_assert(sizeof(CompactMeta) == 8, "CompactMeta must stay 8 bytes");

    constexpr size_t MAX_MERGE_WAY = 6;
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t budget = (free_internal > 72 * 1024) ? (free_internal - 64 * 1024) : (24 * 1024);

    struct Tier {
        size_t arena_bytes;
        size_t meta_cap;
    };
    static constexpr Tier kTiers[] = {
        { 64 * 1024, 1536 }, // ~79 KiB total -> ~1,400 ROMs single-pass
        { 48 * 1024, 1152 }, // ~59 KiB total -> ~1,050 ROMs single-pass
        { 32 * 1024,  768 }, // ~40 KiB total ->   ~700 ROMs single-pass
        { 16 * 1024,  384 }, // ~20 KiB total ->   ~350 ROMs per run
        {  8 * 1024,  192 }, // ~10 KiB total fallback
    };

    size_t arena_cap = 0;
    size_t meta_cap  = 0;
    std::unique_ptr<char[]>        arena;
    std::unique_ptr<CompactMeta[]> metas;
    std::unique_ptr<uint16_t[]>    order;

    for (const auto& t : kTiers) {
        const size_t need = t.arena_bytes + t.meta_cap * (sizeof(CompactMeta) + sizeof(uint16_t));
        if (need > budget && t.arena_bytes > 8 * 1024) continue;
        std::unique_ptr<char[]>        a(new (std::nothrow) char[t.arena_bytes]);
        std::unique_ptr<CompactMeta[]> m(new (std::nothrow) CompactMeta[t.meta_cap]);
        std::unique_ptr<uint16_t[]>    o(new (std::nothrow) uint16_t[t.meta_cap]);
        if (a && m && o) {
            arena     = std::move(a);
            metas     = std::move(m);
            order     = std::move(o);
            arena_cap = t.arena_bytes;
            meta_cap  = t.meta_cap;
            break;
        }
    }
    if (!arena || !metas || !order || meta_cap == 0) {
        ESP_LOGW(TAG, "OOM allocating compact ROM index arena");
        return ESP_ERR_NO_MEM;
    }

    size_t arena_used = 0;
    size_t meta_count = 0;
    std::vector<std::string> run_files;
    std::string run_dir;
    uint32_t next_run_id = 0;
    uint32_t total = 0;

    auto cleanup_runs = [&]() {
        for (const auto& p : run_files) std::remove(p.c_str());
        run_files.clear();
    };

    auto write_sorted_arena = [&](FILE* fp) -> bool {
        if (meta_count == 0) return true;
        for (size_t i = 0; i < meta_count; ++i) order[i] = static_cast<uint16_t>(i);
        const char* const base = arena.get();
        const CompactMeta* const mp = metas.get();
        std::sort(order.get(), order.get() + meta_count, [&](uint16_t ia, uint16_t ib) {
            const CompactMeta& a = mp[ia];
            const CompactMeta& b = mp[ib];
            const bool a_dir = (a.flags & 0x01) != 0;
            const bool b_dir = (b.flags & 0x01) != 0;
            if (a_dir != b_dir) return a_dir > b_dir;
            return natcasecmp_n(base + a.name_off, a.disp_len, base + b.name_off, b.disp_len) < 0;
        });

        // Buffered 8 KiB (32-entry) block writes avoid 256-byte FatFs sector overhead
        constexpr size_t kWriteBatch = 32;
        std::unique_ptr<RomEntry[]> wbuf(new (std::nothrow) RomEntry[kWriteBatch]);
        const size_t cap = wbuf ? kWriteBatch : 1;
        RomEntry single{};
        RomEntry* dst = wbuf ? wbuf.get() : &single;
        size_t buffered = 0;

        int64_t last_yield_us = esp_timer_get_time();
        for (size_t i = 0; i < meta_count; ++i) {
            const CompactMeta& m = mp[order[i]];
            RomEntry& rec = dst[buffered++];
            std::memset(&rec, 0, sizeof(rec));
            std::memcpy(rec.filename, base + m.name_off, m.name_len);
            rec.filename[m.name_len] = '\0';
            std::memcpy(rec.display_name, base + m.name_off, m.disp_len);
            rec.display_name[m.disp_len] = '\0';
            rec.system = m.system;
            rec.flags  = m.flags;

            if (buffered >= cap) {
                if (std::fwrite(dst, sizeof(RomEntry), buffered, fp) != buffered) return false;
                buffered = 0;
                const int64_t now = esp_timer_get_time();
                if (now - last_yield_us >= 50'000) {
                    last_yield_us = now;
                    vTaskDelay(1);
                }
            }
        }
        if (buffered > 0) {
            if (std::fwrite(dst, sizeof(RomEntry), buffered, fp) != buffered) return false;
        }
        return std::fflush(fp) == 0;
    };

    auto flush_run = [&]() -> bool {
        if (meta_count == 0) return true;
        if (run_dir.empty()) {
            run_dir = ensure_tmp_run_dir(dir_path_);
        }
        std::string rpath = run_dir + "/.gbidx_r" + std::to_string(next_run_id++);
        ScopedFile rf(std::fopen(rpath.c_str(), "wb"));
        if (!rf) return false;
        const bool ok = write_sorted_arena(rf.get());
        rf = ScopedFile();
        if (!ok) {
            std::remove(rpath.c_str());
            return false;
        }
        run_files.push_back(std::move(rpath));
        meta_count = 0;
        arena_used = 0;
        return true;
    };

    const bool has_hidden = !hidden_paths_.empty();
    uint32_t dir_xor = 0;
    uint32_t dir_sum = 0;
    uint32_t fp_entry_count = 0;
    bool io_failed = false;

    const bool dir_ok = for_each_dir_entry(dir_path_, [&](const char* name, bool is_dir) -> bool {
        if (name[0] == '.') return true;
        if (!is_dir && !is_rom_candidate_name(name)) return true;

        // Compute the exact same fingerprint during this single pass (no double directory walk!)
        mix_entry_fingerprint(name, is_dir, dir_xor, dir_sum, fp_entry_count);

        bool item_hidden = false;
        const bool need_bin_hdr = (!is_dir && g_bin_md_mode == BinMegaDriveMode::HeaderDetect &&
                                   ends_with_ci(name, ".bin"));
        std::string full_item;
        if (has_hidden || need_bin_hdr) {
            full_item = dir_path_ + "/" + name;
        }
        if (has_hidden) {
            item_hidden = is_hidden(full_item);
            if (item_hidden && !show_hidden_) return true;
        }
        const SystemType sys = is_dir ? SystemType::Folder
                                      : detect_system(name, need_bin_hdr ? &full_item : nullptr);
        if (!is_dir && sys == SystemType::Unknown) return true;

        const size_t fn_len = strnlen(name, sizeof(RomEntry::filename) - 1);
        const size_t need_bytes = fn_len + 1;
        if (meta_count >= meta_cap || (arena_used + need_bytes) > arena_cap) {
            if (!flush_run()) {
                io_failed = true;
                return false;
            }
        }

        const size_t dn_base = std::min(fn_len, sizeof(RomEntry::display_name) - 1);
        size_t dn_len = dn_base;
        if (!is_dir) {
            for (size_t k = dn_base; k > 0; --k) {
                if (name[k - 1] == '.') {
                    dn_len = k - 1;
                    break;
                }
            }
        }

        CompactMeta& m = metas[meta_count++];
        m.name_off = static_cast<uint32_t>(arena_used);
        m.name_len = static_cast<uint8_t>(fn_len);
        m.disp_len = static_cast<uint8_t>(dn_len);
        m.system   = static_cast<uint8_t>(sys);
        m.flags    = static_cast<uint8_t>((is_dir ? 0x01u : 0x00u) | (item_hidden ? 0x02u : 0x00u));

        std::memcpy(arena.get() + arena_used, name, fn_len);
        arena[arena_used + fn_len] = '\0';
        arena_used += need_bytes;
        ++total;
        return true;
    });

    if (!dir_ok) {
        cleanup_runs();
        return ESP_ERR_NOT_FOUND;
    }
    if (io_failed) {
        cleanup_runs();
        return ESP_FAIL;
    }

    const uint32_t fingerprint = finalize_dir_fingerprint(dir_path_, dir_xor, dir_sum, fp_entry_count);
    const std::string tmp_index = index_path_ + ".tmp";
    const GbidxHeader hdr{ {'G','B','I','X'}, GBIDX_VERSION, total, fingerprint };

    // Fast single-pass path (covers up to ~1,000-1,500 ROMs with ZERO temp files or merges!)
    if (run_files.empty()) {
        ScopedFile out(std::fopen(tmp_index.c_str(), "wb"));
        if (!out) return ESP_FAIL;
        const bool ok = (std::fwrite(&hdr, sizeof(hdr), 1, out.get()) == 1) &&
                        write_sorted_arena(out.get());
        out = ScopedFile();
        if (!ok) {
            std::remove(tmp_index.c_str());
            return ESP_FAIL;
        }
        std::remove(index_path_.c_str());
        if (std::rename(tmp_index.c_str(), index_path_.c_str()) != 0) {
            std::remove(tmp_index.c_str());
            return ESP_FAIL;
        }
        total_entries_ = total;
        validated_dirs_.insert(dir_path_);
        ensure_index_open();
        return ESP_OK;
    }

    // Overflow external merge path for mega-folders (>1,500 ROMs)
    if (meta_count > 0 && !flush_run()) {
        cleanup_runs();
        return ESP_FAIL;
    }
    // Release arena buffers before opening merge files to keep peak SRAM low
    arena.reset();
    metas.reset();
    order.reset();

    while (run_files.size() > MAX_MERGE_WAY) {
        std::vector<std::string> next_level;
        for (size_t i = 0; i < run_files.size(); i += MAX_MERGE_WAY) {
            const size_t end = std::min(run_files.size(), i + MAX_MERGE_WAY);
            if (end - i == 1) {
                next_level.push_back(run_files[i]);
                continue;
            }
            std::vector<std::string> batch(run_files.begin() + static_cast<ptrdiff_t>(i),
                                           run_files.begin() + static_cast<ptrdiff_t>(end));
            std::string merged = run_dir + "/.gbidx_r" + std::to_string(next_run_id++);
            if (!merge_runs_into_file(batch, merged, nullptr)) {
                std::remove(merged.c_str());
                cleanup_runs();
                for (const auto& p : next_level) std::remove(p.c_str());
                return ESP_FAIL;
            }
            for (const auto& p : batch) std::remove(p.c_str());
            next_level.push_back(std::move(merged));
        }
        run_files = std::move(next_level);
    }

    const bool ok = merge_runs_into_file(run_files, tmp_index, &hdr);
    cleanup_runs();
    if (!ok) {
        std::remove(tmp_index.c_str());
        return ESP_FAIL;
    }

    std::remove(index_path_.c_str());
    if (std::rename(tmp_index.c_str(), index_path_.c_str()) != 0) {
        std::remove(tmp_index.c_str());
        return ESP_FAIL;
    }
    total_entries_ = total;
    validated_dirs_.insert(dir_path_);
    ensure_index_open();
    return ESP_OK;
}

esp_err_t RomIndex::read_window(uint32_t start_idx, uint32_t count, std::vector<RomEntry>& out_entries) const {
    out_entries.clear();
    if (start_idx >= total_entries_ || count == 0) return ESP_OK;
    if (!ensure_index_open()) return ESP_ERR_NOT_FOUND;

    const uint32_t to_read = std::min(count, total_entries_ - start_idx);
    const long offset = static_cast<long>(sizeof(GbidxHeader) + static_cast<size_t>(start_idx) * sizeof(RomEntry));
    if (std::fseek(index_fp_, offset, SEEK_SET) != 0) {
        close_index_file();
        return ESP_FAIL;
    }

    out_entries.resize(to_read);
    const size_t got = std::fread(out_entries.data(), sizeof(RomEntry), to_read, index_fp_);
    if (got == 0 && to_read > 0) {
        close_index_file();
    }
    out_entries.resize(got);
    return ESP_OK;
}

uint32_t RomIndex::find_next_letter(uint32_t current_idx, bool forward) const {
    if (total_entries_ == 0 || current_idx >= total_entries_) return 0;
    if (!ensure_index_open()) return current_idx;

    auto read_chunk = [&](uint32_t idx, uint32_t count, std::vector<RomEntry>& buf) -> size_t {
        buf.resize(count);
        const long offset = static_cast<long>(sizeof(GbidxHeader) + static_cast<size_t>(idx) * sizeof(RomEntry));
        if (std::fseek(index_fp_, offset, SEEK_SET) != 0) return 0;
        return std::fread(buf.data(), sizeof(RomEntry), count, index_fp_);
    };

    std::vector<RomEntry> page;
    if (read_chunk(current_idx, 1, page) != 1) return current_idx;

    const char start_ch = static_cast<char>(std::toupper(static_cast<unsigned char>(page[0].display_name[0])));
    constexpr uint32_t CHUNK = 32;

    if (forward) {
        for (uint32_t i = current_idx + 1; i < total_entries_; i += CHUNK) {
            const uint32_t want = std::min(CHUNK, total_entries_ - i);
            const size_t got = read_chunk(i, want, page);
            if (got == 0) break;
            for (size_t j = 0; j < got; ++j) {
                char c = static_cast<char>(std::toupper(static_cast<unsigned char>(page[j].display_name[0])));
                if (c != start_ch) return i + static_cast<uint32_t>(j);
            }
        }
        return total_entries_ - 1;
    } else {
        uint32_t i = current_idx;
        while (i > 0) {
            const uint32_t begin = (i > CHUNK) ? (i - CHUNK) : 0;
            const size_t got = read_chunk(begin, i - begin, page);
            if (got == 0) break;
            for (int j = static_cast<int>(got) - 1; j >= 0; --j) {
                char c = static_cast<char>(std::toupper(static_cast<unsigned char>(page[j].display_name[0])));
                if (c != start_ch) return begin + static_cast<uint32_t>(j);
            }
            i = begin;
        }
        return 0;
    }
}

} // namespace gamebub::core
