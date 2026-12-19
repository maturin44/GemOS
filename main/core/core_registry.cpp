#include "core/core_registry.hpp"
#include "core/raii.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <esp_log.h>

namespace gamebub::core {

static constexpr const char* TAG = "core_registry";
static constexpr const char* FOLDER_PREFS_PATH = "/sdcard/system/folder_cores.cfg";

namespace {

class JsonParser {
public:
    explicit JsonParser(const char* src) : p_(src) {}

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
        bool is_object() const { return kind == Kind::Object; }
        bool is_array()  const { return kind == Kind::Array; }
        bool is_string() const { return kind == Kind::String; }
        bool is_number() const { return kind == Kind::Number; }
        bool is_bool()   const { return kind == Kind::Bool; }
    };

    bool parse_root(Value& out) {
        skip_ws();
        if (!parse_value(out, 0)) return false;
        skip_ws();
        return *p_ == '\0';
    }

private:
    static constexpr int MAX_DEPTH = 16;
    const char* p_;

    void skip_ws() {
        while (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n') ++p_;
    }

    bool parse_value(Value& v, int depth) {
        if (depth > MAX_DEPTH) return false;
        skip_ws();
        if (*p_ == '{') return parse_object(v, depth + 1);
        if (*p_ == '[') return parse_array(v, depth + 1);
        if (*p_ == '"') {
            v.kind = Value::Kind::String;
            return parse_string(v.sval);
        }
        if (*p_ == 't' && std::strncmp(p_, "true", 4) == 0) {
            p_ += 4;
            v.kind = Value::Kind::Bool;
            v.bval = true;
            return true;
        }
        if (*p_ == 'f' && std::strncmp(p_, "false", 5) == 0) {
            p_ += 5;
            v.kind = Value::Kind::Bool;
            v.bval = false;
            return true;
        }
        if (*p_ == 'n' && std::strncmp(p_, "null", 4) == 0) {
            p_ += 4;
            v.kind = Value::Kind::Null;
            return true;
        }
        if (*p_ == '-' || (*p_ >= '0' && *p_ <= '9')) {
            char* endp = nullptr;
            double val = std::strtod(p_, &endp);
            if (endp == p_) return false;
            p_ = endp;
            v.kind = Value::Kind::Number;
            v.nval = val;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        if (*p_ != '"') return false;
        ++p_;
        out.clear();
        while (*p_ != '\0') {
            char c = *p_++;
            if (c == '"') return true;
            if (c == '\\') {
                char esc = *p_++;
                if (esc == '\0') return false;
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        unsigned int cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            const char hc = p_[k];
                            if (hc >= '0' && hc <= '9')      cp = (cp << 4) | static_cast<unsigned int>(hc - '0');
                            else if (hc >= 'a' && hc <= 'f') cp = (cp << 4) | static_cast<unsigned int>(hc - 'a' + 10);
                            else if (hc >= 'A' && hc <= 'F') cp = (cp << 4) | static_cast<unsigned int>(hc - 'A' + 10);
                            else return false;
                        }
                        p_ += 4;
                        if (cp > 0 && cp < 0x80) out.push_back(static_cast<char>(cp));
                        else if (cp >= 0x80)     out.push_back('?');
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_array(Value& v, int depth) {
        if (*p_ != '[') return false;
        ++p_;
        v.kind = Value::Kind::Array;
        v.arr.clear();
        skip_ws();
        if (*p_ == ']') { ++p_; return true; }
        while (*p_ != '\0') {
            Value elem;
            if (!parse_value(elem, depth)) return false;
            v.arr.push_back(std::move(elem));
            skip_ws();
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == ']') { ++p_; return true; }
            return false;
        }
        return false;
    }

    bool parse_object(Value& v, int depth) {
        if (*p_ != '{') return false;
        ++p_;
        v.kind = Value::Kind::Object;
        v.obj.clear();
        skip_ws();
        if (*p_ == '}') { ++p_; return true; }
        while (*p_ != '\0') {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (*p_ != ':') return false;
            ++p_;
            Value val;
            if (!parse_value(val, depth)) return false;
            v.obj.emplace_back(std::move(key), std::move(val));
            skip_ws();
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == '}') { ++p_; return true; }
            return false;
        }
        return false;
    }
};

uint32_t parse_u32_val(const JsonParser::Value* item, uint32_t def_val = 0) {
    if (!item) return def_val;
    if (item->is_number()) {
        if (item->nval >= 0.0 && item->nval <= 4294967295.0) {
            return static_cast<uint32_t>(item->nval);
        }
        return def_val;
    }
    if (item->is_string() && !item->sval.empty()) {
        char* endp = nullptr;
        unsigned long v = std::strtoul(item->sval.c_str(), &endp, 0);
        if (endp && endp != item->sval.c_str() && *endp == '\0') {
            return static_cast<uint32_t>(v);
        }
    }
    return def_val;
}

hal::WordSize parse_word_size_val(const JsonParser::Value* item) {
    if (!item) return hal::WordSize::Bits32;
    if (item->is_number()) {
        int v = static_cast<int>(item->nval);
        if (v == 8)  return hal::WordSize::Bits8;
        if (v == 16) return hal::WordSize::Bits16;
        if (v == 64) return hal::WordSize::Bits64;
        return hal::WordSize::Bits32;
    }
    if (item->is_string() && !item->sval.empty()) {
        std::string s = item->sval;
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (s.find("8")  != std::string::npos) return hal::WordSize::Bits8;
        if (s.find("16") != std::string::npos) return hal::WordSize::Bits16;
        if (s.find("64") != std::string::npos) return hal::WordSize::Bits64;
    }
    return hal::WordSize::Bits32;
}

} // namespace

static bool file_exists(const std::string& path) {
    struct stat st{};
    return (stat(path.c_str(), &st) == 0) && S_ISREG(st.st_mode);
}

static std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string read_text_file(const std::string& path) {
    ScopedFile f(std::fopen(path.c_str(), "rb"));
    if (!f) return {};
    std::fseek(f.get(), 0, SEEK_END);
    long sz = std::ftell(f.get());
    if (sz <= 0 || sz > 64 * 1024) return {};
    std::fseek(f.get(), 0, SEEK_SET);
    std::string out(static_cast<size_t>(sz), '\0');
    size_t got = std::fread(out.data(), 1, out.size(), f.get());
    out.resize(got);
    return out;
}

std::string CoreRegistry::extract_ext_lower(const std::string& path) {
    size_t dot   = path.find_last_of('.');
    size_t slash = path.find_last_of('/');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
    return to_lower_ascii(path.substr(dot));
}

int ExternalCoreInfo::find_user_slot_for_extension(const std::string& ext_lower) const {
    if (ext_lower.empty()) return -1;
    // Prefer primary slot id == 0 (matches matches_primary_extension & stock core/info.rs)
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& slot = files[i];
        if (!slot.user_selected || slot.id != 0) continue;
        for (const auto& e : slot.extensions) {
            if (e == ext_lower) return static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& slot = files[i];
        if (!slot.user_selected) continue;
        for (const auto& e : slot.extensions) {
            if (e == ext_lower) return static_cast<int>(i);
        }
    }
    return -1;
}

bool ExternalCoreInfo::supports_extension(const std::string& ext_lower) const {
    return find_user_slot_for_extension(ext_lower) >= 0;
}

bool ExternalCoreInfo::matches_primary_extension(const std::string& ext_lower) const {
    if (ext_lower.empty()) return false;
    for (const auto& slot : files) {
        if (!slot.user_selected || slot.id != 0) continue;
        for (const auto& e : slot.extensions) {
            if (e == ext_lower) return true;
        }
    }
    return false;
}

int ExternalCoreInfo::find_file_0_index() const {
    for (size_t i = 0; i < files.size(); ++i) {
        if (files[i].id == 0) return static_cast<int>(i);
    }
    return -1;
}

int ExternalCoreInfo::find_disc_index() const {
    for (size_t i = 0; i < files.size(); ++i) {
        if (files[i].disc && files[i].user_selected) return static_cast<int>(i);
    }
    return -1;
}

size_t ExternalCoreInfo::user_selected_count() const {
    size_t cnt = 0;
    for (const auto& slot : files) {
        if (slot.user_selected) ++cnt;
    }
    return cnt;
}

bool CoreSettingSpec::is_valid_value(uint32_t val) const {
    switch (kind) {
        case CoreSettingKind::Action:
            return val == 0;
        case CoreSettingKind::Checkbox:
            return checked_value != 0 && (val == 0 || val == checked_value);
        case CoreSettingKind::List:
            for (const auto& it : items) {
                if (it.value == val) return true;
            }
            return false;
    }
    return false;
}

bool load_gba_rom_json(const std::string& json_path, GbaRomJsonConfig& out) {
    std::string txt = read_text_file(json_path);
    if (txt.empty()) return false;

    JsonParser::Value root;
    if (!JsonParser(txt.c_str()).parse_root(root) || !root.is_object()) {
        ESP_LOGW(TAG, "Invalid GBA config override JSON: %s", json_path.c_str());
        return false;
    }

    out = GbaRomJsonConfig{};
    if (const auto* st = root.get("save_type"); st && st->is_string()) {
        const std::string s = to_lower_ascii(st->sval);
        out.has_save_type = true;
        out.save_autodetect = false;
        if (s == "autodetect") {
            out.save_autodetect = true;
            out.save_code = 0;
            out.save_size = 0;
        } else if (s == "none") {
            out.save_code = 0b0000;
            out.save_size = 0;
        } else if (s == "sram") {
            out.save_code = 0b0001;
            out.save_size = 32 * 1024;
        } else if (s == "flash64k" || s == "flash64_k") {
            out.save_code = 0b0010;
            out.save_size = 64 * 1024;
        } else if (s == "flash128k" || s == "flash128_k") {
            out.save_code = 0b0110;
            out.save_size = 128 * 1024;
        } else if (s == "eeprom_auto") {
            out.save_code = 0b1011;
            out.save_size = 8 * 1024;
        } else if (s == "eeprom512") {
            out.save_code = 0b0011;
            out.save_size = 512;
        } else if (s == "eeprom8k" || s == "eeprom8_k") {
            out.save_code = 0b0111;
            out.save_size = 8 * 1024;
        } else {
            out.has_save_type = false;
            out.save_autodetect = true;
        }
    }
    if (const auto* b = root.get("has_rumble"); b && b->is_bool()) out.has_rumble = b->bval;
    if (const auto* b = root.get("has_rtc");    b && b->is_bool()) out.has_rtc    = b->bval;
    if (const auto* b = root.get("has_accel");  b && b->is_bool()) out.has_accel  = b->bval;
    if (const auto* b = root.get("has_gyro");   b && b->is_bool()) out.has_gyro   = b->bval;
    if (const auto* b = root.get("has_solar");  b && b->is_bool()) out.has_solar  = b->bval;
    return true;
}

static std::string escape_json_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
    }
    return out;
}

