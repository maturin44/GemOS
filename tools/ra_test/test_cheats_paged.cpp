// Host unit test for Option 1: SD-Paged CheatEngine catalog (0 B SRAM for disabled cheats!).
// Exercises real main/core/cheats.cpp with a 200-cheat SNES .cht file including a (M) Master
// code, live WRAM cheats, and invalid lines.

#include "core/cheats.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::cerr << "FAIL: " << msg << "\n";
    }
}

} // namespace

int main() {
    std::cout << "=== GemOS Option 1 SD-Paged CheatEngine Unit Test ===\n";

    // Create a synthetic 64 KiB SNES ROM + 200-cheat .cht file (plus 10 invalid lines)
    const std::string rom_path = "/tmp/gemos_cheat_test.sfc";
    const std::string cht_path = "/tmp/gemos_cheat_test.cht";
    {
        std::vector<uint8_t> rom(64 * 1024, 0xEA);
        std::ofstream ofs(rom_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(rom.data()), static_cast<std::streamsize>(rom.size()));
    }
    {
        std::ofstream ofs(cht_path);
        ofs << "cheats = 210\n";
        // Entry 0: Master code (SNES PAR WRAM 7E0001:01)
        ofs << "cheat0_desc = \"(M) Must Be On\"\n";
        ofs << "cheat0_code = \"7E000101\"\n";
        ofs << "cheat0_enable = false\n";
        // Entries 1..199: 199 valid SNES WRAM PAR codes (7E0010..7E00D6)
        for (int i = 1; i < 200; ++i) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "cheat%d_desc = \"Super Mario Cheat #%d\"\n"
                          "cheat%d_code = \"7E%04X%02X\"\n"
                          "cheat%d_enable = false\n",
                          i, i, i, 0x0010 + i, (i & 0xFF), i);
            ofs << buf;
        }
        // Entries 200..209: 10 unsupported/malformed codes (must be filtered out cleanly!)
        for (int i = 200; i < 210; ++i) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "cheat%d_desc = \"Broken Cheat #%d\"\n"
                          "cheat%d_code = \"ZZZZ-INVALID\"\n"
                          "cheat%d_enable = false\n",
                          i, i, i, i);
            ofs << buf;
        }
    }

    gamebub::core::CheatEngine eng;
    bool loaded = eng.load_for_rom(gamebub::core::SystemType::SNES,
                                   rom_path,
                                   /*rom_sdram_base=*/0x01000000u,
                                   /*rom_size=*/64u * 1024u,
                                   /*cart_sram_size=*/0,
                                   /*is_cgb_mode=*/false,
                                   /*gba_bios=*/nullptr,
                                   /*snes_wram_direct=*/true,
                                   /*explicit_cht_path=*/cht_path);
    check(loaded, "load_for_rom() succeeded on 210-entry SNES .cht");
    check(eng.count() == 200, "All 200 working cheats indexed on SD (10 broken filtered out)");
    check(!eng.is_compacted(), "is_compacted() is always false under SD paging");
    check(eng.enabled_count() == 0, "Initially 0 cheats enabled");
    check(eng.active_items().empty(), "0 enabled cheats => 0 items in active_items() (0 B RAM!)");
    check(!eng.has_active_live_ram(), "has_active_live_ram() false when 0 enabled");

    // Test paged catalog window reads (start, middle, tail)
    std::vector<gamebub::core::CheatMenuEntry> w0;
    eng.read_catalog_window(0, 8, w0);
    check(w0.size() == 8, "read_catalog_window(0, 8) returned 8 rows");
    check(w0[0].is_master && w0[0].desc == "(M) Must Be On", "Row 0 is Master code");
    check(w0[1].desc == "Super Mario Cheat #1" && !w0[1].enabled, "Row 1 hydrated cleanly");

    std::vector<gamebub::core::CheatMenuEntry> w_mid;
    eng.read_catalog_window(100, 8, w_mid);
    check(w_mid.size() == 8 && w_mid[0].desc == "Super Mario Cheat #100" && w_mid[0].catalog_index == 100,
          "read_catalog_window(100, 8) returned exact middle slice");

    std::vector<gamebub::core::CheatMenuEntry> w_end;
    eng.read_catalog_window(195, 8, w_end);
    check(w_end.size() == 5 && w_end.back().desc == "Super Mario Cheat #199",
          "read_catalog_window(195, 8) clamped cleanly to 5 tail rows");

    // Toggle cheat #150 ON -> must materialize ONLY cheat #150 + auto-enable Master #0!
    check(eng.toggle(nullptr, 150), "toggle(150) ON succeeded");
    check(eng.is_enabled(150) && eng.is_enabled(0), "Cheat #150 AND Master #0 enabled");
    check(eng.enabled_count() == 2, "enabled_count() == 2 (cheat + master)");
    check(eng.active_items().size() == 2, "active_items() holds ONLY the 2 enabled cheats (not 200!)");
    check(eng.has_active_live_ram(), "has_active_live_ram() true with SNES WRAM cheat active");

    // Verify get_catalog_entry reflects live enabled state
    gamebub::core::CheatMenuEntry e150{};
    check(eng.get_catalog_entry(150, e150) && e150.enabled && e150.desc == "Super Mario Cheat #150",
          "get_catalog_entry(150) reflects enabled=true");

    // Toggle #150 OFF -> Master #0 auto-disables -> active_items() returns to 0!
    check(eng.toggle(nullptr, 150), "toggle(150) OFF succeeded");
    check(!eng.is_enabled(150) && !eng.is_enabled(0), "Cheat #150 & Master #0 both disabled");
    check(eng.enabled_count() == 0 && eng.active_items().empty(),
          "0 enabled => active_items() completely empty again (0 B RAM!)");

    // Test apply_enabled_indices (restoring saved session cheats #5, #42, #199)
    eng.apply_enabled_indices(nullptr, {5, 42, 199});
    check(eng.enabled_count() == 4, "apply_enabled_indices({5,42,199}) enabled 3 + Master = 4");
    check(eng.is_enabled(0) && eng.is_enabled(5) && eng.is_enabled(42) && eng.is_enabled(199),
          "All 3 requested cheats + Master active");
    check(eng.active_items().size() == 4, "active_items() size == 4");

    // Verify disable_all()
    eng.disable_all(nullptr);
    check(eng.enabled_count() == 0 && eng.active_items().empty(), "disable_all() cleared all active cheats");

    // Verify clear() cleans up temp index files
    eng.clear();
    check(eng.count() == 0, "clear() reset catalog_count to 0");

    std::remove(rom_path.c_str());
    std::remove(cht_path.c_str());

    std::cout << "Paged Cheats Test: " << g_pass << " passed, " << g_fail << " failed.\n";
    return (g_fail == 0) ? 0 : 1;
}
