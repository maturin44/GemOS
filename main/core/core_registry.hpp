#pragma once

#include "hal/fpga_bus.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gamebub::core {

enum class CoreCartridgeMode : uint8_t {
    No = 0,
    Yes,
    IfSelected,
};

struct CoreFileSlot {
    uint16_t                 id{0};
    std::string              label;
    std::string              filename;       // Static asset relative to core dir_path
    std::string              blank_filename; // Optional template asset in core dir_path (e.g. blank.mcd)
    std::vector<std::string> extensions;     // lowercased with leading '.'
    uint32_t                 address{0};
    uint32_t                 max_size{0};
    uint32_t                 exact_size{0};
    uint32_t                 max_transfer_khz{5000};
    hal::WordSize            word_size{hal::WordSize::Bits32};
    // Stock Game Bub files.json semantics: "optional" defaults to TRUE when the key is omitted.
    bool                     optional{true};
    bool                     read_only{false};
    bool                     user_selected{false};
    bool                     dependent_on_0{false};
    bool                     initialize{false};
    bool                     on_demand{false};
    bool                     save_on_pause{false};
    // Disc-image cores (e.g. jeremy.PSX): file 0 marked "disc" names its non-per_disc
    // dependent saves after the game (" (Disc N)" dropped) and enables in-game Change Disc.
    bool                     disc{false};
    bool                     per_disc{false};
};

enum class CoreSettingKind : uint8_t {
    Action = 0,
    Checkbox,
    List,
};

struct CoreSettingListItem {
    std::string label;
    uint32_t    value{0};
};

struct CoreActionResultMsg {
    uint32_t    value{0};
    std::string text;
};

struct CoreSettingSpec {
    uint16_t                         id{0};
    std::string                      label;
    CoreSettingKind                  kind{CoreSettingKind::Checkbox};
    uint32_t                         address{0};
    uint32_t                         mask{0};
    uint32_t                         default_value{0};
    uint32_t                         checked_value{1}; // Action/Checkbox non-zero write value
    std::vector<CoreSettingListItem> items;
    // Optional Action QoL metadata (neutralinsomniac / ToadyM cores; gracefully absent on stock cores)
    bool                             save_after{false};
    bool                             resume_after{false};
    bool                             has_result{false};
    uint32_t                         result_address{0};
    uint32_t                         result_timeout_ms{3000};
    std::vector<CoreActionResultMsg> result_messages;

    bool is_valid_value(uint32_t val) const;
};

struct ExternalCoreInfo {
    std::string                  id;
    std::string                  name;
    std::string                  author;
    std::string                  version;
    std::string                  dir_path;
    std::string                  bitstream_path;
    std::string                  min_firmware;
    bool                         firmware_too_new{false};
    CoreCartridgeMode            cartridge_enable{CoreCartridgeMode::No};
    // core.json "firmware_features": register the firmware writes its feature bits to before loading files
    bool                         has_firmware_features{false};
    uint32_t                     firmware_features_addr{0};
    std::vector<CoreFileSlot>    files;
    std::vector<CoreSettingSpec> settings;

    bool   supports_extension(const std::string& ext_lower) const;
    bool   matches_primary_extension(const std::string& ext_lower) const;
    int    find_user_slot_for_extension(const std::string& ext_lower) const;
    int    find_file_0_index() const;
    int    find_disc_index() const;
    size_t user_selected_count() const;
    bool   has_multiple_user_slots() const { return user_selected_count() > 1; }
};

struct GbaRomJsonConfig {
    bool     has_save_type{false};
    uint32_t save_code{0};
    uint32_t save_size{0};
    bool     save_autodetect{true};
    bool     has_rumble{false};
    bool     has_rtc{false};
    bool     has_accel{false};
    bool     has_gyro{false};
    bool     has_solar{false};
};

// Loads official Game Bub per-ROM GBA config override (<rom>.json) if present.
bool load_gba_rom_json(const std::string& json_path, GbaRomJsonConfig& out);

// Persists external core settings & remembered user_selected file_paths
// in official stock /sdcard/settings/<core_id>.json format.
void load_external_core_settings(const ExternalCoreInfo& core,
                                 std::vector<std::pair<uint16_t, uint32_t>>& out_values);
void save_external_core_settings(const std::string& core_id,
                                 const std::vector<std::pair<uint16_t, uint32_t>>& values);
void load_external_core_file_paths(const ExternalCoreInfo& core,
                                   std::vector<std::pair<uint16_t, std::string>>& out_paths);
void save_external_core_file_paths(const std::string& core_id,
                                   const std::vector<std::pair<uint16_t, std::string>>& file_paths);
void save_external_core_state(const std::string& core_id,
                              const std::vector<std::pair<uint16_t, std::string>>& file_paths,
                              const std::vector<std::pair<uint16_t, uint32_t>>& values);

// Scans /sdcard/cores/ for community cores (core.json + files.json + settings.json) and
// manages per-folder remembered core preferences in /sdcard/system/folder_cores.cfg.
class CoreRegistry {
public:
    void scan(const std::string& cores_root = "/sdcard/cores");

    std::vector<const ExternalCoreInfo*> find_matching_cores(const std::string& rom_path) const;
    const ExternalCoreInfo* find_by_id(const std::string& core_id) const;
    const std::unordered_set<std::string>& known_extensions() const { return known_exts_; }
    const std::vector<ExternalCoreInfo>& cores() const { return cores_; }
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
