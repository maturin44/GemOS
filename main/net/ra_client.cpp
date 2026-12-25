#include "net/ra_client.hpp"
#include "version.hpp"

#include "rc_client.h"
#include "rc_consoles.h"
#include "rc_hash.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sys/stat.h>

#ifndef GEMOS_RA_HOST_TEST
#include "net/wifi_mgr.hpp"
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#endif

namespace gamebub::net {

namespace {

#ifndef GEMOS_RA_HOST_TEST
static constexpr const char* TAG = "ra_client";
#define RA_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define RA_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#define RA_LOGE(fmt, ...) ESP_LOGE(TAG, fmt, ##__VA_ARGS__)
static constexpr const char* RA_OFFLINE_Q_PATH  = "/sdcard/system/ra_queue.dat";
#else
#define RA_LOGI(fmt, ...) ((void)0)
#define RA_LOGW(fmt, ...) ((void)0)
#define RA_LOGE(fmt, ...) ((void)0)
static constexpr const char* RA_OFFLINE_Q_PATH  = "/tmp/gemos_ra_queue_test.dat";
#endif

static constexpr const char* NVS_RA_NS          = "ra_cfg";
static constexpr size_t      RA_INLINE_MAX_B    = 8 * 1024;
static constexpr size_t      RA_RP_STRIP_THRESH = 24 * 1024;
static constexpr size_t      RA_MAX_LOAD_MEM_B  = 120 * 1024;

std::atomic<uint32_t> s_ra_tmp_seq{0};

void make_ra_tmp_paths(std::string& raw_out, std::string& comp_out) {
    const uint32_t id = s_ra_tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1u;
    char buf[64];
#ifndef GEMOS_RA_HOST_TEST
    std::snprintf(buf, sizeof(buf), "/sdcard/.gemos_ra_r%lu.tmp", static_cast<unsigned long>(id));
    raw_out = buf;
    std::snprintf(buf, sizeof(buf), "/sdcard/.gemos_ra_c%lu.tmp", static_cast<unsigned long>(id));
    comp_out = buf;
#else
    std::snprintf(buf, sizeof(buf), "/tmp/gemos_ra_r%lu_test.tmp", static_cast<unsigned long>(id));
    raw_out = buf;
    std::snprintf(buf, sizeof(buf), "/tmp/gemos_ra_c%lu_test.tmp", static_cast<unsigned long>(id));
    comp_out = buf;
#endif
}

int64_t now_millis() {
#ifndef GEMOS_RA_HOST_TEST
    return esp_timer_get_time() / 1000LL;
#else
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
#endif
}

// --- JSON Scanner Helpers for Streaming Patch Compaction ---
// Preserves 100% of fields required by rc_api_process_fetch_game_data_server_response()
// while stripping unused Leaderboards (never active in softcore), unofficial entries
// (Flags != 3), and redundant optional metadata (BadgeURL/BadgeLockedURL/Rarity/etc.).

bool skip_json_ws(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    return i < s.size();
}

bool skip_json_string(const std::string& s, size_t& i) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '\\') {
            if (i >= s.size()) return false;
            ++i;
        } else if (c == '"') {
            return true;
        }
    }
    return false;
}

bool skip_json_value(const std::string& s, size_t& i);

bool skip_json_container(const std::string& s, size_t& i, char open_ch, char close_ch) {
    if (i >= s.size() || s[i] != open_ch) return false;
    ++i;
    int depth = 1;
    while (i < s.size() && depth > 0) {
        char c = s[i];
        if (c == '"') {
            if (!skip_json_string(s, i)) return false;
        } else if (c == open_ch) {
            ++depth;
            ++i;
        } else if (c == close_ch) {
            --depth;
            ++i;
        } else {
            ++i;
        }
    }
    return depth == 0;
}

bool skip_json_value(const std::string& s, size_t& i) {
    if (!skip_json_ws(s, i)) return false;
    char c = s[i];
    if (c == '"') return skip_json_string(s, i);
    if (c == '{') return skip_json_container(s, i, '{', '}');
    if (c == '[') return skip_json_container(s, i, '[', ']');
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
           s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') {
        ++i;
    }
    return true;
}

bool is_droppable_ach_key(const std::string& key) {
    return key == "BadgeURL" || key == "BadgeLockedURL" ||
           key == "Rarity" || key == "RarityHardcore" ||
           key == "TrueRatio" || key == "AuthorULID" ||
           key == "DisplayOrder";
}

// Compact a single achievement JSON object; returns false if it should be dropped (unofficial Flags != 3).
bool compact_achievement_obj(const std::string& s, size_t start, size_t end, std::string& out_obj) {
    size_t i = start;
    if (!skip_json_ws(s, i) || i >= end || s[i] != '{') return false;
    ++i;

    std::string buf;
    buf.reserve(end - start);
    buf.push_back('{');
    bool first = true;
    int  flags_val = 3; // Default keep if missing

    while (i < end) {
        skip_json_ws(s, i);
        if (i >= end || s[i] == '}') { ++i; break; }
        if (s[i] == ',') { ++i; continue; }
        size_t ks = i;
        if (!skip_json_string(s, i) || i > end) return false;
        std::string key = s.substr(ks + 1, i - ks - 2);

        skip_json_ws(s, i);
        if (i >= end || s[i] != ':') return false;
        ++i;
        skip_json_ws(s, i);
        size_t vs = i;
        if (!skip_json_value(s, i) || i > end) return false;
        size_t ve = i;

        if (key == "Flags") {
            flags_val = std::atoi(s.substr(vs, ve - vs).c_str());
        }
        if (is_droppable_ach_key(key)) {
            continue;
        }
        if (!first) buf.push_back(',');
        first = false;
        buf.append(s, ks, key.size() + 2);
        buf.push_back(':');
        buf.append(s, vs, ve - vs);
    }
    buf.push_back('}');

    // Keep only core (Flags == 3) achievements when compacting; unofficial is always disabled in softcore.
    if (flags_val != 3) return false;
    out_obj = std::move(buf);
    return true;
}

bool compact_achievements_array(const std::string& s, size_t start, size_t end, std::string& out) {
    size_t i = start;
    if (!skip_json_ws(s, i) || i >= end || s[i] != '[') return false;
    ++i;
    out.push_back('[');
    bool first = true;
    while (i < end) {
        skip_json_ws(s, i);
        if (i >= end || s[i] == ']') { ++i; break; }
        if (s[i] == ',') { ++i; continue; }
        size_t os = i;
        if (!skip_json_value(s, i) || i > end) return false;
        std::string item;
        if (compact_achievement_obj(s, os, i, item)) {
            if (!first) out.push_back(',');
            first = false;
            out.append(item);
        }
    }
    out.push_back(']');
    return true;
}

void compact_patch_object(const std::string& s, size_t start, size_t end, std::string& out) {
    size_t i = start;
    if (!skip_json_ws(s, i) || i >= end || s[i] != '{') {
        out.append(s, start, end - start);
        return;
    }
    ++i;
    out.push_back('{');
    bool first = true;
    while (i < end) {
        skip_json_ws(s, i);
        if (i >= end || s[i] == '}') { ++i; break; }
        if (s[i] == ',') { ++i; continue; }
        size_t ks = i;
        if (!skip_json_string(s, i) || i > end) break;
        std::string key = s.substr(ks + 1, i - ks - 2);
        skip_json_ws(s, i);
        if (i >= end || s[i] != ':') break;
        ++i;
        skip_json_ws(s, i);
        size_t vs = i;
        if (!skip_json_value(s, i) || i > end) break;
        size_t ve = i;

        if (!first) out.push_back(',');
        first = false;
        out.append(s, ks, key.size() + 2);
        out.push_back(':');

        if (key == "Leaderboards") {
            out.append("[]");
        } else if (key == "Achievements") {
            std::string arr;
            if (compact_achievements_array(s, vs, ve, arr)) {
                out.append(arr);
            } else {
                out.append(s, vs, ve - vs);
            }
        } else if (key == "PatchData" || key == "Sets") {
            if (s[vs] == '{') {
                compact_patch_object(s, vs, ve, out);
            } else if (s[vs] == '[') {
                // Multiset array: keep only "core" subset(s) when present to conserve SRAM on ESP32-S3
                struct SubSpan { size_t start; size_t end; bool is_core; };
                std::vector<SubSpan> spans;
                size_t j = vs + 1;
                while (j < ve) {
                    skip_json_ws(s, j);
                    if (j >= ve || s[j] == ']') break;
                    if (s[j] == ',') { ++j; continue; }
                    size_t ss = j;
                    if (!skip_json_value(s, j) || j > ve) break;
                    // Inspect direct top-level "Type" inside this subset object
                    bool is_core = false;
                    size_t k = ss;
                    if (skip_json_ws(s, k) && k < j && s[k] == '{') {
                        ++k;
                        while (k < j) {
                            skip_json_ws(s, k);
                            if (k >= j || s[k] == '}') break;
                            if (s[k] == ',') { ++k; continue; }
                            size_t sks = k;
                            if (!skip_json_string(s, k) || k > j) break;
                            std::string skey = s.substr(sks + 1, k - sks - 2);
                            skip_json_ws(s, k);
                            if (k >= j || s[k] != ':') break;
                            ++k;
                            skip_json_ws(s, k);
                            size_t svs = k;
                            if (!skip_json_value(s, k) || k > j) break;
                            if (skey == "Type" && svs + 2 <= k && s[svs] == '"') {
                                if (s.compare(svs + 1, k - svs - 2, "core") == 0) is_core = true;
                            }
                        }
                    }
                    spans.push_back({ss, j, is_core});
                }
                bool any_core = false;
                for (const auto& sp : spans) {
                    if (sp.is_core) { any_core = true; break; }
                }
                out.push_back('[');
                bool fsub = true;
                for (const auto& sp : spans) {
                    if (any_core && !sp.is_core) continue;
                    if (!fsub) out.push_back(',');
                    fsub = false;
                    compact_patch_object(s, sp.start, sp.end, out);
                }
                out.push_back(']');
            } else {
                out.append(s, vs, ve - vs);
            }
        } else {
            out.append(s, vs, ve - vs);
        }
    }
    out.push_back('}');
}

// Escape/unescape helpers for newline-delimited offline queue records on SD
std::string q_escape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (c == '\\')      out.append("\\\\");
        else if (c == '\t') out.append("\\t");
        else if (c == '\n') out.append("\\n");
        else if (c == '\r') out.append("\\r");
        else                out.push_back(c);
    }
    return out;
}

std::string q_unescape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\\' && i + 1 < in.size()) {
            char n = in[++i];
            if (n == 't')      out.push_back('\t');
            else if (n == 'n') out.push_back('\n');
            else if (n == 'r') out.push_back('\r');
            else               out.push_back(n);
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string trim_line(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t st = 0;
    while (st < s.size() && (s[st] == ' ' || s[st] == '\t')) ++st;
    return st > 0 ? s.substr(st) : s;
}

