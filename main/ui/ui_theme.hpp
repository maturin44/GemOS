#pragma once

#include "hal/board_rev4.hpp"
#include "ui/i18n.hpp"
#include <cstddef>
#include <cstdint>

namespace gamebub::ui {

// Persistent NVS enum values — never renumber existing IDs so user preferences stay stable across updates.
enum class UiTheme : uint8_t {
    Synthwave      = 0,  // Default retro synthwave theme
    Light          = 1,  // Minimalistic light (black on white)
    Dark           = 2,  // Minimalistic dark (white on black)
    Mascot         = 3,  // Gem Mascot (Bub pixel dino)
    DmgClassic     = 4,  // 1989 olive dot-matrix Game Boy
    SuperFamicom   = 5,  // Warm 16-bit light shell & 4-color buttons
    AtomicPurple   = 6,  // 90s translucent purple & exposed PCB
    GbaIndigo      = 7,  // 2001 royal indigo GBA & green power LED
    AmberCrt       = 8,  // Warm night amber phosphor CRT monitor
    QuestRpg       = 9,  // Classic 8-bit/16-bit RPG blue & gold windows
    SakuraTwilight = 10, // Cozy twilight plum & cherry blossoms
    ArcadeCabinet  = 11, // Midnight coin-op marquee neon
    PipBoy         = 12, // Curved 3D P1 green phosphor Pip-Boy CRT
    Count          = 13
};

// Persistent NVS enum values — never renumber existing IDs.
enum class PipBoyColor : uint8_t {
    Green  = 0, // Classic Fallout 3 / 4 P1 Phosphor Green (default)
    Amber  = 1, // Fallout: New Vegas P3 Warm Amber / Yellow
    Blue   = 2, // Fallout 3 / NV / 4 Vault-Tec Ice Blue
    Red    = 3, // Nuka-Cola / Enclave Tactical Red
    Purple = 4, // Wasteland Plasma Violet-Purple
    Count  = 5
};

inline constexpr const char* pipboy_color_label(PipBoyColor c) {
    switch (c) {
        case PipBoyColor::Amber:  return TRNW("Amber", 14);
        case PipBoyColor::Blue:   return TRNW("Blue", 14);
        case PipBoyColor::Red:    return TRNW("Red", 14);
        case PipBoyColor::Purple: return TRNW("Purple", 14);
        case PipBoyColor::Green:
        default:                  return TRNW("Green", 14);
    }
}

inline constexpr const char* pipboy_color_short_label(PipBoyColor c) {
    switch (c) {
        case PipBoyColor::Amber:  return TRNW("AMB", 5);
        case PipBoyColor::Blue:   return TRNW("BLU", 5);
        case PipBoyColor::Red:    return TRNW("RED", 5);
        case PipBoyColor::Purple: return TRNW("PRP", 5);
        case PipBoyColor::Green:
        default:                  return TRNW("GRN", 5);
    }
}

// Persistent NVS enum values — never renumber existing IDs.
enum class PipBoyBanner : uint8_t {
    VaultTecStat   = 0, // Classic STAT telemetry grid, AP bar & Vault-Tec emblem
    GemBoyStat     = 1, // GemBoy STAT-3000 (Bub phosphor mascot + limb bars & HP/AP)
    VaultBoy       = 2, // Classic thumbs-up Vault Boy portrait & S.P.E.C.I.A.L.
    VaultDoor      = 3, // Fallout Vault Gear Door with customizable Vault #
    WastelandRadio = 4, // Radio oscilloscope waveform, sliced sun & broadcast tower
    VatsArmor      = 5, // V.A.T.S. 95% targeting reticle + T-51b Power Armor helmet
    RadarCompass   = 6, // Circular CRT radar sweep + Fallout compass ruler
    Count          = 7
};

inline constexpr const char* pipboy_banner_label(PipBoyBanner b) {
    switch (b) {
        case PipBoyBanner::GemBoyStat:     return TRNW("GemBoy STAT", 17);
        case PipBoyBanner::VaultBoy:       return TRNW("Vault Boy", 17);
        case PipBoyBanner::VaultDoor:      return TRNW("Vault Door", 17);
        case PipBoyBanner::WastelandRadio: return TRNW("Radio Scope", 17);
        case PipBoyBanner::VatsArmor:      return TRNW("V.A.T.S. Armor", 17);
        case PipBoyBanner::RadarCompass:   return TRNW("Radar Compass", 17);
        case PipBoyBanner::VaultTecStat:
        default:                           return TRNW("Vault-Tec STAT", 17);
    }
}

inline constexpr const char* pipboy_banner_short_label(PipBoyBanner b) {
    switch (b) {
        case PipBoyBanner::GemBoyStat:     return TRNW("GemBoy", 8);
        case PipBoyBanner::VaultBoy:       return TRNW("VBoy", 8);
        case PipBoyBanner::VaultDoor:      return TRNW("Vault", 8);
        case PipBoyBanner::WastelandRadio: return TRNW("Radio", 8);
        case PipBoyBanner::VatsArmor:      return TRNW("VATS", 8);
        case PipBoyBanner::RadarCompass:   return TRNW("Radar", 8);
        case PipBoyBanner::VaultTecStat:
        default:                           return TRNW("STAT", 8);
    }
}

inline constexpr const char* pipboy_banner_desc(PipBoyBanner b) {
    switch (b) {
        case PipBoyBanner::GemBoyStat:     return TRNW("Bub phosphor mascot + limb & HP/AP bars", 41);
        case PipBoyBanner::VaultBoy:       return TRNW("Winking Vault Boy face + S.P.E.C.I.A.L.", 41);
        case PipBoyBanner::VaultDoor:      return TRNW("Vault blast door cog w/ custom Vault #", 41);
        case PipBoyBanner::WastelandRadio: return TRNW("Radio oscilloscope, sliced sun & tower", 41);
        case PipBoyBanner::VatsArmor:      return TRNW("T-51b Power Armor + V.A.T.S. 95% lock", 41);
        case PipBoyBanner::RadarCompass:   return TRNW("CRT radar sweep, blips & compass bar", 41);
        case PipBoyBanner::VaultTecStat:
        default:                           return TRNW("Vault-Tec wordmark + Pip-Boy CRT monitor", 41);
    }
}

struct PipBoyCrtTint {
    uint16_t sweep_r_q8, sweep_g_q8, sweep_b_q8; // Rolling phosphor refresh sweep weights
    uint16_t glare_r_q8, glare_g_q8, glare_b_q8; // Curved dome glass specular tint
    uint16_t beam_r_q8,  beam_g_q8,  beam_b_q8;  // Sleep/wake tube beam & cathode dot tint
    uint8_t  unlit_r5,   unlit_g5,   unlit_b5;   // Subtle dark unlit tube base glow (0..1)
    uint8_t  bg_r,       bg_g,       bg_b;       // Box-art filter shadow floor (RGB888)
    uint8_t  peak_r,     peak_g,     peak_b;     // Box-art filter saturated phosphor peak (RGB888)
};

inline constexpr PipBoyCrtTint kPipBoyCrtTints[static_cast<size_t>(PipBoyColor::Count)] = {
    // Green (Classic P1 Phosphor)
    {  32, 256,  32,   90, 256, 116,   56, 256,  80,  0, 1, 0,    2,  10,   3,   64, 255, 104 },
    // Amber (Fallout: New Vegas P3 Amber/Yellow)
    { 256, 186,  24,  256, 196,  84,  256, 186,  28,  1, 1, 0,   12,   6,   1,  255, 198,  48 },
    // Blue (Vault-Tec Ice Blue)
    {  56, 212, 256,  104, 212, 256,   72, 216, 256,  0, 0, 1,    2,   8,  14,   96, 224, 255 },
    // Red (Tactical Crimson Red)
    { 256,  64,  56,  256,  98,  96,  256,  72,  68,  1, 0, 0,   14,   2,   3,  255,  96,  92 },
    // Purple (Plasma Violet-Purple)
    { 212,  96, 256,  216, 118, 256,  212, 104, 256,  1, 0, 1,   10,   3,  14,  216, 136, 255 },
};

inline constexpr const PipBoyCrtTint& pipboy_crt_tint(PipBoyColor c) {
    const size_t idx = static_cast<size_t>(c);
    return kPipBoyCrtTints[(idx < static_cast<size_t>(PipBoyColor::Count)) ? idx : 0u];
}

struct ThemeMeta {
    UiTheme     id;
    const char* name;
    const char* short_name;
    const char* group;
    const char* tagline;
};

// Curated display order for the Theme Picker (Signature -> Minimal -> Hardware -> Moods)
inline constexpr ThemeMeta kThemeCatalog[static_cast<size_t>(UiTheme::Count)] = {
    { UiTheme::Synthwave,      "Synthwave",       "Synth",  "GEM",          TRNW("Default retro neon sunset & grid", 41) },
    { UiTheme::Mascot,         "Gem Mascot",      "Mascot", "GEM",          TRNW("Bub pixel dino & emerald PCB", 41) },
    { UiTheme::Light,          "Minimal Light",   "Light",  TRNW("MIN", 5), TRNW("Crisp black-on-white monochrome", 41) },
    { UiTheme::Dark,           "Minimal Dark",    "Dark",   TRNW("MIN", 5), TRNW("Pure white-on-black OLED", 41) },
    { UiTheme::DmgClassic,     "DMG Classic",     "DMG",    TRNW("HW", 5),  TRNW("1989 olive dot-matrix LCD & LED", 41) },
    { UiTheme::SuperFamicom,   "Super Famicom",   "SFC",    TRNW("HW", 5),  TRNW("16-bit light shell & 4-color buttons", 41) },
    { UiTheme::AtomicPurple,   "Atomic Purple",   "Atomic", TRNW("HW", 5),  TRNW("90s translucent amethyst & gold PCB", 41) },
    { UiTheme::GbaIndigo,      "GBA Indigo",      "Indigo", TRNW("HW", 5),  TRNW("2001 royal indigo & green power LED", 41) },
    { UiTheme::PipBoy,         "Pip-Boy CRT",     "PipCRT", TRNW("MOOD", 5), TRNW("Curved 3D CRT (Color / SFX / Box Art)", 41) },
    { UiTheme::AmberCrt,       "Amber CRT",       "Amber",  TRNW("MOOD", 5), TRNW("Zero-blue warm amber phosphor CRT", 41) },
    { UiTheme::QuestRpg,       "8-Bit Quest",     "Quest",  TRNW("MOOD", 5), TRNW("Classic RPG blue & gold windows", 41) },
    { UiTheme::SakuraTwilight, "Sakura Twilight", "Sakura", TRNW("MOOD", 5), TRNW("Cozy plum dusk & cherry blossoms", 41) },
    { UiTheme::ArcadeCabinet,  "Arcade Cabinet",  "Arcade", TRNW("MOOD", 5), TRNW("Midnight coin-op marquee neon", 41) },
};

inline constexpr bool ui_theme_has_crt_curve(UiTheme t) {
    return t == UiTheme::PipBoy;
}

inline constexpr const ThemeMeta& ui_theme_meta(UiTheme t) {
    for (const auto& m : kThemeCatalog) {
        if (m.id == t) return m;
    }
    return kThemeCatalog[0];
}

inline constexpr int ui_theme_catalog_index(UiTheme t) {
    for (int i = 0; i < static_cast<int>(UiTheme::Count); ++i) {
        if (kThemeCatalog[i].id == t) return i;
    }
    return 0;
}

inline constexpr const char* ui_theme_label(UiTheme t) {
    return ui_theme_meta(t).name;
}

inline constexpr const char* ui_theme_short_label(UiTheme t) {
    return ui_theme_meta(t).short_name;
}

struct ThemePalette {
    // Surfaces
    uint16_t bg;
    uint16_t bg_dark;
    uint16_t bar;
    uint16_t bar_dk;
    uint16_t key;
    uint16_t sel;
    uint16_t sel_dk;
    uint16_t panel;
    uint16_t border;
    uint16_t track;
    uint16_t track_d;
    uint16_t warn_bg;

