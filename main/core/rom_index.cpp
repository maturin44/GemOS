#include "core/rom_index.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <esp_log.h>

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

static int strcasecmp_ascii(const char* a, const char* b) {
    while (*a && *b) {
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
    return strcasecmp_ascii(a.display_name, b.display_name) < 0;
}

static std::unordered_set<std::string> g_extra_exts;

void RomIndex::set_extra_extensions(const std::unordered_set<std::string>& exts) {
    g_extra_exts = exts;
}

SystemType RomIndex::detect_system(const char* filename) {
    if (ends_with_ci(filename, ".gba")) return SystemType::GBA;
    if (ends_with_ci(filename, ".gbc")) return SystemType::GBC;
    if (ends_with_ci(filename, ".gb"))  return SystemType::GB;
    if (ends_with_ci(filename, ".nes") || ends_with_ci(filename, ".fds") || ends_with_ci(filename, ".nsf")) return SystemType::NES;
    if (ends_with_ci(filename, ".sfc") || ends_with_ci(filename, ".smc")) return SystemType::SNES;
    if (ends_with_ci(filename, ".n64") || ends_with_ci(filename, ".z64") || ends_with_ci(filename, ".v64")) return SystemType::N64;
    const char* dot = std::strrchr(filename, '.');
    if (dot && dot[1] != '\0') {
        std::string ext(dot);
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (g_extra_exts.find(ext) != g_extra_exts.end()) return SystemType::External;
    }
    return SystemType::Unknown;
}

void RomIndex::make_display_name(const char* filename, char* out, size_t out_len) {
    std::strncpy(out, filename, out_len - 1);
    out[out_len - 1] = '\0';
    if (char* dot = std::strrchr(out, '.')) *dot = '\0';
}


static constexpr const char* HIDDEN_FILE_PATH = "/sdcard/.gbhidden";

void RomIndex::load_hidden_list() {
    if (hidden_loaded_) return;
    hidden_loaded_ = true;
    hidden_paths_.clear();
    FILE* f = std::fopen(HIDDEN_FILE_PATH, "r");
    if (!f) return;
    char line[320];
    while (std::fgets(line, sizeof(line), f)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len > 0) hidden_paths_.insert(std::string(line, len));
    }
    std::fclose(f);
}

void RomIndex::save_hidden_list() const {
    FILE* f = std::fopen(HIDDEN_FILE_PATH, "w");
    if (!f) return;
    for (const auto& p : hidden_paths_) {
        std::fprintf(f, "%s\n", p.c_str());
    }
    std::fclose(f);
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
    DIR* d = opendir(dir_path.c_str());
    if (!d) return 0;
    uint32_t hash = 2166136261u;
    while (dirent* ent = readdir(d)) {
        if (ent->d_name[0] == '.') continue;
        for (const char* p = ent->d_name; *p; ++p) {
            hash ^= static_cast<uint8_t>(*p);
            hash *= 16777619u;
        }
    }
    closedir(d);
    hash ^= show_hidden_ ? 0x5Au : 0xA5u;
    hash *= 16777619u;
    hash ^= static_cast<uint32_t>(g_extra_exts.size()) + 0x9E3779B9u;
    hash *= 16777619u;
    for (const auto& hp : hidden_paths_) {
        if (hp.rfind(dir_path + "/", 0) == 0) {
            for (char c : hp) {
                hash ^= static_cast<uint8_t>(c);
                hash *= 16777619u;
            }
        }
    }
    return hash;
}

esp_err_t RomIndex::open_directory(const std::string& dir_path, bool force_rebuild) {
    load_hidden_list();
    dir_path_      = dir_path;
    index_path_    = dir_path + "/.gbidx";
    total_entries_ = 0;

    uint32_t fp = compute_dir_fingerprint(dir_path_);
    if (!force_rebuild) {
        if (FILE* f = std::fopen(index_path_.c_str(), "rb")) {
            GbidxHeader hdr{};
            if (std::fread(&hdr, sizeof(hdr), 1, f) == 1 &&
                std::memcmp(hdr.magic, "GBIX", 4) == 0 &&
                hdr.version == 1 && hdr.dir_fingerprint == fp) {
                total_entries_ = hdr.entry_count;
                std::fclose(f);
                ESP_LOGI(TAG, "Loaded cached .gbidx (%lu entries)", static_cast<unsigned long>(total_entries_));
                return ESP_OK;
            }
            std::fclose(f);
        }
    }
    return rebuild_index(fp);
}