bool compact_ra_patch_file_impl(const std::string& in_path,
                                const std::string& out_path,
                                bool strip_rich_presence,
                                size_t& out_bytes) {
    out_bytes = 0;
    FILE* in = std::fopen(in_path.c_str(), "rb");
    if (!in) return false;

    std::unique_ptr<char[]> in_vbuf(new (std::nothrow) char[2048]);
    if (in_vbuf) std::setvbuf(in, in_vbuf.get(), _IOFBF, 2048);

    auto read_ch = [&]() -> int { return std::fgetc(in); };

    auto skip_stream_string = [&]() -> bool {
        bool iesc = false;
        int c = 0;
        while ((c = read_ch()) != EOF) {
            if (iesc) iesc = false;
            else if (c == '\\') iesc = true;
            else if (c == '"') return true;
        }
        return false;
    };

    auto skip_stream_container = [&](char open_c, char close_c) -> bool {
        int depth = 1;
        bool istr = false, iesc = false;
        int c = 0;
        while (depth > 0 && (c = read_ch()) != EOF) {
            if (istr) {
                if (iesc) iesc = false;
                else if (c == '\\') iesc = true;
                else if (c == '"') istr = false;
            } else {
                if (c == '"') istr = true;
                else if (c == open_c) ++depth;
                else if (c == close_c) --depth;
            }
        }
        return depth == 0;
    };

    // Pass 1: scan top-level "Sets": [...] to identify which subset entries have "Type":"core".
    // Uses O(1) RAM (< 256 B) so huge multiset games can discard bonus/specialty subsets cleanly.
    std::vector<uint8_t> keep_subset;
    {
        int obj_depth = 0;
        bool in_str = false, esc = false, saw_colon = false;
        std::string cur_str, last_key;
        int ch = 0;
        while ((ch = read_ch()) != EOF) {
            if (in_str) {
                if (esc) {
                    esc = false;
                } else if (ch == '\\') {
                    esc = true;
                } else if (ch == '"') {
                    in_str = false;
                    if (obj_depth == 1) last_key = cur_str;
                } else if (obj_depth == 1 && cur_str.size() < 32) {
                    cur_str.push_back(static_cast<char>(ch));
                }
                continue;
            }
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
            if (ch == '"') {
                in_str = true;
                esc = false;
                cur_str.clear();
                saw_colon = false;
                continue;
            }
            if (ch == ':') { saw_colon = true; continue; }
            if (ch == '{') { ++obj_depth; saw_colon = false; continue; }
            if (ch == '}') { if (obj_depth > 0) --obj_depth; saw_colon = false; continue; }
            if (obj_depth == 1 && saw_colon && last_key == "Sets" && ch == '[') {
                int c = 0;
                while ((c = read_ch()) != EOF) {
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',') continue;
                    if (c == ']') break;
                    if (c != '{') break;
                    // Inspect direct top-level "Type" inside this subset object (sub_depth == 1)
                    bool is_core = false;
                    int sub_depth = 1;
                    bool s_str = false, s_esc = false, s_colon = false, reading_type = false;
                    std::string s_tok, s_key;
                    while (sub_depth > 0 && (c = read_ch()) != EOF) {
                        if (s_str) {
                            if (s_esc) {
                                s_esc = false;
                            } else if (c == '\\') {
                                s_esc = true;
                            } else if (c == '"') {
                                s_str = false;
                                if (reading_type) {
                                    if (s_tok == "core") is_core = true;
                                    reading_type = false;
                                } else if (sub_depth == 1 && !s_colon) {
                                    s_key = s_tok;
                                }
                            } else if (sub_depth == 1 && s_tok.size() < 32) {
                                s_tok.push_back(static_cast<char>(c));
                            }
                            continue;
                        }
                        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
                        if (c == '"') {
                            s_str = true;
                            s_esc = false;
                            s_tok.clear();
                            if (sub_depth == 1 && s_colon && s_key == "Type") {
                                reading_type = true;
                                s_colon = false;
                            } else {
                                reading_type = false;
                            }
                            continue;
                        }
                        if (c == ':') { if (sub_depth == 1) s_colon = true; continue; }
                        if (c == '{' || c == '[') { ++sub_depth; s_colon = false; continue; }
                        if (c == '}' || c == ']') { --sub_depth; s_colon = false; continue; }
                        if (sub_depth == 1 && c == ',') { s_colon = false; s_key.clear(); }
                    }
                    keep_subset.push_back(is_core ? 1u : 0u);
                }
                break;
            }
            saw_colon = false;
        }
    }
    bool any_core = false;
    for (uint8_t k : keep_subset) {
        if (k) { any_core = true; break; }
    }
    if (!any_core) {
        for (uint8_t& k : keep_subset) k = 1u;
    }

    // Pass 2: true streaming compaction (always < 6 KiB RAM regardless of file size)
    std::rewind(in);
    FILE* out = std::fopen(out_path.c_str(), "wb");
    if (!out) { std::fclose(in); return false; }

    std::unique_ptr<char[]> out_vbuf(new (std::nothrow) char[2048]);
    if (out_vbuf) std::setvbuf(out, out_vbuf.get(), _IOFBF, 2048);

    auto write_ch  = [&](int c) { std::fputc(c, out); ++out_bytes; };
    auto write_str = [&](const char* s, size_t n) { std::fwrite(s, 1, n, out); out_bytes += n; };

    auto stream_compact_ach_array = [&]() -> bool {
        write_ch('[');
        bool first = true;
        int c = 0;
        while ((c = read_ch()) != EOF) {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',') continue;
            if (c == ']') {
                write_ch(']');
                return true;
            }
            if (c != '{') return false;
            // Buffer just this single achievement object (~500-2000 bytes)
            std::string obj;
            obj.reserve(1024);
            obj.push_back('{');
            int depth = 1;
            bool istr = false, iesc = false;
            while (depth > 0 && (c = read_ch()) != EOF) {
                obj.push_back(static_cast<char>(c));
                if (istr) {
                    if (iesc) iesc = false;
                    else if (c == '\\') iesc = true;
                    else if (c == '"') istr = false;
                } else {
                    if (c == '"') istr = true;
                    else if (c == '{') ++depth;
                    else if (c == '}') --depth;
                }
            }
            std::string compacted;
            if (compact_achievement_obj(obj, 0, obj.size(), compacted)) {
                if (!first) write_ch(',');
                first = false;
                write_str(compacted.data(), compacted.size());
            }
        }
        return false;
    };

    // Stream a single subset object after its opening '{' has been consumed.
    auto stream_compact_subset_obj = [&]() -> bool {
        write_ch('{');
        int sub_depth = 1;
        bool istr = false, iesc = false, rkey = false, scolon = false;
        std::string stok, skey;
        int c = 0;
        while (sub_depth > 0 && (c = read_ch()) != EOF) {
            if (istr) {
                write_ch(c);
                if (iesc) {
                    iesc = false;
                    if (rkey && stok.size() < 48) stok.push_back(static_cast<char>(c));
                } else if (c == '\\') {
                    iesc = true;
                } else if (c == '"') {
                    istr = false;
                    if (rkey) {
                        skey = stok;
                        rkey = false;
                    }
                } else if (rkey && stok.size() < 48) {
                    stok.push_back(static_cast<char>(c));
                }
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
            if (c == '"') {
                istr = true;
                iesc = false;
                rkey = !scolon;
                stok.clear();
                scolon = false;
                write_ch('"');
                continue;
            }
            if (c == ':') { scolon = true; write_ch(':'); continue; }
            if (scolon && c == '[') {
                scolon = false;
                if (skey == "Leaderboards") {
                    if (!skip_stream_container('[', ']')) return false;
                    write_str("[]", 2);
                    skey.clear();
                    continue;
                }
                if (skey == "Achievements") {
                    if (!stream_compact_ach_array()) return false;
                    skey.clear();
                    continue;
                }
            }
            if (c == '{') ++sub_depth;
            else if (c == '}') --sub_depth;
            scolon = false;
            write_ch(c);
        }
        return sub_depth == 0;
    };

    int obj_depth = 0;
    int ch = 0;
    std::string last_key;
    bool in_str = false;
    bool esc = false;
    bool reading_key = false;
    std::string cur_str;
    bool saw_colon_after_key = false;

    while ((ch = read_ch()) != EOF) {
        if (in_str) {
            write_ch(ch);
            if (esc) {
                esc = false;
                if (reading_key && cur_str.size() < 48) cur_str.push_back(static_cast<char>(ch));
            } else if (ch == '\\') {
                esc = true;
            } else if (ch == '"') {
                in_str = false;
                if (reading_key) {
                    last_key = cur_str;
                    reading_key = false;
                }
            } else if (reading_key && cur_str.size() < 48) {
                cur_str.push_back(static_cast<char>(ch));
            }
            continue;
        }

        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;

        if (strip_rich_presence && saw_colon_after_key && last_key == "RichPresencePatch" && ch == '"') {
            saw_colon_after_key = false;
            last_key.clear();
            if (!skip_stream_string()) { std::fclose(in); std::fclose(out); return false; }
            write_str("\"\"", 2);
            continue;
        }

        if (ch == '"') {
            in_str = true;
            esc = false;
            reading_key = !saw_colon_after_key;
            cur_str.clear();
            saw_colon_after_key = false;
            write_ch('"');
            continue;
        }

        if (ch == ':') {
            saw_colon_after_key = true;
            write_ch(':');
            continue;
        }

        if (saw_colon_after_key && ch == '[') {
            saw_colon_after_key = false;
            if (obj_depth == 1 && last_key == "Sets" && !keep_subset.empty()) {
                write_ch('[');
                size_t set_idx = 0;
                bool first_kept = true;
                int c = 0;
                bool ok_sets = false;
                while ((c = read_ch()) != EOF) {
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',') continue;
                    if (c == ']') {
                        write_ch(']');
                        ok_sets = true;
                        break;
                    }
                    if (c != '{') break;
                    const bool keep = (set_idx < keep_subset.size()) ? (keep_subset[set_idx] != 0) : true;
                    ++set_idx;
                    if (!keep) {
                        if (!skip_stream_container('{', '}')) break;
                    } else {
                        if (!first_kept) write_ch(',');
                        first_kept = false;
                        if (!stream_compact_subset_obj()) break;
                    }
                }
                if (!ok_sets) { std::fclose(in); std::fclose(out); return false; }
                last_key.clear();
                continue;
            }
            if (last_key == "Leaderboards") {
                if (!skip_stream_container('[', ']')) { std::fclose(in); std::fclose(out); return false; }
                write_str("[]", 2);
                last_key.clear();
                continue;
            }
            if (last_key == "Achievements") {
                if (!stream_compact_ach_array()) { std::fclose(in); std::fclose(out); return false; }
                last_key.clear();
                continue;
            }
        }

        if (ch == '{') ++obj_depth;
        else if (ch == '}' && obj_depth > 0) --obj_depth;
        saw_colon_after_key = false;
        write_ch(ch);
    }

    const bool write_ok = (std::fflush(out) == 0) && !std::ferror(out) && !std::ferror(in);
    std::fclose(in);
    if (std::fclose(out) != 0) return false;
    return write_ok && out_bytes > 0;
}

// --- Yielding rcheevos File Reader & Error Capture ---
// Prevents Core 1 IDLE task WDT starvation when hashing large ROMs (32 MiB GBA / 64 MiB N64)
// and keeps on-demand FPGA core file requests (e.g. PSX) serviced during disc hashing.
struct RaHashFileHandle {
    FILE*            fp{nullptr};
    const RaYieldFn* yield_fn{nullptr};
    size_t           since_yield{0};
};

const RaYieldFn* g_active_hash_yield = nullptr;

void* ra_hash_fopen(const char* path) {
    if (!path || !path[0]) return nullptr;
    FILE* fp = std::fopen(path, "rb");
    if (!fp) return nullptr;
    auto* h = new (std::nothrow) RaHashFileHandle{fp, g_active_hash_yield, 0};
    if (!h) {
        std::fclose(fp);
        return nullptr;
    }
    return h;
}

void ra_hash_fseek(void* handle, int64_t offset, int origin) {
    auto* h = static_cast<RaHashFileHandle*>(handle);
    if (h && h->fp) {
        std::fseek(h->fp, static_cast<long>(offset), origin);
    }
}

int64_t ra_hash_ftell(void* handle) {
    auto* h = static_cast<RaHashFileHandle*>(handle);
    return (h && h->fp) ? static_cast<int64_t>(std::ftell(h->fp)) : -1;
}

size_t ra_hash_fread(void* handle, void* buffer, size_t requested_bytes) {
    auto* h = static_cast<RaHashFileHandle*>(handle);
    if (!h || !h->fp) return 0;
    const size_t got = std::fread(buffer, 1, requested_bytes, h->fp);
    h->since_yield += got;
    if (h->since_yield >= 256u * 1024u) {
        h->since_yield = 0;
        if (h->yield_fn && *h->yield_fn) (*h->yield_fn)();
#ifndef GEMOS_RA_HOST_TEST
        vTaskDelay(1);
#endif
    }
    return got;
}

void ra_hash_fclose(void* handle) {
    auto* h = static_cast<RaHashFileHandle*>(handle);
    if (h) {
        if (h->fp) std::fclose(h->fp);
        delete h;
    }
}

void ra_hash_err_cb(const char* message, const rc_hash_iterator_t* iterator) {
    if (!message || !iterator || !iterator->userdata) return;
    auto* err = static_cast<std::string*>(iterator->userdata);
    if (err->empty()) *err = message;
}

bool hash_rom_file_streaming(uint32_t console_id,
                             const std::string& path,
                             const RaYieldFn* yield_fn,
                             char out_hash[33],
                             std::string& out_err) {
    out_hash[0] = '\0';
    out_err.clear();
    rc_hash_iterator_t it{};
    rc_hash_initialize_iterator(&it, path.c_str(), nullptr, 0);
    it.userdata                   = &out_err;
    it.callbacks.error_message    = ra_hash_err_cb;
    it.callbacks.filereader.open  = ra_hash_fopen;
    it.callbacks.filereader.seek  = ra_hash_fseek;
    it.callbacks.filereader.tell  = ra_hash_ftell;
    it.callbacks.filereader.read  = ra_hash_fread;
    it.callbacks.filereader.close = ra_hash_fclose;

    g_active_hash_yield = yield_fn;
    const int ok = rc_hash_generate(out_hash, console_id, &it);
    g_active_hash_yield = nullptr;
    rc_hash_destroy_iterator(&it);
    return ok && out_hash[0] != '\0';
}

} // namespace

bool compact_ra_patch_json(const std::string& input_json, std::string& output_json) {
    output_json.clear();
    if (input_json.empty()) return false;
    output_json.reserve(input_json.size() / 2 + 256);
    compact_patch_object(input_json, 0, input_json.size(), output_json);
    return !output_json.empty() && output_json.front() == '{';
}

