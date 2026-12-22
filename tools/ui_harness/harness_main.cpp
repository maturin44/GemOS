#include "ui/menu_renderer.hpp"
#include "ui/font8x8.hpp"
#include "ui/font_unicode.hpp"
#include "ui/i18n.hpp"
#include "ui/ui_theme.hpp"
#include "version.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <png.h>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
using namespace gamebub;
using namespace gamebub::ui;

// -----------------------------------------------------------------------------
// Text Draw Capture & Pixel-Accurate Layout Auditor
// -----------------------------------------------------------------------------

struct TextDraw {
    int         x{0};
    int         y{0};
    std::string text;
    int         max_px{0};   // >0: draw_text[_px]/draw_char, -4: micro 3x5, 0: clipped
    int         clip_x{0};
    int         clip_w{0};
    int         text_px{0};
    int         drawn_px{0};
    int         bx0{0};
    int         bx1{0};
    int         by0{0};
    int         by1{0};
};

static std::vector<TextDraw> g_cur_draws;

static bool is_all_spaces(const std::string& s) {
    for (unsigned char c : s) {
        if (c != ' ') return false;
    }
    return true;
}

static int count_utf8_codepoints(const char* s) {
    if (!s) return 0;
    int n = 0;
    const char* p = s;
    while (*p) {
        (void)utf8_next(p);
        ++n;
    }
    return n;
}

static std::string escape_for_log(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\n')      out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c == '"')  out += "\\\"";
        else if (c < 0x20 || c == 0x7F) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\x%02X", c);
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

extern void ui_harness_on_text(int /*strip_y*/, int x, int y, const char* text,
                               int max_px, int clip_x, int clip_w) {
    if (!text || text[0] == '\0') return;

    // Deduplicate per-strip callbacks by (x, y, text, max_px, clip_x, clip_w)
    for (const auto& d : g_cur_draws) {
        if (d.x == x && d.y == y && d.max_px == max_px &&
            d.clip_x == clip_x && d.clip_w == clip_w && d.text == text) {
            return;
        }
    }

    TextDraw td;
    td.x      = x;
    td.y      = y;
    td.text   = text;
    td.max_px = max_px;
    td.clip_x = clip_x;
    td.clip_w = clip_w;

    const bool is_micro   = (max_px == -4);
    const bool is_clipped = (clip_w > 0);
    const int  h_box      = is_micro ? 5 : 8;

    if (is_micro) {
        td.text_px  = count_utf8_codepoints(text) * 4;
        td.drawn_px = td.text_px;
        td.bx0      = x;
        td.bx1      = x + td.drawn_px;
    } else if (is_clipped) {
        td.text_px  = measure_text_px(text);
        const int x_min = std::max(0, clip_x);
        const int x_max = std::min<int>(MenuRenderer::WIDTH, clip_x + clip_w);
        td.bx0      = std::max(x_min, x);
        td.bx1      = std::min(x_max, x + td.text_px);
        td.drawn_px = std::max(0, td.bx1 - td.bx0);
    } else {
        td.text_px  = measure_text_px(text);
        td.drawn_px = (max_px > 0) ? std::min(td.text_px, max_px) : td.text_px;
        td.bx0      = x;
        td.bx1      = x + td.drawn_px;
    }
    td.by0 = y;
    td.by1 = y + h_box;

    g_cur_draws.push_back(std::move(td));
}

enum class IssueKind {
    Truncation,
    Offscreen,
    Overlap,
    MissingGlyph,
};

static const char* issue_kind_str(IssueKind k) {
    switch (k) {
        case IssueKind::Truncation:   return "TRUNCATION";
        case IssueKind::Offscreen:    return "OFFSCREEN";
        case IssueKind::Overlap:      return "OVERLAP";
        case IssueKind::MissingGlyph: return "MISSING_GLYPH";
    }
    return "UNKNOWN";
}

struct AuditIssue {
    IssueKind   kind;
    std::string theme;
    std::string lang;
    std::string screen;
    int         x{0};
    int         y{0};
    std::string detail;
};

static bool boxes_overlap(const TextDraw& a, const TextDraw& b) {
    if (a.bx0 >= a.bx1 || b.bx0 >= b.bx1) return false;
    if (a.by0 >= a.by1 || b.by0 >= b.by1) return false;
    return (a.bx0 < b.bx1) && (b.bx0 < a.bx1) && (a.by0 < b.by1) && (b.by0 < a.by1);
}

static bool en_baseline_overlapped(const std::vector<TextDraw>& en_draws,
                                   size_t i, size_t j,
                                   const TextDraw& a, const TextDraw& b) {
    // Fast exact-slot match when the screen emitted the same number of draws
    if (i < en_draws.size() && j < en_draws.size() &&
        en_draws[i].y == a.y && en_draws[j].y == b.y) {
        if (boxes_overlap(en_draws[i], en_draws[j])) return true;
    }
    // Fallback: check if any pair on the same vertical lines overlapped in English
    for (size_t ei = 0; ei < en_draws.size(); ++ei) {
        if (en_draws[ei].y != a.y) continue;
        for (size_t ej = ei + 1; ej < en_draws.size(); ++ej) {
            if (en_draws[ej].y != b.y) continue;
            if (boxes_overlap(en_draws[ei], en_draws[ej])) return true;
        }
    }
    return false;
}

static bool is_intentional_arrow_split(const TextDraw& d, const std::vector<TextDraw>& draws) {
    // Matches render_ingame_menu's `< value >` styling where `<` and `>` are drawn in gray
    // via draw_char_in_strip and `r.value.c_str() + 1` is drawn in white with max_chars = val_chars - 2.
    if (d.text.size() < 2 || d.text.back() != '>') return false;
    if (d.text_px != d.max_px + 8) return false;
    for (const auto& other : draws) {
        if (other.x == d.x + d.max_px && other.y == d.y &&
            other.max_px == 8 && other.text == ">") {
            return true;
        }
    }
    return false;
}

static bool draw_in_set(const TextDraw& d, const std::vector<TextDraw>& set) {
    for (const auto& s : set) {
        if (s.x == d.x && s.y == d.y && s.max_px == d.max_px &&
            s.clip_x == d.clip_x && s.clip_w == d.clip_w && s.text == d.text) {
            return true;
        }
    }
    return false;
}

static void audit_screen_draws(const std::string& theme_slug,
                               const std::string& lang_code,
                               bool is_english,
                               const std::string& screen_name,
                               const std::vector<TextDraw>& draws,
                               const std::vector<TextDraw>& en_draws,
                               const std::vector<TextDraw>* overlay_bg_draws,
                               std::vector<AuditIssue>& issues) {
    // 1. TRUNCATION, OFFSCREEN, MISSING_GLYPH
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto& d = draws[i];
        const bool is_micro   = (d.max_px == -4);
        const bool is_clipped = (d.clip_w > 0);
        const int  h_box      = is_micro ? 5 : 8;

        // (a) TRUNCATION
        if (d.max_px > 0 && d.text_px > d.max_px && !is_intentional_arrow_split(d, draws)) {
            bool en_also_trunc = false;
            bool same_as_en    = false;
            if (!is_english) {
                // Find matching slot in English baseline (by index if y matches, else by (x, y, max_px))
                const TextDraw* en_match = nullptr;
                if (i < en_draws.size() && en_draws[i].y == d.y && en_draws[i].max_px == d.max_px) {
                    en_match = &en_draws[i];
                } else {
                    for (const auto& ed : en_draws) {
                        if (ed.x == d.x && ed.y == d.y && ed.max_px == d.max_px) {
                            en_match = &ed;
                            break;
                        }
                    }
                }
                if (en_match) {
                    en_also_trunc = (en_match->max_px > 0 && en_match->text_px > en_match->max_px);
                    same_as_en    = (en_match->text == d.text);
                }
            }
            // Always flag if English itself truncates, OR if translated string differs from EN,
            // OR if EN baseline on the same slot was NOT truncated.
            if (is_english || !en_also_trunc || !same_as_en) {
                std::ostringstream oss;
                oss << "text_px=" << d.text_px << " > max_px=" << d.max_px
                    << " (overflow +" << (d.text_px - d.max_px) << "px) text=\""
                    << escape_for_log(d.text) << "\"";
                if (!is_english && en_also_trunc) {
                    oss << " [also truncated in EN]";
                }
                issues.push_back({IssueKind::Truncation, theme_slug, lang_code, screen_name,
                                  d.x, d.y, oss.str()});
            }
        }

        // (b) OFFSCREEN (for non-clipped text)
        if (!is_clipped) {
            if (d.x < 0 || d.x + d.drawn_px > MenuRenderer::WIDTH ||
                d.y < 0 || d.y + h_box > MenuRenderer::HEIGHT) {
                std::ostringstream oss;
                oss << "box=[" << d.x << "," << d.y << ".." << (d.x + d.drawn_px)
                    << "," << (d.y + h_box) << "] outside 360x240 text=\""
                    << escape_for_log(d.text) << "\"";
                issues.push_back({IssueKind::Offscreen, theme_slug, lang_code, screen_name,
                                  d.x, d.y, oss.str()});
            }
        }

        // (d) MISSING_GLYPH
        const char* p = d.text.c_str();
        std::vector<uint32_t> bad_cps;
        while (*p) {
            const uint32_t cp = utf8_next(p);
            bool bad = false;
            if (cp == 0xFFFDu) {
                bad = true;
            } else if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u)) {
                bad = true;
            } else if (cp >= 0x100u) {
                if (is_micro) {
                    bad = true; // 3x5 micro font folds >= 0x100 to '?'
                } else if (find_unicode_glyph(cp) == nullptr) {
                    bad = true;
                }
            }
            if (bad && std::find(bad_cps.begin(), bad_cps.end(), cp) == bad_cps.end()) {
                bad_cps.push_back(cp);
            }
        }
        if (!bad_cps.empty()) {
            std::ostringstream oss;
            oss << "missing/invalid codepoints=[";
            for (size_t k = 0; k < bad_cps.size(); ++k) {
                if (k) oss << ",";
                char ubuf[16];
                std::snprintf(ubuf, sizeof(ubuf), "U+%04X", bad_cps[k]);
                oss << ubuf;
            }
            oss << "] text=\"" << escape_for_log(d.text) << "\"";
            if (is_micro) oss << " (micro 3x5 font)";
            issues.push_back({IssueKind::MissingGlyph, theme_slug, lang_code, screen_name,
                              d.x, d.y, oss.str()});
        }
    }

    // 2. (c) OVERLAP between distinct draws
    for (size_t i = 0; i < draws.size(); ++i) {
        const auto& a = draws[i];
        if (is_all_spaces(a.text)) continue;
        const bool a_is_bg = overlay_bg_draws ? draw_in_set(a, *overlay_bg_draws) : false;
        for (size_t j = i + 1; j < draws.size(); ++j) {
            const auto& b = draws[j];
            if (is_all_spaces(b.text)) continue;
            if (!boxes_overlap(a, b)) continue;

            // On screens compositing opaque floating OSD/toast boxes over a menu screen,
            // ignore overlap between an opaque floating overlay draw and an underlying menu draw
            // (overlaps within the overlay or within the menu are still checked).
            if (overlay_bg_draws) {
                const bool b_is_bg = draw_in_set(b, *overlay_bg_draws);
                if (a_is_bg != b_is_bg) continue;
            }

            if (!is_english && en_baseline_overlapped(en_draws, i, j, a, b)) {
                continue; // Same pair already overlapped in English baseline
            }

            const int ov_x = std::min(a.bx1, b.bx1) - std::max(a.bx0, b.bx0);
            const int ov_y = std::min(a.by1, b.by1) - std::max(a.by0, b.by0);
            std::ostringstream oss;
            oss << "overlap " << ov_x << "x" << ov_y << "px: "
                << "[" << a.bx0 << "," << a.by0 << ".." << a.bx1 << "," << a.by1 << "] \""
                << escape_for_log(a.text) << "\" vs "
                << "[" << b.bx0 << "," << b.by0 << ".." << b.bx1 << "," << b.by1 << "] \""
                << escape_for_log(b.text) << "\"";
            issues.push_back({IssueKind::Overlap, theme_slug, lang_code, screen_name,
                              std::max(a.bx0, b.bx0), std::max(a.by0, b.by0), oss.str()});
        }
    }
}