static bool is_safe_subpath(const std::string& p) {
    if (p.empty() || p.find('\\') != std::string::npos) return false;
    size_t start = 0;
    while (start <= p.size()) {
        size_t slash = p.find('/', start);
        size_t len = (slash == std::string::npos) ? (p.size() - start) : (slash - start);
        if (len == 0) return false;
        if ((len == 1 && p[start] == '.') ||
            (len == 2 && p[start] == '.' && p[start + 1] == '.')) {
            return false;
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

static void read_raw_core_json(const std::string& core_id,
                               std::vector<std::pair<uint16_t, std::string>>& out_paths,
                               std::vector<std::pair<uint16_t, uint32_t>>& out_settings) {
    out_paths.clear();
    out_settings.clear();
    if (core_id.empty()) return;
    const std::string path = std::string("/sdcard/settings/") + core_id + ".json";
    std::string txt = read_text_file(path);
    if (txt.empty()) return;

    JsonParser::Value root;
    if (!JsonParser(txt.c_str()).parse_root(root) || !root.is_object()) return;

    if (const auto* fp = root.get("file_paths"); fp && fp->is_array()) {
        for (const auto& entry : fp->arr) {
            if (entry.is_array() && entry.arr.size() >= 2 &&
                entry.arr[0].is_number() && entry.arr[1].is_string()) {
                out_paths.emplace_back(
                    static_cast<uint16_t>(parse_u32_val(&entry.arr[0], 0)),
                    entry.arr[1].sval);
            }
        }
    }
    if (const auto* arr = root.get("settings"); arr && arr->is_array()) {
        for (const auto& pair_v : arr->arr) {
            if (pair_v.is_array() && pair_v.arr.size() >= 2 && pair_v.arr[0].is_number()) {
                out_settings.emplace_back(
                    static_cast<uint16_t>(parse_u32_val(&pair_v.arr[0], 0)),
                    parse_u32_val(&pair_v.arr[1], 0));
            }
        }
    }
}

void save_external_core_state(const std::string& core_id,
                              const std::vector<std::pair<uint16_t, std::string>>& file_paths,
                              const std::vector<std::pair<uint16_t, uint32_t>>& values) {
    if (core_id.empty()) return;
    mkdir("/sdcard/settings", 0755);
    const std::string path = std::string("/sdcard/settings/") + core_id + ".json";
    const std::string tmp  = path + ".tmp";
    bool ok = false;
    {
        ScopedFile f(std::fopen(tmp.c_str(), "w"));
        if (f) {
            std::fprintf(f.get(), "{\"file_paths\":[");
            for (size_t i = 0; i < file_paths.size(); ++i) {
                std::fprintf(f.get(), "%s[%u,\"%s\"]", i ? "," : "",
                             static_cast<unsigned>(file_paths[i].first),
                             escape_json_str(file_paths[i].second).c_str());
            }
            std::fprintf(f.get(), "],\"settings\":[");
            for (size_t i = 0; i < values.size(); ++i) {
                std::fprintf(f.get(), "%s[%u,%lu]", i ? "," : "",
                             static_cast<unsigned>(values[i].first),
                             static_cast<unsigned long>(values[i].second));
            }
            std::fprintf(f.get(), "]}\n");
            ok = (std::fflush(f.get()) == 0) && !std::ferror(f.get());
        }
    }
    if (ok) {
        std::remove(path.c_str());
        if (std::rename(tmp.c_str(), path.c_str()) != 0) {
            std::remove(tmp.c_str());
        }
    } else {
        std::remove(tmp.c_str());
    }
}

void load_external_core_settings(const ExternalCoreInfo& core,
                                 std::vector<std::pair<uint16_t, uint32_t>>& out_values) {
    out_values.clear();
    std::vector<std::pair<uint16_t, std::string>> unused_paths;
    std::vector<std::pair<uint16_t, uint32_t>> raw_settings;
    read_raw_core_json(core.id, unused_paths, raw_settings);

    std::unordered_map<uint16_t, uint32_t> saved;
    for (const auto& kv : raw_settings) saved[kv.first] = kv.second;

    out_values.reserve(core.settings.size());
    for (const auto& spec : core.settings) {
        uint32_t val = spec.default_value;
        auto it = saved.find(spec.id);
        if (it != saved.end() && spec.is_valid_value(it->second)) {
            val = it->second;
        }
        out_values.emplace_back(spec.id, val);
    }
}

void save_external_core_settings(const std::string& core_id,
                                 const std::vector<std::pair<uint16_t, uint32_t>>& values) {
    if (core_id.empty()) return;
    std::vector<std::pair<uint16_t, std::string>> kept_paths;
    std::vector<std::pair<uint16_t, uint32_t>> unused_settings;
    read_raw_core_json(core_id, kept_paths, unused_settings);
    save_external_core_state(core_id, kept_paths, values);
}

void load_external_core_file_paths(const ExternalCoreInfo& core,
                                   std::vector<std::pair<uint16_t, std::string>>& out_paths) {
    out_paths.clear();
    std::vector<std::pair<uint16_t, std::string>> raw_paths;
    std::vector<std::pair<uint16_t, uint32_t>> unused_settings;
    read_raw_core_json(core.id, raw_paths, unused_settings);

    // Match stock load_settings(): retain only paths belonging to user_selected slots
    for (const auto& kv : raw_paths) {
        if (kv.second.empty()) continue;
        bool valid_slot = false;
        for (const auto& f : core.files) {
            if (f.id == kv.first && f.user_selected) {
                valid_slot = true;
                break;
            }
        }
        if (valid_slot) {
            // Keep latest entry per file id
            bool replaced = false;
            for (auto& existing : out_paths) {
                if (existing.first == kv.first) {
                    existing.second = kv.second;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) out_paths.push_back(kv);
        }
    }
}

void save_external_core_file_paths(const std::string& core_id,
                                   const std::vector<std::pair<uint16_t, std::string>>& file_paths) {
    if (core_id.empty()) return;
    std::vector<std::pair<uint16_t, std::string>> unused_paths;
    std::vector<std::pair<uint16_t, uint32_t>> kept_settings;
    read_raw_core_json(core_id, unused_paths, kept_settings);
    save_external_core_state(core_id, file_paths, kept_settings);
}

namespace {

struct FrameworkSemver {
    uint8_t major{0};
    uint8_t minor{0};
    uint8_t patch{0};
    uint8_t pre{0}; // 0 = full release (sorts AFTER any prerelease pre > 0)
};

bool parse_framework_semver(const std::string& raw, FrameworkSemver& out) {
    auto parse_u8 = [](const char* beg, const char* end, uint8_t& dst) -> bool {
        if (beg >= end) return false;
        unsigned val = 0;
        for (const char* p = beg; p < end; ++p) {
            if (*p < '0' || *p > '9') return false;
            val = val * 10u + static_cast<unsigned>(*p - '0');
            if (val > 255u) return false;
        }
        dst = static_cast<uint8_t>(val);
        return true;
    };

    const std::string s = (!raw.empty() && (raw[0] == 'v' || raw[0] == 'V')) ? raw.substr(1) : raw;
    const size_t dash = s.find('-');
    const std::string ver = (dash == std::string::npos) ? s : s.substr(0, dash);
    const std::string pre_str = (dash == std::string::npos) ? std::string{} : s.substr(dash + 1);

    FrameworkSemver fv{};
    const size_t d1 = ver.find('.');
    if (d1 == std::string::npos) return false;
    if (!parse_u8(ver.data(), ver.data() + d1, fv.major)) return false;

    const size_t d2 = ver.find('.', d1 + 1);
    if (d2 == std::string::npos) {
        if (!parse_u8(ver.data() + d1 + 1, ver.data() + ver.size(), fv.minor)) return false;
        fv.patch = 0;
    } else {
        if (ver.find('.', d2 + 1) != std::string::npos) return false;
        if (!parse_u8(ver.data() + d1 + 1, ver.data() + d2, fv.minor)) return false;
        if (!parse_u8(ver.data() + d2 + 1, ver.data() + ver.size(), fv.patch)) return false;
    }

    if (!pre_str.empty()) {
        size_t i = 0;
        while (i < pre_str.size() && pre_str[i] >= 'a' && pre_str[i] <= 'z') ++i;
        if (i == 0) return false;
        if (i < pre_str.size() && (pre_str[i] == '.' || pre_str[i] == '-')) ++i;
        if (!parse_u8(pre_str.data() + i, pre_str.data() + pre_str.size(), fv.pre) || fv.pre == 0) {
            return false;
        }
    }
    out = fv;
    return true;
}

bool framework_semver_gt(const FrameworkSemver& a, const FrameworkSemver& b) {
    if (a.major != b.major) return a.major > b.major;
    if (a.minor != b.minor) return a.minor > b.minor;
    if (a.patch != b.patch) return a.patch > b.patch;
    const bool a_rel = (a.pre == 0);
    const bool b_rel = (b.pre == 0);
    if (a_rel != b_rel) return a_rel;
    return a.pre > b.pre;
}

bool is_safe_core_id(const std::string& id) {
    if (id.empty() || id.size() > 64 || id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (c < 0x20u || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}

} // namespace

bool CoreRegistry::parse_core_dir(const std::string& dir_path, ExternalCoreInfo& out) {
    std::string core_txt = read_text_file(dir_path + "/core.json");
    if (core_txt.empty()) return false;

    JsonParser::Value cj;
    if (!JsonParser(core_txt.c_str()).parse_root(cj) || !cj.is_object()) return false;

    out = ExternalCoreInfo{};
    out.dir_path = dir_path;

    // Parse optional min_firmware and compare against stock Game Bub 1.1.0 framework parity level
    static constexpr FrameworkSemver kSupportedFrameworkVer{1, 1, 0, 0};
    if (const auto* mf = cj.get("min_firmware"); mf && mf->is_string() && !mf->sval.empty()) {
        out.min_firmware = mf->sval;
        FrameworkSemver req{};
        if (parse_framework_semver(mf->sval, req) && framework_semver_gt(req, kSupportedFrameworkVer)) {
            out.firmware_too_new = true;
            ESP_LOGW(TAG, "Core in %s requires firmware %s (> supported 1.1.0)",
                     dir_path.c_str(), mf->sval.c_str());
        }
    }

    const auto* meta = cj.get("metadata");
    if (meta && meta->is_object()) {
        if (const auto* id = meta->get("id"); id && id->is_string()) out.id = id->sval;
        if (const auto* nm = meta->get("name"); nm && nm->is_string()) out.name = nm->sval;
        if (const auto* au = meta->get("author"); au && au->is_string()) out.author = au->sval;
        if (const auto* vr = meta->get("version"); vr && vr->is_string()) out.version = vr->sval;
    }

    if (const auto* hw = cj.get("hardware"); hw && hw->is_object()) {
        if (const auto* ce = hw->get("cartridge_enable"); ce && ce->is_string()) {
            std::string s = to_lower_ascii(ce->sval);
            if (s == "yes")              out.cartridge_enable = CoreCartridgeMode::Yes;
            else if (s == "if_selected") out.cartridge_enable = CoreCartridgeMode::IfSelected;
            else                         out.cartridge_enable = CoreCartridgeMode::No;
        }
    }

    if (const auto* ff = cj.get("firmware_features"); ff && (ff->is_string() || ff->is_number())) {
        const uint32_t addr = parse_u32_val(ff, 0xFFFF'FFFFu);
        if (addr < 0xF000'0000u && (addr % 4u) == 0) {
            out.has_firmware_features  = true;
            out.firmware_features_addr = addr;
        }
    }

    const auto* bitstreams = cj.get("bitstreams");
    if (bitstreams && bitstreams->is_array()) {
        for (const auto& bs : bitstreams->arr) {
            if (!bs.is_object()) continue;
            const auto* tgt = bs.get("target");
            const auto* fn  = bs.get("filename");
            if (tgt && fn && tgt->is_string() && fn->is_string() &&
                tgt->sval == "gamebub_rev4" && is_safe_subpath(fn->sval)) {
                std::string p1 = dir_path + "/" + fn->sval;
                std::string p2 = p1 + ".hs";
                if (file_exists(p1))       { out.bitstream_path = p1; break; }
                else if (file_exists(p2))  { out.bitstream_path = p2; break; }
            }
        }
    }

    if (!is_safe_core_id(out.id) || out.bitstream_path.empty()) return false;
    if (out.name.empty()) out.name = out.id;

    // files.json is optional per stock Game Bub v1.1.0 (cores may define 0 files)
    const std::string files_path = dir_path + "/files.json";
    if (file_exists(files_path)) {
        std::string files_txt = read_text_file(files_path);
        JsonParser::Value fj;
        if (files_txt.empty() || !JsonParser(files_txt.c_str()).parse_root(fj)) return false;

        const auto* arr = fj.is_array() ? &fj : fj.get("files");
        if (arr && arr->is_array()) {
            for (const auto& item : arr->arr) {
                if (!item.is_object() || out.files.size() >= 32) continue;
                CoreFileSlot slot;
                slot.id               = static_cast<uint16_t>(parse_u32_val(item.get("id"), 0));
                slot.address          = parse_u32_val(item.get("address"), 0);
                slot.max_size         = parse_u32_val(item.get("max_size"), 0);
                slot.exact_size       = parse_u32_val(item.get("exact_size"), 0);
                slot.max_transfer_khz = std::clamp<uint32_t>(
                    parse_u32_val(item.get("max_transfer_speed"), 5000), 1000u, 1'000'000u);
                slot.word_size        = parse_word_size_val(item.get("transfer_word_size"));

                if (const auto* lb = item.get("label"); lb && lb->is_string()) slot.label = lb->sval;
                if (const auto* fn = item.get("filename"); fn && fn->is_string()) slot.filename = fn->sval;
                if (const auto* bl = item.get("blank"); bl && bl->is_string()) {
                    if (is_safe_subpath(bl->sval)) slot.blank_filename = bl->sval;
                }
                if (const auto* op = item.get("optional"); op && op->is_bool()) slot.optional = op->bval;
                if (const auto* ro = item.get("read_only"); ro && ro->is_bool()) slot.read_only = ro->bval;
                if (const auto* us = item.get("user_selected"); us && us->is_bool()) slot.user_selected = us->bval;
                if (const auto* dp = item.get("dependent_on_0"); dp && dp->is_bool()) slot.dependent_on_0 = dp->bval;
                if (const auto* in = item.get("initialize"); in && in->is_bool()) slot.initialize = in->bval;
                if (const auto* od = item.get("on_demand"); od && od->is_bool()) slot.on_demand = od->bval;
                if (const auto* sp = item.get("save_on_pause"); sp && sp->is_bool()) slot.save_on_pause = sp->bval;
                if (const auto* dc = item.get("disc"); dc && dc->is_bool()) slot.disc = dc->bval;
                if (const auto* pd = item.get("per_disc"); pd && pd->is_bool()) slot.per_disc = pd->bval;

                if (!slot.filename.empty() && !is_safe_subpath(slot.filename)) {
                    ESP_LOGW(TAG, "%s: invalid filename '%s' for file id=%u",
                             out.id.c_str(), slot.filename.c_str(), static_cast<unsigned>(slot.id));
                    continue;
                }
                // Static filename and dependent_on_0 take precedence over user_selected (matches stock files.rs)
                if (!slot.filename.empty()) {
                    slot.user_selected  = false;
                    slot.dependent_on_0 = false;
                } else if (slot.dependent_on_0) {
                    slot.user_selected = false;
                }
                if (!slot.on_demand && ((slot.address % 4u) != 0 || slot.address >= 0xF000'0000u)) {
                    ESP_LOGW(TAG, "%s: invalid address 0x%08lX for file id=%u",
                             out.id.c_str(), static_cast<unsigned long>(slot.address), static_cast<unsigned>(slot.id));
                    continue;
                }
                bool dup_id = false;
                for (const auto& prev : out.files) {
                    if (prev.id == slot.id) { dup_id = true; break; }
                }
                if (dup_id) continue;

                const auto* exts = item.get("extensions");
                if (exts && exts->is_array()) {
                    for (const auto& e : exts->arr) {
                        if (e.is_string() && !e.sval.empty() &&
                            e.sval.find('/') == std::string::npos &&
                            e.sval.find('\\') == std::string::npos) {
                            std::string ext = to_lower_ascii(e.sval);
                            if (ext[0] != '.') ext = "." + ext;
                            if (ext.size() < 2) continue;
                            if (std::find(slot.extensions.begin(), slot.extensions.end(), ext) == slot.extensions.end()) {
                                slot.extensions.push_back(std::move(ext));
                            }
                        }
                    }
                }

                // Legacy compatibility: if a pre-1.1.0 core defined id=0 with extensions but omitted user_selected
                if (slot.id == 0 && slot.filename.empty() && !slot.dependent_on_0 &&
                    !slot.user_selected && !slot.extensions.empty()) {
                    slot.user_selected = true;
                }
                if (slot.label.empty()) {
                    char def_lbl[20];
                    std::snprintf(def_lbl, sizeof(def_lbl), "File %u", static_cast<unsigned>(slot.id));
                    slot.label = def_lbl;
                }
                out.files.push_back(std::move(slot));
            }

            // Validate dependent_on_0 slots against file id=0 (matching stock info.rs validate_files)
            const int f0_idx = out.find_file_0_index();
            const bool f0_user_sel = (f0_idx >= 0 && out.files[static_cast<size_t>(f0_idx)].user_selected);
            out.files.erase(
                std::remove_if(out.files.begin(), out.files.end(), [&](const CoreFileSlot& s) {
                    if (!s.dependent_on_0) return false;
                    if (s.id == 0 || s.extensions.empty() || !f0_user_sel) {
                        ESP_LOGW(TAG, "%s: dropping invalid dependent_on_0 slot id=%u",
                                 out.id.c_str(), static_cast<unsigned>(s.id));
                        return true;
                    }
                    return false;
                }),
                out.files.end());
        }
    }

    // Parse optional settings.json (v1.1.0 community core settings spec + optional Action QoL fields)
    std::string settings_txt = read_text_file(dir_path + "/settings.json");
    if (!settings_txt.empty()) {
        JsonParser::Value sj;
        if (!JsonParser(settings_txt.c_str()).parse_root(sj)) {
            ESP_LOGW(TAG, "%s: failed to parse settings.json", out.id.c_str());
        } else {
            const auto* sarr = sj.is_array() ? &sj : sj.get("settings");
            if (sarr && sarr->is_array()) {
                for (const auto& item : sarr->arr) {
                    if (!item.is_object() || out.settings.size() >= 32) continue;
                    CoreSettingSpec spec;
                    spec.id            = static_cast<uint16_t>(parse_u32_val(item.get("id"), 0));
                    spec.address       = parse_u32_val(item.get("address"), 0);
                    spec.mask          = parse_u32_val(item.get("mask"), 0);
                    spec.default_value = parse_u32_val(item.get("default"), 0);
                    if (const auto* lb = item.get("label"); lb && lb->is_string()) spec.label = lb->sval;
                    if (spec.label.empty() || spec.address >= 0xF000'0000u || (spec.address % 4u) != 0) continue;

                    bool dup_sid = false;
                    for (const auto& prev : out.settings) {
                        if (prev.id == spec.id) { dup_sid = true; break; }
                    }
                    if (dup_sid) continue;

                    std::string type_s;
                    if (const auto* tp = item.get("type"); tp && tp->is_string()) {
                        type_s = to_lower_ascii(tp->sval);
                    }
                    if (type_s == "action") {
                        spec.kind          = CoreSettingKind::Action;
                        spec.checked_value = parse_u32_val(item.get("value"), 1);
                        if (const auto* sa = item.get("save_after"); sa && sa->is_bool()) spec.save_after = sa->bval;
                        if (const auto* ra = item.get("resume_after"); ra && ra->is_bool()) spec.resume_after = ra->bval;
                        if (const auto* res = item.get("result"); res && res->is_object()) {
                            const uint32_t raddr = parse_u32_val(res->get("address"), 0xFFFFFFFFu);
                            if (raddr < 0xF000'0000u && (raddr % 4u) == 0) {
                                spec.has_result        = true;
                                spec.result_address    = raddr;
                                spec.result_timeout_ms = std::clamp<uint32_t>(
                                    parse_u32_val(res->get("timeout_ms"), 3000), 100u, 15000u);
                                if (const auto* msgs = res->get("messages"); msgs && msgs->is_array()) {
                                    for (const auto& m : msgs->arr) {
                                        if (!m.is_object() || spec.result_messages.size() >= 16) continue;
                                        const auto* mt = m.get("text");
                                        if (mt && mt->is_string() && !mt->sval.empty()) {
                                            spec.result_messages.push_back({
                                                parse_u32_val(m.get("value"), 0),
                                                mt->sval
                                            });
                                        }
                                    }
                                }
                            }
                        }
                    } else if (type_s == "checkbox") {
                        spec.kind          = CoreSettingKind::Checkbox;
                        spec.checked_value = parse_u32_val(item.get("value"), 1);
                        if (spec.checked_value == 0) {
                            ESP_LOGW(TAG, "%s: skipping checkbox id=%u with value=0",
                                     out.id.c_str(), static_cast<unsigned>(spec.id));
                            continue;
                        }
                        if (const auto* df = item.get("default"); df && df->is_bool()) {
                            spec.default_value = df->bval ? spec.checked_value : 0u;
                        } else if (spec.default_value != 0) {
                            spec.default_value = spec.checked_value;
                        }
                    } else if (type_s == "list") {
                        spec.kind = CoreSettingKind::List;
                        if (const auto* items = item.get("items"); items && items->is_array()) {
                            for (const auto& li : items->arr) {
                                if (!li.is_object() || spec.items.size() >= 64) continue;
                                CoreSettingListItem opt;
                                if (const auto* ol = li.get("label"); ol && ol->is_string()) opt.label = ol->sval;
                                opt.value = parse_u32_val(li.get("value"), 0);
                                if (!opt.label.empty()) spec.items.push_back(std::move(opt));
                            }
                        }
                        if (spec.items.empty()) continue;
                        if (!spec.is_valid_value(spec.default_value)) {
                            spec.default_value = spec.items[0].value;
                        }
                    } else {
                        continue;
                    }
                    out.settings.push_back(std::move(spec));
                }
            }
        }
    }

    return true;
}

void CoreRegistry::scan(const std::string& cores_root) {
    cores_.clear();
    known_exts_.clear();
    load_folder_prefs();

    ScopedDir dir(opendir(cores_root.c_str()));
    if (!dir) {
        ESP_LOGI(TAG, "No external cores directory at %s", cores_root.c_str());
        return;
    }

    struct dirent* ent = nullptr;
    while ((ent = readdir(dir.get())) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        // Skip built-in Game Bub core directory names (matches stock core/info.rs)
        if (std::strcmp(ent->d_name, "Game-Bub.GB") == 0 ||
            std::strcmp(ent->d_name, "Game-Bub.GBA") == 0) {
            continue;
        }
        std::string sub = cores_root + "/" + ent->d_name;
        struct stat st{};
        if (stat(sub.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        ExternalCoreInfo info;
        if (parse_core_dir(sub, info)) {
            const bool exact_dir_match = (info.id == ent->d_name);
            if (!exact_dir_match) {
                ESP_LOGW(TAG, "Core ID '%s' does not match folder '%s'", info.id.c_str(), ent->d_name);
            }
            // Deduplicate duplicate installs with the same metadata.id (prefer exact folder-name match)
            bool replaced = false;
            bool skip_dup = false;
            for (auto& existing : cores_) {
                if (existing.id == info.id) {
                    const size_t sl = existing.dir_path.find_last_of('/');
                    const bool existing_exact = (sl != std::string::npos && existing.dir_path.substr(sl + 1) == existing.id);
                    if (exact_dir_match && !existing_exact) {
                        existing = std::move(info);
                        replaced = true;
                    } else {
                        ESP_LOGW(TAG, "Skipping duplicate core ID '%s' in %s", info.id.c_str(), sub.c_str());
                        skip_dup = true;
                    }
                    break;
                }
            }
            if (skip_dup) continue;
            if (!replaced) {
                ESP_LOGI(TAG, "Discovered core: %s (%s, %u files, %u settings) -> %s",
                         info.id.c_str(), info.name.c_str(),
                         static_cast<unsigned>(info.files.size()),
                         static_cast<unsigned>(info.settings.size()),
                         info.bitstream_path.c_str());
                cores_.push_back(std::move(info));
            }
        } else {
            ESP_LOGW(TAG, "Skipped %s (missing core.json or rev4 bitstream)", sub.c_str());
        }
    }

    // Collect extensions after deduplication
    for (const auto& info : cores_) {
        for (const auto& slot : info.files) {
            if (!slot.user_selected) continue;
            for (const auto& ext : slot.extensions) {
                if (ext != ".gb" && ext != ".gbc" && ext != ".gba") {
                    known_exts_.insert(ext);
                }
            }
        }
    }

    // Zero-recursion insertion sort avoids std::sort stack frames on heavy ExternalCoreInfo structs
    for (size_t i = 1; i < cores_.size(); ++i) {
        size_t j = i;
        while (j > 0 && cores_[j].name < cores_[j - 1].name) {
            std::swap(cores_[j], cores_[j - 1]);
            --j;
        }
    }
    std::string summary;
    for (size_t i = 0; i < cores_.size(); ++i) {
        if (i > 0) summary += ", ";
        summary += cores_[i].name;
    }
    ESP_LOGI(TAG, "Total external cores discovered: %u%s%s%s",
             static_cast<unsigned>(cores_.size()),
             summary.empty() ? "" : " [",
             summary.c_str(),
             summary.empty() ? "" : "]");
}

std::vector<const ExternalCoreInfo*> CoreRegistry::find_matching_cores(const std::string& rom_path) const {
    std::vector<const ExternalCoreInfo*> out;
    std::string ext = extract_ext_lower(rom_path);
    if (ext.empty()) return out;
    for (const auto& c : cores_) {
        if (c.supports_extension(ext)) out.push_back(&c);
    }
    // Prefer cores where the extension matches primary slot id=0 (e.g. arcade .rom cores ahead of Minimig Kickstart)
    std::stable_sort(out.begin(), out.end(), [&](const ExternalCoreInfo* a, const ExternalCoreInfo* b) {
        const bool pa = a->matches_primary_extension(ext);
        const bool pb = b->matches_primary_extension(ext);
        if (pa != pb) return pa;
        return false;
    });
    return out;
}

const ExternalCoreInfo* CoreRegistry::find_by_id(const std::string& core_id) const {
    for (const auto& c : cores_) {
        if (c.id == core_id) return &c;
    }
    return nullptr;
}

void CoreRegistry::load_folder_prefs() {
    folder_prefs_.clear();
    ScopedFile f(std::fopen(FOLDER_PREFS_PATH, "r"));
    if (!f) return;
    char line[320];
    while (std::fgets(line, sizeof(line), f.get())) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char* eq = std::strrchr(line, '=');
        if (eq && eq > line && eq[1] != '\0') {
            *eq = '\0';
            folder_prefs_[line] = (eq + 1);
        }
    }
}

void CoreRegistry::save_folder_prefs() const {
    mkdir("/sdcard/system", 0755);
    const std::string tmp = std::string(FOLDER_PREFS_PATH) + ".tmp";
    bool ok = false;
    {
        ScopedFile f(std::fopen(tmp.c_str(), "w"));
        if (f) {
            for (const auto& [dir, cid] : folder_prefs_) {
                std::fprintf(f.get(), "%s=%s\n", dir.c_str(), cid.c_str());
            }
            ok = (std::fflush(f.get()) == 0) && !std::ferror(f.get());
        }
    }
    if (ok) {
        std::remove(FOLDER_PREFS_PATH);
        if (std::rename(tmp.c_str(), FOLDER_PREFS_PATH) != 0) {
            std::remove(tmp.c_str());
        }
    } else {
        std::remove(tmp.c_str());
    }
}

std::string CoreRegistry::get_folder_core(const std::string& dir_path) const {
    auto it = folder_prefs_.find(dir_path);
    return (it != folder_prefs_.end()) ? it->second : std::string{};
}

void CoreRegistry::set_folder_core(const std::string& dir_path, const std::string& core_id) {
    folder_prefs_[dir_path] = core_id;
    save_folder_prefs();
}

void CoreRegistry::clear_folder_core(const std::string& dir_path) {
    if (folder_prefs_.erase(dir_path) > 0) save_folder_prefs();
}

} // namespace gamebub::core