// Streaming file-to-file compactor: reads only small chunks/objects at a time (< 6 KiB RAM)
// so even massive 250+ KiB multiset JSONs compact cleanly on ESP32-S3 without PSRAM.
bool compact_ra_patch_file(const std::string& in_path, const std::string& out_path) {
    size_t out_bytes = 0;
    if (!compact_ra_patch_file_impl(in_path, out_path, /*strip_rich_presence=*/false, out_bytes)) {
        return false;
    }
    // If compacted core set still exceeds 24 KiB, strip RichPresencePatch to reclaim another
    // 4-15 KiB of both JSON buffer and compiled rc_richpresence_t SRAM while keeping all achievements.
    if (out_bytes > RA_RP_STRIP_THRESH) {
        size_t stripped_bytes = 0;
        if (compact_ra_patch_file_impl(in_path, out_path, /*strip_rich_presence=*/true, stripped_bytes) &&
            stripped_bytes > 0) {
            RA_LOGI("RA large set: stripped RichPresencePatch (%u -> %u B)",
                    static_cast<unsigned>(out_bytes), static_cast<unsigned>(stripped_bytes));
            return true;
        }
        // Fallback: re-emit with RichPresencePatch if strip pass failed
        return compact_ra_patch_file_impl(in_path, out_path, /*strip_rich_presence=*/false, out_bytes);
    }
    return true;
}

RetroAchievementsClient::~RetroAchievementsClient() {
    shutdown();
}

#ifndef GEMOS_RA_HOST_TEST
void RetroAchievementsClient::init(WifiManager* wifi) {
    wifi_ = wifi;
    load_config_nvs();
    refresh_offline_queue_count();
    if (cfg_.enabled && cfg_.has_credentials()) {
        auth_state_ = RaAuthState::SignedOut;
        user_display_name_ = cfg_.username;
    }
}
#else
void RetroAchievementsClient::init_host(CustomHttpHandler http_handler) {
    host_http_ = std::move(http_handler);
}
#endif

void RetroAchievementsClient::shutdown() {
    end_game_session();
    defer_http_dispatch_ = false;
    for (PendingHttpReq* r : deferred_reqs_) delete r;
    deferred_reqs_.clear();
    stop_http_worker(/*wait_forever=*/true);
#ifndef GEMOS_RA_HOST_TEST
    if (req_queue_)  { vQueueDelete(req_queue_);  req_queue_  = nullptr; }
    if (resp_queue_) { vQueueDelete(resp_queue_); resp_queue_ = nullptr; }
#endif
    if (client_) {
        rc_client_destroy(client_);
        client_ = nullptr;
    }
    auth_state_ = RaAuthState::SignedOut;
}