// -----------------------------------------------------------------------------
// Framebuffer -> RGB888 PNG Writer
// -----------------------------------------------------------------------------

static bool save_framebuffer_png(const uint16_t* fb, const fs::path& path) {
    if (!fb) return false;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);

    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) {
        std::fprintf(stderr, "ERROR: Failed to open PNG for writing: %s\n", path.c_str());
        return false;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) {
        std::fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        std::fclose(fp);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_set_compression_level(png, 3);
    png_set_IHDR(png, info, MenuRenderer::WIDTH, MenuRenderer::HEIGHT, 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    std::array<uint8_t, MenuRenderer::WIDTH * 3> row{};
    for (int y = 0; y < MenuRenderer::HEIGHT; ++y) {
        const uint16_t* src = fb + static_cast<size_t>(y) * MenuRenderer::WIDTH;
        for (int x = 0; x < MenuRenderer::WIDTH; ++x) {
            const uint16_t p = src[x];
            if (p & 0x8000u) {
                const uint8_t r5 = static_cast<uint8_t>((p >> 10) & 0x1Fu);
                const uint8_t g5 = static_cast<uint8_t>((p >> 5)  & 0x1Fu);
                const uint8_t b5 = static_cast<uint8_t>(p & 0x1Fu);
                row[static_cast<size_t>(x) * 3 + 0] = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
                row[static_cast<size_t>(x) * 3 + 1] = static_cast<uint8_t>((g5 << 3) | (g5 >> 2));
                row[static_cast<size_t>(x) * 3 + 2] = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
            } else {
                // Subtle dark checkerboard backdrop for transparent in-game overlays
                const bool odd = (((x >> 3) ^ (y >> 3)) & 1) != 0;
                row[static_cast<size_t>(x) * 3 + 0] = odd ? 24 : 34;
                row[static_cast<size_t>(x) * 3 + 1] = odd ? 30 : 42;
                row[static_cast<size_t>(x) * 3 + 2] = odd ? 42 : 56;
            }
        }
        png_write_row(png, row.data());
    }

    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    std::fclose(fp);
    return true;
}

// -----------------------------------------------------------------------------
// Language & Theme Tables
// -----------------------------------------------------------------------------

struct LangSpec {
    i18n::Lang  id;
    const char* code; // lowercase CLI slug
    const char* name;
};

static constexpr LangSpec kAllLangs[] = {
    { i18n::Lang::English,    "en", "English"    },
    { i18n::Lang::German,     "de", "German"     },
    { i18n::Lang::Spanish,    "es", "Spanish"    },
    { i18n::Lang::French,     "fr", "French"     },
    { i18n::Lang::Italian,    "it", "Italian"    },
    { i18n::Lang::Portuguese, "pt", "Portuguese" },
    { i18n::Lang::Chinese,    "zh", "Chinese"    },
    { i18n::Lang::Japanese,   "ja", "Japanese"   },
    { i18n::Lang::Korean,     "ko", "Korean"     },
    { i18n::Lang::Hindi,      "hi", "Hindi"      },
};
static_assert(sizeof(kAllLangs) / sizeof(kAllLangs[0]) == static_cast<size_t>(i18n::Lang::Count),
              "kAllLangs mismatch with i18n::Lang::Count");

struct ThemeSpec {
    UiTheme     id;
    const char* slug;
    const char* alias;
};

static constexpr ThemeSpec kAllThemes[] = {
    { UiTheme::Synthwave,      "synthwave", "synth"          },
    { UiTheme::Light,          "light",     "minimallight"   },
    { UiTheme::Dark,           "dark",      "minimaldark"    },
    { UiTheme::Mascot,         "mascot",    "gemmascot"      },
    { UiTheme::DmgClassic,     "dmg",       "dmgclassic"     },
    { UiTheme::SuperFamicom,   "sfc",       "superfamicom"   },
    { UiTheme::AtomicPurple,   "atomic",    "atomicpurple"   },
    { UiTheme::GbaIndigo,      "indigo",    "gbaindigo"      },
    { UiTheme::AmberCrt,       "amber",     "ambercrt"       },
    { UiTheme::QuestRpg,       "quest",     "questrpg"       },
    { UiTheme::SakuraTwilight, "sakura",    "sakuratwilight" },
    { UiTheme::ArcadeCabinet,  "arcade",    "arcadecabinet"  },
    { UiTheme::PipBoy,         "pipboy",    "pipcrt"         },
};
static_assert(sizeof(kAllThemes) / sizeof(kAllThemes[0]) == static_cast<size_t>(UiTheme::Count),
              "kAllThemes mismatch with UiTheme::Count");

// -----------------------------------------------------------------------------
// Realistic View-State Builders (matching main.cpp, passing strings via TR/TRF)
// -----------------------------------------------------------------------------

static core::RomEntry make_rom_entry(const char* filename, const char* display_name,
                                     core::SystemType sys, bool is_dir = false, uint32_t sz = 0,
                                     bool is_hidden = false) {
    core::RomEntry e{};
    std::snprintf(e.filename, sizeof(e.filename), "%s", filename);
    std::snprintf(e.display_name, sizeof(e.display_name), "%s", display_name);
    e.system    = static_cast<uint8_t>(sys);
    e.flags     = (is_dir ? 0x01u : 0x00u) | (is_hidden ? 0x02u : 0x00u);
    e.file_size = sz;
    return e;
}

static SettingsViewState make_settings_view(UiTheme theme, bool docked) {
    SettingsViewState st{};
    st.volume              = 179; // 70%
    st.brightness          = 0.75f;
    st.auto_dim_label      = TR("2 min");
    st.tz_label            = "UTC-5 (Auto)";
    st.dmg_pal_label       = TR("DMG Green");
    st.color_prof_label    = TR("GBC / GBA");
    st.gba_gbp             = true;
    st.dock_use_builtin    = false;
    st.dock_swap_abxy      = false;
    st.power_on_hold       = false;
    st.usb_jtag_mode       = false;
    st.ui_classic          = false;
    st.ui_theme            = theme;
    st.pipboy_opts_summary = "GRN|STAT|SFX";
    st.perf_osd_enabled    = true;
    st.perf_osd_summary    = TRF("[ON] %s", TR(PerfOsdConfig::position_label(PerfOsdPosition::TopLeft)));
    st.docked              = docked;
    st.dock_fw             = "1.4.2";
    st.dock_serial         = 0x00A1B2C3u;
    st.dock_gamepads       = docked ? 2u : 0u;
    st.wifi_state          = net::WifiState::Active;
    st.wifi_parked         = false;
    st.ssid                = "RetroLab_5G";
    st.ip                  = "192.168.1.42";
    st.ra_enabled          = true;
    st.ra_summary          = "RetroFan";
    return st;
}

static HomeViewState make_home_view(bool docked) {
    HomeViewState st{};
    st.clock_str        = "14:35";
    st.batt_pct         = docked ? 100 : 84;
    st.batt_charging    = docked;
    st.wifi_state       = docked ? net::WifiState::Idle : net::WifiState::Active;
    st.docked           = docked;
    st.dock_gamepads    = docked ? 2u : 0u;
    st.dock_use_builtin = false;
    st.is_gb_cart       = !docked;
    st.ext_core_count   = 5;
    st.sd_mounted       = true;
    return st;
}

static PerfOsdConfig make_hud_cfg() {
    PerfOsdConfig cfg{};
    cfg.enabled      = true;
    cfg.position     = PerfOsdPosition::TopLeft;
    cfg.style        = PerfOsdStyle::CompactBox;
    cfg.metrics      = perf_metric::DEFAULT | perf_metric::CLOCK;
    cfg.refresh_mode = 1;
    return cfg;
}

struct ScreenEntry {
    std::string name;
    std::function<void(MenuRenderer&, hal::FpgaBus&, UiTheme, i18n::Lang)> render;
    // Optional background-only render for screens that composite opaque floating overlays (OSD/toast)
    std::function<void(MenuRenderer&, hal::FpgaBus&, UiTheme, i18n::Lang)> bg_render{};
};

static std::vector<ScreenEntry> build_screen_registry() {
    std::vector<ScreenEntry> s;

    // 1. Home (handheld, docked, and with toast + volume OSD overlays)
    s.push_back({"home", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_home(fpga, 0, make_home_view(false));
    }});
    s.push_back({"home_docked", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_home(fpga, 2, make_home_view(true));
    }});
    s.push_back({"home_overlays",
        [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
            ui.set_volume_osd(true, 179, true);
            ui.set_toast(true, TR("Screenshot saved!"));
            ui.render_home(fpga, 1, make_home_view(false));
            ui.set_volume_osd(false, 179, false);
            ui.set_toast(false, "");
        },
        [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
            ui.render_home(fpga, 1, make_home_view(false));
        }
    });

    // 2. Power Menu & Power Dialog (menu & in-game)
    s.push_back({"power_menu", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_power_menu(fpga, 0, true);
    }});
    s.push_back({"power_dialog_menu", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_power_dialog(fpga, 0, /*in_game=*/false, 84, false, false);
    }});
    s.push_back({"power_dialog_ingame", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_power_dialog(fpga, 1, /*in_game=*/true, 62, true, false);
    }});

    // 3. ROM Browser (handheld, docked, hidden-mode, and empty-folder states)
    s.push_back({"browser", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<core::RomEntry> rows = {
            make_rom_entry("Favorites", "Favorites", core::SystemType::Folder, true),
            make_rom_entry("Castlevania - Aria of Sorrow (USA).gba", "Castlevania - Aria of Sorrow", core::SystemType::GBA, false, 8 * 1024 * 1024),
            make_rom_entry("Pokemon - Emerald Version (USA, Europe).gba", "Pokemon - Emerald Version", core::SystemType::GBA, false, 16 * 1024 * 1024),
            make_rom_entry("Legend of Zelda, The - Link's Awakening DX (USA).gbc", "Legend of Zelda - Link's Awakening DX", core::SystemType::GBC, false, 1024 * 1024),
            make_rom_entry("Tetris (World) (Rev 1).gb", "Tetris", core::SystemType::GB, false, 32 * 1024),
            make_rom_entry("Super Mario Bros. 3 (USA).nes", "Super Mario Bros. 3", core::SystemType::NES, false, 384 * 1024),
            make_rom_entry("Chrono Trigger (USA).sfc", "Chrono Trigger", core::SystemType::SNES, false, 4 * 1024 * 1024),
            make_rom_entry("Sonic the Hedgehog 2 (World).md", "Sonic the Hedgehog 2", core::SystemType::MegaDrive, false, 1024 * 1024),
            make_rom_entry("Super Mario 64 (USA).z64", "Super Mario 64", core::SystemType::N64, false, 8 * 1024 * 1024),
        };
        ui.render_menu(fpga, "GEM OS " GEM_OS_VERSION, TR("A:Play X:Opts Y:ShowHid B:Home"),
                       net::WifiState::Active, rows, 2, true, "", "14:35",
                       2, 128, 84, false, false, 0, TR("LOADING..."), false);
    }});
    s.push_back({"browser_docked", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<core::RomEntry> rows = {
            make_rom_entry("Chrono Trigger (USA).sfc", "Chrono Trigger", core::SystemType::SNES, false, 4 * 1024 * 1024),
            make_rom_entry("Super Metroid (Japan, USA).sfc", "Super Metroid", core::SystemType::SNES, false, 3 * 1024 * 1024),
            make_rom_entry("Streets of Rage 2 (USA).md", "Streets of Rage 2", core::SystemType::MegaDrive, false, 2 * 1024 * 1024),
            make_rom_entry("Metroid Fusion (USA).gba", "Metroid Fusion", core::SystemType::GBA, false, 8 * 1024 * 1024),
        };
        ui.render_menu(fpga, "GEM OS", TR("A:Play X:Opts Y:ShowHid B:Back"),
                       net::WifiState::Idle, rows, 0, true, "", "14:35",
                       0, 42, 100, true, true, 2, nullptr, false);
    }});
    s.push_back({"browser_hidden_mode", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<core::RomEntry> rows = {
            make_rom_entry("BIOS", "BIOS", core::SystemType::Folder, true, 0, true),
            make_rom_entry("Favorites", "Favorites", core::SystemType::Folder, true, 0, false),
            make_rom_entry("Super Mario World (USA).sfc", "Super Mario World", core::SystemType::SNES, false, 512 * 1024, false),
        };
        ui.render_menu(fpga, "GEM OS " GEM_OS_VERSION, TR("X:Unhide Y:HideHid B:Back"),
                       net::WifiState::Active, rows, 0, false, "", "14:35",
                       0, 128, 84, false, false, 0, nullptr, true);
    }});
    s.push_back({"browser_empty", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<core::RomEntry> rows;
        ui.render_menu(fpga, "NES", TR("Y:Show Hidden B:Back START:Set"),
                       net::WifiState::Idle, rows, 0, false, "", "14:35",
                       0, 0, 84, false, false, 0, nullptr, false);
    }});

    // 4. Settings Hub, All 5 Categories, and Legacy Settings
    s.push_back({"settings_hub", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        ui.render_settings_hub(fpga, 0, make_settings_view(theme, false));
    }});
    s.push_back({"settings_cat_display", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        using SI = SettingsItem;
        std::vector<SI> items = {
            SI::Volume, SI::Brightness, SI::AutoDim, SI::PerfHudConfig,
            SI::HomeStyle, SI::UiTheme, SI::PipBoyOptions
        };
        ui.render_settings_category(fpga, SettingsCategory::DisplayAudio, items, 5, make_settings_view(theme, false));
    }});
    s.push_back({"settings_cat_display_minimal", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        using SI = SettingsItem;
        std::vector<SI> items = {
            SI::Volume, SI::Brightness, SI::AutoDim, SI::PerfHudConfig,
            SI::HomeStyle, SI::UiTheme, SI::PipBoyOptions
        };
        SettingsViewState st = make_settings_view(theme, false);
        st.ui_minimal = true;
        ui.render_settings_category(fpga, SettingsCategory::DisplayAudio, items, 4, st);
    }});
    s.push_back({"settings_hub_minimal", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        SettingsViewState st = make_settings_view(theme, false);
        st.ui_minimal = true;
        ui.render_settings_hub(fpga, 0, st);
    }});
    s.push_back({"settings_cat_emulation", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        using SI = SettingsItem;
        std::vector<SI> items = {
            SI::LaunchCore, SI::DmgPalette, SI::ColorProfile, SI::GbaGbp,
            SI::BootCart, SI::CartOptions, SI::FlashGbx, SI::BatchScrape
        };
        ui.render_settings_category(fpga, SettingsCategory::Emulation, items, 1, make_settings_view(theme, false));
    }});
    s.push_back({"settings_cat_dock", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        using SI = SettingsItem;
        std::vector<SI> items = { SI::DockScreen, SI::DockSwapAbxy };
        ui.render_settings_category(fpga, SettingsCategory::DockInput, items, 0, make_settings_view(theme, true));
    }});
    s.push_back({"settings_cat_network", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        using SI = SettingsItem;
        std::vector<SI> items = {
            SI::WifiRadio, SI::WifiScan, SI::RetroAchievements,
            SI::FileManager, SI::UsbMsc, SI::TimeZone
        };
        ui.render_settings_category(fpga, SettingsCategory::NetworkStorage, items, 2, make_settings_view(theme, false));
    }});
    s.push_back({"settings_cat_system", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        using SI = SettingsItem;
        std::vector<SI> items = {
            SI::Language, SI::PowerOnHold, SI::Diagnostics, SI::About,
            SI::Reboot, SI::PowerOff, SI::FactoryReset
        };
        ui.render_settings_category(fpga, SettingsCategory::System, items, 0, make_settings_view(theme, false));
    }});
    s.push_back({"settings_legacy", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        ui.render_settings(fpga, 4, make_settings_view(theme, false));
    }});

    // 5. HUD Config, Theme Picker, Language Picker, Pip-Boy Options
    s.push_back({"hud_config", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_hud_config(fpga, make_hud_cfg(), 1);
    }});
    s.push_back({"theme_picker", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme theme, i18n::Lang) {
        int sel = 0;
        for (int i = 0; i < static_cast<int>(UiTheme::Count); ++i) {
            if (kThemeCatalog[i].id == theme) { sel = i; break; }
        }
        ui.render_theme_picker(fpga, sel, theme);
    }});
    s.push_back({"language_picker", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang lang) {
        ui.render_language_picker(fpga, static_cast<int>(lang), lang);
    }});
    s.push_back({"pipboy_options_stat", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_pipboy_options(fpga, 1, PipBoyColor::Green, PipBoyBanner::VaultTecStat, "33", true, true);
    }});
    s.push_back({"pipboy_options_door", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_pipboy_options(fpga, 2, PipBoyColor::Amber, PipBoyBanner::VaultDoor, "101", false, true);
    }});

    // 6. File Manager, File Action, Confirm Dialogs
    s.push_back({"file_manager", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<FileManagerEntry> entries = {
            {"..", true, 0, false},
            {"Saves", true, 0, false},
            {"Pokemon Emerald (USA).gba", false, 16 * 1024 * 1024, true},
            {"Metroid Zero Mission (USA).gba", false, 8 * 1024 * 1024, true},
            {"Golden Sun (USA, Europe).gba", false, 8 * 1024 * 1024, true},
            {"readme.txt", false, 4096, false},
            {"gba_bios.bin", false, 16384, false},
        };
        std::string clip = std::string(TR("COPY: ")) + "Pokemon Emerald (USA).gba";
        ui.render_file_manager(fpga, "/sdcard/roms/GBA", entries, 2, 0, clip, TR("A:Open X:Act Y:Paste B:Up"));
    }});
    s.push_back({"file_action", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<std::string> actions = {
            TR("Play ROM"),
            TR("Rename..."),
            TR("Move (Cut)"),
            TR("Copy"),
            TR("Delete..."),
            TR("New Folder..."),
            TR("Paste Here (Copy)"),
            TR("Clear Clipboard"),
        };
        ui.render_file_action(fpga, "Pokemon Emerald (USA).gba", false, actions, 0);
    }});
    s.push_back({"confirm_dialog", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_confirm_dialog(fpga,
                                 TR("DELETE FOLDER?"),
                                 "Super Mario World (USA)",
                                 TR("All contents will be erased!"),
                                 TR("Delete"),
                                 false,
                                 true,
                                 "",
                                 TR("Cancel"));
    }});
    s.push_back({"confirm_pipboy", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_confirm_dialog(fpga,
                                 TR("PIP-BOY CRT (IN TESTING)"),
                                 TR("Pip-Boy CRT is currently in testing;"),
                                 TR("some features may not work properly."),
                                 TR("Enable"),
                                 true,
                                 false,
                                 TR("Switch themes if you hit any issues."),
                                 TR("Cancel"));
    }});

    // 7. ROM Options, Cart Options, ROM Cheats, Cheat Sources
    s.push_back({"rom_options", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<MenuRenderer::InGameMenuRow> rows = {
            {TR("Launch Game"), "", false, true},
            {TR("Manage Cheats"), TRF("%u/%u On", 3u, 18u), false, true},
            {TR("Change Cheat Source"), "", false, false},
            {TR("Manual Cheat Search"), "", false, false},
            {TR("Delete Cheat File"), "", true, false},
            {TR("RTC Override"), std::string("< ") + TR("Auto (ON)") + " >", false, false},
            {TR("Refresh Box Art"), "", false, false},
            {TR("Hide from Browser"), "", false, false},
        };
        ui.render_rom_options(fpga,
                              "Pokemon - Emerald Version (USA)",
                              "GBA",
                              TRF("Cheats: %u / %u ON", 3u, 18u),
                              true,
                              rows,
                              0,
                              TR("ROM OPTIONS"));
    }});
    s.push_back({"cart_options", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        CartInfoView info{};
        info.display_title = "Pokemon - Emerald Version";
        info.subtitle      = "(USA, Europe)";
        info.header_title  = "POKEMON EMER";
        info.hw_spec       = "GBA | 16MB | BPEE v0";
        info.crc_text      = "CRC: 1F1C08FB";
        info.sys_badge     = "GBA";
        info.cheat_status  = TRF("Cheats: %u/%u ON", 2u, 14u);
        info.art_path      = "";
        info.art_loading   = false;
        info.wifi_off      = false;
        info.cheat_ready   = true;
        info.cheat_mode    = true;
        std::vector<MenuRenderer::InGameMenuRow> rows = {
            {TR("Launch with Cheats"), "", false, true},
            {TR("Manage Cheats"), TRF("%u/%u On", 2u, 14u), false, true},
            {TR("Change Cheat Source"), "", false, false},
            {TR("Manual Cheat Search"), "", false, false},
            {TR("Delete Cheat File"), "", true, false},
            {TR("Re-scan Cartridge"), "", false, false},
        };
        ui.render_cart_options(fpga, info, rows, 0);
    }});
    s.push_back({"rom_cheats", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<MenuRenderer::InGameMenuRow> rows = {
            {"[M] Master Code (Must Be On)", TR("[AUTO]"), false, false},
            {"Infinite Money (999999)", TR("[ ON ]"), false, true},
            {"Infinite Master Balls in Bag", TR("[ ON ]"), false, true},
            {"Walk Through Walls", TR("[OFF ]"), false, false},
            {"100% Catch Rate", TR("[ ON ]"), false, true},
            {"Instant Max Level After Battle", TR("[OFF ]"), false, false},
            {"No Random Encounters", TR("[OFF ]"), false, false},
        };
        ui.render_rom_cheats(fpga, "Pokemon - Emerald Version (USA)", 3, 18, rows, 1);
    }});
    s.push_back({"cheat_sources", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<MenuRenderer::InGameMenuRow> rows = {
            {"Pokemon - Emerald Version (USA, Europe)", TR("BEST"), false, true},
            {"Pokemon - Emerald Version (USA) [Rev 1]", "GBA", false, false},
            {"Pokemon - Emerald (Germany)", "GBA", false, false},
            {"Pokemon - Emerald (Japan)", "GBA", false, false},
        };
        ui.render_cheat_sources(fpga,
                                TRF("Matches for: %s", "Pokemon Emerald"),
                                rows,
                                0,
                                "Pokemon - Emerald Version (USA, Europe).cht");
    }});

    // 8. Wi-Fi Scan & On-Screen Keyboard
    s.push_back({"wifi_scan", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<net::WifiNetwork> nets = {
            {"RetroLab_5G", -42, true},
            {"GameBub_Hotspot", -58, true},
            {"CoffeeShop_Guest", -71, false},
            {"HomeNet_2.4GHz", -79, true},
            {"NeighborWiFi", -86, true},
        };
        ui.render_wifi_scan(fpga, nets, 1, TRF("Found %u networks  (A:Connect)", 5u));
    }});
    s.push_back({"osk", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_osk(fpga, std::string(TR("PASS: ")) + "RetroLab_5G",
                      "MySecret42", 1, 4, true, TR("Connect"), false);
    }});

    // 9. Launch Core, Core Slot Setup, Core File Picker, Core Select
    s.push_back({"launch_core", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<LaunchCoreViewItem> items = {
            {"Game Boy / Color", "Eli Lipsitz", "GB/C", true},
            {"Game Boy Advance", "Eli Lipsitz", "GBA", true},
            {"Mega Drive / Genesis", "Community", "MD", false},
            {"Super Nintendo (SNES)", "Jeremy", "SNES", false},
            {"Minimig Amiga 500", "MiSTer", "AMIGA", false},
            {"Nintendo Entertainment Sys", "Eli Lipsitz", "NES", false},
        };
        ui.render_launch_core(fpga, items, 2);
    }});
    s.push_back({"core_slot_setup", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<CoreSlotViewRow> rows = {
            {TR("> Launch Core"), TR("[ READY ]"), true, false, false},
            {"Kickstart ROM *", "kick13.rom", false, true, false},
            {"Floppy DF0: *", "Turrican_II_Disk1.adf", false, true, false},
            {"Floppy DF1:", "Turrican_II_Disk2.adf", false, false, false},
            {"Hard Disk HDF:", TR("<None>"), false, false, false},
        };
        ui.render_core_slot_setup(fpga, "Minimig Amiga",
                                  TR("READY TO LAUNCH (START or A on Launch)"),
                                  true, rows, 0);
    }});
    s.push_back({"core_file_picker", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<CoreFilePickerEntry> entries = {
            {TR("<None / Clear>"), true, false, 0},
            {"..", false, true, 0},
            {"Kickstarts", false, true, 0},
            {"Turrican_II_Disk1.adf", false, false, 901120},
            {"Turrican_II_Disk2.adf", false, false, 901120},
            {"kick13.rom", false, false, 262144},
            {"kick31.rom", false, false, 524288},
        };
        ui.render_core_file_picker(fpga, "Floppy DF0: *", "/roms/Amiga", ".adf .rom .bin",
                                   entries, 3, 0);
    }});
    s.push_back({"core_select", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<std::string> cores = {
            "GameBub Mega Drive (Nuked-MD)",
            "Genesis Plus GX",
            "PicoDrive Fast",
        };
        ui.render_core_select(fpga, "Sonic the Hedgehog 2 (World).md", cores, 0);
    }});

    // 10. Factory Reset Choice & PIN
    s.push_back({"factory_reset_choice", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_factory_reset_choice(fpga, 0);
    }});
    s.push_back({"factory_reset_pin", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        const int target_pin[4]  = {4, 8, 2, 7};
        const int entered_pin[4] = {4, 8, 1, 0};
        ui.render_factory_reset_pin(fpga, true, target_pin, entered_pin, 2, true);
    }});

    // 11. Message & Loading Progress
    s.push_back({"message", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_message(fpga, TR("USB SD CARD MOUNTED"), TR("Eject drive on PC, then press B"));
    }});
    s.push_back({"loading_progress", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_loading_progress(fpga, TR("LOADING GAME..."), "Chrono Trigger (USA).sfc", 68, false);
    }});

    // 12. In-Game Menu, In-Game Perf OSD, and RetroAchievements Screens
    s.push_back({"ingame_menu", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        std::vector<MenuRenderer::InGameMenuRow> rows = {
            {TR("Resume Game"), "", false, true},
            {TR("Restart Core"), "", false, false},
            {TR("Achievements..."), "12/45 >", false, true},
            {TR("Cheats..."), TRF("%u/%u On >", 3u, 18u), false, true},
            {TR("Overlay HUD..."), TR("< On >"), false, false},
            {TR("Color Profile"), std::string("< ") + TR("GBC / GBA") + " >", false, false},
            {TR("GB Player"), TR("< On >"), false, false},
            {TR("Save & Exit"), "", true, false},
        };
        ui.render_ingame_menu(fpga, "Pokemon - Emerald Version", rows, 2,
                              TR("Cheats active in RAM"),
                              TR("A:Select  L/R:Adjust  B:Resume"));
    }});
    s.push_back({"perf_osd_ingame", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        PerfOsdSnapshot snap{};
        snap.fps_x10       = 599;
        snap.cpu0_pct      = 14;
        snap.cpu1_pct      = 37;
        snap.free_ram_kb   = 168;
        snap.batt_pct      = 84;
        snap.batt_volts    = 4.02f;
        snap.batt_ma       = -310;
        snap.batt_mw       = -1246;
        snap.batt_charging = false;
        snap.stall_pct_x10 = 2;
        std::snprintf(snap.clock_str, sizeof(snap.clock_str), "14:35");
        ui.render_perf_osd_ingame(fpga, make_hud_cfg(), snap);
    }});
    s.push_back({"ra_settings", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        RaSettingsView v{};
        v.enabled            = true;
        v.signed_in          = true;
        v.signing_in         = false;
        v.username           = "RetroFan";
        v.softcore_points    = 1420;
        v.status_line        = "";
        v.pending_sync_count = 2;
        v.toast_pos          = net::RaToastPosition::Top;
        v.progress_hud       = true;
        v.unlock_haptic      = true;
        ui.render_ra_settings(fpga, v, 0);
    }});
    s.push_back({"ra_settings_signed_out", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        RaSettingsView v{};
        v.enabled            = true;
        v.signed_in          = false;
        v.signing_in         = false;
        v.username           = "";
        v.softcore_points    = 0;
        v.status_line        = TR("Sign in with RA account");
        v.pending_sync_count = 0;
        v.toast_pos          = net::RaToastPosition::Bottom;
        v.progress_hud       = true;
        v.unlock_haptic      = true;
        ui.render_ra_settings(fpga, v, 1);
    }});
    s.push_back({"ra_achievements", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        net::RaGameSummary sum{};
        sum.active          = true;
        sum.loading         = false;
        sum.identified      = true;
        sum.offline_pending = false;
        sum.game_id         = 1446;
        sum.console_id      = 7;
        sum.num_core        = 45;
        sum.num_unlocked    = 12;
        sum.points_core     = 480;
        sum.points_unlocked = 125;
        sum.game_title      = "Super Mario Bros. 3";
        sum.rom_hash        = "0123456789abcdef0123456789abcdef";
        sum.rich_presence   = "World 1-3 - Score: 18400";
        sum.core_name       = "jeremy.NES";
        std::vector<net::RaAchievementView> items = {
            {101, 5,  "Grass Land Hero", "Defeat Larry Koopa aboard the World 1 Airship without losing a life.", "", true,  false, true,  false},
            {102, 10, "Coin Collector",  "Collect 50 coins in a single stage before reaching the goal card.",      "32/50", false, false, false, false},
            {103, 10, "Warp Whistle",    "Discover the hidden Magic Whistle behind the white block in World 1-3.", "", false, true,  false, false},
            {104, 15, "Tanooki Master",  "Clear Fortress 5 while wearing the Tanooki Suit from start to finish.",  "", false, false, false, false},
            {105, 25, "King of Koopas",  "Rescue Princess Toadstool from Bowser in Dark Land Castle.",             "", false, false, false, true},
            {106, 5,  "Mushroom House",  "Open three Toad House chests during a single adventure.",                "2/3", false, false, false, false},
            {107, 10, "Hammer Bro Bane", "Defeat every Hammer Brother patrol on the World 1 map screen.",          "", true,  false, false, false},
        };
        ui.render_ra_achievements(fpga, sum, items, 1, 0);
    }});
    s.push_back({"ra_toast_ingame", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        net::RaToast toast{};
        toast.kind     = net::RaToastKind::Unlock;
        toast.title    = "Grass Land Hero";
        toast.subtitle = "Defeat Larry Koopa aboard the World 1 Airship";
        toast.points   = 5;
        ui.render_ra_toast_ingame(fpga, toast, net::RaToastPosition::Top);

        net::RaProgressState prog{};
        prog.visible       = true;
        prog.title         = "Coin Collector";
        prog.progress_text = "32/50";
        prog.percent       = 64.0f;
        net::RaChallengeState chal{};
        chal.visible = true;
        chal.title   = "No Damage Boss";
        ui.render_ra_indicator_ingame(fpga, prog, chal, net::RaToastPosition::Top);
    }});

    // 13. Diagnostics, Diagnostics Warning, About (top + bottom), FlashGBX, Splash, Pip-Boy Boot
    s.push_back({"diagnostics", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_diagnostics(fpga,
                              168 * 1024, 112 * 1024, 320 * 1024, 96 * 1024,
                              18, 42,
                              84, 4.02f, -310, false,
                              7385,
                              "192.168.1.42",
                              TR("Not docked"),
                              "GB4-001234",
                              34.5f,
                              0x0000u,
                              false);
    }});
    s.push_back({"diagnostics_warning", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_diagnostics_warning(fpga);
    }});
    s.push_back({"about", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        int max_scroll = 0;
        ui.render_about(fpga, 0, max_scroll);
    }});
    s.push_back({"about_bottom", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        int max_scroll = 0;
        ui.render_about(fpga, 99, max_scroll);
    }});
    s.push_back({"flashgbx", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_flashgbx(fpga, true, true, true, true, 524288, 1048576);
    }});
    s.push_back({"splash", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_splash(fpga);
    }});
    s.push_back({"pipboy_boot_terminal", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_pipboy_boot_terminal(fpga, 9, true, -1);
    }});
    s.push_back({"pipboy_boot_mascot", [](MenuRenderer& ui, hal::FpgaBus& fpga, UiTheme, i18n::Lang) {
        ui.render_pipboy_boot_mascot(fpga, -1, true);
    }});

    return s;
}