    // Foreground on normal surfaces
    uint16_t text;
    uint16_t dim;

    // Foreground & elements inside selected rows / cards / buttons (sel or sel_dk)
    uint16_t sel_text;
    uint16_t sel_dim;
    uint16_t sel_accent;
    uint16_t sel_bar;
    uint16_t sel_good;
    uint16_t sel_warn;
    uint16_t sel_track;
    uint16_t sel_pill_bg;
    uint16_t btn_danger_fg;

    // Semantic & brand accents on normal surfaces
    uint16_t fill;
    uint16_t accent;
    uint16_t accent2;
    uint16_t warn;
    uint16_t amber;
    uint16_t green;
    uint16_t gb;
    uint16_t gbc;
    uint16_t md;
    uint16_t wifi_on;
    uint16_t wifi_of;

    // Home tile icon badge internals
    uint16_t icon_bg;
    uint16_t icon_cutout;
    uint16_t icon_detail;

    // Styling flags
    bool     dual_header_divider;
};

namespace detail {
using gamebub::rev4::rgb888_to_argb1555;

// 0. Retro Synthwave (default on install)
inline constexpr ThemePalette kPaletteSynthwave = {
    rgb888_to_argb1555(16, 19, 27),    // bg
    rgb888_to_argb1555(10, 13, 22),    // bg_dark
    rgb888_to_argb1555(28, 34, 50),    // bar
    rgb888_to_argb1555(18, 24, 40),    // bar_dk
    rgb888_to_argb1555(34, 42, 62),    // key
    rgb888_to_argb1555(48, 108, 214),  // sel
    rgb888_to_argb1555(30, 58, 110),   // sel_dk
    rgb888_to_argb1555(16, 21, 36),    // panel
    rgb888_to_argb1555(52, 62, 88),    // border
    rgb888_to_argb1555(44, 52, 72),    // track
    rgb888_to_argb1555(24, 32, 52),    // track_d
    rgb888_to_argb1555(54, 24, 24),    // warn_bg

    rgb888_to_argb1555(236, 240, 248), // text
    rgb888_to_argb1555(145, 155, 175), // dim

    rgb888_to_argb1555(236, 240, 248), // sel_text
    rgb888_to_argb1555(204, 216, 236), // sel_dim
    rgb888_to_argb1555(0, 216, 255),   // sel_accent
    rgb888_to_argb1555(0, 216, 255),   // sel_bar
    rgb888_to_argb1555(72, 220, 128),  // sel_good
    rgb888_to_argb1555(255, 110, 90),  // sel_warn
    rgb888_to_argb1555(44, 52, 72),    // sel_track
    rgb888_to_argb1555(18, 24, 40),    // sel_pill_bg
    rgb888_to_argb1555(236, 240, 248), // btn_danger_fg

    rgb888_to_argb1555(72, 220, 128),  // fill
    rgb888_to_argb1555(0, 216, 255),   // accent
    rgb888_to_argb1555(255, 46, 151),  // accent2
    rgb888_to_argb1555(255, 110, 90),  // warn
    rgb888_to_argb1555(255, 202, 74),  // amber
    rgb888_to_argb1555(72, 220, 128),  // green
    rgb888_to_argb1555(120, 216, 132), // gb
    rgb888_to_argb1555(214, 112, 255), // gbc
    rgb888_to_argb1555(96, 176, 255),  // md
    rgb888_to_argb1555(64, 228, 144),  // wifi_on
    rgb888_to_argb1555(100, 110, 132), // wifi_of

    rgb888_to_argb1555(10, 13, 22),    // icon_bg
    rgb888_to_argb1555(10, 13, 22),    // icon_cutout
    rgb888_to_argb1555(236, 240, 248), // icon_detail
    true,
};

// 1. Minimalistic Light (black on white)
inline constexpr ThemePalette kPaletteLight = {
    rgb888_to_argb1555(248, 248, 248), // bg
    rgb888_to_argb1555(255, 255, 255), // bg_dark
    rgb888_to_argb1555(232, 232, 232), // bar
    rgb888_to_argb1555(232, 232, 232), // bar_dk
    rgb888_to_argb1555(224, 224, 224), // key
    rgb888_to_argb1555(16, 16, 16),    // sel
    rgb888_to_argb1555(16, 16, 16),    // sel_dk
    rgb888_to_argb1555(240, 240, 240), // panel
    rgb888_to_argb1555(136, 136, 136), // border
    rgb888_to_argb1555(200, 200, 200), // track
    rgb888_to_argb1555(216, 216, 216), // track_d
    rgb888_to_argb1555(232, 232, 232), // warn_bg

    rgb888_to_argb1555(8, 8, 8),       // text
    rgb888_to_argb1555(96, 96, 96),    // dim

    rgb888_to_argb1555(255, 255, 255), // sel_text
    rgb888_to_argb1555(192, 192, 192), // sel_dim
    rgb888_to_argb1555(255, 255, 255), // sel_accent
    rgb888_to_argb1555(144, 144, 144), // sel_bar
    rgb888_to_argb1555(255, 255, 255), // sel_good
    rgb888_to_argb1555(255, 255, 255), // sel_warn
    rgb888_to_argb1555(88, 88, 88),    // sel_track
    rgb888_to_argb1555(248, 248, 248), // sel_pill_bg
    rgb888_to_argb1555(255, 255, 255), // btn_danger_fg

    rgb888_to_argb1555(16, 16, 16),    // fill
    rgb888_to_argb1555(8, 8, 8),       // accent
    rgb888_to_argb1555(56, 56, 56),    // accent2
    rgb888_to_argb1555(8, 8, 8),       // warn
    rgb888_to_argb1555(48, 48, 48),    // amber
    rgb888_to_argb1555(24, 24, 24),    // green
    rgb888_to_argb1555(32, 32, 32),    // gb
    rgb888_to_argb1555(48, 48, 48),    // gbc
    rgb888_to_argb1555(24, 24, 24),    // md
    rgb888_to_argb1555(16, 16, 16),    // wifi_on
    rgb888_to_argb1555(120, 120, 120), // wifi_of

    rgb888_to_argb1555(255, 255, 255), // icon_bg
    rgb888_to_argb1555(255, 255, 255), // icon_cutout
    rgb888_to_argb1555(24, 24, 24),    // icon_detail
    false,
};

// 2. Minimalistic Dark (white on black)
inline constexpr ThemePalette kPaletteDark = {
    rgb888_to_argb1555(8, 8, 8),       // bg
    rgb888_to_argb1555(0, 0, 0),       // bg_dark
    rgb888_to_argb1555(24, 24, 24),    // bar
    rgb888_to_argb1555(16, 16, 16),    // bar_dk
    rgb888_to_argb1555(32, 32, 32),    // key
    rgb888_to_argb1555(240, 240, 240), // sel
    rgb888_to_argb1555(240, 240, 240), // sel_dk
    rgb888_to_argb1555(16, 16, 16),    // panel
    rgb888_to_argb1555(96, 96, 96),    // border
    rgb888_to_argb1555(56, 56, 56),    // track
    rgb888_to_argb1555(32, 32, 32),    // track_d
    rgb888_to_argb1555(24, 24, 24),    // warn_bg

    rgb888_to_argb1555(248, 248, 248), // text
    rgb888_to_argb1555(152, 152, 152), // dim

    rgb888_to_argb1555(8, 8, 8),       // sel_text
    rgb888_to_argb1555(72, 72, 72),    // sel_dim
    rgb888_to_argb1555(8, 8, 8),       // sel_accent
    rgb888_to_argb1555(120, 120, 120), // sel_bar
    rgb888_to_argb1555(8, 8, 8),       // sel_good
    rgb888_to_argb1555(8, 8, 8),       // sel_warn
    rgb888_to_argb1555(176, 176, 176), // sel_track
    rgb888_to_argb1555(16, 16, 16),    // sel_pill_bg
    rgb888_to_argb1555(8, 8, 8),       // btn_danger_fg

    rgb888_to_argb1555(248, 248, 248), // fill
    rgb888_to_argb1555(248, 248, 248), // accent
    rgb888_to_argb1555(192, 192, 192), // accent2
    rgb888_to_argb1555(248, 248, 248), // warn
    rgb888_to_argb1555(208, 208, 208), // amber
    rgb888_to_argb1555(232, 232, 232), // green
    rgb888_to_argb1555(224, 224, 224), // gb
    rgb888_to_argb1555(208, 208, 208), // gbc
    rgb888_to_argb1555(240, 240, 240), // md
    rgb888_to_argb1555(248, 248, 248), // wifi_on
    rgb888_to_argb1555(112, 112, 112), // wifi_of

    rgb888_to_argb1555(8, 8, 8),       // icon_bg
    rgb888_to_argb1555(8, 8, 8),       // icon_cutout
    rgb888_to_argb1555(240, 240, 240), // icon_detail
    false,
};

// 3. Gem Mascot (emerald forest, dino lime, golden belly & orange spikes)
inline constexpr ThemePalette kPaletteMascot = {
    rgb888_to_argb1555(12, 28, 22),    // bg
    rgb888_to_argb1555(8, 20, 16),     // bg_dark
    rgb888_to_argb1555(20, 44, 34),    // bar
    rgb888_to_argb1555(12, 30, 22),    // bar_dk
    rgb888_to_argb1555(26, 54, 42),    // key
    rgb888_to_argb1555(32, 116, 72),   // sel
    rgb888_to_argb1555(24, 88, 56),    // sel_dk
    rgb888_to_argb1555(16, 36, 28),    // panel
    rgb888_to_argb1555(40, 96, 72),    // border
    rgb888_to_argb1555(28, 64, 48),    // track
    rgb888_to_argb1555(18, 44, 34),    // track_d
    rgb888_to_argb1555(52, 26, 20),    // warn_bg

    rgb888_to_argb1555(244, 248, 232), // text
    rgb888_to_argb1555(140, 184, 156), // dim

    rgb888_to_argb1555(252, 252, 240), // sel_text
    rgb888_to_argb1555(208, 236, 204), // sel_dim
    rgb888_to_argb1555(252, 224, 96),  // sel_accent
    rgb888_to_argb1555(252, 224, 96),  // sel_bar
    rgb888_to_argb1555(120, 248, 128), // sel_good
    rgb888_to_argb1555(255, 136, 96),  // sel_warn
    rgb888_to_argb1555(16, 56, 38),    // sel_track
    rgb888_to_argb1555(12, 30, 22),    // sel_pill_bg
    rgb888_to_argb1555(252, 252, 240), // btn_danger_fg

    rgb888_to_argb1555(80, 216, 72),   // fill
    rgb888_to_argb1555(80, 216, 72),   // accent
    rgb888_to_argb1555(248, 144, 48),  // accent2
    rgb888_to_argb1555(248, 96, 80),   // warn
    rgb888_to_argb1555(252, 224, 96),  // amber
    rgb888_to_argb1555(80, 224, 112),  // green
    rgb888_to_argb1555(120, 232, 104), // gb
    rgb888_to_argb1555(72, 216, 232),  // gbc
    rgb888_to_argb1555(128, 184, 255), // md
    rgb888_to_argb1555(88, 232, 112),  // wifi_on
    rgb888_to_argb1555(96, 128, 112),  // wifi_of

    rgb888_to_argb1555(8, 22, 16),     // icon_bg
    rgb888_to_argb1555(8, 22, 16),     // icon_cutout
    rgb888_to_argb1555(252, 224, 96),  // icon_detail
    true,
};

// 4. DMG Classic (1989 olive dot-matrix 4-shade LCD + DMG bezel maroon accent)
inline constexpr ThemePalette kPaletteDmgClassic = {
    rgb888_to_argb1555(144, 176, 16),  // bg
    rgb888_to_argb1555(152, 184, 16),  // bg_dark
    rgb888_to_argb1555(128, 160, 16),  // bar
    rgb888_to_argb1555(128, 160, 16),  // bar_dk
    rgb888_to_argb1555(120, 152, 16),  // key
    rgb888_to_argb1555(16, 56, 16),    // sel
    rgb888_to_argb1555(16, 56, 16),    // sel_dk
    rgb888_to_argb1555(136, 168, 16),  // panel
    rgb888_to_argb1555(48, 96, 48),    // border
    rgb888_to_argb1555(104, 136, 24),  // track
    rgb888_to_argb1555(112, 144, 16),  // track_d
    rgb888_to_argb1555(128, 160, 16),  // warn_bg

    rgb888_to_argb1555(16, 56, 16),    // text
    rgb888_to_argb1555(48, 96, 48),    // dim

    rgb888_to_argb1555(168, 200, 24),  // sel_text
    rgb888_to_argb1555(128, 168, 24),  // sel_dim
    rgb888_to_argb1555(176, 208, 32),  // sel_accent
    rgb888_to_argb1555(80, 128, 48),   // sel_bar
    rgb888_to_argb1555(168, 200, 24),  // sel_good
    rgb888_to_argb1555(176, 208, 32),  // sel_warn
    rgb888_to_argb1555(48, 96, 48),    // sel_track
    rgb888_to_argb1555(152, 184, 16),  // sel_pill_bg
    rgb888_to_argb1555(168, 200, 24),  // btn_danger_fg

    rgb888_to_argb1555(16, 56, 16),    // fill
    rgb888_to_argb1555(16, 56, 16),    // accent
    rgb888_to_argb1555(136, 32, 64),   // accent2 (DMG lens magenta-maroon)
    rgb888_to_argb1555(128, 24, 56),   // warn
    rgb888_to_argb1555(40, 88, 32),    // amber
    rgb888_to_argb1555(16, 56, 16),    // green
    rgb888_to_argb1555(16, 56, 16),    // gb
    rgb888_to_argb1555(40, 88, 40),    // gbc
    rgb888_to_argb1555(24, 72, 32),    // md
    rgb888_to_argb1555(16, 56, 16),    // wifi_on
    rgb888_to_argb1555(64, 112, 48),   // wifi_of

    rgb888_to_argb1555(152, 184, 16),  // icon_bg
    rgb888_to_argb1555(152, 184, 16),  // icon_cutout
    rgb888_to_argb1555(16, 56, 16),    // icon_detail
    true,
};

// 5. Super Famicom (16-bit warm light shell + 4-color red/yellow/green/blue buttons)
inline constexpr ThemePalette kPaletteSuperFamicom = {
    rgb888_to_argb1555(228, 224, 216), // bg
    rgb888_to_argb1555(236, 232, 224), // bg_dark
    rgb888_to_argb1555(216, 212, 204), // bar
    rgb888_to_argb1555(212, 208, 200), // bar_dk
    rgb888_to_argb1555(208, 204, 196), // key
    rgb888_to_argb1555(40, 42, 52),    // sel
    rgb888_to_argb1555(40, 42, 52),    // sel_dk
    rgb888_to_argb1555(244, 240, 232), // panel
    rgb888_to_argb1555(136, 132, 128), // border
    rgb888_to_argb1555(184, 180, 172), // track
    rgb888_to_argb1555(204, 200, 192), // track_d
    rgb888_to_argb1555(248, 224, 220), // warn_bg

    rgb888_to_argb1555(28, 30, 36),    // text
    rgb888_to_argb1555(92, 92, 98),    // dim

    rgb888_to_argb1555(252, 250, 246), // sel_text
    rgb888_to_argb1555(196, 194, 202), // sel_dim
    rgb888_to_argb1555(252, 212, 56),  // sel_accent (SFC yellow)
    rgb888_to_argb1555(232, 56, 56),   // sel_bar (SFC red)
    rgb888_to_argb1555(64, 216, 112),  // sel_good (SFC green)
    rgb888_to_argb1555(255, 112, 104), // sel_warn
    rgb888_to_argb1555(80, 82, 96),    // sel_track
    rgb888_to_argb1555(240, 236, 228), // sel_pill_bg
    rgb888_to_argb1555(255, 255, 255), // btn_danger_fg

    rgb888_to_argb1555(20, 136, 64),   // fill (SFC green)
    rgb888_to_argb1555(24, 88, 208),   // accent (SFC blue)
    rgb888_to_argb1555(208, 36, 40),   // accent2 (SFC red)
    rgb888_to_argb1555(208, 36, 40),   // warn
    rgb888_to_argb1555(184, 124, 0),   // amber (SFC gold-ochre)
    rgb888_to_argb1555(20, 136, 64),   // green (SFC green)
    rgb888_to_argb1555(20, 136, 64),   // gb
    rgb888_to_argb1555(112, 64, 184),  // gbc (SNES purple)
    rgb888_to_argb1555(24, 88, 208),   // md
    rgb888_to_argb1555(20, 136, 64),   // wifi_on
    rgb888_to_argb1555(128, 124, 120), // wifi_of

    rgb888_to_argb1555(244, 240, 232), // icon_bg
    rgb888_to_argb1555(244, 240, 232), // icon_cutout
    rgb888_to_argb1555(40, 42, 52),    // icon_detail
    true,
};

// 6. Atomic Purple (90s translucent amethyst + exposed gold PCB traces & electric lime)
inline constexpr ThemePalette kPaletteAtomicPurple = {
    rgb888_to_argb1555(24, 14, 42),    // bg
    rgb888_to_argb1555(18, 10, 32),    // bg_dark
    rgb888_to_argb1555(38, 22, 64),    // bar
    rgb888_to_argb1555(26, 14, 46),    // bar_dk
    rgb888_to_argb1555(46, 28, 78),    // key
    rgb888_to_argb1555(92, 52, 168),   // sel
    rgb888_to_argb1555(68, 36, 128),   // sel_dk
    rgb888_to_argb1555(32, 18, 56),    // panel
    rgb888_to_argb1555(104, 72, 160),  // border
    rgb888_to_argb1555(54, 34, 88),    // track
    rgb888_to_argb1555(36, 20, 62),    // track_d
    rgb888_to_argb1555(64, 20, 44),    // warn_bg

    rgb888_to_argb1555(244, 236, 255), // text
    rgb888_to_argb1555(168, 144, 204), // dim

    rgb888_to_argb1555(255, 252, 255), // sel_text
    rgb888_to_argb1555(220, 204, 248), // sel_dim
    rgb888_to_argb1555(152, 248, 88),  // sel_accent (electric lime)
    rgb888_to_argb1555(244, 196, 64),  // sel_bar (gold PCB)
    rgb888_to_argb1555(128, 248, 120), // sel_good
    rgb888_to_argb1555(255, 112, 144), // sel_warn
    rgb888_to_argb1555(44, 24, 80),    // sel_track
    rgb888_to_argb1555(24, 12, 44),    // sel_pill_bg
    rgb888_to_argb1555(255, 252, 255), // btn_danger_fg

    rgb888_to_argb1555(136, 240, 96),  // fill
    rgb888_to_argb1555(192, 136, 255), // accent
    rgb888_to_argb1555(244, 196, 64),  // accent2 (gold copper trace)
    rgb888_to_argb1555(255, 96, 136),  // warn
    rgb888_to_argb1555(244, 196, 64),  // amber
    rgb888_to_argb1555(136, 240, 96),  // green
    rgb888_to_argb1555(136, 240, 96),  // gb
    rgb888_to_argb1555(216, 136, 255), // gbc
    rgb888_to_argb1555(104, 192, 255), // md
    rgb888_to_argb1555(136, 240, 96),  // wifi_on
    rgb888_to_argb1555(112, 92, 148),  // wifi_of

    rgb888_to_argb1555(18, 10, 32),    // icon_bg
    rgb888_to_argb1555(18, 10, 32),    // icon_cutout
    rgb888_to_argb1555(244, 196, 64),  // icon_detail
    true,
};

// 7. GBA Indigo (2001 royal indigo shell + light-gray buttons + green power LED)
inline constexpr ThemePalette kPaletteGbaIndigo = {
    rgb888_to_argb1555(24, 24, 66),    // bg
    rgb888_to_argb1555(18, 18, 52),    // bg_dark
    rgb888_to_argb1555(36, 36, 94),    // bar
    rgb888_to_argb1555(22, 22, 62),    // bar_dk
    rgb888_to_argb1555(46, 46, 112),   // key
    rgb888_to_argb1555(64, 62, 160),   // sel
    rgb888_to_argb1555(52, 50, 136),   // sel_dk
    rgb888_to_argb1555(30, 30, 82),    // panel
    rgb888_to_argb1555(96, 96, 168),   // border
    rgb888_to_argb1555(52, 52, 118),   // track
    rgb888_to_argb1555(28, 28, 76),    // track_d
    rgb888_to_argb1555(68, 24, 48),    // warn_bg

    rgb888_to_argb1555(240, 242, 248), // text
    rgb888_to_argb1555(160, 164, 200), // dim

    rgb888_to_argb1555(252, 252, 255), // sel_text
    rgb888_to_argb1555(212, 216, 240), // sel_dim
    rgb888_to_argb1555(72, 240, 120),  // sel_accent (power LED green)
    rgb888_to_argb1555(72, 240, 120),  // sel_bar
    rgb888_to_argb1555(72, 240, 120),  // sel_good
    rgb888_to_argb1555(255, 112, 96),  // sel_warn
    rgb888_to_argb1555(32, 32, 88),    // sel_track
    rgb888_to_argb1555(20, 20, 56),    // sel_pill_bg
    rgb888_to_argb1555(252, 252, 255), // btn_danger_fg

    rgb888_to_argb1555(72, 240, 120),  // fill
    rgb888_to_argb1555(168, 176, 255), // accent
    rgb888_to_argb1555(216, 220, 232), // accent2 (GBA light-gray trim)
    rgb888_to_argb1555(255, 96, 96),   // warn
    rgb888_to_argb1555(255, 208, 88),  // amber
    rgb888_to_argb1555(72, 240, 120),  // green
    rgb888_to_argb1555(128, 232, 136), // gb
    rgb888_to_argb1555(216, 136, 255), // gbc
    rgb888_to_argb1555(112, 192, 255), // md
    rgb888_to_argb1555(72, 240, 120),  // wifi_on
    rgb888_to_argb1555(112, 116, 152), // wifi_of

    rgb888_to_argb1555(16, 16, 46),    // icon_bg
    rgb888_to_argb1555(16, 16, 46),    // icon_cutout
    rgb888_to_argb1555(216, 220, 232), // icon_detail
    true,
};

// 8. Amber CRT (zero-blue-light warm night amber phosphor monitor)
inline constexpr ThemePalette kPaletteAmberCrt = {
    rgb888_to_argb1555(14, 8, 0),      // bg
    rgb888_to_argb1555(8, 4, 0),       // bg_dark
    rgb888_to_argb1555(28, 16, 0),     // bar
    rgb888_to_argb1555(16, 8, 0),      // bar_dk
    rgb888_to_argb1555(36, 20, 0),     // key
    rgb888_to_argb1555(224, 136, 8),   // sel
    rgb888_to_argb1555(208, 120, 8),   // sel_dk
    rgb888_to_argb1555(20, 12, 0),     // panel
    rgb888_to_argb1555(120, 68, 8),    // border
    rgb888_to_argb1555(56, 32, 0),     // track
    rgb888_to_argb1555(28, 16, 0),     // track_d
    rgb888_to_argb1555(44, 16, 0),     // warn_bg

    rgb888_to_argb1555(255, 192, 64),  // text
    rgb888_to_argb1555(168, 104, 24),  // dim

    rgb888_to_argb1555(12, 6, 0),      // sel_text
    rgb888_to_argb1555(48, 24, 0),     // sel_dim
    rgb888_to_argb1555(12, 6, 0),      // sel_accent
    rgb888_to_argb1555(255, 232, 136), // sel_bar
    rgb888_to_argb1555(12, 6, 0),      // sel_good
    rgb888_to_argb1555(12, 6, 0),      // sel_warn
    rgb888_to_argb1555(136, 76, 8),    // sel_track
    rgb888_to_argb1555(16, 8, 0),      // sel_pill_bg
    rgb888_to_argb1555(12, 6, 0),      // btn_danger_fg

    rgb888_to_argb1555(255, 184, 32),  // fill
    rgb888_to_argb1555(255, 176, 24),  // accent
    rgb888_to_argb1555(255, 112, 16),  // accent2
    rgb888_to_argb1555(255, 96, 16),   // warn
    rgb888_to_argb1555(255, 176, 24),  // amber
    rgb888_to_argb1555(255, 212, 88),  // green
    rgb888_to_argb1555(255, 208, 80),  // gb
    rgb888_to_argb1555(255, 144, 32),  // gbc
    rgb888_to_argb1555(255, 184, 56),  // md
    rgb888_to_argb1555(255, 208, 64),  // wifi_on
    rgb888_to_argb1555(112, 64, 12),   // wifi_of

    rgb888_to_argb1555(8, 4, 0),       // icon_bg
    rgb888_to_argb1555(8, 4, 0),       // icon_cutout
    rgb888_to_argb1555(255, 216, 104), // icon_detail
    false,
};

// 9. 8-Bit Quest (classic RPG royal-blue dialogue windows, crisp white frames & gold)
inline constexpr ThemePalette kPaletteQuestRpg = {
    rgb888_to_argb1555(10, 20, 64),    // bg
    rgb888_to_argb1555(6, 12, 44),     // bg_dark
    rgb888_to_argb1555(18, 40, 120),   // bar
    rgb888_to_argb1555(10, 22, 74),    // bar_dk
    rgb888_to_argb1555(24, 52, 140),   // key
    rgb888_to_argb1555(36, 88, 196),   // sel
    rgb888_to_argb1555(28, 68, 168),   // sel_dk
    rgb888_to_argb1555(14, 32, 104),   // panel
    rgb888_to_argb1555(224, 232, 248), // border (classic RPG white window frame)
    rgb888_to_argb1555(28, 56, 136),   // track
    rgb888_to_argb1555(12, 24, 80),    // track_d
    rgb888_to_argb1555(64, 16, 36),    // warn_bg

    rgb888_to_argb1555(248, 248, 244), // text
    rgb888_to_argb1555(168, 188, 232), // dim

    rgb888_to_argb1555(255, 255, 255), // sel_text
    rgb888_to_argb1555(216, 228, 255), // sel_dim
    rgb888_to_argb1555(255, 220, 72),  // sel_accent (quest gold)
    rgb888_to_argb1555(255, 220, 72),  // sel_bar
    rgb888_to_argb1555(96, 240, 144),  // sel_good
    rgb888_to_argb1555(255, 112, 96),  // sel_warn
    rgb888_to_argb1555(16, 40, 108),   // sel_track
    rgb888_to_argb1555(8, 18, 60),     // sel_pill_bg
    rgb888_to_argb1555(255, 255, 255), // btn_danger_fg

    rgb888_to_argb1555(88, 232, 136),  // fill
    rgb888_to_argb1555(255, 216, 64),  // accent (quest gold)
    rgb888_to_argb1555(255, 96, 112),  // accent2 (ruby heart)
    rgb888_to_argb1555(248, 88, 88),   // warn
    rgb888_to_argb1555(255, 216, 64),  // amber
    rgb888_to_argb1555(88, 232, 136),  // green
    rgb888_to_argb1555(112, 236, 136), // gb
    rgb888_to_argb1555(112, 216, 255), // gbc (MP crystal cyan)
    rgb888_to_argb1555(144, 192, 255), // md
    rgb888_to_argb1555(88, 232, 136),  // wifi_on
    rgb888_to_argb1555(112, 132, 184), // wifi_of

    rgb888_to_argb1555(8, 16, 56),     // icon_bg
    rgb888_to_argb1555(8, 16, 56),     // icon_cutout
    rgb888_to_argb1555(255, 216, 64),  // icon_detail
    true,
};

// 10. Sakura Twilight (cozy plum dusk, cherry-blossom pink, lantern gold & matcha mint)
inline constexpr ThemePalette kPaletteSakuraTwilight = {
    rgb888_to_argb1555(30, 20, 42),    // bg
    rgb888_to_argb1555(24, 16, 34),    // bg_dark
    rgb888_to_argb1555(46, 32, 62),    // bar
    rgb888_to_argb1555(32, 22, 46),    // bar_dk
    rgb888_to_argb1555(56, 40, 74),    // key
    rgb888_to_argb1555(116, 58, 108),  // sel
    rgb888_to_argb1555(86, 44, 86),    // sel_dk
    rgb888_to_argb1555(38, 26, 52),    // panel
    rgb888_to_argb1555(116, 84, 136),  // border
    rgb888_to_argb1555(68, 48, 88),    // track
    rgb888_to_argb1555(44, 30, 60),    // track_d
    rgb888_to_argb1555(68, 28, 44),    // warn_bg

    rgb888_to_argb1555(252, 240, 244), // text
    rgb888_to_argb1555(184, 152, 176), // dim

    rgb888_to_argb1555(255, 248, 250), // sel_text
    rgb888_to_argb1555(232, 200, 218), // sel_dim
    rgb888_to_argb1555(255, 176, 204), // sel_accent
    rgb888_to_argb1555(255, 158, 190), // sel_bar
    rgb888_to_argb1555(144, 236, 196), // sel_good
    rgb888_to_argb1555(255, 128, 128), // sel_warn
    rgb888_to_argb1555(56, 32, 64),    // sel_track
    rgb888_to_argb1555(32, 18, 44),    // sel_pill_bg
    rgb888_to_argb1555(255, 248, 250), // btn_danger_fg

    rgb888_to_argb1555(144, 232, 192), // fill (matcha mint)
    rgb888_to_argb1555(255, 158, 190), // accent (sakura pink)
    rgb888_to_argb1555(255, 214, 132), // accent2 (lantern gold)
    rgb888_to_argb1555(255, 112, 120), // warn
    rgb888_to_argb1555(255, 214, 132), // amber
    rgb888_to_argb1555(144, 232, 192), // green
    rgb888_to_argb1555(144, 232, 192), // gb
    rgb888_to_argb1555(208, 160, 255), // gbc (wisteria)
    rgb888_to_argb1555(144, 200, 255), // md
    rgb888_to_argb1555(144, 232, 192), // wifi_on
    rgb888_to_argb1555(132, 108, 136), // wifi_of

    rgb888_to_argb1555(22, 14, 32),    // icon_bg
    rgb888_to_argb1555(22, 14, 32),    // icon_cutout
    rgb888_to_argb1555(255, 214, 132), // icon_detail
    true,
};

// 11. Arcade Cabinet (midnight coin-op black, marquee red, insert-coin yellow & cobalt)
inline constexpr ThemePalette kPaletteArcadeCabinet = {
    rgb888_to_argb1555(14, 14, 24),    // bg
    rgb888_to_argb1555(8, 8, 16),      // bg_dark
    rgb888_to_argb1555(24, 24, 42),    // bar
    rgb888_to_argb1555(16, 16, 28),    // bar_dk
    rgb888_to_argb1555(32, 32, 54),    // key
    rgb888_to_argb1555(184, 28, 44),   // sel
    rgb888_to_argb1555(112, 20, 34),   // sel_dk
    rgb888_to_argb1555(18, 18, 32),    // panel
    rgb888_to_argb1555(68, 72, 112),   // border
    rgb888_to_argb1555(44, 44, 72),    // track
    rgb888_to_argb1555(24, 24, 44),    // track_d
    rgb888_to_argb1555(60, 14, 20),    // warn_bg

    rgb888_to_argb1555(248, 248, 252), // text
    rgb888_to_argb1555(152, 156, 184), // dim

    rgb888_to_argb1555(255, 255, 255), // sel_text
    rgb888_to_argb1555(236, 204, 212), // sel_dim
    rgb888_to_argb1555(255, 224, 48),  // sel_accent (insert-coin yellow)
    rgb888_to_argb1555(255, 224, 48),  // sel_bar
    rgb888_to_argb1555(80, 240, 128),  // sel_good
    rgb888_to_argb1555(255, 224, 48),  // sel_warn
    rgb888_to_argb1555(68, 16, 24),    // sel_track
    rgb888_to_argb1555(16, 16, 28),    // sel_pill_bg
    rgb888_to_argb1555(255, 255, 255), // btn_danger_fg

    rgb888_to_argb1555(64, 232, 120),  // fill (1UP green)
    rgb888_to_argb1555(255, 224, 48),  // accent (insert-coin yellow)
    rgb888_to_argb1555(255, 48, 64),   // accent2 (marquee red)
    rgb888_to_argb1555(255, 48, 64),   // warn
    rgb888_to_argb1555(255, 168, 32),  // amber
    rgb888_to_argb1555(64, 232, 120),  // green
    rgb888_to_argb1555(64, 232, 120),  // gb
    rgb888_to_argb1555(56, 168, 255),  // gbc (P2 cobalt)
    rgb888_to_argb1555(56, 168, 255),  // md
    rgb888_to_argb1555(64, 232, 120),  // wifi_on
    rgb888_to_argb1555(104, 108, 136), // wifi_of

    rgb888_to_argb1555(8, 8, 16),      // icon_bg
    rgb888_to_argb1555(8, 8, 16),      // icon_cutout
    rgb888_to_argb1555(255, 224, 48),  // icon_detail
    true,
};

// 12. Pip-Boy CRT (retro P1 green phosphor + curved 3D CRT tube post-filter)
inline constexpr ThemePalette kPalettePipBoy = {
    rgb888_to_argb1555(4, 16, 5),      // bg
    rgb888_to_argb1555(2, 10, 3),      // bg_dark
    rgb888_to_argb1555(8, 28, 10),     // bar
    rgb888_to_argb1555(4, 18, 6),      // bar_dk
    rgb888_to_argb1555(10, 36, 12),    // key
    rgb888_to_argb1555(40, 224, 84),   // sel (reverse-video glowing Pip-Boy green)
    rgb888_to_argb1555(32, 204, 72),   // sel_dk
    rgb888_to_argb1555(6, 22, 8),      // panel
    rgb888_to_argb1555(24, 128, 46),   // border
    rgb888_to_argb1555(14, 58, 20),    // track
    rgb888_to_argb1555(8, 32, 11),     // track_d
    rgb888_to_argb1555(16, 48, 16),    // warn_bg

    rgb888_to_argb1555(64, 255, 104),  // text (luminous P1 phosphor green)
    rgb888_to_argb1555(28, 152, 56),   // dim

    rgb888_to_argb1555(2, 12, 4),      // sel_text (pitch phosphor-black on green)
    rgb888_to_argb1555(8, 44, 16),     // sel_dim
    rgb888_to_argb1555(2, 12, 4),      // sel_accent
    rgb888_to_argb1555(176, 255, 192), // sel_bar (bright phosphor beam edge)
    rgb888_to_argb1555(2, 12, 4),      // sel_good
    rgb888_to_argb1555(2, 12, 4),      // sel_warn
    rgb888_to_argb1555(18, 128, 44),   // sel_track
    rgb888_to_argb1555(4, 18, 6),      // sel_pill_bg
    rgb888_to_argb1555(2, 12, 4),      // btn_danger_fg

    rgb888_to_argb1555(48, 248, 92),   // fill
    rgb888_to_argb1555(48, 248, 92),   // accent (primary Pip-Boy phosphor)
    rgb888_to_argb1555(144, 255, 168), // accent2 (bright phosphor peak)
    rgb888_to_argb1555(176, 255, 128), // warn (intense lime phosphor alert)
    rgb888_to_argb1555(120, 248, 120), // amber (bright phosphor highlight)
    rgb888_to_argb1555(48, 248, 92),   // green
    rgb888_to_argb1555(64, 255, 104),  // gb
    rgb888_to_argb1555(120, 255, 152), // gbc
    rgb888_to_argb1555(88, 240, 120),  // md
    rgb888_to_argb1555(64, 255, 104),  // wifi_on
    rgb888_to_argb1555(20, 100, 36),   // wifi_of

    rgb888_to_argb1555(2, 10, 3),      // icon_bg
    rgb888_to_argb1555(2, 10, 3),      // icon_cutout
    rgb888_to_argb1555(144, 255, 168), // icon_detail
    false,
};

// 12b. Pip-Boy CRT — Amber / Yellow (Fallout: New Vegas P3 warm amber phosphor)
inline constexpr ThemePalette kPalettePipBoyAmber = {
    rgb888_to_argb1555(18, 10, 2),     // bg
    rgb888_to_argb1555(12, 6, 1),      // bg_dark
    rgb888_to_argb1555(32, 20, 4),     // bar
    rgb888_to_argb1555(20, 12, 2),     // bar_dk
    rgb888_to_argb1555(40, 26, 6),     // key
    rgb888_to_argb1555(244, 172, 24),  // sel (reverse-video glowing New Vegas amber)
    rgb888_to_argb1555(224, 152, 18),  // sel_dk
    rgb888_to_argb1555(24, 14, 3),     // panel
    rgb888_to_argb1555(144, 92, 16),   // border
    rgb888_to_argb1555(66, 42, 8),     // track
    rgb888_to_argb1555(36, 22, 4),     // track_d
    rgb888_to_argb1555(54, 32, 6),     // warn_bg

    rgb888_to_argb1555(255, 198, 48),  // text (luminous P3 amber phosphor)
    rgb888_to_argb1555(168, 114, 22),  // dim

    rgb888_to_argb1555(14, 7, 1),      // sel_text
    rgb888_to_argb1555(48, 28, 4),     // sel_dim
    rgb888_to_argb1555(14, 7, 1),      // sel_accent
    rgb888_to_argb1555(255, 236, 152), // sel_bar
    rgb888_to_argb1555(14, 7, 1),      // sel_good
    rgb888_to_argb1555(14, 7, 1),      // sel_warn
    rgb888_to_argb1555(144, 92, 14),   // sel_track
    rgb888_to_argb1555(20, 12, 2),     // sel_pill_bg
    rgb888_to_argb1555(14, 7, 1),      // btn_danger_fg

    rgb888_to_argb1555(255, 184, 28),  // fill
    rgb888_to_argb1555(255, 184, 28),  // accent
    rgb888_to_argb1555(255, 228, 120), // accent2
    rgb888_to_argb1555(255, 236, 144), // warn
    rgb888_to_argb1555(255, 212, 84),  // amber
    rgb888_to_argb1555(255, 184, 28),  // green
    rgb888_to_argb1555(255, 198, 48),  // gb
    rgb888_to_argb1555(255, 224, 104), // gbc
    rgb888_to_argb1555(248, 180, 44),  // md
    rgb888_to_argb1555(255, 198, 48),  // wifi_on
    rgb888_to_argb1555(112, 72, 12),   // wifi_of

    rgb888_to_argb1555(12, 6, 1),      // icon_bg
    rgb888_to_argb1555(12, 6, 1),      // icon_cutout
    rgb888_to_argb1555(255, 228, 120), // icon_detail
    false,
};

// 12c. Pip-Boy CRT — Blue (Fallout Vault-Tec Ice Blue / Cyan phosphor)
inline constexpr ThemePalette kPalettePipBoyBlue = {
    rgb888_to_argb1555(4, 12, 20),     // bg
    rgb888_to_argb1555(2, 8, 14),      // bg_dark
    rgb888_to_argb1555(10, 26, 40),    // bar
    rgb888_to_argb1555(5, 15, 24),     // bar_dk
    rgb888_to_argb1555(12, 34, 52),    // key
    rgb888_to_argb1555(48, 196, 248),  // sel (reverse-video glowing Vault-Tec blue)
    rgb888_to_argb1555(36, 176, 232),  // sel_dk
    rgb888_to_argb1555(6, 18, 28),     // panel
    rgb888_to_argb1555(26, 108, 156),  // border
    rgb888_to_argb1555(14, 52, 76),    // track
    rgb888_to_argb1555(8, 28, 44),     // track_d
    rgb888_to_argb1555(16, 40, 58),    // warn_bg

    rgb888_to_argb1555(96, 224, 255),  // text (luminous ice blue phosphor)
    rgb888_to_argb1555(42, 138, 178),  // dim

    rgb888_to_argb1555(2, 10, 18),     // sel_text
    rgb888_to_argb1555(10, 38, 56),    // sel_dim
    rgb888_to_argb1555(2, 10, 18),     // sel_accent
    rgb888_to_argb1555(196, 244, 255), // sel_bar
    rgb888_to_argb1555(2, 10, 18),     // sel_good
    rgb888_to_argb1555(2, 10, 18),     // sel_warn
    rgb888_to_argb1555(22, 108, 148),  // sel_track
    rgb888_to_argb1555(5, 15, 24),     // sel_pill_bg
    rgb888_to_argb1555(2, 10, 18),     // btn_danger_fg

    rgb888_to_argb1555(64, 212, 255),  // fill
    rgb888_to_argb1555(64, 212, 255),  // accent
    rgb888_to_argb1555(168, 240, 255), // accent2
    rgb888_to_argb1555(188, 248, 255), // warn
    rgb888_to_argb1555(132, 232, 255), // amber
    rgb888_to_argb1555(64, 212, 255),  // green
    rgb888_to_argb1555(96, 224, 255),  // gb
    rgb888_to_argb1555(148, 236, 255), // gbc
    rgb888_to_argb1555(84, 208, 255),  // md
    rgb888_to_argb1555(96, 224, 255),  // wifi_on
    rgb888_to_argb1555(22, 84, 116),   // wifi_of

    rgb888_to_argb1555(2, 8, 14),      // icon_bg
    rgb888_to_argb1555(2, 8, 14),      // icon_cutout
    rgb888_to_argb1555(168, 240, 255), // icon_detail
    false,
};

// 12d. Pip-Boy CRT — Red (Nuka-Cola / Enclave Tactical Crimson phosphor)
inline constexpr ThemePalette kPalettePipBoyRed = {
    rgb888_to_argb1555(20, 4, 5),      // bg
    rgb888_to_argb1555(14, 2, 3),      // bg_dark
    rgb888_to_argb1555(38, 10, 12),    // bar
    rgb888_to_argb1555(24, 5, 6),      // bar_dk
    rgb888_to_argb1555(48, 12, 14),    // key
    rgb888_to_argb1555(240, 64, 64),   // sel (reverse-video tactical red)
    rgb888_to_argb1555(216, 48, 52),   // sel_dk
    rgb888_to_argb1555(28, 6, 7),      // panel
    rgb888_to_argb1555(148, 34, 38),   // border
    rgb888_to_argb1555(72, 16, 18),    // track
    rgb888_to_argb1555(40, 9, 10),     // track_d
    rgb888_to_argb1555(58, 14, 14),    // warn_bg

    rgb888_to_argb1555(255, 96, 92),   // text (bright readable tactical crimson)
    rgb888_to_argb1555(176, 52, 54),   // dim

    rgb888_to_argb1555(16, 2, 3),      // sel_text
    rgb888_to_argb1555(52, 10, 12),    // sel_dim
    rgb888_to_argb1555(16, 2, 3),      // sel_accent
    rgb888_to_argb1555(255, 192, 184), // sel_bar
    rgb888_to_argb1555(16, 2, 3),      // sel_good
    rgb888_to_argb1555(16, 2, 3),      // sel_warn
    rgb888_to_argb1555(144, 30, 34),   // sel_track
    rgb888_to_argb1555(24, 5, 6),      // sel_pill_bg
    rgb888_to_argb1555(16, 2, 3),      // btn_danger_fg

    rgb888_to_argb1555(255, 76, 76),   // fill
    rgb888_to_argb1555(255, 76, 76),   // accent
    rgb888_to_argb1555(255, 164, 156), // accent2
    rgb888_to_argb1555(255, 196, 172), // warn
    rgb888_to_argb1555(255, 132, 124), // amber
    rgb888_to_argb1555(255, 76, 76),   // green
    rgb888_to_argb1555(255, 96, 92),   // gb
    rgb888_to_argb1555(255, 148, 140), // gbc
    rgb888_to_argb1555(248, 84, 88),   // md
    rgb888_to_argb1555(255, 96, 92),   // wifi_on
    rgb888_to_argb1555(116, 30, 32),   // wifi_of

    rgb888_to_argb1555(14, 2, 3),      // icon_bg
    rgb888_to_argb1555(14, 2, 3),      // icon_cutout
    rgb888_to_argb1555(255, 164, 156), // icon_detail
    false,
};

// 12e. Pip-Boy CRT — Purple (Wasteland Plasma Violet-Purple phosphor)
inline constexpr ThemePalette kPalettePipBoyPurple = {
    rgb888_to_argb1555(15, 5, 22),     // bg
    rgb888_to_argb1555(10, 3, 14),     // bg_dark
    rgb888_to_argb1555(32, 12, 46),    // bar
    rgb888_to_argb1555(19, 6, 28),     // bar_dk
    rgb888_to_argb1555(42, 16, 58),    // key
    rgb888_to_argb1555(192, 92, 255),  // sel (reverse-video glowing violet)
    rgb888_to_argb1555(172, 74, 236),  // sel_dk
    rgb888_to_argb1555(22, 8, 32),     // panel
    rgb888_to_argb1555(114, 52, 164),  // border
    rgb888_to_argb1555(56, 24, 82),    // track
    rgb888_to_argb1555(30, 12, 46),    // track_d
    rgb888_to_argb1555(46, 18, 64),    // warn_bg

    rgb888_to_argb1555(216, 136, 255), // text (luminous plasma violet)
    rgb888_to_argb1555(140, 78, 188),  // dim

    rgb888_to_argb1555(12, 3, 18),     // sel_text
    rgb888_to_argb1555(40, 14, 58),    // sel_dim
    rgb888_to_argb1555(12, 3, 18),     // sel_accent
    rgb888_to_argb1555(238, 200, 255), // sel_bar
    rgb888_to_argb1555(12, 3, 18),     // sel_good
    rgb888_to_argb1555(12, 3, 18),     // sel_warn
    rgb888_to_argb1555(114, 48, 162),  // sel_track
    rgb888_to_argb1555(19, 6, 28),     // sel_pill_bg
    rgb888_to_argb1555(12, 3, 18),     // btn_danger_fg

    rgb888_to_argb1555(204, 108, 255), // fill
    rgb888_to_argb1555(204, 108, 255), // accent
    rgb888_to_argb1555(232, 180, 255), // accent2
    rgb888_to_argb1555(244, 196, 255), // warn
    rgb888_to_argb1555(222, 152, 255), // amber
    rgb888_to_argb1555(204, 108, 255), // green
    rgb888_to_argb1555(216, 136, 255), // gb
    rgb888_to_argb1555(228, 168, 255), // gbc
    rgb888_to_argb1555(196, 116, 255), // md
    rgb888_to_argb1555(216, 136, 255), // wifi_on
    rgb888_to_argb1555(88, 44, 124),   // wifi_of

    rgb888_to_argb1555(10, 3, 14),     // icon_bg
    rgb888_to_argb1555(10, 3, 14),     // icon_cutout
    rgb888_to_argb1555(232, 180, 255), // icon_detail
    false,
};

// Compile-time 32-level monochrome phosphor ramp generator for box-art filtering (0 bytes SRAM).
struct PipBoyArtRampTable {
    uint16_t lut[static_cast<size_t>(PipBoyColor::Count)][32];
};

inline constexpr PipBoyArtRampTable make_pipboy_art_ramps() {
    PipBoyArtRampTable t{};
    for (size_t ci = 0; ci < static_cast<size_t>(PipBoyColor::Count); ++ci) {
        const auto& p = kPipBoyCrtTints[ci];
        for (int l = 0; l < 32; ++l) {
            // Gentle CRT phosphor lift so shadow details stay visible; incandescent highlight above l >= 24
            const int lin_q8 = (l * 256) / 31;
            const int lift_q8 = (l * (62 - l) * 256) / (31 * 31); // subtle gamma ~0.78 lift
            const int t_q8 = (lin_q8 + lift_q8) / 2;
            int r = p.bg_r + (((static_cast<int>(p.peak_r) - p.bg_r) * t_q8) >> 8);
            int g = p.bg_g + (((static_cast<int>(p.peak_g) - p.bg_g) * t_q8) >> 8);
            int b = p.bg_b + (((static_cast<int>(p.peak_b) - p.bg_b) * t_q8) >> 8);
            if (l > 23) {
                const int hot_q8 = ((l - 23) * 108) / 8; // up to ~42% incandescent white bloom at l=31
                r += ((255 - r) * hot_q8) >> 8;
                g += ((255 - g) * hot_q8) >> 8;
                b += ((255 - b) * hot_q8) >> 8;
            }
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            t.lut[ci][l] = rgb888_to_argb1555(static_cast<uint8_t>(r),
                                              static_cast<uint8_t>(g),
                                              static_cast<uint8_t>(b));
        }
    }
    return t;
}

inline constexpr PipBoyArtRampTable kPipBoyArtRamps = make_pipboy_art_ramps();

} // namespace detail

inline constexpr const uint16_t* pipboy_art_ramp(PipBoyColor c) {
    const size_t idx = static_cast<size_t>(c);
    return detail::kPipBoyArtRamps.lut[(idx < static_cast<size_t>(PipBoyColor::Count)) ? idx : 0u];
}

inline constexpr uint16_t pipboy_filter_pixel(uint16_t px, const uint16_t* ramp) {
    const uint32_t r5 = (px >> 10) & 31u;
    const uint32_t g5 = (px >> 5)  & 31u;
    const uint32_t b5 =  px        & 31u;
    const uint32_t luma = (r5 * 77u + g5 * 150u + b5 * 29u + 128u) >> 8;
    return ramp[(luma > 31u) ? 31u : luma];
}

inline const ThemePalette& pipboy_theme_palette(PipBoyColor c) {
    switch (c) {
        case PipBoyColor::Amber:  return detail::kPalettePipBoyAmber;
        case PipBoyColor::Blue:   return detail::kPalettePipBoyBlue;
        case PipBoyColor::Red:    return detail::kPalettePipBoyRed;
        case PipBoyColor::Purple: return detail::kPalettePipBoyPurple;
        case PipBoyColor::Green:
        default:                  return detail::kPalettePipBoy;
    }
}

inline const ThemePalette& theme_palette(UiTheme t, PipBoyColor pb_color = PipBoyColor::Green) {
    switch (t) {
        case UiTheme::Light:          return detail::kPaletteLight;
        case UiTheme::Dark:           return detail::kPaletteDark;
        case UiTheme::Mascot:         return detail::kPaletteMascot;
        case UiTheme::DmgClassic:     return detail::kPaletteDmgClassic;
        case UiTheme::SuperFamicom:   return detail::kPaletteSuperFamicom;
        case UiTheme::AtomicPurple:   return detail::kPaletteAtomicPurple;
        case UiTheme::GbaIndigo:      return detail::kPaletteGbaIndigo;
        case UiTheme::AmberCrt:       return detail::kPaletteAmberCrt;
        case UiTheme::QuestRpg:       return detail::kPaletteQuestRpg;
        case UiTheme::SakuraTwilight: return detail::kPaletteSakuraTwilight;
        case UiTheme::ArcadeCabinet:  return detail::kPaletteArcadeCabinet;
        case UiTheme::PipBoy:         return pipboy_theme_palette(pb_color);
        case UiTheme::Synthwave:
        default:                      return detail::kPaletteSynthwave;
    }
}

} // namespace gamebub::ui