void RetroAchievementsClient::load_config_nvs() {
#ifndef GEMOS_RA_HOST_TEST
    nvs_handle_t h{};
    if (nvs_open(NVS_RA_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t u8 = 0;
    if (nvs_get_u8(h, "en", &u8) == ESP_OK)    cfg_.enabled       = (u8 != 0);
    if (nvs_get_u8(h, "tpos", &u8) == ESP_OK)  cfg_.toast_pos     = (u8 == 1) ? RaToastPosition::Bottom : RaToastPosition::Top;
    if (nvs_get_u8(h, "prog", &u8) == ESP_OK)  cfg_.progress_hud  = (u8 != 0);
    if (nvs_get_u8(h, "hap", &u8) == ESP_OK)   cfg_.unlock_haptic = (u8 != 0);

    char buf[96]{};
    size_t len = sizeof(buf);
    if (nvs_get_str(h, "user", buf, &len) == ESP_OK) cfg_.username = buf;
    len = sizeof(buf);
    if (nvs_get_str(h, "tok", buf, &len) == ESP_OK)  cfg_.token    = buf;
    nvs_close(h);
#endif
}

void RetroAchievementsClient::save_config_nvs() const {
#ifndef GEMOS_RA_HOST_TEST
    nvs_handle_t h{};
    if (nvs_open(NVS_RA_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "en",   cfg_.enabled ? 1 : 0);
    nvs_set_u8(h, "tpos", static_cast<uint8_t>(cfg_.toast_pos));
    nvs_set_u8(h, "prog", cfg_.progress_hud ? 1 : 0);
    nvs_set_u8(h, "hap",  cfg_.unlock_haptic ? 1 : 0);
    if (cfg_.username.empty()) nvs_erase_key(h, "user");
    else                       nvs_set_str(h, "user", cfg_.username.c_str());
    if (cfg_.token.empty())    nvs_erase_key(h, "tok");
    else                       nvs_set_str(h, "tok", cfg_.token.c_str());
    nvs_commit(h);
    nvs_close(h);
#endif
}

void RetroAchievementsClient::set_enabled(bool enabled) {
    if (cfg_.enabled == enabled) return;
    cfg_.enabled = enabled;
    save_config_nvs();
    if (!enabled) {
        end_game_session();
        stop_http_worker();
    }
}

void RetroAchievementsClient::set_toast_position(RaToastPosition pos) {
    cfg_.toast_pos = pos;
    save_config_nvs();
}

void RetroAchievementsClient::set_progress_hud(bool enabled) {
    cfg_.progress_hud = enabled;
    save_config_nvs();
}

void RetroAchievementsClient::set_unlock_haptic(bool enabled) {
    cfg_.unlock_haptic = enabled;
    save_config_nvs();
}

bool RetroAchievementsClient::ensure_client() {
    if (client_) return true;
    client_ = rc_client_create(rc_read_memory_cb, rc_server_call_cb);
    if (!client_) return false;
    rc_client_set_userdata(client_, this);
    // MANDATORY RetroAchievements policy for unapproved / casual-only clients:
    // hardcore is enabled by default in rcheevos and MUST be explicitly disabled!
    rc_client_set_hardcore_enabled(client_, 0);
    rc_client_set_unofficial_enabled(client_, 0);
    rc_client_set_encore_mode_enabled(client_, 0);
    rc_client_set_event_handler(client_, rc_event_handler_cb);
    rc_client_set_get_time_millisecs_function(client_, rc_get_time_ms_cb);
    rc_client_enable_logging(client_, RC_CLIENT_LOG_LEVEL_WARN, rc_log_message_cb);
    return true;
}

std::string RetroAchievementsClient::build_user_agent() const {
    char rc_clause[48]{};
    if (client_) {
        rc_client_get_user_agent_clause(client_, rc_clause, sizeof(rc_clause));
    } else {
        std::snprintf(rc_clause, sizeof(rc_clause), "rcheevos/12.5");
    }
    std::string ua = std::string("GemOS/") + GEM_OS_VERSION + " (ESP32-S3)";
    if (!active_profile_.core_name.empty()) {
        ua += " " + active_profile_.core_name + "/" +
              (active_profile_.core_version.empty() ? "1.0.0" : active_profile_.core_version);
    }
    if (rc_clause[0]) {
        ua += " ";
        ua += rc_clause;
    }
    return ua;
}

bool RetroAchievementsClient::ensure_http_worker() {
#ifndef GEMOS_RA_HOST_TEST
    if (http_task_.load(std::memory_order_acquire) != nullptr) {
        if (!stop_worker_.load(std::memory_order_acquire)) return true;
        // Previous worker is still winding down from stop_http_worker(); wait briefly for it to exit
        // rather than queueing work behind a dying worker.
        for (int i = 0; i < 100 && http_task_.load(std::memory_order_acquire) != nullptr; ++i) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (http_task_.load(std::memory_order_acquire) != nullptr) return false;
    }
    if (!req_queue_)  req_queue_  = xQueueCreate(12, sizeof(PendingHttpReq*));
    if (!resp_queue_) resp_queue_ = xQueueCreate(12, sizeof(CompletedHttpResp*));
    if (!req_queue_ || !resp_queue_) {
        RA_LOGW("RA HTTP queue alloc failed (free=%u, largest=%u)",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        return false;
    }
    stop_worker_.store(false, std::memory_order_release);
    TaskHandle_t hdl = nullptr;
    // TLS 1.2 + X.509 bundle verification + esp_http_client needs ~6-7 KiB stack on Xtensa;
    // 10 KiB provides ample headroom and is reclaimed automatically once login/session ends.
    const BaseType_t ok = xTaskCreatePinnedToCore(
        http_worker_entry, "ra_http", 10 * 1024, this, 2, &hdl, 0);
    if (ok != pdPASS || !hdl) {
        RA_LOGW("Failed to start ra_http task (free=%u, largest=%u)",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        http_task_.store(nullptr, std::memory_order_release);
        return false;
    }
    http_task_.store(hdl, std::memory_order_release);
#endif
    return true;
}

void RetroAchievementsClient::stop_http_worker(bool wait_forever) {
#ifndef GEMOS_RA_HOST_TEST
    if (http_task_.load(std::memory_order_acquire) == nullptr) return;
    stop_worker_.store(true, std::memory_order_release);
    PendingHttpReq* sentinel = nullptr;
    if (req_queue_) xQueueSend(req_queue_, &sentinel, pdMS_TO_TICKS(50));
    int waited = 0;
    while (http_task_.load(std::memory_order_acquire) != nullptr && (wait_forever || waited < 60)) {
        vTaskDelay(pdMS_TO_TICKS(20));
        ++waited;
    }
    if (http_task_.load(std::memory_order_acquire) != nullptr) {
        // Worker is still inside a blocking socket call; leave queues intact so it finishes cleanly.
        return;
    }
    // Give Core 0 IDLE task a moment to reclaim the deleted ra_http stack before callers allocate
    vTaskDelay(pdMS_TO_TICKS(25));
    if (req_queue_) {
        PendingHttpReq* item = nullptr;
        while (xQueueReceive(req_queue_, &item, 0) == pdTRUE) {
            if (item) {
                dec_in_flight(item->is_award || item->is_offline_replay);
                delete item;
            }
        }
    }
    if (resp_queue_) {
        CompletedHttpResp* item = nullptr;
        while (xQueueReceive(resp_queue_, &item, 0) == pdTRUE) {
            if (item) {
                dec_in_flight(item->is_award || item->is_offline_replay);
                if (!item->tmp_file.empty()) std::remove(item->tmp_file.c_str());
                delete item;
            }
        }
    }
#else
    (void)wait_forever;
#endif
}

void RetroAchievementsClient::begin_login_with_password(const std::string& username,
                                                        const std::string& password,
                                                        LoginDoneCallback cb) {
    if (username.empty() || password.empty()) {
        auth_state_ = RaAuthState::Error;
        auth_msg_   = "Username and password required";
        if (cb) cb(false, auth_msg_);
        return;
    }
    if (!ensure_client() || !ensure_http_worker()) {
        auth_state_ = RaAuthState::Error;
        auth_msg_   = "Low memory, retry later";
        if (cb) cb(false, auth_msg_);
        return;
    }
    login_cb_   = std::move(cb);
    auth_state_ = RaAuthState::SigningIn;
    auth_msg_   = "Signing in...";
    // Note: password is used strictly in-flight by rcheevos and NEVER saved to NVS or SD.
    rc_client_begin_login_with_password(client_, username.c_str(), password.c_str(), rc_login_cb, this);
}

void RetroAchievementsClient::begin_login_with_saved_token(LoginDoneCallback cb) {
    if (!cfg_.has_credentials()) {
        auth_state_ = RaAuthState::SignedOut;
        auth_msg_   = "Not signed in";
        if (cb) cb(false, auth_msg_);
        return;
    }
    if (!ensure_client()) {
        auth_state_ = RaAuthState::Error;
        auth_msg_   = "Low memory, retry later";
        if (cb) cb(false, auth_msg_);
        return;
    }
    if (rc_client_get_user_info(client_) != nullptr && auth_state_ == RaAuthState::SignedIn) {
        if (cb) cb(true, "Signed in");
        return;
    }
    if (!ensure_http_worker()) {
        auth_state_ = RaAuthState::Error;
        auth_msg_   = "Low memory, retry later";
        if (cb) cb(false, auth_msg_);
        return;
    }
    login_cb_   = std::move(cb);
    auth_state_ = RaAuthState::SigningIn;
    auth_msg_   = "Connecting...";
    rc_client_begin_login_with_token(client_, cfg_.username.c_str(), cfg_.token.c_str(), rc_login_cb, this);
}

bool RetroAchievementsClient::begin_login_from_sd_file(const std::string& path,
                                                       std::string& out_err,
                                                       LoginDoneCallback cb) {
    out_err.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        out_err = "Create /sdcard/ra_login.txt (line 1: user, line 2: pass)";
        return false;
    }
    char line1[128]{};
    char line2[128]{};
    bool ok1 = (std::fgets(line1, sizeof(line1), f) != nullptr);
    bool ok2 = (std::fgets(line2, sizeof(line2), f) != nullptr);
    std::fclose(f);
    // Immediately wipe the SD credential file so plaintext password never remains on FAT32!
    std::remove(path.c_str());

    std::string user = ok1 ? trim_line(line1) : "";
    std::string pass = ok2 ? trim_line(line2) : "";
    std::memset(line1, 0, sizeof(line1));
    std::memset(line2, 0, sizeof(line2));

    if (user.empty() || pass.empty()) {
        out_err = "ra_login.txt needs 2 lines: username + password";
        return false;
    }
    begin_login_with_password(user, pass, std::move(cb));
    std::fill(pass.begin(), pass.end(), '\0');
    return true;
}

void RetroAchievementsClient::logout() {
    end_game_session();
    ++game_gen_;
    if (client_) rc_client_logout(client_);
    cfg_.username.clear();
    cfg_.token.clear();
    user_display_name_.clear();
    user_score_softcore_ = 0;
    auth_state_          = RaAuthState::SignedOut;
    auth_msg_            = "Signed out";
    save_config_nvs();
}

std::string RetroAchievementsClient::user_display_name() const {
    if (!user_display_name_.empty()) return user_display_name_;
    return cfg_.username;
}

bool RetroAchievementsClient::begin_game_session(core::SystemType sys,
                                                 const std::string& ext_core_id,
                                                 const std::string& ext_core_dir,
                                                 const std::string& ext_core_version,
                                                 const std::string& rom_path,
                                                 bool is_physical_cart,
                                                 RaBusReadFn bus_read,
                                                 RaYieldFn yield_fn,
                                                 const std::string& precomputed_hash,
                                                 const std::string& fallback_hash) {
    end_game_session();
    if (!cfg_.enabled || !cfg_.has_credentials()) return false;
    const bool has_precomputed = (precomputed_hash.size() == 32u);
    if (!has_precomputed && rom_path.empty()) return false;

    RaCoreMemoryProfile prof{};
    if (!resolve_ra_memory_profile(sys, ext_core_id, ext_core_dir, ext_core_version, is_physical_cart, prof)) {
        session_status_ = "Core unsupported for RA";
        return false;
    }

    if (bus_read) {
        std::string probe_err;
        if (!probe_ra_memory_profile(prof, bus_read, probe_err)) {
            session_status_ = probe_err;
            push_toast(RaToastKind::Warning, "RetroAchievements", probe_err, 0, 3800);
            RA_LOGW("RA probe failed for %s: %s", prof.core_name.c_str(), probe_err.c_str());
            return false;
        }
    }

    // Use precomputed whole-ROM MD5 (e.g. physical GB/GBC/GBA cartridge) or hash SD file via rcheevos
    char hash[33]{};
    if (has_precomputed) {
        std::memcpy(hash, precomputed_hash.data(), 32u);
        hash[32] = '\0';
    } else {
        std::string hash_err;
        if (!hash_rom_file_streaming(prof.console_id, rom_path, &yield_fn, hash, hash_err)) {
            session_status_ = hash_err.empty() ? "ROM hash failed" : ("ROM hash: " + hash_err);
            push_toast(RaToastKind::Warning, "RetroAchievements", session_status_, 0, 3800);
            RA_LOGW("RA hash failed for console=%u path=%s (%s)",
                    static_cast<unsigned>(prof.console_id), rom_path.c_str(),
                    hash_err.empty() ? "unknown" : hash_err.c_str());
            return false;
        }
    }

    if (!ensure_client() || !ensure_http_worker()) {
        session_status_ = "RA out of memory";
        return false;
    }

    active_profile_    = std::move(prof);
    active_rom_hash_   = hash;
    fallback_rom_hash_ = (fallback_hash.size() == 32u && fallback_hash != active_rom_hash_)
                             ? fallback_hash
                             : std::string{};
    reader_.configure(active_profile_, std::move(bus_read), std::move(yield_fn));
    session_active_  = true;
    game_loading_    = true;
    game_identified_ = false;
    session_status_  = "Identifying game...";
    ++http_gen_;
    ++game_gen_;

    RA_LOGI("RA session start: core=%s console=%u hash=%s%s%s",
            active_profile_.core_name.c_str(),
            static_cast<unsigned>(active_profile_.console_id),
            active_rom_hash_.c_str(),
            has_precomputed ? " (physical cart)" : "",
            reader_.has_bus_reader() ? "" : " (pre-launch)");

    if (rc_client_get_user_info(client_) != nullptr && auth_state_ == RaAuthState::SignedIn) {
        rc_client_begin_load_game(client_, active_rom_hash_.c_str(), rc_load_game_cb, this);
    } else {
        waiting_login_for_game_ = true;
        pending_game_hash_      = active_rom_hash_;
        begin_login_with_saved_token();
    }
    return true;
}

bool RetroAchievementsClient::attach_bus_reader(RaBusReadFn bus_read, RaYieldFn yield_fn) {
    if (!session_active_ || !bus_read) return false;

    std::string probe_err;
    if (!probe_ra_memory_profile(active_profile_, bus_read, probe_err)) {
        session_status_ = probe_err;
        RA_LOGW("RA deferred probe failed for %s: %s", active_profile_.core_name.c_str(), probe_err.c_str());
        end_game_session();
        push_toast(RaToastKind::Warning, "RetroAchievements", probe_err, 0, 3800);
        return false;
    }

    if (!reader_.attach_bus_reader(std::move(bus_read), std::move(yield_fn))) {
        RA_LOGW("RA attach_bus_reader failed (low RAM for 4 KiB line cache)");
        end_game_session();
        push_toast(RaToastKind::Warning, "RetroAchievements", "Low RAM for RA reader", 0, 3500);
        return false;
    }

    // Reset all triggers cleanly to WAITING for frame 0 of the newly booted FPGA core
    if (client_ && game_identified_) {
        rc_client_reset(client_);
    }
    RA_LOGI("RA bus reader attached for %s (identified=%d)",
            active_profile_.core_name.c_str(), game_identified_ ? 1 : 0);
    return true;
}

bool RetroAchievementsClient::needs_live_network() const {
    if (game_loading_ || auth_state_ == RaAuthState::SigningIn ||
        in_flight_http_ > 0 || in_flight_awards_ > 0) {
        return true;
    }
    if (last_http_done_ms_ > 0 && (now_millis() - last_http_done_ms_) < 4000LL) {
        return true;
    }
    return false;
}

bool RetroAchievementsClient::sync_pending_unlocks(uint32_t timeout_ms,
                                                   bool unload_game_first,
                                                   SyncStatusCallback status_cb,
                                                   SyncCancelCallback cancel_cb) {
    poll_responses();
    if (!has_unsynced_unlocks()) {
        if (unload_game_first) end_game_session();
        return true;
    }

#ifndef GEMOS_RA_HOST_TEST
    if (!wifi_ || !wifi_->is_enabled() || !wifi_->has_credentials()) {
        if (unload_game_first) end_game_session();
        return false;
    }
#endif

    if (status_cb) {
        status_cb("SYNCING ACHIEVEMENTS...", "Please wait... (B:Skip)");
    }
#ifndef GEMOS_RA_HOST_TEST
    wifi_->clear_auto_wake_cooldown();
#endif

    const int64_t deadline = now_millis() + static_cast<int64_t>(timeout_ms);
    bool canceled = false;

    auto wait_in_flight = [&]() {
        while (in_flight_awards_ > 0 && now_millis() < deadline) {
            poll_responses();
            if (in_flight_awards_ == 0) break;
            if (cancel_cb && cancel_cb()) {
                canceled = true;
                break;
            }
#ifndef GEMOS_RA_HOST_TEST
            vTaskDelay(pdMS_TO_TICKS(20));
#else
            break;
#endif
        }
    };

    // Phase 1: finish any live in-flight r=awardachievement before unloading rc_client game state
    if (in_flight_awards_ > 0) {
        wait_in_flight();
    }

    // If exiting/powering off, unload rcheevos game RAM NOW to maximize SRAM for offline replay!
    if (unload_game_first) {
        end_game_session();
    }

    // Phase 2: flush SD offline queue once (each item is self-contained and does not need game loaded)
    if (!canceled && pending_queue_count_ > 0 && now_millis() < deadline) {
        flush_offline_queue();
        wait_in_flight();
    }

    release_idle_worker();
    return !has_unsynced_unlocks();
}

void RetroAchievementsClient::change_disc(const std::string& new_disc_path) {
    if (!session_active_ || !client_ || new_disc_path.empty()) return;
    char hash[33]{};
    std::string hash_err;
    if (hash_rom_file_streaming(active_profile_.console_id, new_disc_path, nullptr, hash, hash_err)) {
        ++game_gen_;
        active_rom_hash_ = hash;
        fallback_rom_hash_.clear();
        rc_client_begin_change_media(client_, hash, rc_change_media_cb, this);
    } else {
        RA_LOGW("RA change_disc hash failed for console=%u path=%s (%s)",
                static_cast<unsigned>(active_profile_.console_id), new_disc_path.c_str(),
                hash_err.empty() ? "unknown" : hash_err.c_str());
    }
}

void RetroAchievementsClient::reset_game() {
    if (session_active_ && client_ && game_identified_) {
        rc_client_reset(client_);
    }
}

void RetroAchievementsClient::dec_in_flight(bool track_award) {
    uint32_t cur = in_flight_http_.load(std::memory_order_relaxed);
    while (cur > 0 && !in_flight_http_.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {}
    if (track_award) {
        uint32_t aw = in_flight_awards_.load(std::memory_order_relaxed);
        while (aw > 0 && !in_flight_awards_.compare_exchange_weak(aw, aw - 1, std::memory_order_acq_rel)) {}
    }
}

void RetroAchievementsClient::discard_held_game_set() {
    hold_game_set_ = false;
    if (!held_set_) return;
    CompletedHttpResp* parked = held_set_;
    held_set_ = nullptr;
    if (!parked->tmp_file.empty()) std::remove(parked->tmp_file.c_str());
    dec_in_flight(parked->is_award || parked->is_offline_replay);
    // Notify rcheevos so any aborted rc_client_load_state_t + game struct is freed instead of leaking SRAM.
    if (client_ && parked->rc_callback) {
        rc_api_server_response_t sr{};
        sr.http_status_code = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
        auto cb = reinterpret_cast<void (*)(const rc_api_server_response_t*, void*)>(parked->rc_callback);
        cb(&sr, parked->rc_callback_data);
    }
    delete parked;
}

void RetroAchievementsClient::end_game_session() {
    hold_game_set_ = false;
    if (!session_active_ && !game_loading_) {
        discard_held_game_set();
        return;
    }
    ++http_gen_;
    ++game_gen_;
    waiting_login_for_game_ = false;
    pending_fallback_load_  = false;
    defer_http_dispatch_    = false;
    // Always call rc_client_unload_game() FIRST so client->state.load is marked ABORTED before
    // discard_held_game_set() / deferred callbacks notify rcheevos to free load_state cleanly!
    if (client_) {
        rc_client_unload_game(client_);
    }
    discard_held_game_set();
    for (PendingHttpReq* r : deferred_reqs_) {
        if (r && client_ && r->rc_callback) {
            rc_api_server_response_t sr{};
            sr.http_status_code = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
            auto cb = reinterpret_cast<void (*)(const rc_api_server_response_t*, void*)>(r->rc_callback);
            cb(&sr, r->rc_callback_data);
        }
        delete r;
    }
    std::vector<PendingHttpReq*>().swap(deferred_reqs_);
    pending_game_hash_.clear();
    pending_game_hash_.shrink_to_fit();
    reader_.reset();
    active_profile_  = {};
    active_rom_hash_.clear();
    active_rom_hash_.shrink_to_fit();
    fallback_rom_hash_.clear();
    fallback_rom_hash_.shrink_to_fit();
    session_active_  = false;
    game_loading_    = false;
    game_identified_ = false;
    session_status_.clear();
    session_status_.shrink_to_fit();
    toast_queue_.clear();
    progress_state_  = {};
    challenge_state_ = {};
    if (in_flight_http_.load(std::memory_order_acquire) == 0 && auth_state_ != RaAuthState::SigningIn) {
        stop_http_worker();
    }
}

void RetroAchievementsClient::do_frame() {
    poll_responses();
    if (!session_active_ || !client_ || !game_identified_ || !reader_.has_bus_reader()) return;
    reader_.begin_frame();
    rc_client_do_frame(client_);
}

void RetroAchievementsClient::idle() {
    poll_responses();
    const int64_t now = now_millis();
    if (client_ && (now - last_idle_ms_) >= 1000LL) {
        last_idle_ms_ = now;
        rc_client_idle(client_);
    }
#ifndef GEMOS_RA_HOST_TEST
    // Never wake parked Wi-Fi on a background timer during gameplay — only an achievement
    // unlock (or clean Exit / Sleep / Power-Off sync) should wake the radio mid-game.
    const bool allow_bg_queue_flush = !session_active_ || (wifi_ && wifi_->is_connected());
#else
    const bool allow_bg_queue_flush = true;
#endif
    if (allow_bg_queue_flush && pending_queue_count_ > 0 && auth_state_ == RaAuthState::SignedIn &&
        (now - last_queue_flush_ms_) >= 120'000LL && in_flight_http_ == 0) {
        last_queue_flush_ms_ = now;
        flush_offline_queue();
    }
#ifndef GEMOS_RA_HOST_TEST
    if (!game_loading_ &&
        auth_state_ != RaAuthState::SigningIn &&
        in_flight_http_ == 0 &&
        http_task_.load(std::memory_order_acquire) != nullptr) {
        const bool can_reclaim = !session_active_ ||
            (last_http_done_ms_ > 0 && (now - last_http_done_ms_) >= 4000LL);
        if (can_reclaim) {
            stop_http_worker();
        }
    }
#endif
}

void RetroAchievementsClient::poll_responses() {
#ifndef GEMOS_RA_HOST_TEST
    if (ram_reclaim_requested_.exchange(false, std::memory_order_acq_rel)) {
        if (reclaim_ram_cb_) reclaim_ram_cb_();
    }
#endif
    auto dispatch_one = [&](CompletedHttpResp& resp) {
        dec_in_flight(resp.is_award || resp.is_offline_replay);
        last_http_done_ms_ = now_millis();

        if (resp.is_offline_replay) {
            // Replaying queued offline unlock: if still failing, re-queue at tail
            if (resp.http_status < 200 || resp.http_status >= 300) {
                if (resp.http_status <= 0 || resp.http_status >= 500) {
                    append_offline_unlock(resp.url, resp.post_data, resp.content_type, resp.user_agent);
                }
            } else {
                RA_LOGI("RA offline queued unlock synced successfully!");
            }
            if (!resp.tmp_file.empty()) std::remove(resp.tmp_file.c_str());
            return;
        }

        // If an award failed with a transport error, also persist to SD offline queue across reboots!
        if (resp.is_award && (resp.http_status <= 0 || resp.http_status >= 500)) {
            append_offline_unlock(resp.url, resp.post_data, resp.content_type, resp.user_agent);
        }

        // Skip stale callbacks from an ended session (except login callbacks)
        if (!resp.rc_callback) {
            if (!resp.tmp_file.empty()) std::remove(resp.tmp_file.c_str());
            return;
        }

        std::unique_ptr<char[]> loaded_buf;
        std::string err_body;
        std::string stream_marker;
        const char* body_ptr = resp.body.c_str();
        size_t      body_len = resp.body.size();
        const bool  spilled  = !resp.tmp_file.empty();
        bool        streamed = false;
#ifndef GEMOS_RA_HOST_TEST
        void*       tls_guard    = nullptr;
        size_t      tls_guard_sz = 0;
#endif

        if (spilled && resp.is_game_sets && (!session_active_ || resp.generation != http_gen_)) {
            // Session already ended while r=achievementsets was in flight: pass an empty aborted
            // response so rcheevos frees load_state immediately with zero SD/heap allocations.
            resp.http_status = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
            body_ptr         = "";
            body_len         = 0;
        } else if (spilled && resp.is_game_sets && resp.http_status == 200) {
            // Stream r=achievementsets directly from SD one achievement at a time inside
            // rcheevos (0 B monolithic JSON buffer!). Peak contiguous allocation drops from
            // ~90-120 KiB down to ~11-15 KiB (subset->achievements array only).
            struct stat st{};
            if (stat(resp.tmp_file.c_str(), &st) == 0 && st.st_size > 0) {
                // Always reclaim transient UI/cheat buffers first so rcheevos packs into clean DRAM.
                if (reclaim_ram_cb_) reclaim_ram_cb_();
#ifndef GEMOS_RA_HOST_TEST
                // Keep ra_http (10 KiB stack) ALREADY running before reserving tls_guard so
                // r=startsession right after load never steals 10 KiB out of the freed TLS island!
                ensure_http_worker();
                // Pin a dedicated 24 KiB contiguous island so rcheevos's 2 KiB chunks cannot
                // fragment the largest free block below mbedTLS's 18 KiB requirement.
                for (size_t try_sz : {24u * 1024u, 22u * 1024u, 20u * 1024u}) {
                    tls_guard = heap_caps_malloc(try_sz, MALLOC_CAP_INTERNAL);
                    if (tls_guard) {
                        tls_guard_sz = try_sz;
                        break;
                    }
                }
                RA_LOGI("RA streaming game set from %s (%ld B; guard=%u B, free=%u, largest=%u)",
                        resp.tmp_file.c_str(),
                        static_cast<long>(st.st_size),
                        static_cast<unsigned>(tls_guard_sz),
                        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
#endif
                stream_marker = std::string("@@RC_FILE:") + resp.tmp_file;
                body_ptr      = stream_marker.c_str();
                body_len      = stream_marker.size();
                streamed      = true;
            } else {
                err_body         = "SD temp file read failed";
                resp.http_status = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
                body_ptr         = err_body.c_str();
                body_len         = err_body.size();
            }
        } else if (spilled) {
            FILE* f = std::fopen(resp.tmp_file.c_str(), "rb");
            if (f) {
                std::fseek(f, 0, SEEK_END);
                long sz = std::ftell(f);
                std::rewind(f);
#ifndef GEMOS_RA_HOST_TEST
                if (sz > 0 && static_cast<size_t>(sz) <= RA_MAX_LOAD_MEM_B && in_flight_http_ == 0) {
                    const size_t need_largest = static_cast<size_t>(sz) + 16 * 1024u;
                    const size_t need_free    = static_cast<size_t>(sz) + 48 * 1024u;
                    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < need_largest ||
                        heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < need_free) {
                        if (reclaim_ram_cb_) reclaim_ram_cb_();
                        stop_http_worker();
                        if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < need_largest ||
                            heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < need_free) {
                            if (wifi_) wifi_->park_now();
                        }
                    }
                }
#endif
                bool fits = (sz > 0 && static_cast<size_t>(sz) <= RA_MAX_LOAD_MEM_B);
#ifndef GEMOS_RA_HOST_TEST
                const size_t free_after    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                const size_t largest_after = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
                if (fits && largest_after < static_cast<size_t>(sz) + 2048u) {
                    fits = false;
                }
#endif
                if (fits) {
                    loaded_buf.reset(new (std::nothrow) char[static_cast<size_t>(sz) + 1u]);
                    if (loaded_buf) {
                        size_t got = std::fread(loaded_buf.get(), 1, static_cast<size_t>(sz), f);
                        loaded_buf[got] = '\0';
                        body_ptr = loaded_buf.get();
                        body_len = got;
                    } else {
                        fits = false;
                    }
                }
                if (!fits) {
                    char msg[64]{};
#ifndef GEMOS_RA_HOST_TEST
                    RA_LOGE("RA response too large for SRAM (%ld B, free=%u, largest=%u)",
                            sz, static_cast<unsigned>(free_after), static_cast<unsigned>(largest_after));
                    std::snprintf(msg, sizeof(msg), "RA set too large (%ldKB / %uKB)",
                                  (sz + 512L) / 1024L, static_cast<unsigned>(largest_after / 1024u));
#else
                    std::snprintf(msg, sizeof(msg), "RA set too large (%ldKB)", (sz + 512L) / 1024L);
#endif
                    err_body = msg;
                    resp.http_status = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
                    body_ptr = err_body.c_str();
                    body_len = err_body.size();
                }
                std::fclose(f);
            } else {
                err_body = "SD temp file read failed";
                resp.http_status = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
                body_ptr = err_body.c_str();
                body_len = err_body.size();
            }
        }

        rc_api_server_response_t srv{};
        srv.http_status_code = resp.http_status;
        srv.body             = body_ptr;
        srv.body_length      = body_len;

        // Defer any synchronous follow-up HTTP requests (e.g. r=startsession triggered inside
        // rc_client_fetch_game_sets_callback) until AFTER streaming / parse temps and tls_guard are freed!
        if (spilled) defer_http_dispatch_ = true;

        auto cb = reinterpret_cast<void (*)(const rc_api_server_response_t*, void*)>(resp.rc_callback);
        cb(&srv, resp.rc_callback_data);

        // Immediately release buffers, tls_guard, and temp file BEFORE dispatching r=startsession
        loaded_buf.reset();
        err_body.clear();
        stream_marker.clear();
#ifndef GEMOS_RA_HOST_TEST
        if (tls_guard) {
            heap_caps_free(tls_guard);
            tls_guard = nullptr;
        }
#endif
        if (spilled) {
            std::remove(resp.tmp_file.c_str());
#ifndef GEMOS_RA_HOST_TEST
            if (streamed) {
                RA_LOGI("RA streamed game set complete (free=%u, largest=%u)",
                        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            }
#else
            (void)streamed;
#endif
            defer_http_dispatch_ = false;
            std::vector<PendingHttpReq*> queued;
            queued.swap(deferred_reqs_);
            for (PendingHttpReq* r : queued) {
                enqueue_http_request(r);
            }
        }

        // Dispatch deferred fallback hash load strictly AFTER rcheevos callback finishes freeing load_state
        if (pending_fallback_load_ && session_active_ && client_ && !active_rom_hash_.empty()) {
            pending_fallback_load_ = false;
            ++game_gen_;
            rc_client_begin_load_game(client_, active_rom_hash_.c_str(), rc_load_game_cb, this);
        }
    };

#ifndef GEMOS_RA_HOST_TEST
    if (resp_queue_) {
        CompletedHttpResp* item = nullptr;
        while (xQueueReceive(resp_queue_, &item, 0) == pdTRUE) {
            if (item) {
                if (hold_game_set_ && item->is_game_sets && !item->tmp_file.empty() &&
                    item->http_status == 200 && session_active_ && item->generation == http_gen_) {
                    // Park the downloaded set on SD; parse it after the core has booted so the
                    // ROM/bitstream load sees the full heap. in_flight_http_ stays counted so
                    // Wi-Fi and ra_http are not released while it is pending.
                    if (held_set_) {
                        dispatch_one(*held_set_);
                        delete held_set_;
                    }
                    held_set_ = item;
                    RA_LOGI("RA game set (%s) held on SD until the core has booted (free=%u, largest=%u)",
                            item->tmp_file.c_str(),
                            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
                    continue;
                }
                dispatch_one(*item);
                delete item;
            }
        }
    }
    if (held_set_ && !hold_game_set_) {
        CompletedHttpResp* parked = held_set_;
        held_set_ = nullptr;
        RA_LOGI("RA parsing held game set (free=%u, largest=%u)",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        dispatch_one(*parked);
        delete parked;
    }
    if (!session_active_ && !game_loading_ &&
        auth_state_ != RaAuthState::SigningIn &&
        in_flight_http_ == 0 && http_task_.load(std::memory_order_acquire) != nullptr) {
        stop_http_worker();
    }
#else
    while (!host_resp_queue_.empty()) {
        CompletedHttpResp item = std::move(host_resp_queue_.front());
        host_resp_queue_.pop_front();
        dispatch_one(item);
    }
#endif
}

void RetroAchievementsClient::enqueue_http_request(PendingHttpReq* req) {
    if (!req) return;
    if (defer_http_dispatch_) {
        deferred_reqs_.push_back(req);
        return;
    }
    const bool track_award = (req->is_award || req->is_offline_replay);
    ++in_flight_http_;
    if (track_award) ++in_flight_awards_;
#ifndef GEMOS_RA_HOST_TEST
    if (!ensure_http_worker() || !req_queue_ || xQueueSend(req_queue_, &req, pdMS_TO_TICKS(50)) != pdTRUE) {
        RA_LOGW("RA HTTP worker/queue unavailable, failing request cleanly");
        auto* fail = new (std::nothrow) CompletedHttpResp{};
        if (fail) {
            fail->http_status       = RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
            fail->body              = "RA HTTP worker busy/low RAM";
            fail->url               = req->url;
            fail->post_data         = req->post_data;
            fail->content_type      = req->content_type;
            fail->user_agent        = req->user_agent;
            fail->rc_callback       = req->rc_callback;
            fail->rc_callback_data  = req->rc_callback_data;
            fail->is_award          = req->is_award;
            fail->is_game_sets      = req->is_game_sets;
            fail->is_offline_replay = req->is_offline_replay;
            fail->generation        = req->generation;
        }
        delete req;
        if (!fail || !resp_queue_ || xQueueSend(resp_queue_, &fail, 0) != pdTRUE) {
            delete fail;
            dec_in_flight(track_award);
        }
    }
#else
    if (!host_http_) {
        CompletedHttpResp fail{};
        fail.http_status      = RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
        fail.body             = "No HTTP handler";
        fail.rc_callback      = req->rc_callback;
        fail.rc_callback_data = req->rc_callback_data;
        fail.is_award         = req->is_award;
        fail.is_game_sets     = req->is_game_sets;
        host_resp_queue_.push_back(std::move(fail));
        delete req;
        return;
    }
    PendingHttpReq copy = *req;
    delete req;
    host_http_(copy.url, copy.post_data, copy.content_type, copy.user_agent,
               [this, copy](int status, std::string body) {
                   CompletedHttpResp resp{};
                   resp.http_status       = status;
                   if (copy.is_game_sets && status == 200 && body.size() > RA_INLINE_MAX_B) {
                       std::string raw_path, comp_path;
                       make_ra_tmp_paths(raw_path, comp_path);
                       if (FILE* tf = std::fopen(raw_path.c_str(), "wb")) {
                           std::fwrite(body.data(), 1, body.size(), tf);
                           std::fclose(tf);
                           if (compact_ra_patch_file(raw_path, comp_path)) {
                               std::remove(raw_path.c_str());
                               resp.tmp_file = comp_path;
                           } else {
                               resp.tmp_file = raw_path;
                           }
                       } else {
                           resp.body = std::move(body);
                       }
                   } else {
                       resp.body = std::move(body);
                   }
                   resp.url               = copy.url;
                   resp.post_data         = copy.post_data;
                   resp.content_type      = copy.content_type;
                   resp.user_agent        = copy.user_agent;
                   resp.rc_callback       = copy.rc_callback;
                   resp.rc_callback_data  = copy.rc_callback_data;
                   resp.is_award          = copy.is_award;
                   resp.is_game_sets      = copy.is_game_sets;
                   resp.is_offline_replay = copy.is_offline_replay;
                   resp.generation        = copy.generation;
                   host_resp_queue_.push_back(std::move(resp));
               });
#endif
}

#ifndef GEMOS_RA_HOST_TEST
void RetroAchievementsClient::http_worker_entry(void* arg) {
    auto* self = static_cast<RetroAchievementsClient*>(arg);
    self->http_worker_loop();
    self->http_task_.store(nullptr, std::memory_order_release);
    vTaskDelete(nullptr);
}

void RetroAchievementsClient::http_worker_loop() {
    while (!stop_worker_.load(std::memory_order_acquire)) {
        PendingHttpReq* req = nullptr;
        if (xQueueReceive(req_queue_, &req, pdMS_TO_TICKS(250)) != pdTRUE) continue;
        if (!req) break;

        const bool track_award = (req->is_award || req->is_offline_replay);
        auto* resp = new (std::nothrow) CompletedHttpResp{};
        if (!resp) {
            RA_LOGW("RA HTTP response alloc failed (free=%u, largest=%u)",
                    static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            if (track_award) {
                append_offline_unlock(req->url, req->post_data, req->content_type, req->user_agent);
            }
            dec_in_flight(track_award);
            delete req;
            continue;
        }
        resp->url               = req->url;
        resp->post_data         = req->post_data;
        resp->content_type      = req->content_type;
        resp->user_agent        = req->user_agent;
        resp->rc_callback       = req->rc_callback;
        resp->rc_callback_data  = req->rc_callback_data;
        resp->is_award          = req->is_award;
        resp->is_game_sets      = req->is_game_sets;
        resp->is_offline_replay = req->is_offline_replay;
        resp->generation        = req->generation;

        perform_esp_http(*req, *resp);
        delete req;

        if (!resp_queue_ || xQueueSend(resp_queue_, &resp, pdMS_TO_TICKS(500)) != pdTRUE) {
            if (!resp->tmp_file.empty()) std::remove(resp->tmp_file.c_str());
            if (track_award && resp->http_status != 200) {
                append_offline_unlock(resp->url, resp->post_data, resp->content_type, resp->user_agent);
            }
            dec_in_flight(track_award);
            delete resp;
        } else if (TaskHandle_t ui = notify_task_.load(std::memory_order_acquire)) {
            xTaskNotifyGive(ui);
        }
    }
}

void RetroAchievementsClient::perform_esp_http(const PendingHttpReq& req, CompletedHttpResp& out) {
    auto set_client_err = [&](int code, const char* msg) {
        out.http_status = code;
        out.body        = msg ? msg : "Network error";
        out.tmp_file.clear();
    };

    if (!wifi_ || !wifi_->is_enabled() || !wifi_->has_credentials()) {
        set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "Wi-Fi disabled");
        return;
    }

    // Hold a network lease BEFORE waking so poll_idle_park() can never race with connecting
    ScopedWifiLease lease(*wifi_);
    if (!wifi_->is_connected()) {
        // Reclaim transient UI/menu RAM BEFORE esp_wifi_start() allocates DMA buffers,
        // preventing "Wi-Fi wake failed (low RAM)" when waking cold mid-game.
        constexpr size_t kMinWakeFree    = 52 * 1024;
        constexpr size_t kMinWakeLargest = 20 * 1024;
        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < kMinWakeFree ||
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < kMinWakeLargest) {
            ram_reclaim_requested_.store(true, std::memory_order_release);
            if (TaskHandle_t ui = notify_task_.load(std::memory_order_acquire)) {
                xTaskNotifyGive(ui);
            }
            for (int w = 0; w < 6 && !stop_worker_.load(std::memory_order_acquire); ++w) {
                vTaskDelay(pdMS_TO_TICKS(40));
                if (!ram_reclaim_requested_.load(std::memory_order_acquire) ||
                    (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= kMinWakeFree &&
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= kMinWakeLargest)) {
                    break;
                }
            }
        }
        if (!wifi_->wake_and_wait(12000, [&]() { return stop_worker_.load(std::memory_order_acquire); })) {
            const esp_err_t werr = wifi_->last_wake_error();
            if (werr == ESP_ERR_NO_MEM) {
                set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "Wi-Fi wake failed (low RAM)");
            } else {
                set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "Wi-Fi connect timeout");
            }
            return;
        }
    }

    // Match scraper.cpp's hardware-verified mbedTLS thresholds (CONFIG_MBEDTLS_DYNAMIC_BUFFER=y
    // needs a 16 KiB single contiguous block for TLS RX record, NOT 30 KiB) and wait briefly
    // for transient heap pressure to clear before failing.
    constexpr size_t kMinFree    = 38 * 1024;
    constexpr size_t kMinLargest = 18 * 1024;
    size_t free_now    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    for (int wait_it = 0;
         wait_it < 16 && (free_now < kMinFree || largest_now < kMinLargest) &&
         !stop_worker_.load(std::memory_order_acquire);
         ++wait_it) {
        if (wait_it == 0 || wait_it == 4) {
            ram_reclaim_requested_.store(true, std::memory_order_release);
            if (TaskHandle_t ui = notify_task_.load(std::memory_order_acquire)) {
                xTaskNotifyGive(ui);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(150));
        free_now    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        largest_now = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    }
    if (free_now < kMinFree || largest_now < kMinLargest) {
        char msg[64]{};
        std::snprintf(msg, sizeof(msg), "Low RAM (%u/%uKB)",
                      static_cast<unsigned>(free_now / 1024u),
                      static_cast<unsigned>(largest_now / 1024u));
        RA_LOGW("RA HTTP deferred due to low SRAM (free=%u, largest=%u, need_free=%u, need_largest=%u)",
                static_cast<unsigned>(free_now),
                static_cast<unsigned>(largest_now),
                static_cast<unsigned>(kMinFree),
                static_cast<unsigned>(kMinLargest));
        set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, msg);
        return;
    }

    // Keep chunk buffer on heap (not task stack!) so mbedTLS handshake has the full 10 KiB stack
    std::unique_ptr<uint8_t[]> chunk(new (std::nothrow) uint8_t[1024]);
    if (!chunk) {
        set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "Low RAM (chunk)");
        return;
    }

    // Retry once on transient TLS/network failures (rcheevos does not auto-retry fetch_game_sets)
    for (int attempt = 0; attempt < 2 && !stop_worker_.load(std::memory_order_acquire); ++attempt) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            if (stop_worker_.load(std::memory_order_acquire)) break;
            if (!wifi_->is_connected()) {
                if (!wifi_->wake_and_wait(8000, [&]() { return stop_worker_.load(std::memory_order_acquire); })) {
                    set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "Wi-Fi lost");
                    return;
                }
            }
        }

        out.body.clear();
        out.tmp_file.clear();

        esp_http_client_config_t cfg{};
        cfg.url               = req.url.c_str();
        cfg.method            = req.post_data.empty() ? HTTP_METHOD_GET : HTTP_METHOD_POST;
        cfg.timeout_ms        = 20000;
        cfg.buffer_size       = req.is_game_sets ? 4096 : 2048;
        cfg.buffer_size_tx    = 1024;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.addr_type         = HTTP_ADDR_TYPE_INET;
        cfg.user_agent        = req.user_agent.c_str();

        esp_http_client_handle_t h = esp_http_client_init(&cfg);
        if (!h) {
            set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "HTTP init failed");
            continue;
        }
        if (!req.post_data.empty()) {
            esp_http_client_set_header(h, "Content-Type",
                req.content_type.empty() ? "application/x-www-form-urlencoded" : req.content_type.c_str());
        }

        esp_err_t err = esp_http_client_open(h, static_cast<int>(req.post_data.size()));
        if (err != ESP_OK) {
            char msg[64]{};
            std::snprintf(msg, sizeof(msg), "HTTPS open: %s", esp_err_to_name(err));
            RA_LOGW("RA HTTP open failed (attempt %d: %s, free=%u, largest=%u)",
                    attempt + 1, esp_err_to_name(err),
                    static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            esp_http_client_cleanup(h);
            set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, msg);
            continue;
        }

        if (!req.post_data.empty()) {
            int written = esp_http_client_write(h, req.post_data.data(), static_cast<int>(req.post_data.size()));
            if (written < 0) {
                RA_LOGW("RA HTTP write failed (attempt %d)", attempt + 1);
                esp_http_client_close(h);
                esp_http_client_cleanup(h);
                set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "HTTPS write failed");
                continue;
            }
        }

        const int64_t hdr_len = esp_http_client_fetch_headers(h);
        const int status = esp_http_client_get_status_code(h);
        if (hdr_len < 0 || status <= 0) {
            RA_LOGW("RA HTTP headers failed (attempt %d: hdr=%lld, status=%d)",
                    attempt + 1, static_cast<long long>(hdr_len), status);
            esp_http_client_close(h);
            esp_http_client_cleanup(h);
            set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "HTTPS header timeout");
            continue;
        }
        out.http_status = status;

        // Stream response: keep tiny responses (<= 8 KiB) in RAM, spill larger ones (e.g.
        // r=achievementsets JSON) to a unique temp file on SD so TLS socket closes and frees
        // ~45 KiB mbedTLS RAM before compacting & parsing (and never clobbers a parked held_set_!).
        std::string raw_path, comp_path;
        FILE* tmp_fp = nullptr;
        size_t total = 0;
        bool read_err = false;
        int eagain_retries = 0;
        while (!stop_worker_.load(std::memory_order_acquire)) {
            int n = esp_http_client_read(h, reinterpret_cast<char*>(chunk.get()), 1024);
            if (n == -ESP_ERR_HTTP_EAGAIN) {
                if (++eagain_retries <= 3) continue;
                read_err = true;
                break;
            }
            eagain_retries = 0;
            if (n < 0) {
                read_err = true;
                break;
            }
            if (n == 0) break;
            if (!tmp_fp && total + static_cast<size_t>(n) > RA_INLINE_MAX_B) {
                make_ra_tmp_paths(raw_path, comp_path);
                tmp_fp = std::fopen(raw_path.c_str(), "wb");
                if (!tmp_fp) {
                    RA_LOGW("RA HTTP SD spill fopen failed (%s); aborting oversized read", raw_path.c_str());
                    read_err = true;
                    break;
                }
                if (!out.body.empty()) {
                    if (std::fwrite(out.body.data(), 1, out.body.size(), tmp_fp) != out.body.size()) {
                        read_err = true;
                        break;
                    }
                    out.body.clear();
                    out.body.shrink_to_fit();
                }
            }
            if (tmp_fp) {
                if (std::fwrite(chunk.get(), 1, static_cast<size_t>(n), tmp_fp) != static_cast<size_t>(n)) {
                    read_err = true;
                    break;
                }
            } else {
                out.body.append(reinterpret_cast<const char*>(chunk.get()), static_cast<size_t>(n));
            }
            total += static_cast<size_t>(n);
        }

        const bool complete = esp_http_client_is_complete_data_received(h);
        // Close & free mbedTLS immediately!
        esp_http_client_close(h);
        esp_http_client_cleanup(h);

        if (read_err || stop_worker_.load(std::memory_order_acquire) || (!complete && hdr_len > 0)) {
            if (tmp_fp) {
                std::fclose(tmp_fp);
                std::remove(raw_path.c_str());
            }
            RA_LOGW("RA HTTP read incomplete (attempt %d: err=%d complete=%d total=%u)",
                    attempt + 1, read_err ? 1 : 0, complete ? 1 : 0, static_cast<unsigned>(total));
            set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "HTTPS read failed");
            continue;
        }

        chunk.reset();
        if (tmp_fp) {
            const bool flush_ok = (std::fflush(tmp_fp) == 0) && !std::ferror(tmp_fp);
            const bool close_ok = (std::fclose(tmp_fp) == 0);
            if (!flush_ok || !close_ok) {
                std::remove(raw_path.c_str());
                set_client_err(RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR, "SD write failed");
                continue;
            }
            if (compact_ra_patch_file(raw_path, comp_path)) {
                struct stat st{};
                const long comp_sz = (stat(comp_path.c_str(), &st) == 0) ? static_cast<long>(st.st_size) : -1;
                RA_LOGI("RA compacted response: %u -> %ld B", static_cast<unsigned>(total), comp_sz);
                std::remove(raw_path.c_str());
                out.tmp_file = comp_path;
            } else {
                std::remove(comp_path.c_str());
                out.tmp_file = raw_path;
            }
        }
        return;
    }
}
#endif