// -----------------------------------------------------------------------------
// CLI Parsing
// -----------------------------------------------------------------------------

static std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::vector<std::string> split_csv(const std::string& arg) {
    std::vector<std::string> out;
    std::stringstream ss(arg);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        if (!tok.empty()) out.push_back(tok);
    }
    return out;
}

static int run_ingame_overlay_tests() {
    using namespace gamebub;
    using namespace gamebub::ui;

    int checks = 0;
    int fails  = 0;
    auto expect = [&](bool cond, const char* msg) {
        ++checks;
        if (!cond) {
            ++fails;
            std::cerr << "[overlay_test] FAIL: " << msg << "\n";
        }
    };

    auto band_slice = [](const hal::FpgaBus& fpga, int y0, int y1) {
        const size_t start = static_cast<size_t>(y0) * MenuRenderer::WIDTH;
        const size_t end   = static_cast<size_t>(y1) * MenuRenderer::WIDTH;
        return std::vector<uint16_t>(fpga.framebuffer() + start, fpga.framebuffer() + end);
    };
    auto band_all_zero = [](const hal::FpgaBus& fpga, int y0, int y1) {
        const uint16_t* fb = fpga.framebuffer();
        for (int y = y0; y < y1; ++y) {
            for (int x = 0; x < MenuRenderer::WIDTH; ++x) {
                if (fb[static_cast<size_t>(y) * MenuRenderer::WIDTH + x] != 0u) return false;
            }
        }
        return true;
    };
    auto band_has_nonzero = [&](const hal::FpgaBus& fpga, int y0, int y1) {
        return !band_all_zero(fpga, y0, y1);
    };

    PerfOsdSnapshot snap{};
    snap.fps_x10       = 599;
    snap.cpu0_pct      = 15;
    snap.cpu1_pct      = 32;
    snap.free_ram_kb   = 180;
    snap.batt_pct      = 88;
    snap.batt_volts    = 4.05f;
    snap.batt_ma       = -280;
    snap.batt_mw       = -1134;
    snap.batt_charging = false;
    snap.stall_pct_x10 = 1;
    std::snprintf(snap.clock_str, sizeof(snap.clock_str), "12:34");

    net::RaToast unlock_toast{};
    unlock_toast.kind        = net::RaToastKind::Unlock;
    unlock_toast.title       = "Weaponized Balls";
    unlock_toast.subtitle    = "Defeat 10 enemies with Superballs in World 1-1";
    unlock_toast.points      = 10;
    unlock_toast.duration_ms = 5000;

    // 1. Test ALL 4 Perf HUD corners x 3 styles x 2 RA Toast positions (24 full scenarios)
    const PerfOsdPosition all_pos[4] = {
        PerfOsdPosition::TopLeft, PerfOsdPosition::TopRight,
        PerfOsdPosition::BottomLeft, PerfOsdPosition::BottomRight,
    };
    const PerfOsdStyle all_styles[3] = {
        PerfOsdStyle::MinimalBar, PerfOsdStyle::CompactBox, PerfOsdStyle::TextOnly,
    };
    const net::RaToastPosition toast_positions[2] = {
        net::RaToastPosition::Top, net::RaToastPosition::Bottom,
    };

    for (auto tpos : toast_positions) {
        const int ty0 = (tpos == net::RaToastPosition::Top) ? 0 : 192;
        const int ty1 = (tpos == net::RaToastPosition::Top) ? 48 : 240;

        // Capture golden standalone toast pixels
        MenuRenderer ref_ui;
        hal::FpgaBus ref_fpga;
        ref_ui.init();
        ref_fpga.clear(0);
        expect(ref_ui.render_ra_toast_ingame(ref_fpga, unlock_toast, tpos), "golden toast render succeeded");
        const auto golden_toast = band_slice(ref_fpga, ty0, ty1);
        expect(band_has_nonzero(ref_fpga, ty0, ty1), "golden toast has non-zero pixels");

        for (auto hpos : all_pos) {
            const bool hud_bottom   = (hpos == PerfOsdPosition::BottomLeft || hpos == PerfOsdPosition::BottomRight);
            const bool toast_bottom = (tpos == net::RaToastPosition::Bottom);
            const bool same_edge    = (hud_bottom == toast_bottom);

            for (auto hsty : all_styles) {
                MenuRenderer ui;
                hal::FpgaBus fpga;
                ui.init();
                fpga.clear(0);

                PerfOsdConfig cfg{};
                cfg.enabled  = true;
                cfg.position = hpos;
                cfg.style    = hsty;
                cfg.metrics  = perf_metric::FPS | perf_metric::CPU | perf_metric::RAM |
                               perf_metric::BATTERY | perf_metric::POWER | perf_metric::CLOCK;

                // Step A: Perf HUD renders first
                ui.render_perf_osd_ingame(fpga, cfg, snap);

                // Step B: RA unlock toast triggers
                expect(ui.render_ra_toast_ingame(fpga, unlock_toast, tpos), "RA toast render over HUD");
                expect(band_slice(fpga, ty0, ty1) == golden_toast, "RA toast matches golden pixels after HUD");

                // If same edge (including tall 6-line CompactBox!), verify ZERO overhanging HUD pixels outside toast band
                if (same_edge) {
                    if (tpos == net::RaToastPosition::Top) {
                        expect(band_all_zero(fpga, 48, 128), "No dangling Top CompactBox pixels below Top RA toast");
                    } else {
                        expect(band_all_zero(fpga, 112, 192), "No dangling Bottom CompactBox pixels above Bottom RA toast");
                    }
                }

                // Step C: Periodic Perf HUD ticks while RA toast is active must NEVER touch a single toast pixel
                for (int tick = 0; tick < 5; ++tick) {
                    snap.fps_x10 = 580 + tick * 5;
                    snap.free_ram_kb = 170 + static_cast<uint32_t>(tick);
                    ui.render_perf_osd_ingame(fpga, cfg, snap);
                    expect(band_slice(fpga, ty0, ty1) == golden_toast, "RA toast intact after Perf HUD tick");
                    if (same_edge) {
                        if (tpos == net::RaToastPosition::Top) {
                            expect(band_all_zero(fpga, 48, 128), "No dangling Top HUD after tick during RA toast");
                        } else {
                            expect(band_all_zero(fpga, 112, 192), "No dangling Bottom HUD after tick during RA toast");
                        }
                    }
                }

                // Step D: RA toast expires -> band clears cleanly, then Perf HUD returns
                ui.clear_ra_toast_ingame(fpga);
                expect(band_all_zero(fpga, ty0, ty1), "RA toast band fully transparent after clear");
                ui.render_perf_osd_ingame(fpga, cfg, snap);
                if (same_edge) {
                    expect(band_has_nonzero(fpga, ty0, ty1), "Same-edge Perf HUD restores after RA toast clears");
                }
            }
        }
    }

    // 2. Volume & Brightness OSD during Top RA Toast (must shift to y=48..80, 0 pixels touched in 0..48)
    {
        MenuRenderer ui;
        hal::FpgaBus fpga;
        ui.init();
        fpga.clear(0);

        expect(ui.render_ra_toast_ingame(fpga, unlock_toast, net::RaToastPosition::Top), "Top RA toast for Vol OSD test");
        const auto golden_top = band_slice(fpga, 0, 48);

        // Press Vol+ 3 times while toast is active
        for (uint8_t v : {150u, 170u, 190u}) {
            ui.set_volume_osd(true, v, false);
            ui.render_volume_osd_ingame(fpga, v, false, false);
            expect(band_slice(fpga, 0, 48) == golden_top, "Volume OSD must not alter Top RA toast");
            expect(band_has_nonzero(fpga, 48, 80), "Volume OSD shifts cleanly below Top RA toast (y=48..80)");
        }
        // Volume OSD expires while Top RA toast is still active
        ui.set_volume_osd(false, 190, false);
        ui.render_volume_osd_ingame(fpga, 0, false, true);
        expect(band_slice(fpga, 0, 48) == golden_top, "Volume OSD clear must not alter Top RA toast");
        expect(band_all_zero(fpga, 48, 80), "Shifted Volume OSD clears cleanly at y=48..80");

        // Brightness OSD during Top RA toast
        ui.set_brightness_osd(true, 0.80f);
        ui.render_brightness_osd_ingame(fpga, 0.80f, false);
        expect(band_slice(fpga, 0, 48) == golden_top, "Brightness OSD must not alter Top RA toast");
        expect(band_has_nonzero(fpga, 48, 80), "Brightness OSD shifts cleanly below Top RA toast");
        ui.set_brightness_osd(false, 0.80f);
        ui.render_brightness_osd_ingame(fpga, 0.80f, true);
        expect(band_slice(fpga, 0, 48) == golden_top, "Brightness OSD clear must not alter Top RA toast");
        expect(band_all_zero(fpga, 48, 80), "Shifted Brightness OSD clears cleanly");

        // Reverse order: Volume OSD visible FIRST at y=8..32, then Top RA toast pops
        ui.clear_ra_toast_ingame(fpga);
        expect(band_all_zero(fpga, 0, 240), "Screen clean before reverse Vol->RA test");
        ui.set_volume_osd(true, 180, false);
        ui.render_volume_osd_ingame(fpga, 180, false, false);
        expect(band_has_nonzero(fpga, 0, 32), "Volume OSD renders at y=0..32 when no RA toast");
        expect(ui.render_ra_toast_ingame(fpga, unlock_toast, net::RaToastPosition::Top), "Top RA toast pops over active Vol OSD");
        expect(band_slice(fpga, 0, 48) == golden_top, "Top RA toast renders cleanly unoccluded when Vol OSD was active");
        expect(band_has_nonzero(fpga, 48, 80), "Previously active Vol OSD relocates to y=48..80");
        ui.clear_ra_toast_ingame(fpga);
        expect(band_all_zero(fpga, 0, 48), "Top RA toast clears 0..48 cleanly");
        expect(band_has_nonzero(fpga, 48, 80), "Relocated Vol OSD remains intact after RA toast clears");
        ui.set_volume_osd(false, 180, false);
        ui.render_volume_osd_ingame(fpga, 0, false, true);
        expect(band_all_zero(fpga, 0, 80), "Relocated Vol OSD clears completely on timeout");
    }

    // 3. System Toast during Bottom RA Toast (must never overwrite Bottom RA toast strips 192..240)
    {
        MenuRenderer ui;
        hal::FpgaBus fpga;
        ui.init();
        fpga.clear(0);

        expect(ui.render_ra_toast_ingame(fpga, unlock_toast, net::RaToastPosition::Bottom), "Bottom RA toast render");
        const auto golden_bot = band_slice(fpga, 192, 240);
        ui.set_toast(true, "Screenshot saved");
        ui.render_toast_ingame(fpga, false);
        expect(band_slice(fpga, 192, 240) == golden_bot, "System toast must not overwrite Bottom RA toast");
        ui.set_toast(false);
        ui.render_toast_ingame(fpga, true);
        expect(band_slice(fpga, 192, 240) == golden_bot, "System toast clear must not overwrite Bottom RA toast");
    }

    // 4. RA Progress/Challenge Indicator + Perf HUD + RA Toast
    {
        MenuRenderer ui;
        hal::FpgaBus fpga;
        ui.init();
        fpga.clear(0);

        PerfOsdConfig cfg{};
        cfg.enabled  = true;
        cfg.position = PerfOsdPosition::BottomLeft;
        cfg.style    = PerfOsdStyle::MinimalBar;
        cfg.metrics  = perf_metric::FPS | perf_metric::RAM;

        net::RaProgressState prog{};
        prog.visible       = true;
        prog.progress_text = "2/15";
        net::RaChallengeState chal{};

        ui.render_perf_osd_ingame(fpga, cfg, snap);
        ui.render_ra_indicator_ingame(fpga, prog, chal, net::RaToastPosition::Top);
        ui.render_perf_osd_ingame(fpga, cfg, snap);

        expect(ui.render_ra_toast_ingame(fpga, unlock_toast, net::RaToastPosition::Top), "Top RA toast with indicator + bottom HUD");
        const auto golden_top = band_slice(fpga, 0, 48);
        ui.clear_ra_indicator_ingame(fpga);
        ui.render_perf_osd_ingame(fpga, cfg, snap);
        expect(band_slice(fpga, 0, 48) == golden_top, "Clearing indicator & ticking opposite HUD preserves Top RA toast");
    }

    std::cout << "[overlay_test] " << (checks - fails) << "/" << checks << " pixel assertions passed";
    if (fails > 0) std::cout << " (" << fails << " FAILED)";
    std::cout << "\n";
    return fails == 0 ? 0 : 1;
}

