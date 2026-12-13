#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>
#include <esp_err.h>

namespace gamebub::core {

enum class SystemType : uint8_t {
    Unknown   = 0,
    GB        = 1,
    GBC       = 2,
    GBA       = 3,
    NES       = 4,
    SNES      = 5,
    External  = 6,
    N64       = 7,
    MegaDrive = 8,
    Folder    = 255,
};

enum class BinMegaDriveMode : uint8_t {
    Disabled     = 0, // No installed Mega Drive core claims .bin
    Always       = 1, // Only Mega Drive core(s) claim .bin
    HeaderDetect = 2, // Multiple cores claim .bin -> check "SEGA" at 0x100..0x10F
};

struct alignas(4) GbidxHeader {
    char     magic[4];
    uint32_t version;
    uint32_t entry_count;
    uint32_t dir_fingerprint;
};

struct alignas(4) RomEntry {
    char       filename[160];
    char       display_name[88];
    uint8_t    system;
    uint8_t    flags;
    uint16_t   reserved;
    uint32_t   file_size;
};
static_assert(sizeof(RomEntry) == 256, "RomEntry must stay 256 bytes");

class RomIndex {
public:
    RomIndex() = default;
    ~RomIndex();
    RomIndex(const RomIndex&) = delete;
    RomIndex& operator=(const RomIndex&) = delete;

    esp_err_t open_directory(const std::string& dir_path,
                             bool force_rebuild = false,
                             const std::function<void()>& before_rebuild = {});
    esp_err_t read_window(uint32_t start_idx, uint32_t count, std::vector<RomEntry>& out_entries) const;
    uint32_t find_next_letter(uint32_t current_idx, bool forward) const;

    // Session cache & handle lifecycle helpers
    void close_index_file() const;
    void invalidate_dir(const std::string& dir_path);
    void invalidate_prefix(const std::string& dir_prefix);
    void invalidate_all_dirs();

    uint32_t count() const { return total_entries_; }
    void set_show_hidden(bool show) {
        if (show_hidden_ != show) {
            show_hidden_ = show;
            invalidate_all_dirs();
        }
    }
    bool show_hidden() const { return show_hidden_; }
    bool toggle_hidden(const std::string& full_path);
    bool is_hidden(const std::string& full_path) const;
    void reload_hidden_list() {
        hidden_loaded_ = false;
        load_hidden_list();
        invalidate_all_dirs();
    }
    const std::string& directory() const { return dir_path_; }

    static void set_extra_extensions(const std::unordered_set<std::string>& exts);
    static void set_bin_megadrive_mode(BinMegaDriveMode mode);
    static SystemType detect_system(const char* filename, const std::string* full_path = nullptr);
    static void make_display_name(const char* filename, char* out, size_t out_len);

private:
    std::string dir_path_;
    std::string index_path_;
    uint32_t    total_entries_{0};
    bool        show_hidden_{false};
    bool        hidden_loaded_{false};
    std::unordered_set<std::string> hidden_paths_;
    std::unordered_set<std::string> validated_dirs_;
    mutable FILE* index_fp_{nullptr};

    void load_hidden_list();
    void save_hidden_list() const;
    bool ensure_index_open() const;

    uint32_t finalize_dir_fingerprint(const std::string& dir_path,
                                      uint32_t dir_xor,
                                      uint32_t dir_sum,
                                      uint32_t entry_count) const;
    uint32_t compute_dir_fingerprint(const std::string& dir_path) const;
    esp_err_t rebuild_index(const uint32_t* precomputed_fp = nullptr);
};

} // namespace gamebub::core