void RetroAchievementsClient::append_offline_unlock(const std::string& url,
                                                    const std::string& post_data,
                                                    const std::string& content_type,
                                                    const std::string& user_agent) {
#ifndef GEMOS_RA_HOST_TEST
    mkdir("/sdcard/system", 0775);
#endif
    const std::string esc_post = q_escape(post_data);
    // Deduplicate against existing queued entries (rcheevos performs its own retry on failure)
    if (FILE* rf = std::fopen(RA_OFFLINE_Q_PATH, "rb")) {
        std::unique_ptr<char[]> heap_line(new (std::nothrow) char[1024]);
        char stack_line[256];
        char*  line     = heap_line ? heap_line.get() : stack_line;
        size_t line_cap = heap_line ? 1024u           : sizeof(stack_line);
        bool dup = false;
        while (std::fgets(line, static_cast<int>(line_cap), rf)) {
            std::string s = trim_line(line);
            size_t t1 = s.find('\t');
            size_t t2 = (t1 != std::string::npos) ? s.find('\t', t1 + 1) : std::string::npos;
            if (t1 != std::string::npos && t2 != std::string::npos) {
                if (s.compare(t1 + 1, t2 - t1 - 1, esc_post) == 0) {
                    dup = true;
                    break;
                }
            }
        }
        std::fclose(rf);
        if (dup) return;
    }

    FILE* f = std::fopen(RA_OFFLINE_Q_PATH, "ab");
    if (!f) return;
    std::fprintf(f, "%s\t%s\t%s\t%s\n",
                 q_escape(url).c_str(),
                 esc_post.c_str(),
                 q_escape(content_type).c_str(),
                 q_escape(user_agent).c_str());
    std::fclose(f);
    ++pending_queue_count_;
}