esp_err_t RomIndex::rebuild_index(uint32_t fingerprint) {
    DIR* d = opendir(dir_path_.c_str());
    if (!d) return ESP_ERR_NOT_FOUND;

    constexpr size_t RUN_CAP = 128;
    std::vector<RomEntry> chunk;
    chunk.reserve(RUN_CAP);
    std::vector<std::string> run_files;
    uint32_t total = 0;

    auto flush_run = [&]() -> bool {
        if (chunk.empty()) return true;
        std::sort(chunk.begin(), chunk.end(), entry_less);
        std::string rpath = dir_path_ + "/.gbidx_r" + std::to_string(run_files.size());
        FILE* rf = std::fopen(rpath.c_str(), "wb");
        if (!rf) return false;
        std::fwrite(chunk.data(), sizeof(RomEntry), chunk.size(), rf);
        std::fclose(rf);
        run_files.push_back(rpath);
        chunk.clear();
        return true;
    };

    while (dirent* ent = readdir(d)) {
        if (ent->d_name[0] == '.') continue;
        std::string full_item = dir_path_ + "/" + ent->d_name;
        bool item_hidden = is_hidden(full_item);
        if (item_hidden && !show_hidden_) continue;
        bool is_dir = (ent->d_type == DT_DIR);
        SystemType sys = is_dir ? SystemType::Folder : detect_system(ent->d_name);
        if (!is_dir && sys == SystemType::Unknown) continue;

        RomEntry rec{};
        std::strncpy(rec.filename, ent->d_name, sizeof(rec.filename) - 1);
        if (is_dir) {
            std::strncpy(rec.display_name, ent->d_name, sizeof(rec.display_name) - 1);
            rec.flags = 0x01;
        } else {
            make_display_name(ent->d_name, rec.display_name, sizeof(rec.display_name));
            rec.flags = 0x00;
        }
        rec.system = static_cast<uint8_t>(sys);
        if (item_hidden) rec.flags |= 0x02;
        chunk.push_back(rec);
        ++total;

        if (chunk.size() >= RUN_CAP && !flush_run()) {
            closedir(d);
            return ESP_FAIL;
        }
    }
    closedir(d);

    FILE* out = std::fopen(index_path_.c_str(), "wb");
    if (!out) return ESP_FAIL;

    GbidxHeader hdr{ {'G','B','I','X'}, 1, total, fingerprint };
    std::fwrite(&hdr, sizeof(hdr), 1, out);

    if (run_files.empty()) {
        std::sort(chunk.begin(), chunk.end(), entry_less);
        if (!chunk.empty()) std::fwrite(chunk.data(), sizeof(RomEntry), chunk.size(), out);
        std::fclose(out);
        total_entries_ = total;
        return ESP_OK;
    }

    if (!chunk.empty()) flush_run();
    chunk.shrink_to_fit();

    struct RunCursor { FILE* f{nullptr}; RomEntry head{}; bool valid{false}; };
    std::vector<RunCursor> cursors(run_files.size());
    for (size_t i = 0; i < run_files.size(); ++i) {
        cursors[i].f = std::fopen(run_files[i].c_str(), "rb");
        if (cursors[i].f && std::fread(&cursors[i].head, sizeof(RomEntry), 1, cursors[i].f) == 1) {
            cursors[i].valid = true;
        }
    }

    while (true) {
        int best = -1;
        for (size_t i = 0; i < cursors.size(); ++i) {
            if (!cursors[i].valid) continue;
            if (best < 0 || entry_less(cursors[i].head, cursors[best].head)) best = static_cast<int>(i);
        }
        if (best < 0) break;
        std::fwrite(&cursors[best].head, sizeof(RomEntry), 1, out);
        if (std::fread(&cursors[best].head, sizeof(RomEntry), 1, cursors[best].f) != 1) {
            cursors[best].valid = false;
        }
    }

    for (size_t i = 0; i < cursors.size(); ++i) {
        if (cursors[i].f) std::fclose(cursors[i].f);
        std::remove(run_files[i].c_str());
    }
    std::fclose(out);
    total_entries_ = total;
    return ESP_OK;
}

esp_err_t RomIndex::read_window(uint32_t start_idx, uint32_t count, std::vector<RomEntry>& out_entries) const {
    out_entries.clear();
    if (start_idx >= total_entries_ || count == 0) return ESP_OK;

    uint32_t to_read = std::min(count, total_entries_ - start_idx);
    FILE* f = std::fopen(index_path_.c_str(), "rb");
    if (!f) return ESP_ERR_NOT_FOUND;

    long offset = static_cast<long>(sizeof(GbidxHeader) + static_cast<size_t>(start_idx) * sizeof(RomEntry));
    std::fseek(f, offset, SEEK_SET);

    out_entries.resize(to_read);
    size_t got = std::fread(out_entries.data(), sizeof(RomEntry), to_read, f);
    std::fclose(f);
    out_entries.resize(got);
    return ESP_OK;
}

uint32_t RomIndex::find_next_letter(uint32_t current_idx, bool forward) const {
    if (total_entries_ == 0) return 0;
    std::vector<RomEntry> cur;
    if (read_window(current_idx, 1, cur) != ESP_OK || cur.empty()) return current_idx;

    char start_ch = static_cast<char>(std::toupper(static_cast<unsigned char>(cur[0].display_name[0])));
    constexpr uint32_t CHUNK = 32;
    std::vector<RomEntry> page;

    if (forward) {
        for (uint32_t i = current_idx + 1; i < total_entries_; i += CHUNK) {
            read_window(i, CHUNK, page);
            for (uint32_t j = 0; j < page.size(); ++j) {
                char c = static_cast<char>(std::toupper(static_cast<unsigned char>(page[j].display_name[0])));
                if (c != start_ch) return i + j;
            }
        }
        return total_entries_ - 1;
    } else {
        uint32_t i = current_idx;
        while (i > 0) {
            uint32_t begin = (i > CHUNK) ? (i - CHUNK) : 0;
            read_window(begin, i - begin, page);
            for (int j = static_cast<int>(page.size()) - 1; j >= 0; --j) {
                char c = static_cast<char>(std::toupper(static_cast<unsigned char>(page[j].display_name[0])));
                if (c != start_ch) return begin + static_cast<uint32_t>(j);
            }
            i = begin;
        }
        return 0;
    }
}

} // namespace gamebub::core
