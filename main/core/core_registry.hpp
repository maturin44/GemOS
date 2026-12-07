#pragma once

#include "hal/fpga_bus.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gamebub::core {

struct CoreFileSlot {
    uint16_t                 id{0};
    std::string              label;
    std::vector<std::string> extensions; // lowercased with leading '.'
    uint32_t                 address{0};
    uint32_t                 max_size{0};
    uint32_t                 exact_size{0};
    uint32_t                 max_transfer_khz{10000};
    hal::WordSize            word_size{hal::WordSize::Bits32};
    bool                     optional{false};
    bool                     read_only{true};
    bool                     dependent_on_0{false};
    bool                     initialize{false};
};

struct ExternalCoreInfo {
    std::string               id;
    std::string               name;
    std::string               author;
    std::string               dir_path;
    std::string               bitstream_path;
    std::vector<CoreFileSlot> files;

    bool supports_extension(const std::string& ext_lower) const;
};

// Scans /sdcard/cores/ for community cores (core.json + files.json) and
// manages per-folder remembered core preferences in /sdcard/system/folder_cores.cfg.
class CoreRegistry {
public:
    void scan(const std::string& cores_root = "/sdcard/cores");

    std::vector<const ExternalCoreInfo*> find_matching_cores(const std::string& rom_path) const;
    const ExternalCoreInfo* find_by_id(const std::string& core_id) const;
    const std::unordered_set<std::string>& known_extensions() const { return known_exts_; }
    size_t count() const { return cores_.size(); }

    std::string get_folder_core(const std::string& dir_path) const;
    void set_folder_core(const std::string& dir_path, const std::string& core_id);
    void clear_folder_core(const std::string& dir_path);

    static std::string extract_ext_lower(const std::string& path);

private:
    std::vector<ExternalCoreInfo>                cores_;
    std::unordered_set<std::string>              known_exts_;
    std::unordered_map<std::string, std::string> folder_prefs_;

    void load_folder_prefs();
    void save_folder_prefs() const;
    bool parse_core_dir(const std::string& dir_path, ExternalCoreInfo& out);
};

} // namespace gamebub::core