void RetroAchievementsClient::refresh_offline_queue_count() {
    pending_queue_count_ = 0;
    FILE* f = std::fopen(RA_OFFLINE_Q_PATH, "rb");
    if (!f) return;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        if (line[0] != '\0' && line[0] != '\n' && line[0] != '\r') {
            ++pending_queue_count_;
            // Skip remainder of long line without counting twice
            while (std::strchr(line, '\n') == nullptr && std::fgets(line, sizeof(line), f)) {}
        }
    }
    std::fclose(f);
}

void RetroAchievementsClient::flush_offline_queue() {
    std::unique_ptr<char[]> heap_line(new (std::nothrow) char[1024]);
    if (!heap_line) return; // Defer flush until 1 KiB buffer fits so long records are never split/lost
    FILE* f = std::fopen(RA_OFFLINE_Q_PATH, "rb");
    if (!f) {
        pending_queue_count_ = 0;
        return;
    }
    std::vector<PendingHttpReq> items;
    while (std::fgets(heap_line.get(), 1024, f)) {
        std::string s = trim_line(heap_line.get());
        if (s.empty()) continue;
        size_t t1 = s.find('\t');
        size_t t2 = (t1 != std::string::npos) ? s.find('\t', t1 + 1) : std::string::npos;
        size_t t3 = (t2 != std::string::npos) ? s.find('\t', t2 + 1) : std::string::npos;
        if (t1 == std::string::npos || t2 == std::string::npos || t3 == std::string::npos) continue;
        PendingHttpReq r{};
        r.url               = q_unescape(s.substr(0, t1));
        r.post_data         = q_unescape(s.substr(t1 + 1, t2 - t1 - 1));
        r.content_type      = q_unescape(s.substr(t2 + 1, t3 - t2 - 1));
        r.user_agent        = q_unescape(s.substr(t3 + 1));
        r.is_offline_replay = true;
        items.push_back(std::move(r));
    }
    std::fclose(f);
    std::remove(RA_OFFLINE_Q_PATH);
    pending_queue_count_ = 0;

    for (auto& it : items) {
        auto* req = new (std::nothrow) PendingHttpReq(it);
        if (req) {
            enqueue_http_request(req);
        } else {
            append_offline_unlock(it.url, it.post_data, it.content_type, it.user_agent);
        }
    }
}

