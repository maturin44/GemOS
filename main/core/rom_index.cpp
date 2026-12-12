#include "core/rom_index.hpp"
#include "core/raii.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <dirent.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace gamebub::core {

static constexpr const char* TAG = "rom_index";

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

static int natcasecmp_ascii(const char* a, const char* b) {
    while (*a && *b) {
        const bool da = std::isdigit(static_cast<unsigned char>(*a)) != 0;
        const bool db = std::isdigit(static_cast<unsigned char>(*b)) != 0;
        if (da && db) {
            // Skip leading zeros while tracking count for tie-breaking
            const char* za = a;
            const char* zb = b;
            while (*a == '0') ++a;
            while (*b == '0') ++b;
            const char* sa = a;
            const char* sb = b;
            while (std::isdigit(static_cast<unsigned char>(*a))) ++a;
            while (std::isdigit(static_cast<unsigned char>(*b))) ++b;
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
    return static_cast<unsigned char>(*a) - static_cast<unsigned char>(*b);
}

static bool entry_less(const RomEntry& a, const RomEntry& b) {
    bool a_dir = (a.flags & 0x01) != 0;
    bool b_dir = (b.flags & 0x01) != 0;
    if (a_dir != b_dir) return a_dir > b_dir;
    return natcasecmp_ascii(a.display_name, b.display_name) < 0;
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
static BinMegaDriveMode g_bin_md_mode = BinMegaDriveMode::Disabled;
static constexpr uint32_t GBIDX_VERSION = 3;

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
    const char* dot = std::strrchr(filename, '.');
    if (dot && dot[1] != '\0') {
        std::string ext(dot);
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (g_extra_exts.find(ext) != g_extra_exts.end()) return SystemType::External;
    }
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


static constexpr const char* HIDDEN_FILE_PATH = "/sdcard/.gbhidden";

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
    return now_hidden;
}

uint32_t RomIndex::compute_dir_fingerprint(const std::string& dir_path) const {
    ScopedDir d(opendir(dir_path.c_str()));
    if (!d) return 0;
    uint32_t hash = 2166136261u;
    while (dirent* ent = readdir(d.get())) {
        if (ent->d_name[0] == '.') continue;
        for (const char* p = ent->d_name; *p; ++p) {
            hash ^= static_cast<uint8_t>(*p);
            hash *= 16777619u;
        }
    }
    hash ^= show_hidden_ ? 0x5Au : 0xA5u;
    hash *= 16777619u;
    // Order-independent hash over extra extensions, .bin mode & hidden paths in this directory
    uint32_t ext_mix = 0;
    for (const auto& e : g_extra_exts) ext_mix ^= fnv1a_str(e.c_str());
    hash ^= ext_mix + static_cast<uint32_t>(g_extra_exts.size()) * 0x9E3779B9u;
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

esp_err_t RomIndex::open_directory(const std::string& dir_path,
                                   bool force_rebuild,
                                   const std::function<void()>& before_rebuild) {
    load_hidden_list();
    dir_path_      = dir_path;
    index_path_    = dir_path + "/.gbidx";
    total_entries_ = 0;

    uint32_t fp = compute_dir_fingerprint(dir_path_);
    if (!force_rebuild) {
        if (ScopedFile f(std::fopen(index_path_.c_str(), "rb")); f) {
            GbidxHeader hdr{};
            if (std::fread(&hdr, sizeof(hdr), 1, f.get()) == 1 &&
                std::memcmp(hdr.magic, "GBIX", 4) == 0 &&
                hdr.version == GBIDX_VERSION && hdr.dir_fingerprint == fp) {
                std::fseek(f.get(), 0, SEEK_END);
                long file_sz = std::ftell(f.get());
                uint64_t expected_sz = sizeof(GbidxHeader) +
                                       static_cast<uint64_t>(hdr.entry_count) * sizeof(RomEntry);
                if (file_sz >= 0 && static_cast<uint64_t>(file_sz) >= expected_sz) {
                    total_entries_ = hdr.entry_count;
                    ESP_LOGD(TAG, "Loaded cached .gbidx (%lu entries)", static_cast<unsigned long>(total_entries_));
                    return ESP_OK;
                }
                ESP_LOGW(TAG, "Cached .gbidx truncated (%ld < %llu), rebuilding",
                         file_sz, static_cast<unsigned long long>(expected_sz));
            }
        }
    }
    if (before_rebuild) {
        before_rebuild();
    }
    return rebuild_index(fp);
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
        if (std::fread(&cursors[i].head, sizeof(RomEntry), 1, cursors[i].f.get()) == 1) {
            cursors[i].valid = true;
        }
    }

    ScopedFile out(std::fopen(out_path.c_str(), "wb"));
    if (!out) return false;
    if (header && std::fwrite(header, sizeof(*header), 1, out.get()) != 1) return false;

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
            vTaskDelay(1);
        }
    }
    return true;
}

