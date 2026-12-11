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
                        if (std::strlen(p_) < 4) return false;
                        unsigned int cp = static_cast<unsigned int>(std::strtoul(std::string(p_, 4).c_str(), nullptr, 16));
                        p_ += 4;
                        if (cp < 0x80) out.push_back(static_cast<char>(cp));
                        else out.push_back('?');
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
    if (item->is_number()) return (item->nval >= 0.0) ? static_cast<uint32_t>(item->nval) : def_val;
    if (item->is_string() && !item->sval.empty()) {
        return static_cast<uint32_t>(std::strtoul(item->sval.c_str(), nullptr, 0));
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

bool ExternalCoreInfo::supports_extension(const std::string& ext_lower) const {
    if (ext_lower.empty()) return false;
    for (const auto& slot : files) {
        if (slot.id != 0) continue;
        for (const auto& e : slot.extensions) {
            if (e == ext_lower) return true;
        }
    }
    return false;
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

void load_external_core_settings(const ExternalCoreInfo& core,
                                 std::vector<std::pair<uint16_t, uint32_t>>& out_values) {
    out_values.clear();
    std::unordered_map<uint16_t, uint32_t> saved;
    const std::string path = std::string("/sdcard/settings/") + core.id + ".json";
    std::string txt = read_text_file(path);
    if (!txt.empty()) {
        JsonParser::Value root;
        if (JsonParser(txt.c_str()).parse_root(root) && root.is_object()) {
            const auto* arr = root.get("settings");
            if (arr && arr->is_array()) {
                for (const auto& pair_v : arr->arr) {
                    if (pair_v.is_array() && pair_v.arr.size() >= 2) {
                        uint16_t sid = static_cast<uint16_t>(parse_u32_val(&pair_v.arr[0], 0));
                        uint32_t val = parse_u32_val(&pair_v.arr[1], 0);
                        saved[sid] = val;
                    }
                }
            }
        }
    }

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
    mkdir("/sdcard/settings", 0755);
    const std::string path = std::string("/sdcard/settings/") + core_id + ".json";

    // Preserve any existing file_paths written by stock firmware
    std::vector<std::pair<uint16_t, std::string>> kept_paths;
    if (std::string existing = read_text_file(path); !existing.empty()) {
        JsonParser::Value root;
        if (JsonParser(existing.c_str()).parse_root(root) && root.is_object()) {
            if (const auto* fp = root.get("file_paths"); fp && fp->is_array()) {
                for (const auto& entry : fp->arr) {
                    if (entry.is_array() && entry.arr.size() >= 2 && entry.arr[1].is_string()) {
                        kept_paths.emplace_back(
                            static_cast<uint16_t>(parse_u32_val(&entry.arr[0], 0)),
                            entry.arr[1].sval);
                    }
                }
            }
        }
    }

    const std::string tmp = path + ".tmp";
    bool ok = false;
    {
        ScopedFile f(std::fopen(tmp.c_str(), "w"));
        if (f) {
            std::fprintf(f.get(), "{\"file_paths\":[");
            for (size_t i = 0; i < kept_paths.size(); ++i) {
                std::fprintf(f.get(), "%s[%u,\"%s\"]", i ? "," : "",
                             static_cast<unsigned>(kept_paths[i].first),
                             escape_json_str(kept_paths[i].second).c_str());
            }
            std::fprintf(f.get(), "],\"settings\":[");
            for (size_t i = 0; i < values.size(); ++i) {
                std::fprintf(f.get(), "%s[%u,%lu]", i ? "," : "",
                             static_cast<unsigned>(values[i].first),
                             static_cast<unsigned long>(values[i].second));
            }
            std::fprintf(f.get(), "]}\n");
            ok = (std::fflush(f.get()) == 0);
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

bool CoreRegistry::parse_core_dir(const std::string& dir_path, ExternalCoreInfo& out) {
    std::string core_txt  = read_text_file(dir_path + "/core.json");
    std::string files_txt = read_text_file(dir_path + "/files.json");
    if (core_txt.empty() || files_txt.empty()) return false;

    JsonParser::Value cj;
    if (!JsonParser(core_txt.c_str()).parse_root(cj)) return false;

    out = ExternalCoreInfo{};
    out.dir_path = dir_path;

    const auto* meta = cj.get("metadata");
    if (meta && meta->is_object()) {
        if (const auto* id = meta->get("id"); id && id->is_string()) out.id = id->sval;
        if (const auto* nm = meta->get("name"); nm && nm->is_string()) out.name = nm->sval;
        if (const auto* au = meta->get("author"); au && au->is_string()) out.author = au->sval;
    }

    if (const auto* hw = cj.get("hardware"); hw && hw->is_object()) {
        if (const auto* ce = hw->get("cartridge_enable"); ce && ce->is_string()) {
            std::string s = to_lower_ascii(ce->sval);
            if (s == "yes")              out.cartridge_enable = CoreCartridgeMode::Yes;
            else if (s == "if_selected") out.cartridge_enable = CoreCartridgeMode::IfSelected;
            else                         out.cartridge_enable = CoreCartridgeMode::No;
        }
    }

    const auto* bitstreams = cj.get("bitstreams");
    if (bitstreams && bitstreams->is_array()) {
        for (const auto& bs : bitstreams->arr) {
            if (!bs.is_object()) continue;
            const auto* tgt = bs.get("target");
            const auto* fn  = bs.get("filename");
            if (tgt && fn && tgt->is_string() && fn->is_string() &&
                tgt->sval == "gamebub_rev4") {
                std::string p1 = dir_path + "/" + fn->sval;
                std::string p2 = p1 + ".hs";
                if (file_exists(p1))       out.bitstream_path = p1;
                else if (file_exists(p2))  out.bitstream_path = p2;
                break;
            }
        }
    }

    if (out.id.empty() || out.bitstream_path.empty()) return false;
    if (out.name.empty()) out.name = out.id;

    JsonParser::Value fj;
    if (!JsonParser(files_txt.c_str()).parse_root(fj)) return false;

    const auto* arr = fj.is_array() ? &fj : fj.get("files");
    if (arr && arr->is_array()) {
        for (const auto& item : arr->arr) {
            if (!item.is_object()) continue;
            CoreFileSlot slot;
            slot.id               = static_cast<uint16_t>(parse_u32_val(item.get("id"), 0));
            slot.address          = parse_u32_val(item.get("address"), 0);
            slot.max_size         = parse_u32_val(item.get("max_size"), 0);
            slot.exact_size       = parse_u32_val(item.get("exact_size"), 0);
            slot.max_transfer_khz = parse_u32_val(item.get("max_transfer_speed"), 5000);
            slot.word_size        = parse_word_size_val(item.get("transfer_word_size"));

            if (const auto* lb = item.get("label"); lb && lb->is_string()) slot.label = lb->sval;
            if (const auto* fn = item.get("filename"); fn && fn->is_string()) slot.filename = fn->sval;
            if (const auto* op = item.get("optional"); op && op->is_bool()) slot.optional = op->bval;
            if (const auto* ro = item.get("read_only"); ro && ro->is_bool()) slot.read_only = ro->bval;
            if (const auto* us = item.get("user_selected"); us && us->is_bool()) slot.user_selected = us->bval;
            if (const auto* dp = item.get("dependent_on_0"); dp && dp->is_bool()) slot.dependent_on_0 = dp->bval;
            if (const auto* in = item.get("initialize"); in && in->is_bool()) slot.initialize = in->bval;
            if (const auto* od = item.get("on_demand"); od && od->is_bool()) slot.on_demand = od->bval;

            const auto* exts = item.get("extensions");
            if (exts && exts->is_array()) {
                for (const auto& e : exts->arr) {
                    if (e.is_string() && !e.sval.empty()) {
                        std::string ext = to_lower_ascii(e.sval);
                        if (ext[0] != '.') ext = "." + ext;
                        slot.extensions.push_back(std::move(ext));
                    }
                }
            }
            out.files.push_back(std::move(slot));
        }
    }

    // Parse optional settings.json (v1.1.0 community core settings spec)
    std::string settings_txt = read_text_file(dir_path + "/settings.json");
    if (!settings_txt.empty()) {
        JsonParser::Value sj;
        if (JsonParser(settings_txt.c_str()).parse_root(sj)) {
            const auto* sarr = sj.is_array() ? &sj : sj.get("settings");
            if (sarr && sarr->is_array()) {
                for (const auto& item : sarr->arr) {
                    if (!item.is_object() || out.settings.size() >= 16) continue;
                    CoreSettingSpec spec;
                    spec.id            = static_cast<uint16_t>(parse_u32_val(item.get("id"), 0));
                    spec.address       = parse_u32_val(item.get("address"), 0);
                    spec.mask          = parse_u32_val(item.get("mask"), 0);
                    spec.default_value = parse_u32_val(item.get("default"), 0);
                    if (const auto* lb = item.get("label"); lb && lb->is_string()) spec.label = lb->sval;
                    if (spec.label.empty() || spec.address >= 0xF000'0000u || (spec.address % 4u) != 0) continue;

                    std::string type_s;
                    if (const auto* tp = item.get("type"); tp && tp->is_string()) {
                        type_s = to_lower_ascii(tp->sval);
                    }
                    if (type_s == "action") {
                        spec.kind          = CoreSettingKind::Action;
                        spec.checked_value = parse_u32_val(item.get("value"), 1);
                    } else if (type_s == "checkbox") {
                        spec.kind          = CoreSettingKind::Checkbox;
                        spec.checked_value = parse_u32_val(item.get("value"), 1);
                    } else if (type_s == "list") {
                        spec.kind = CoreSettingKind::List;
                        if (const auto* items = item.get("items"); items && items->is_array()) {
                            for (const auto& li : items->arr) {
                                if (!li.is_object() || spec.items.size() >= 8) continue;
                                CoreSettingListItem opt;
                                if (const auto* ol = li.get("label"); ol && ol->is_string()) opt.label = ol->sval;
                                opt.value = parse_u32_val(li.get("value"), 0);
                                if (!opt.label.empty()) spec.items.push_back(std::move(opt));
                            }
                        }
                        if (spec.items.empty()) continue;
                    } else {
                        continue;
                    }
                    out.settings.push_back(std::move(spec));
                }
            }
        }
    }

    return !out.files.empty();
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
        std::string sub = cores_root + "/" + ent->d_name;
        struct stat st{};
        if (stat(sub.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        ExternalCoreInfo info;
        if (parse_core_dir(sub, info)) {
            ESP_LOGI(TAG, "Discovered core: %s (%s) -> %s",
                     info.id.c_str(), info.name.c_str(), info.bitstream_path.c_str());
            for (const auto& slot : info.files) {
                if (slot.id != 0) continue;
                for (const auto& ext : slot.extensions) {
                    if (ext != ".gb" && ext != ".gbc" && ext != ".gba") {
                        known_exts_.insert(ext);
                    }
                }
            }
            cores_.push_back(std::move(info));
        } else {
            ESP_LOGW(TAG, "Skipped %s (missing core.json/files.json or rev4 bitstream)", sub.c_str());
        }
    }

    std::sort(cores_.begin(), cores_.end(), [](const ExternalCoreInfo& a, const ExternalCoreInfo& b) {
        return a.name < b.name;
    });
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
        char* eq = std::strchr(line, '=');
        if (eq && eq > line && eq[1] != '\0') {
            *eq = '\0';
            folder_prefs_[line] = (eq + 1);
        }
    }
}

void CoreRegistry::save_folder_prefs() const {
    mkdir("/sdcard/system", 0755);
    ScopedFile f(std::fopen(FOLDER_PREFS_PATH, "w"));
    if (!f) return;
    for (const auto& [dir, cid] : folder_prefs_) {
        std::fprintf(f.get(), "%s=%s\n", dir.c_str(), cid.c_str());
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