void RetroAchievementsClient::push_toast(RaToastKind kind,
                                         const std::string& title,
                                         const std::string& sub,
                                         uint32_t points,
                                         uint32_t duration_ms) {
    if (toast_queue_.size() >= 8) toast_queue_.pop_front();
    toast_queue_.push_back({kind, title, sub, points, duration_ms});
}

bool RetroAchievementsClient::pop_toast(RaToast& out_toast) {
    if (toast_queue_.empty()) return false;
    out_toast = std::move(toast_queue_.front());
    toast_queue_.pop_front();
    return true;
}

RaGameSummary RetroAchievementsClient::game_summary() const {
    RaGameSummary s{};
    s.active          = session_active_;
    s.loading         = game_loading_;
    s.identified      = game_identified_;
    s.offline_pending = (pending_queue_count_ > 0);
    s.console_id      = active_profile_.console_id;
    s.rom_hash        = active_rom_hash_;
    s.status_text     = session_status_;
    s.core_name       = active_profile_.core_name;

    if (client_ && game_identified_) {
        if (const auto* g = rc_client_get_game_info(client_)) {
            s.game_id    = g->id;
            s.game_title = g->title ? g->title : "";
        }
        rc_client_user_game_summary_t sum{};
        rc_client_get_user_game_summary(client_, &sum);
        s.num_core        = sum.num_core_achievements;
        s.num_unlocked    = sum.num_unlocked_achievements;
        s.points_core     = sum.points_core;
        s.points_unlocked = sum.points_unlocked;

        if (rc_client_has_rich_presence(client_)) {
            char rp[128]{};
            rc_client_get_rich_presence_message(client_, rp, sizeof(rp));
            s.rich_presence = rp;
        }
    }
    return s;
}

// RetroAchievements servers inject synthetic warning achievements (e.g. 101000001 "Warning:
// Unknown Emulator") for unregistered softcore-only clients. rcheevos already excludes IDs >=
// RC_CLIENT_ACHIEVEMENT_WARNING_ID (101000001) from game summaries and server award submissions;
// filter them out of the UI list and unlock popups too so casual play stays clean.
static constexpr uint32_t kRaWarningAchievementId = 101000001u;

namespace {
void hydrate_achievement_meta(const rc_client_achievement_t* ach,
                              uint16_t meta_idx,
                              FILE* meta_fp,
                              std::string& out_title,
                              std::string& out_desc) {
    out_title = (ach && ach->title) ? ach->title : "";
    out_desc  = (ach && ach->description) ? ach->description : "";
    if (!ach || (!out_title.empty() && !out_desc.empty())) return;

    rc_client_sd_meta_record_t rec{};
    bool ok = false;
    if (meta_fp && meta_idx != 0xFFFFu) {
        const long off = static_cast<long>(meta_idx) * static_cast<long>(sizeof(rec));
        if (std::fseek(meta_fp, off, SEEK_SET) == 0 &&
            std::fread(&rec, sizeof(rec), 1, meta_fp) == 1 &&
            rec.id == ach->id) {
            rec.title[sizeof(rec.title) - 1]             = '\0';
            rec.description[sizeof(rec.description) - 1] = '\0';
            ok = true;
        }
    }
    if (!ok && meta_idx != 0xFFFFu) {
        ok = (rc_client_read_sd_meta(meta_idx, &rec) != 0 && rec.id == ach->id);
    }
    if (!ok) {
        ok = (rc_client_find_sd_meta_by_id(ach->id, &rec) != 0);
    }
    if (ok) {
        if (out_title.empty() && rec.title[0])       out_title = rec.title;
        if (out_desc.empty() && rec.description[0])  out_desc  = rec.description;
    }
    if (out_title.empty()) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "Achievement #%lu", static_cast<unsigned long>(ach->id));
        out_title = buf;
    }
}
} // namespace

size_t RetroAchievementsClient::achievement_count() const {
    if (!client_ || !game_identified_) return 0;
    return static_cast<size_t>(rc_client_count_core_achievements(client_));
}

std::vector<RaAchievementEntry> RetroAchievementsClient::read_achievements_window(size_t start,
                                                                                  size_t max_count) const {
    std::vector<RaAchievementEntry> out;
    if (!client_ || !game_identified_ || max_count == 0) return out;

    constexpr size_t kMaxPage = 16u;
    const size_t want = std::min(max_count, kMaxPage);
    const rc_client_achievement_t* items[kMaxPage]{};
    uint16_t meta_idx[kMaxPage]{};

    const uint32_t got = rc_client_get_core_achievements_page(
        client_, static_cast<uint32_t>(start), static_cast<uint32_t>(want), items, meta_idx);
    if (got == 0) return out;

    bool need_sd = false;
    for (uint32_t i = 0; i < got; ++i) {
        if (items[i] && ((!items[i]->title || !items[i]->title[0]) ||
                         (!items[i]->description || !items[i]->description[0]))) {
            need_sd = true;
            break;
        }
    }
    FILE* meta_fp = need_sd ? std::fopen(rc_client_get_sd_meta_path(), "rb") : nullptr;

    out.reserve(got);
    for (uint32_t i = 0; i < got; ++i) {
        const rc_client_achievement_t* ach = items[i];
        if (!ach || ach->id >= kRaWarningAchievementId) continue;
        RaAchievementEntry e{};
        e.id                = ach->id;
        e.points            = ach->points;
        hydrate_achievement_meta(ach, meta_idx[i], meta_fp, e.title, e.description);
        e.measured_progress = ach->measured_progress;
        e.unlocked          = (ach->unlocked != RC_CLIENT_ACHIEVEMENT_UNLOCKED_NONE);
        e.missable          = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_MISSABLE);
        e.progression       = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_PROGRESSION);
        e.win_condition     = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_WIN);
        e.unsupported       = (!e.unlocked && ach->state == RC_CLIENT_ACHIEVEMENT_STATE_DISABLED);
        out.push_back(std::move(e));
    }
    if (meta_fp) std::fclose(meta_fp);
    return out;
}

std::vector<RaAchievementEntry> RetroAchievementsClient::list_achievements() const {
    std::vector<RaAchievementEntry> out;
    if (!client_ || !game_identified_) return out;

    rc_client_achievement_list_t* list = rc_client_create_achievement_list(
        client_, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_PROGRESS);
    if (!list) return out;

    for (uint32_t b = 0; b < list->num_buckets; ++b) {
        const auto& bucket = list->buckets[b];
        for (uint32_t a = 0; a < bucket.num_achievements; ++a) {
            const rc_client_achievement_t* ach = bucket.achievements[a];
            if (!ach || ach->id >= kRaWarningAchievementId) continue;
            RaAchievementEntry e{};
            e.id                = ach->id;
            e.points            = ach->points;
            hydrate_achievement_meta(ach, 0xFFFFu, nullptr, e.title, e.description);
            e.measured_progress = ach->measured_progress;
            e.unlocked          = (ach->unlocked != RC_CLIENT_ACHIEVEMENT_UNLOCKED_NONE);
            e.missable          = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_MISSABLE);
            e.progression       = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_PROGRESSION);
            e.win_condition     = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_WIN);
            e.unsupported       = (!e.unlocked && ach->state == RC_CLIENT_ACHIEVEMENT_STATE_DISABLED);
            out.push_back(std::move(e));
        }
    }
    rc_client_destroy_achievement_list(list);
    return out;
}

void RetroAchievementsClient::release_idle_worker() {
    if (in_flight_http_ == 0 && !game_loading_ && auth_state_ != RaAuthState::SigningIn) {
        last_http_done_ms_ = 0;
    }
#ifndef GEMOS_RA_HOST_TEST
    if (in_flight_http_ == 0 && !game_loading_ &&
        auth_state_ != RaAuthState::SigningIn &&
        http_task_.load(std::memory_order_acquire) != nullptr) {
        stop_http_worker();
        // Allow Core 0 IDLE task to immediately reclaim the deleted 10 KiB ra_http stack
        vTaskDelay(pdMS_TO_TICKS(25));
    }
#endif
}

std::vector<RaAchievementView> RetroAchievementsClient::list_achievements_view() const {
    std::vector<RaAchievementView> out;
    if (!client_ || !game_identified_) return out;

    rc_client_achievement_list_t* list = rc_client_create_achievement_list(
        client_, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_PROGRESS);
    if (!list) return out;

    size_t total = 0;
    for (uint32_t b = 0; b < list->num_buckets; ++b) {
        const auto& bucket = list->buckets[b];
        for (uint32_t a = 0; a < bucket.num_achievements; ++a) {
            const rc_client_achievement_t* ach = bucket.achievements[a];
            if (ach && ach->id < kRaWarningAchievementId) ++total;
        }
    }
#ifndef GEMOS_RA_HOST_TEST
    // Under -fno-exceptions, std::vector::reserve() aborts if allocation fails: verify headroom first
    const size_t need_bytes = total * sizeof(RaAchievementView);
    if (total > 0 &&
        (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < need_bytes + 8192u ||
         heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < need_bytes + 1024u)) {
        RA_LOGW("list_achievements_view: low SRAM (%u/%u B) for %u items",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(total));
        rc_client_destroy_achievement_list(list);
        return out;
    }
#endif
    out.reserve(total);

    for (uint32_t b = 0; b < list->num_buckets; ++b) {
        const auto& bucket = list->buckets[b];
        for (uint32_t a = 0; a < bucket.num_achievements; ++a) {
            const rc_client_achievement_t* ach = bucket.achievements[a];
            if (!ach || ach->id >= kRaWarningAchievementId) continue;
            RaAchievementView v{};
            v.id                = ach->id;
            v.points            = ach->points;
            v.title             = ach->title ? ach->title : "";
            v.description       = ach->description ? ach->description : "";
            v.measured_progress = ach->measured_progress;
            v.unlocked          = (ach->unlocked != RC_CLIENT_ACHIEVEMENT_UNLOCKED_NONE);
            v.missable          = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_MISSABLE);
            v.progression       = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_PROGRESSION);
            v.win_condition     = (ach->type == RC_CLIENT_ACHIEVEMENT_TYPE_WIN);
            v.unsupported       = (!v.unlocked && ach->state == RC_CLIENT_ACHIEVEMENT_STATE_DISABLED);
            out.push_back(v);
        }
    }
    rc_client_destroy_achievement_list(list);
    return out;
}