esp_err_t RomIndex::rebuild_index(uint32_t fingerprint) {
    ScopedDir d(opendir(dir_path_.c_str()));
    if (!d) return ESP_ERR_NOT_FOUND;

    constexpr size_t MAX_RUN_CAP   = 64; // 16 KiB max contiguous (adaptive fallback to 8/4 KiB)
    constexpr size_t MAX_MERGE_WAY = 6;  // Keep simultaneous FatFs+stdio buffers modest

    size_t run_cap = 0;
    std::unique_ptr<RomEntry[]> chunk;
    for (size_t try_cap : {MAX_RUN_CAP, size_t{32}, size_t{16}}) {
        chunk.reset(new (std::nothrow) RomEntry[try_cap]);
        if (chunk) {
            run_cap = try_cap;
            break;
        }
    }
    if (!chunk || run_cap == 0) {
        ESP_LOGW(TAG, "OOM allocating ROM index buffer");
        return ESP_ERR_NO_MEM;
    }

    size_t chunk_count = 0;
    uint16_t order[MAX_RUN_CAP];
    std::vector<std::string> run_files;
    uint32_t next_run_id = 0;
    uint32_t total = 0;

    auto cleanup_runs = [&]() {
        for (const auto& p : run_files) std::remove(p.c_str());
        run_files.clear();
    };

    auto write_sorted_chunk = [&](FILE* fp) -> bool {
        for (size_t i = 0; i < chunk_count; ++i) order[i] = static_cast<uint16_t>(i);
        // Sort 2-byte indices instead of swapping 256-byte RomEntry structs (faster & tiny stack)
        std::sort(order, order + chunk_count, [&](uint16_t a, uint16_t b) {
            return entry_less(chunk[a], chunk[b]);
        });
        for (size_t i = 0; i < chunk_count; ++i) {
            if (std::fwrite(&chunk[order[i]], sizeof(RomEntry), 1, fp) != 1) return false;
        }
        return true;
    };

    auto flush_run = [&]() -> bool {
        if (chunk_count == 0) return true;
        std::string rpath = dir_path_ + "/.gbidx_r" + std::to_string(next_run_id++);
        ScopedFile rf(std::fopen(rpath.c_str(), "wb"));
        if (!rf) return false;
        bool ok = write_sorted_chunk(rf.get());
        rf = ScopedFile();
        if (!ok) {
            std::remove(rpath.c_str());
            return false;
        }
        run_files.push_back(std::move(rpath));
        chunk_count = 0;
        return true;
    };

    const bool has_hidden = !hidden_paths_.empty();
    uint32_t scanned = 0;
    while (dirent* ent = readdir(d.get())) {
        if ((++scanned & 63u) == 0u) {
            vTaskDelay(1);
        }
        if (ent->d_name[0] == '.') continue;
        bool is_dir = (ent->d_type == DT_DIR);
        bool item_hidden = false;
        const bool need_bin_hdr = (!is_dir && g_bin_md_mode == BinMegaDriveMode::HeaderDetect &&
                                   ends_with_ci(ent->d_name, ".bin"));
        std::string full_item;
        if (has_hidden || need_bin_hdr) {
            full_item = dir_path_ + "/" + ent->d_name;
        }
        if (has_hidden) {
            item_hidden = is_hidden(full_item);
            if (item_hidden && !show_hidden_) continue;
        }
        SystemType sys = is_dir ? SystemType::Folder
                                : detect_system(ent->d_name, need_bin_hdr ? &full_item : nullptr);
        if (!is_dir && sys == SystemType::Unknown) continue;

        RomEntry& rec = chunk[chunk_count++];
        std::memset(&rec, 0, sizeof(rec));
        const size_t fn_len = strnlen(ent->d_name, sizeof(rec.filename) - 1);
        std::memcpy(rec.filename, ent->d_name, fn_len);
        rec.filename[fn_len] = '\0';
        if (is_dir) {
            const size_t dn_len = std::min(fn_len, sizeof(rec.display_name) - 1);
            std::memcpy(rec.display_name, ent->d_name, dn_len);
            rec.display_name[dn_len] = '\0';
            rec.flags = 0x01;
        } else {
            make_display_name(ent->d_name, rec.display_name, sizeof(rec.display_name));
            rec.flags = 0x00;
        }
        rec.system = static_cast<uint8_t>(sys);
        if (item_hidden) rec.flags |= 0x02;
        ++total;

        if (chunk_count >= run_cap && !flush_run()) {
            cleanup_runs();
            return ESP_FAIL;
        }
    }
    d = ScopedDir();

    const std::string tmp_index = index_path_ + ".tmp";
    const GbidxHeader hdr{ {'G','B','I','X'}, GBIDX_VERSION, total, fingerprint };

    if (run_files.empty()) {
        ScopedFile out(std::fopen(tmp_index.c_str(), "wb"));
        if (!out) return ESP_FAIL;
        bool ok = (std::fwrite(&hdr, sizeof(hdr), 1, out.get()) == 1) &&
                  (chunk_count == 0 || write_sorted_chunk(out.get()));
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
        return ESP_OK;
    }

    if (chunk_count > 0 && !flush_run()) {
        cleanup_runs();
        return ESP_FAIL;
    }
    // Release chunk buffer before opening multi-way merge files to minimize peak internal SRAM
    chunk.reset();

    // Multi-pass bounded merge so open files never exceed MAX_MERGE_WAY + 1
    while (run_files.size() > MAX_MERGE_WAY) {
        std::vector<std::string> next_level;
        for (size_t i = 0; i < run_files.size(); i += MAX_MERGE_WAY) {
            size_t end = std::min(run_files.size(), i + MAX_MERGE_WAY);
            if (end - i == 1) {
                next_level.push_back(run_files[i]);
                continue;
            }
            std::vector<std::string> batch(run_files.begin() + static_cast<ptrdiff_t>(i),
                                           run_files.begin() + static_cast<ptrdiff_t>(end));
            std::string merged = dir_path_ + "/.gbidx_r" + std::to_string(next_run_id++);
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

    bool ok = merge_runs_into_file(run_files, tmp_index, &hdr);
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
    return ESP_OK;
}

esp_err_t RomIndex::read_window(uint32_t start_idx, uint32_t count, std::vector<RomEntry>& out_entries) const {
    out_entries.clear();
    if (start_idx >= total_entries_ || count == 0) return ESP_OK;

    uint32_t to_read = std::min(count, total_entries_ - start_idx);
    ScopedFile f(std::fopen(index_path_.c_str(), "rb"));
    if (!f) return ESP_ERR_NOT_FOUND;

    long offset = static_cast<long>(sizeof(GbidxHeader) + static_cast<size_t>(start_idx) * sizeof(RomEntry));
    if (std::fseek(f.get(), offset, SEEK_SET) != 0) return ESP_FAIL;

    out_entries.resize(to_read);
    size_t got = std::fread(out_entries.data(), sizeof(RomEntry), to_read, f.get());
    out_entries.resize(got);
    return ESP_OK;
}

uint32_t RomIndex::find_next_letter(uint32_t current_idx, bool forward) const {
    if (total_entries_ == 0 || current_idx >= total_entries_) return 0;

    ScopedFile f(std::fopen(index_path_.c_str(), "rb"));
    if (!f) return current_idx;

    auto read_chunk = [&](uint32_t idx, uint32_t count, std::vector<RomEntry>& buf) -> size_t {
        buf.resize(count);
        long offset = static_cast<long>(sizeof(GbidxHeader) + static_cast<size_t>(idx) * sizeof(RomEntry));
        if (std::fseek(f.get(), offset, SEEK_SET) != 0) return 0;
        return std::fread(buf.data(), sizeof(RomEntry), count, f.get());
    };

    std::vector<RomEntry> page;
    if (read_chunk(current_idx, 1, page) != 1) return current_idx;

    const char start_ch = static_cast<char>(std::toupper(static_cast<unsigned char>(page[0].display_name[0])));
    constexpr uint32_t CHUNK = 32;

    if (forward) {
        for (uint32_t i = current_idx + 1; i < total_entries_; i += CHUNK) {
            uint32_t want = std::min(CHUNK, total_entries_ - i);
            size_t got = read_chunk(i, want, page);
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
            uint32_t begin = (i > CHUNK) ? (i - CHUNK) : 0;
            size_t got = read_chunk(begin, i - begin, page);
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