static void print_usage(const char* prog) {
    std::cout
        << "GEM OS Host-Side UI Screenshot & Pixel-Layout Verification Harness\n"
        << "Usage: " << prog << " [options]\n\n"
        << "Options:\n"
        << "  --langs   all|en,de,es,fr,it,pt,zh,ja,ko,hi   Languages to render/audit (default: all)\n"
        << "  --themes  all|synthwave,pipboy,dmg,...        Themes to render/audit (default: synthwave,pipboy)\n"
        << "  --screens all|home,browser,settings_hub,...   Screens to render/audit (default: all)\n"
        << "  --no-png                                      Audit-only fast mode (skip writing PNGs)\n"
        << "  --out     <dir>                               Output directory (default: tools/ui_harness/out)\n"
        << "  --strict                                      Exit with code 1 if any layout issue is detected\n"
        << "  --test-overlays                               Run pixel-level in-game RA toast & OSD regression tests\n"
        << "  --list                                        List all languages, themes, and screens\n"
        << "  --help                                        Show this help\n";
}

int main(int argc, char** argv) {
    std::string langs_arg   = "all";
    std::string themes_arg  = "synthwave,pipboy";
    std::string screens_arg = "all";
    std::string out_arg     = fs::exists("tools/ui_harness") ? "tools/ui_harness/out" : "out";
    bool no_png = false;
    bool strict = false;
    bool list_only = false;
    bool test_overlays = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "ERROR: Missing value for " << flag << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (a == "--list") {
            list_only = true;
        } else if (a == "--test-overlays") {
            test_overlays = true;
        } else if (a == "--langs") {
            langs_arg = need_val("--langs");
        } else if (a == "--themes") {
            themes_arg = need_val("--themes");
        } else if (a == "--screens") {
            screens_arg = need_val("--screens");
        } else if (a == "--out") {
            out_arg = need_val("--out");
        } else if (a == "--no-png") {
            no_png = true;
        } else if (a == "--strict") {
            strict = true;
        } else {
            std::cerr << "ERROR: Unknown argument: " << a << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (test_overlays) {
        return run_ingame_overlay_tests();
    }

    const auto all_screens = build_screen_registry();

    if (list_only) {
        std::cout << "Languages (" << (sizeof(kAllLangs) / sizeof(kAllLangs[0])) << "): ";
        for (size_t i = 0; i < sizeof(kAllLangs) / sizeof(kAllLangs[0]); ++i) {
            if (i) std::cout << ", ";
            std::cout << kAllLangs[i].code;
        }
        std::cout << "\nThemes (" << (sizeof(kAllThemes) / sizeof(kAllThemes[0])) << "): ";
        for (size_t i = 0; i < sizeof(kAllThemes) / sizeof(kAllThemes[0]); ++i) {
            if (i) std::cout << ", ";
            std::cout << kAllThemes[i].slug;
        }
        std::cout << "\nScreens (" << all_screens.size() << "):\n";
        for (const auto& sc : all_screens) {
            std::cout << "  " << sc.name << "\n";
        }
        return 0;
    }

    // Resolve languages
    std::vector<LangSpec> sel_langs;
    if (to_lower(langs_arg) == "all") {
        for (const auto& l : kAllLangs) sel_langs.push_back(l);
    } else {
        for (const auto& tok : split_csv(langs_arg)) {
            const std::string low = to_lower(tok);
            bool found = false;
            for (const auto& l : kAllLangs) {
                if (low == l.code || low == to_lower(l.name)) {
                    sel_langs.push_back(l);
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::cerr << "ERROR: Unknown language '" << tok << "'. Use --list to see valid values.\n";
                return 2;
            }
        }
    }

    // Resolve themes
    std::vector<ThemeSpec> sel_themes;
    if (to_lower(themes_arg) == "all") {
        for (const auto& t : kAllThemes) sel_themes.push_back(t);
    } else {
        for (const auto& tok : split_csv(themes_arg)) {
            const std::string low = to_lower(tok);
            bool found = false;
            for (const auto& t : kAllThemes) {
                if (low == t.slug || low == t.alias) {
                    sel_themes.push_back(t);
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::cerr << "ERROR: Unknown theme '" << tok << "'. Use --list to see valid values.\n";
                return 2;
            }
        }
    }

    // Resolve screens
    std::vector<size_t> sel_screens;
    if (to_lower(screens_arg) == "all") {
        for (size_t i = 0; i < all_screens.size(); ++i) sel_screens.push_back(i);
    } else {
        for (const auto& tok : split_csv(screens_arg)) {
            const std::string low = to_lower(tok);
            bool found = false;
            for (size_t i = 0; i < all_screens.size(); ++i) {
                if (low == all_screens[i].name) {
                    sel_screens.push_back(i);
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::cerr << "ERROR: Unknown screen '" << tok << "'. Use --list to see valid values.\n";
                return 2;
            }
        }
    }

    MenuRenderer ui;
    if (!ui.init()) {
        std::cerr << "ERROR: MenuRenderer::init() failed\n";
        return 1;
    }
    hal::FpgaBus fpga;

    fs::path out_dir(out_arg);
    std::error_code ec;
    fs::create_directories(out_dir, ec);

    std::vector<AuditIssue> issues;
    size_t total_renders = 0;
    size_t total_pngs    = 0;
    size_t total_draws   = 0;

    // Render and audit every selected (theme, screen, language).
    // Always capture English baseline per (theme, screen) first for diffing TRUNCATION and OVERLAP.
    for (const auto& theme : sel_themes) {
        ui.set_theme(theme.id);
        ui.set_pipboy_color(PipBoyColor::Green);
        ui.set_pipboy_banner(PipBoyBanner::VaultTecStat);
        ui.set_pipboy_vault_num("33");
        ui.set_pipboy_art_filter(true);

        for (size_t sidx : sel_screens) {
            const auto& scr = all_screens[sidx];

            // Capture English baseline draws first
            i18n::set_language(i18n::Lang::English);
            ui.clear_marquee();
            ui.clear_crt_dirty_band();
            fpga.clear();
            g_cur_draws.clear();
            scr.render(ui, fpga, theme.id, i18n::Lang::English);
            const std::vector<TextDraw> en_draws = g_cur_draws;

            for (const auto& lang : sel_langs) {
                const bool is_en = (lang.id == i18n::Lang::English);
                std::vector<TextDraw> bg_draws;
                if (scr.bg_render) {
                    i18n::set_language(lang.id);
                    ui.clear_marquee();
                    ui.clear_crt_dirty_band();
                    fpga.clear();
                    g_cur_draws.clear();
                    scr.bg_render(ui, fpga, theme.id, lang.id);
                    bg_draws = g_cur_draws;
                }

                std::vector<TextDraw> draws;
                if (is_en && !scr.bg_render) {
                    // Reuse English framebuffer & draws we just rendered!
                    draws = en_draws;
                } else {
                    i18n::set_language(lang.id);
                    ui.clear_marquee();
                    ui.clear_crt_dirty_band();
                    fpga.clear();
                    g_cur_draws.clear();
                    scr.render(ui, fpga, theme.id, lang.id);
                    draws = g_cur_draws;
                }

                ++total_renders;
                total_draws += draws.size();

                audit_screen_draws(theme.slug, lang.code, is_en, scr.name,
                                   draws, en_draws,
                                   scr.bg_render ? &bg_draws : nullptr,
                                   issues);

                if (!no_png) {
                    const fs::path png_path = out_dir / "png" / theme.slug / lang.code / (scr.name + ".png");
                    if (save_framebuffer_png(fpga.framebuffer(), png_path)) {
                        ++total_pngs;
                    }
                }
            }
        }
    }

    // Aggregate statistics
    size_t cnt_trunc = 0, cnt_off = 0, cnt_ov = 0, cnt_miss = 0;
    std::map<std::string, size_t> by_lang;
    std::map<std::string, size_t> by_screen;
    for (const auto& iss : issues) {
        switch (iss.kind) {
            case IssueKind::Truncation:   ++cnt_trunc; break;
            case IssueKind::Offscreen:    ++cnt_off;   break;
            case IssueKind::Overlap:      ++cnt_ov;    break;
            case IssueKind::MissingGlyph: ++cnt_miss;  break;
        }
        ++by_lang[iss.lang];
        ++by_screen[iss.screen];
    }

    // Write detailed report.txt
    const fs::path report_path = out_dir / "report.txt";
    {
        std::ofstream rep(report_path);
        rep << "GEM OS UI Harness Pixel-Layout Audit Report\n";
        rep << "===========================================\n";
        rep << "GEM OS Version : " << GEM_OS_VERSION << "\n";
        rep << "Themes (" << sel_themes.size() << ")     : ";
        for (size_t i = 0; i < sel_themes.size(); ++i) rep << (i ? "," : "") << sel_themes[i].slug;
        rep << "\nLanguages (" << sel_langs.size() << ")  : ";
        for (size_t i = 0; i < sel_langs.size(); ++i) rep << (i ? "," : "") << sel_langs[i].code;
        rep << "\nScreens (" << sel_screens.size() << ")   : " << screens_arg << "\n";
        rep << "Total renders  : " << total_renders << " (unique text draws audited: " << total_draws << ")\n";
        rep << "PNGs written   : " << total_pngs << (no_png ? " (--no-png mode)" : "") << "\n\n";

        rep << "Issue Summary\n";
        rep << "-------------\n";
        rep << "  TOTAL         : " << issues.size() << "\n";
        rep << "  TRUNCATION    : " << cnt_trunc << "\n";
        rep << "  OFFSCREEN     : " << cnt_off << "\n";
        rep << "  OVERLAP       : " << cnt_ov << "\n";
        rep << "  MISSING_GLYPH : " << cnt_miss << "\n\n";

        if (!by_lang.empty()) {
            rep << "Issues by Language:\n";
            for (const auto& [k, v] : by_lang) {
                rep << "  " << std::left << std::setw(6) << k << ": " << v << "\n";
            }
            rep << "\n";
        }
        if (!by_screen.empty()) {
            rep << "Issues by Screen:\n";
            for (const auto& [k, v] : by_screen) {
                rep << "  " << std::left << std::setw(24) << k << ": " << v << "\n";
            }
            rep << "\n";
        }

        if (issues.empty()) {
            rep << "ALL CHECKS PASSED — 0 layout or glyph issues detected.\n";
        } else {
            rep << "Detailed Issues (" << issues.size() << ")\n";
            rep << "-------------------------\n";
            for (const auto& iss : issues) {
                rep << "[" << issue_kind_str(iss.kind) << "] "
                    << "theme=" << iss.theme
                    << " lang=" << iss.lang
                    << " screen=" << iss.screen
                    << " pos=(" << iss.x << "," << iss.y << ") "
                    << iss.detail << "\n";
            }
        }
    }

    // Concise stdout summary
    std::cout << "[ui_harness] Rendered " << total_renders << " frames ("
              << sel_themes.size() << " theme(s) x "
              << sel_screens.size() << " screen(s) x "
              << sel_langs.size() << " lang(s)), "
              << total_draws << " text draws audited";
    if (!no_png) {
        std::cout << ", " << total_pngs << " PNGs -> " << (out_dir / "png").string();
    }
    std::cout << "\n";

    std::cout << "[ui_harness] Issues: total=" << issues.size()
              << " (TRUNCATION=" << cnt_trunc
              << ", OFFSCREEN=" << cnt_off
              << ", OVERLAP=" << cnt_ov
              << ", MISSING_GLYPH=" << cnt_miss << ")\n";

    if (!issues.empty()) {
        const size_t preview = std::min<size_t>(issues.size(), 25);
        for (size_t i = 0; i < preview; ++i) {
            const auto& iss = issues[i];
            std::cout << "  [" << issue_kind_str(iss.kind) << "] "
                      << iss.theme << "/" << iss.lang << "/" << iss.screen
                      << " (" << iss.x << "," << iss.y << ") " << iss.detail << "\n";
        }
        if (issues.size() > preview) {
            std::cout << "  ... and " << (issues.size() - preview)
                      << " more (see " << report_path.string() << ")\n";
        }
    }
    std::cout << "[ui_harness] Report: " << report_path.string() << "\n";

    if (strict && !issues.empty()) {
        return 1;
    }
    return 0;
}