// --- rcheevos Static Callbacks ---

uint32_t RetroAchievementsClient::rc_read_memory_cb(uint32_t address,
                                                    uint8_t* buffer,
                                                    uint32_t num_bytes,
                                                    rc_client_t* client) {
    auto* self = static_cast<RetroAchievementsClient*>(rc_client_get_userdata(client));
    if (!self) return 0;
    return self->reader_.read_memory(address, buffer, num_bytes);
}

void RetroAchievementsClient::rc_server_call_cb(const rc_api_request_t* request,
                                                void (*callback)(const rc_api_server_response_t*, void*),
                                                void* callback_data,
                                                rc_client_t* client) {
    auto* self = static_cast<RetroAchievementsClient*>(rc_client_get_userdata(client));
    if (!self || !request || !request->url) return;

    const char* post_cstr = request->post_data ? request->post_data : "";
#ifndef GEMOS_RA_HOST_TEST
    // Keep Wi-Fi parked during gameplay (Option 5): periodic 2-minute r=ping rich-presence
    // heartbeats must NOT wake the radio or spawn the 10 KiB ra_http stack when parked.
    // Real achievement unlocks (r=awardachievement) ALWAYS wake Wi-Fi and sync immediately!
    const bool is_ping = (std::strstr(post_cstr, "r=ping") != nullptr ||
                          std::strstr(request->url, "r=ping") != nullptr);
    if (is_ping && (!self->wifi_ || !self->wifi_->is_connected())) {
        static constexpr const char kOkBody[] = "{\"Success\":true}";
        rc_api_server_response_t srv{};
        srv.http_status_code = 200;
        srv.body             = kOkBody;
        srv.body_length      = sizeof(kOkBody) - 1u;
        if (callback) callback(&srv, callback_data);
        return;
    }
#endif

    auto* req = new (std::nothrow) PendingHttpReq{};
    if (!req) {
        rc_api_server_response_t srv{};
        srv.http_status_code = RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
        srv.body             = "";
        srv.body_length      = 0;
        if (callback) callback(&srv, callback_data);
        return;
    }
    req->url              = request->url;
    req->post_data        = post_cstr;
    req->content_type     = request->content_type ? request->content_type : "";
    req->user_agent       = self->build_user_agent();
    req->rc_callback      = reinterpret_cast<void*>(callback);
    req->rc_callback_data = callback_data;
    req->is_award         = (req->post_data.find("r=awardachievement") != std::string::npos ||
                             req->url.find("r=awardachievement") != std::string::npos);
    req->is_game_sets     = (req->post_data.find("r=achievementsets") != std::string::npos ||
                             req->url.find("r=achievementsets") != std::string::npos);
    req->generation       = self->http_gen_;
    self->enqueue_http_request(req);
}

void RetroAchievementsClient::rc_event_handler_cb(const rc_client_event_t* event, rc_client_t* client) {
    auto* self = static_cast<RetroAchievementsClient*>(rc_client_get_userdata(client));
    if (self && event) self->handle_event(event);
}

void RetroAchievementsClient::rc_log_message_cb(const char* message, const rc_client_t* /*client*/) {
    if (message) RA_LOGI("rcheevos: %s", message);
}

uint64_t RetroAchievementsClient::rc_get_time_ms_cb(const rc_client_t* /*client*/) {
    return static_cast<uint64_t>(now_millis());
}

void RetroAchievementsClient::rc_login_cb(int result, const char* error_message, rc_client_t* client, void* userdata) {
    auto* self = static_cast<RetroAchievementsClient*>(userdata);
    if (!self && client) self = static_cast<RetroAchievementsClient*>(rc_client_get_userdata(client));
    if (self) self->handle_login_result(result, error_message);
}

void RetroAchievementsClient::rc_load_game_cb(int result, const char* error_message, rc_client_t* client, void* userdata) {
    auto* self = static_cast<RetroAchievementsClient*>(userdata);
    if (!self && client) self = static_cast<RetroAchievementsClient*>(rc_client_get_userdata(client));
    if (self) self->handle_load_game_result(result, error_message);
}

void RetroAchievementsClient::rc_change_media_cb(int result, const char* error_message, rc_client_t* /*client*/, void* userdata) {
    auto* self = static_cast<RetroAchievementsClient*>(userdata);
    if (!self) return;
    ++self->game_gen_;
    if (result == RC_OK) {
        self->push_toast(RaToastKind::Info, "RetroAchievements", "Disc recognized (Softcore)", 0, 3000);
    } else if (error_message && error_message[0]) {
        self->push_toast(RaToastKind::Warning, "RetroAchievements", error_message, 0, 3500);
    }
}

void RetroAchievementsClient::handle_login_result(int result, const char* error_message) {
    if (result == RC_OK) {
        const auto* u = rc_client_get_user_info(client_);
        if (u) {
            cfg_.username        = u->username ? u->username : cfg_.username;
            cfg_.token           = u->token ? u->token : cfg_.token;
            user_display_name_   = u->display_name ? u->display_name : cfg_.username;
            user_score_softcore_ = u->score_softcore;
            save_config_nvs();
        }
        auth_state_ = RaAuthState::SignedIn;
        auth_msg_   = "Signed in (Softcore)";
        RA_LOGI("RA login ok: %s (%lu softcore pts)",
                user_display_name_.c_str(), static_cast<unsigned long>(user_score_softcore_));

        if (pending_queue_count_ > 0) flush_offline_queue();

        if (waiting_login_for_game_ && session_active_ && !pending_game_hash_.empty()) {
            waiting_login_for_game_ = false;
            std::string h = pending_game_hash_;
            pending_game_hash_.clear();
            ++game_gen_;
            rc_client_begin_load_game(client_, h.c_str(), rc_load_game_cb, this);
        }
    } else {
        auth_state_ = RaAuthState::Error;
        auth_msg_   = (error_message && error_message[0]) ? error_message : "Login failed";
        RA_LOGW("RA login failed (%d): %s", result, auth_msg_.c_str());
        if (waiting_login_for_game_) {
            waiting_login_for_game_ = false;
            game_loading_           = false;
            session_status_         = auth_msg_;
            push_toast(RaToastKind::Warning, "RA Offline", auth_msg_, 0, 3500);
        }
    }

    if (login_cb_) {
        auto cb = std::move(login_cb_);
        login_cb_ = {};
        cb(result == RC_OK, auth_msg_);
    }
}

void RetroAchievementsClient::handle_load_game_result(int result, const char* error_message) {
    game_loading_ = false;
    ++game_gen_;
    if (!session_active_) return;

    const auto* g = (result == RC_OK) ? rc_client_get_game_info(client_) : nullptr;
    const bool unrecognized = (result == RC_NO_GAME_LOADED) || (result == RC_OK && (!g || g->id == 0));

    if (unrecognized && !fallback_rom_hash_.empty()) {
        // Padded GBA flashcart fallback: defer trimmed power-of-2 MD5 hash load until callback unwinds
        std::string fb = std::move(fallback_rom_hash_);
        fallback_rom_hash_.clear();
        active_rom_hash_       = fb;
        game_loading_          = true;
        pending_fallback_load_ = true;
        session_status_        = "Identifying game...";
        RA_LOGI("RA primary cart hash unrecognized; queuing trimmed fallback hash=%s", active_rom_hash_.c_str());
        return;
    }

    if (result == RC_OK) {
        if (g && g->id != 0) {
            game_identified_ = true;
            rc_client_user_game_summary_t sum{};
            rc_client_get_user_game_summary(client_, &sum);
            char sub[96]{};
            if (sum.num_core_achievements > 0) {
                std::snprintf(sub, sizeof(sub), "Softcore • %lu/%lu (%lu pts)",
                              static_cast<unsigned long>(sum.num_unlocked_achievements),
                              static_cast<unsigned long>(sum.num_core_achievements),
                              static_cast<unsigned long>(sum.points_unlocked));
            } else {
                std::snprintf(sub, sizeof(sub), "Softcore • No achievements yet");
            }
            session_status_ = sub;
            push_toast(RaToastKind::Info, g->title ? g->title : "RetroAchievements", sub, 0, 4200);
            RA_LOGI("RA game loaded: id=%lu title=%s (%s)",
                    static_cast<unsigned long>(g->id), g->title ? g->title : "", sub);
        } else {
            game_identified_ = false;
            session_status_  = "Game not recognized by RA";
            push_toast(RaToastKind::Warning, "RetroAchievements", session_status_, 0, 3200);
        }
    } else {
        game_identified_ = false;
        session_status_  = (error_message && error_message[0]) ? error_message : "Failed to load RA set";
        push_toast(RaToastKind::Warning, "RetroAchievements", session_status_, 0, 3500);
        RA_LOGW("RA load game failed (%d): %s", result, session_status_.c_str());
    }
}

void RetroAchievementsClient::handle_event(const rc_client_event_t* event) {
    switch (event->type) {
        case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
            if (event->achievement) {
                if (event->achievement->id >= kRaWarningAchievementId) {
                    RA_LOGI("RA suppressed server warning achievement %u: %s",
                            static_cast<unsigned>(event->achievement->id),
                            event->achievement->title ? event->achievement->title : "");
                    break;
                }
                ++game_gen_;
                std::string title, desc;
                hydrate_achievement_meta(event->achievement, 0xFFFFu, nullptr, title, desc);
                if (title.empty()) title = "Achievement Unlocked!";
                push_toast(RaToastKind::Unlock, title, desc, event->achievement->points, 5000);
                user_score_softcore_ += event->achievement->points;
                if (cfg_.unlock_haptic && haptic_cb_) haptic_cb_();
                RA_LOGI("RA UNLOCKED (Softcore): %s (+%lu pts)",
                        title.c_str(), static_cast<unsigned long>(event->achievement->points));
            }
            break;

        case RC_CLIENT_EVENT_GAME_COMPLETED:
        case RC_CLIENT_EVENT_SUBSET_COMPLETED:
            if (const auto* g = rc_client_get_game_info(client_)) {
                push_toast(RaToastKind::Mastered, "Completed! (Softcore)",
                           g->title ? g->title : "All achievements earned", 0, 5500);
                if (cfg_.unlock_haptic && haptic_cb_) haptic_cb_();
            }
            break;

        case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_SHOW:
        case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_UPDATE:
            if (cfg_.progress_hud && event->achievement &&
                event->achievement->id < kRaWarningAchievementId) {
                const bool same_ach = (progress_state_.visible &&
                                       progress_state_.achievement_id == event->achievement->id &&
                                       !progress_state_.title.empty());
                progress_state_.visible        = true;
                progress_state_.achievement_id = event->achievement->id;
                if (!same_ach) {
                    std::string title, desc;
                    hydrate_achievement_meta(event->achievement, 0xFFFFu, nullptr, title, desc);
                    progress_state_.title = std::move(title);
                }
                progress_state_.progress_text  = event->achievement->measured_progress;
                progress_state_.percent        = event->achievement->measured_percent;
            }
            break;

        case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_HIDE:
            progress_state_ = {};
            break;

        case RC_CLIENT_EVENT_ACHIEVEMENT_CHALLENGE_INDICATOR_SHOW:
            if (cfg_.progress_hud && event->achievement &&
                event->achievement->id < kRaWarningAchievementId) {
                const bool same_ach = (challenge_state_.visible &&
                                       challenge_state_.achievement_id == event->achievement->id &&
                                       !challenge_state_.title.empty());
                challenge_state_.visible        = true;
                challenge_state_.achievement_id = event->achievement->id;
                if (!same_ach) {
                    std::string title, desc;
                    hydrate_achievement_meta(event->achievement, 0xFFFFu, nullptr, title, desc);
                    challenge_state_.title = std::move(title);
                }
            }
            break;

        case RC_CLIENT_EVENT_ACHIEVEMENT_CHALLENGE_INDICATOR_HIDE:
            challenge_state_ = {};
            break;

        case RC_CLIENT_EVENT_DISCONNECTED:
            push_toast(RaToastKind::Warning, "RA Disconnected", "Unlock queued for sync", 0, 3500);
            break;

        case RC_CLIENT_EVENT_RECONNECTED:
            push_toast(RaToastKind::Info, "RA Reconnected", "Pending unlocks synced!", 0, 3200);
            break;

        case RC_CLIENT_EVENT_SERVER_ERROR:
            if (event->server_error && event->server_error->error_message) {
                push_toast(RaToastKind::Warning, "RA Server Error", event->server_error->error_message, 0, 3500);
            }
            break;

        default:
            break;
    }
}

} // namespace gamebub::net
