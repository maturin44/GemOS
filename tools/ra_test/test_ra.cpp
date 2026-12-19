// Host unit & integration test suite for GemOS RetroAchievements (Softcore)
// Links real official rcheevos v12.5.0 + main/net/ra_mem.cpp + main/net/ra_client.cpp.

#include "net/ra_client.hpp"
#include "net/ra_mem.hpp"
#include "version.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "rc_consoles.h"
#include "rc_hash.h"
}

using namespace gamebub;
using namespace gamebub::net;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (cond) {                                                                                \
            ++g_pass;                                                                              \
        } else {                                                                                   \
            ++g_fail;                                                                              \
            std::cerr << "FAIL [" << __LINE__ << "]: " << (msg) << "\n";                           \
        }                                                                                          \
    } while (0)

static std::string write_temp_file(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return path;
}

static void test_profiles_and_frame_reader() {
    std::cout << "[1/5] Testing RA memory profiles, Xor3, mirroring, probing & ra_map.json...\n";

    // 1. NES 2 KiB prefetch + mirroring
    RaCoreMemoryProfile nes{};
    CHECK(resolve_ra_memory_profile(core::SystemType::NES, "jeremy.NES", "", "0.5.0", false, nes),
          "NES profile resolves");
    CHECK(nes.console_id == RC_CONSOLE_NINTENDO && nes.prefetch_full_small_ram,
          "NES console_id & small RAM prefetch");

    std::vector<uint8_t> nes_ram(0x800, 0);
    nes_ram[0x005] = 0x42;
    nes_ram[0x7FE] = 0xAB;
    nes_ram[0x7FF] = 0xCD;
    std::vector<uint8_t> nes_sram(0x2000, 0);
    nes_sram[0x0010] = 0x77;

    int bus_calls = 0;
    RaBusReadFn nes_bus = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        ++bus_calls;
        if (addr >= 0x30380000u && addr + len <= 0x30380800u) {
            std::memcpy(out, nes_ram.data() + (addr - 0x30380000u), len);
            return true;
        }
        if (addr >= 0x303C0000u && addr + len <= 0x303C2000u) {
            std::memcpy(out, nes_sram.data() + (addr - 0x303C0000u), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };
    RaFrameReader reader;
    reader.configure(nes, nes_bus, nullptr);
    reader.begin_frame();
    const int prefetched_calls = bus_calls;
    CHECK(prefetched_calls == 8, "NES 2 KiB RAM prefetched in 8 x 256 B chunks");
    uint8_t b0 = 0, b1 = 0, b2 = 0, b_sram = 0;
    uint8_t pair[2]{};
    CHECK(reader.read_memory(0x0005, &b0, 1) == 1 && b0 == 0x42, "NES direct RAM read");
    CHECK(reader.read_memory(0x0805, &b1, 1) == 1 && b1 == 0x42, "NES mirror $0805 == $0005");
    CHECK(reader.read_memory(0x1805, &b2, 1) == 1 && b2 == 0x42, "NES mirror $1805 == $0005");
    CHECK(reader.read_memory(0x07FE, pair, 2) == 2 && pair[0] == 0xAB && pair[1] == 0xCD, "NES 16-bit read");
    CHECK(bus_calls == prefetched_calls, "Zero extra bus reads for cached NES RAM & mirrors");
    CHECK(reader.read_memory(0x6010, &b_sram, 1) == 1 && b_sram == 0x77, "NES cart SRAM read");

    // 2. N64 Xor3 swizzling
    RaCoreMemoryProfile n64{};
    CHECK(resolve_ra_memory_profile(core::SystemType::N64, "elipsitz.N64", "", "0.3.0", false, n64),
          "N64 profile resolves");
    std::vector<uint8_t> n64_rdram(256, 0);
    // Big-endian N64 32-bit word 0x11223344 stored as bytes [0x11, 0x22, 0x33, 0x44]
    n64_rdram[0] = 0x11;
    n64_rdram[1] = 0x22;
    n64_rdram[2] = 0x33;
    n64_rdram[3] = 0x44;
    RaBusReadFn n64_bus = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        if (addr >= 0x03800000u && addr + len <= 0x03800000u + n64_rdram.size()) {
            std::memcpy(out, n64_rdram.data() + (addr - 0x03800000u), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };
    reader.configure(n64, n64_bus, nullptr);
    reader.begin_frame();
    uint8_t n64_out[4]{};
    CHECK(reader.read_memory(0x000000, n64_out, 4) == 4, "N64 4-byte read");
    CHECK(n64_out[0] == 0x44 && n64_out[1] == 0x33 && n64_out[2] == 0x22 && n64_out[3] == 0x11,
          "N64 Xor3 converts BE RDRAM to RA LE word order");

    // 3. Probe gating for Mega Drive, GB, GBA
    RaCoreMemoryProfile md{}, gb{}, gbc{}, gba{}, snes{}, psx{};
    CHECK(resolve_ra_memory_profile(core::SystemType::MegaDrive, "Maturin44.MegaDrive", "", "0.1.1", false, md), "MD profile");
    CHECK(resolve_ra_memory_profile(core::SystemType::GB, "", "", "", false, gb), "GB profile");
    CHECK(resolve_ra_memory_profile(core::SystemType::GBC, "", "", "", false, gbc), "GBC profile");
    CHECK(resolve_ra_memory_profile(core::SystemType::GBA, "", "", "", false, gba), "GBA profile");
    CHECK(resolve_ra_memory_profile(core::SystemType::SNES, "jeremy.SNES", "", "0.2.0", false, snes), "SNES profile");
    CHECK(resolve_ra_memory_profile(core::SystemType::External, "jeremy.PSX", "", "0.2.7", false, psx), "PSX profile");

    CHECK(gb.console_id == RC_CONSOLE_GAMEBOY && gbc.console_id == RC_CONSOLE_GAMEBOY_COLOR, "GB/GBC console IDs");
    CHECK(gba.console_id == RC_CONSOLE_GAMEBOY_ADVANCE && snes.console_id == RC_CONSOLE_SUPER_NINTENDO, "GBA/SNES console IDs");
    CHECK(psx.console_id == RC_CONSOLE_PLAYSTATION && md.console_id == RC_CONSOLE_MEGA_DRIVE, "PSX/MD console IDs");

    std::string reason;
    auto bad_magic_bus = [](uint32_t, uint8_t* out, size_t len) {
        std::memset(out, 0, len);
        return true;
    };
    CHECK(!probe_ra_memory_profile(md, bad_magic_bus, reason), "MD probe rejects old bitstream without RAMD");
    CHECK(!probe_ra_memory_profile(gb, bad_magic_bus, reason), "GB probe rejects old bitstream without RAGB");
    CHECK(!probe_ra_memory_profile(gba, bad_magic_bus, reason), "GBA probe rejects old bitstream without RAGA");

    auto good_md_bus = [](uint32_t addr, uint8_t* out, size_t len) {
        if (addr == ra_tap::MAGIC_ADDR && len == 4) {
            uint32_t m = ra_tap::MAGIC_MD;
            std::memcpy(out, &m, 4);
            return true;
        }
        return false;
    };
    CHECK(probe_ra_memory_profile(md, good_md_bus, reason), "MD probe accepts RAMD magic");
    CHECK(probe_ra_memory_profile(snes, bad_magic_bus, reason), "SNES needs no probe magic (works on stock)");
    CHECK(probe_ra_memory_profile(psx, bad_magic_bus, reason), "PSX needs no probe magic (works on stock)");
    CHECK(probe_ra_memory_profile(n64, bad_magic_bus, reason), "N64 needs no probe magic (works on stock)");

    // 4. Custom sidecar ra_map.json (future community core, e.g. PC Engine)
    const std::string custom_json = R"({
        "console": "pc_engine",
        "core_name": "Community.PCE",
        "core_version": "0.9.0",
        "probe_addr": "0x600FFFFC",
        "probe_magic": "0x52415043",
        "regions": [
            { "ra_addr": "0x0000", "size": "0x2000", "fpga_addr": "0x60000000", "swap": "none" },
            { "ra_addr": "0x2000", "size": "0x2000", "mirror_to": "0x0000", "mirror_mask": "0x1FFF" }
        ]
    })";
    RaCoreMemoryProfile custom{};
    CHECK(parse_ra_map_json(custom_json, "fallback", "1.0", custom), "Custom ra_map.json parses");
    CHECK(custom.console_id == RC_CONSOLE_PC_ENGINE && custom.probe_magic == 0x52415043u && custom.regions.size() == 2,
          "Custom ra_map.json fields match");
}

static void test_patch_compactor() {
    std::cout << "[2/5] Testing streaming RA patch JSON compactor...\n";
    const std::string raw = R"JSON({
        "Success": true,
        "PatchData": {
            "ID": 1234,
            "Title": "Super Test Game",
            "ConsoleID": 4,
            "ImageIcon": "/Images/000001.png",
            "RichPresencePatch": "Display:\nStage @Stage(0x0001)",
            "Achievements": [
                {
                    "ID": 101,
                    "MemAddr": "0xH0000=10",
                    "Title": "Ten Coins",
                    "Description": "Collect 10 coins in Stage 1",
                    "Points": 5,
                    "Author": "DevA",
                    "AuthorULID": "01ABCDEF",
                    "Modified": 1700000000,
                    "Created": 1600000000,
                    "BadgeName": "12345",
                    "BadgeURL": "https://media.retroachievements.org/Badge/12345.png",
                    "BadgeLockedURL": "https://media.retroachievements.org/Badge/12345_lock.png",
                    "Rarity": 42.5,
                    "RarityHardcore": 12.1,
                    "TrueRatio": 25,
                    "DisplayOrder": 1,
                    "Flags": 3,
                    "Type": "progression"
                },
                {
                    "ID": 999,
                    "MemAddr": "0xH0000=99",
                    "Title": "Unofficial Test",
                    "Description": "Should be stripped",
                    "Points": 1,
                    "Author": "DevB",
                    "Modified": 1700000000,
                    "Created": 1600000000,
                    "BadgeName": "99999",
                    "Flags": 5
                }
            ],
            "Leaderboards": [
                { "ID": 500, "Mem": "STA:0=1::CAN:0=2::SUB:0=3::VAL:0xH0000", "Title": "Speedrun", "Description": "Fast", "Format": "SCORE", "LowerIsBetter": false }
            ]
        }
    })JSON";

    std::string compacted;
    CHECK(compact_ra_patch_json(raw, compacted), "compact_ra_patch_json succeeds");
    CHECK(compacted.size() < raw.size() * 7 / 10, "Compacted JSON significantly smaller");
    CHECK(compacted.find("\"ID\":101") != std::string::npos || compacted.find("\"ID\": 101") != std::string::npos,
          "Core achievement 101 preserved");
    CHECK(compacted.find("Unofficial Test") == std::string::npos, "Unofficial achievement (Flags=5) stripped");
    CHECK(compacted.find("Speedrun") == std::string::npos, "Leaderboards stripped in softcore mode");
    CHECK(compacted.find("BadgeLockedURL") == std::string::npos, "Unused badge URLs stripped");
    CHECK(compacted.find("DevA") != std::string::npos, "Required Author field preserved for rcheevos");
    CHECK(compacted.find("1600000000") != std::string::npos, "Required Created field preserved for rcheevos");
}

static void test_rc_hash_gb_and_nes() {
    std::cout << "[3/5] Testing real rcheevos rc_hash on synthetic GB & NES ROMs...\n";
    // Synthetic 32 KiB GB ROM
    std::vector<uint8_t> gb_rom(32768, 0x00);
    std::memcpy(gb_rom.data() + 0x134, "TESTGB", 6);
    const std::string gb_path = write_temp_file("/tmp/gemos_ra_test.gb", gb_rom);
    char gb_hash[33]{};
    CHECK(rc_hash_generate_from_file(gb_hash, RC_CONSOLE_GAMEBOY, gb_path.c_str()) != 0,
          "rc_hash hashes GB ROM");
    CHECK(std::strlen(gb_hash) == 32, "GB hash is 32-char MD5");

    // Synthetic iNES ROM (16-byte header + 16 KiB PRG)
    std::vector<uint8_t> nes_rom(16 + 16384, 0xEA);
    nes_rom[0] = 'N'; nes_rom[1] = 'E'; nes_rom[2] = 'S'; nes_rom[3] = 0x1A;
    nes_rom[4] = 1; nes_rom[5] = 0;
    const std::string nes_path = write_temp_file("/tmp/gemos_ra_test.nes", nes_rom);
    char nes_hash[33]{};
    CHECK(rc_hash_generate_from_file(nes_hash, RC_CONSOLE_NINTENDO, nes_path.c_str()) != 0,
          "rc_hash hashes iNES ROM");
    CHECK(std::strlen(nes_hash) == 32, "NES hash is 32-char MD5");
}

static void test_end_to_end_softcore_unlock_and_offline_queue() {
    std::cout << "[4/5] Testing full rc_client softcore login, unlock, haptic & offline queue...\n";

    // Synthetic iNES ROM for test session
    std::vector<uint8_t> nes_rom(16 + 16384, 0xEA);
    nes_rom[0] = 'N'; nes_rom[1] = 'E'; nes_rom[2] = 'S'; nes_rom[3] = 0x1A;
    nes_rom[4] = 1; nes_rom[5] = 0;
    const std::string nes_path = write_temp_file("/tmp/gemos_ra_e2e.nes", nes_rom);

    // Clear any stale offline queue
    std::remove("/tmp/gemos_ra_queue_test.dat");

    bool fail_awards = false;
    int award_calls_h0 = 0;
    int award_calls_h1 = 0;
    int startsession_h1 = 0;
    std::string seen_ua;

    RetroAchievementsClient ra;
    ra.init_host([&](const std::string& url,
                     const std::string& post_data,
                     const std::string& /*content_type*/,
                     const std::string& user_agent,
                     std::function<void(int, std::string)> done) {
        seen_ua = user_agent;
        const std::string req = url + "&" + post_data;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"TestPlayer","Token":"tok_secret_123","Score":0,"SoftcoreScore":250,"Messages":0,"Permissions":1,"AccountType":"Registered"})");
        } else if (req.find("r=gameid") != std::string::npos) {
            done(200, R"({"Success":true,"GameID":4242})");
        } else if (req.find("r=achievementsets") != std::string::npos || req.find("r=patch") != std::string::npos) {
            const std::string sets_json = R"JSON({
                "Success": true,
                "GameId": 4242,
                "Title": "GemOS Test Quest",
                "ConsoleId": 7,
                "ImageIconUrl": "https://media.retroachievements.org/Images/000042.png",
                "RichPresencePatch": "Display:\nCoins: @Number(0xH0000)",
                "Sets": [
                    {
                        "AchievementSetId": 1,
                        "GameId": 4242,
                        "Title": "",
                        "Type": "core",
                        "ImageIconUrl": "https://media.retroachievements.org/Images/000042.png",
                        "Achievements": [
                            {
                                "ID": 101,
                                "MemAddr": "0xH0000=10",
                                "Title": "First Ten",
                                "Description": "Reach 10 coins in RAM $0000",
                                "Points": 5,
                                "Author": "GemDev",
                                "Modified": 1700000000,
                                "Created": 1600000000,
                                "BadgeName": "00101",
                                "BadgeURL": "https://media.retroachievements.org/Badge/00101.png",
                                "BadgeLockedURL": "https://media.retroachievements.org/Badge/00101_lock.png",
                                "Rarity": 45.0,
                                "Flags": 3,
                                "Type": "progression"
                            },
                            {
                                "ID": 102,
                                "MemAddr": "0xH0001=20",
                                "Title": "Second Milestone",
                                "Description": "Reach 20 gems in RAM $0001",
                                "Points": 10,
                                "Author": "GemDev",
                                "Modified": 1700000000,
                                "Created": 1600000000,
                                "BadgeName": "00102",
                                "Flags": 3,
                                "Type": "missable"
                            }
                        ],
                        "Leaderboards": [
                            { "ID": 55, "Mem": "STA:0=1::CAN:0=2::SUB:0=3::VAL:0xH0000", "Title": "DropMe", "Description": "LB", "Format": "SCORE", "LowerIsBetter": false }
                        ]
                    }
                ]
            })JSON";
            // Exercise the compactor end-to-end on real r=achievementsets payload!
            std::string compacted;
            compact_ra_patch_json(sets_json, compacted);
            done(200, compacted);
        } else if (req.find("r=startsession") != std::string::npos) {
            if (req.find("h=1") != std::string::npos) ++startsession_h1;
            done(200, R"({"Success":true,"HardcoreUnlocks":[],"Unlocks":[],"ServerNow":1700000100})");
        } else if (req.find("r=awardachievement") != std::string::npos) {
            if (req.find("h=1") != std::string::npos) ++award_calls_h1;
            if (fail_awards) {
                done(0, "");
                return;
            }
            if (req.find("h=0") != std::string::npos) ++award_calls_h0;
            const bool is_102 = (req.find("a=102") != std::string::npos);
            done(200, is_102
                          ? R"({"Success":true,"Score":0,"SoftcoreScore":265,"AchievementID":102,"AchievementsRemaining":0})"
                          : R"({"Success":true,"Score":0,"SoftcoreScore":255,"AchievementID":101,"AchievementsRemaining":1})");
        } else if (req.find("r=ping") != std::string::npos) {
            done(200, R"({"Success":true})");
        } else {
            done(404, R"({"Success":false})");
        }
    });

    int haptic_pulses = 0;
    ra.set_haptic_callback([&]() { ++haptic_pulses; });
    ra.set_enabled(true);

    // Test SD login import + immediate secure file deletion!
    const std::string login_path = "/tmp/gemos_ra_login_test.txt";
    {
        std::ofstream lf(login_path);
        lf << "TestPlayer\nSuperSecretPass123!\n";
    }
    std::string sd_err;
    bool login_ok = false;
    CHECK(ra.begin_login_from_sd_file(login_path, sd_err, [&](bool ok, const std::string&) { login_ok = ok; }),
          "SD login file import starts");
    CHECK(!std::filesystem::exists(login_path), "ra_login.txt deleted immediately after read!");
    ra.poll_responses();
    CHECK(login_ok && ra.auth_state() == RaAuthState::SignedIn, "Logged in via r=login2");
    CHECK(ra.config().token == "tok_secret_123", "Token stored (not plaintext password)");
    CHECK(ra.user_softcore_score() == 250, "Softcore score parsed");

    // Start NES session
    std::vector<uint8_t> nes_ram(0x800, 0);
    auto bus_read = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        if (addr >= 0x30380000u && addr + len <= 0x30380800u) {
            std::memcpy(out, nes_ram.data() + (addr - 0x30380000u), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };
    CHECK(ra.begin_game_session(core::SystemType::NES, "jeremy.NES", "", "0.5.0", nes_path, false, bus_read),
          "NES RA session starts");
    for (int i = 0; i < 6; ++i) ra.poll_responses();

    const std::string ua = ra.build_user_agent();
    std::cout << "  User-Agent: " << ua << "\n";
    CHECK(ua.find("GemOS/" GEM_OS_VERSION " (ESP32-S3) jeremy.NES/0.5.0 rcheevos/") == 0,
          "Compliant User-Agent header format");
    CHECK(seen_ua.find("GemOS/") == 0 && seen_ua.find("rcheevos/") != std::string::npos,
          "Compliant User-Agent sent on HTTP requests");

    auto sum = ra.game_summary();
    CHECK(sum.identified && sum.game_id == 4242 && sum.num_core == 2 && sum.num_unlocked == 0,
          "Game identified with 2 core achievements");

    // Drain initial game-identified info toast
    RaToast t{};
    CHECK(ra.pop_toast(t) && t.kind == RaToastKind::Info, "Game-identified info toast queued");

    // Frame 1: RAM[0]=0 -> no unlock
    ra.do_frame();
    ra.poll_responses();
    CHECK(!ra.pop_toast(t), "No unlock when condition false");

    // Frame 2: Set RAM[0]=10 -> triggers Achievement 101 in SOFTCORE mode!
    nes_ram[0] = 10;
    ra.do_frame();
    ra.poll_responses();
    CHECK(ra.pop_toast(t) && t.kind == RaToastKind::Unlock && t.title == "First Ten" && t.points == 5,
          "Achievement 101 unlocked & toast queued");
    CHECK(haptic_pulses == 1, "Haptic callback triggered on unlock");
    CHECK(award_calls_h0 == 1 && award_calls_h1 == 0 && startsession_h1 == 0,
          "Strict softcore enforcement (h=0 only, NEVER h=1!)");

    auto achs = ra.list_achievements();
    CHECK(achs.size() == 2 && achs[0].unlocked && !achs[1].unlocked && achs[1].missable,
          "Achievement list reflects unlock state & missable tag");

    // Test offline unlock queue & replay on Achievement 102!
    fail_awards = true;
    nes_ram[1] = 20;
    ra.do_frame();
    ra.poll_responses();
    CHECK(ra.pop_toast(t) && (t.kind == RaToastKind::Unlock || t.kind == RaToastKind::Mastered),
          "Achievement 102 triggers locally even offline");
    CHECK(ra.pending_offline_unlocks() == 1, "Offline award persisted to queue");

    fail_awards = false;
    ra.flush_offline_queue();
    ra.poll_responses();
    CHECK(ra.pending_offline_unlocks() == 0 && award_calls_h0 == 2 && award_calls_h1 == 0,
          "Offline softcore unlock replayed cleanly once online");

    ra.end_game_session();
    ra.shutdown();
}

static void test_megadrive_ra_map_json_file() {
    std::cout << "[5/5] Testing real Gamebub-MegaDrive-Core-beta/metadata/ra_map.json...\n";
    const std::string path = "/home/antigravity/maturin44/Gamebub-MegaDrive-Core-beta/metadata/ra_map.json";
    std::ifstream f(path);
    if (!f) {
        CHECK(false, "MegaDrive ra_map.json exists");
        return;
    }
    std::string txt((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    RaCoreMemoryProfile prof{};
    CHECK(parse_ra_map_json(txt, "Maturin44.MegaDrive", "0.1.1", prof), "MegaDrive ra_map.json parses cleanly");
    CHECK(prof.console_id == RC_CONSOLE_MEGA_DRIVE && prof.probe_addr == ra_tap::MAGIC_ADDR &&
              prof.probe_magic == ra_tap::MAGIC_MD && prof.regions.size() == 2,
          "MegaDrive ra_map.json matches RAMD tap layout");
}

static void test_physical_cart_maps_and_fallback_hash() {
    std::cout << "[6/6] Testing physical GB/GBC/GBA cart RA maps, precomputed hash & flashcart fallback...\n";

    // Direct physical GB/GBC cart omits FPGA SDRAM ROM ($0000) & FPGA SRAM Cart RAM ($A000/$16000)
    {
        RaCoreMemoryProfile prof{};
        CHECK(resolve_ra_memory_profile(core::SystemType::GBC, "", "", "", /*is_physical_cart=*/true, prof),
              "Physical GBC profile resolves");
        bool has_rom0 = false, has_cram0 = false, has_cram_ext = false, has_wram = false, has_wram_ext = false, has_hram = false;
        for (const auto& r : prof.regions) {
            if (r.ra_start == 0x000000u) has_rom0     = true;
            if (r.ra_start == 0x00A000u) has_cram0    = true;
            if (r.ra_start == 0x016000u) has_cram_ext = true;
            if (r.ra_start == 0x00C000u) has_wram     = true;
            if (r.ra_start == 0x010000u) has_wram_ext = true;
            if (r.ra_start == 0x00FF80u) has_hram     = true;
        }
        CHECK(!has_rom0 && !has_cram0 && !has_cram_ext,
              "Physical GBC omits unmapped SDRAM ROM & FPGA Cart RAM");
        CHECK(has_wram && has_wram_ext && has_hram,
              "Physical GBC preserves WRAM banks 0-7 & HRAM BRAM tap");
    }

    // Direct physical GBA cart omits FPGA Save RAM (0x048000) while preserving IWRAM + EWRAM
    {
        RaCoreMemoryProfile prof{};
        CHECK(resolve_ra_memory_profile(core::SystemType::GBA, "", "", "", /*is_physical_cart=*/true, prof),
              "Physical GBA profile resolves");
        CHECK(prof.regions.size() == 2 &&
                  prof.regions[0].ra_start == 0x000000u && prof.regions[0].fpga_addr == ra_tap::BASE &&
                  prof.regions[1].ra_start == 0x008000u && prof.regions[1].fpga_addr == 0x4004'0000u,
              "Physical GBA maps live IWRAM + EWRAM and omits FPGA Save RAM");
    }

    // End-to-end physical GBA cart session with empty rom_path + padded primary hash -> fallback hash match!
    const std::string padded_hash  = "11111111111111111111111111111111";
    const std::string trimmed_hash = "22222222222222222222222222222222";
    int gameid_primary_calls = 0;
    int gameid_fallback_calls = 0;

    RetroAchievementsClient ra;
    ra.init_host([&](const std::string& url,
                     const std::string& post_data,
                     const std::string&,
                     const std::string&,
                     std::function<void(int, std::string)> done) {
        const std::string req = url + "?" + post_data;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"CartTester","Token":"tok_cart","Score":0,"SoftcoreScore":100,"Messages":0,"Permissions":1,"AccountType":"Registered"})");
        } else if (req.find("r=gameid") != std::string::npos) {
            if (req.find("m=" + padded_hash) != std::string::npos) {
                ++gameid_primary_calls;
                done(200, R"({"Success":true,"GameID":0})");
            } else if (req.find("m=" + trimmed_hash) != std::string::npos) {
                ++gameid_fallback_calls;
                done(200, R"({"Success":true,"GameID":7777})");
            } else {
                done(200, R"({"Success":true,"GameID":0})");
            }
        } else if (req.find("r=achievementsets") != std::string::npos || req.find("r=patch") != std::string::npos) {
            if (req.find("m=" + padded_hash) != std::string::npos) {
                ++gameid_primary_calls;
                done(404, R"({"Success":false,"Error":"Unknown game","Code":"not_found"})");
                return;
            }
            if (req.find("m=" + trimmed_hash) != std::string::npos) {
                ++gameid_fallback_calls;
            }
            done(200, R"JSON({
                "Success": true,
                "GameId": 7777,
                "Title": "Physical GBA Cart Test",
                "ConsoleId": 5,
                "ImageIconUrl": "https://media.retroachievements.org/Images/000001.png",
                "Sets": [{
                    "GameId": 7777,
                    "AchievementSetId": 7777,
                    "Title": "Physical GBA Cart Test",
                    "Type": "core",
                    "ImageIconUrl": "https://media.retroachievements.org/Images/000001.png",
                    "Achievements": [{
                        "ID": 701,
                        "MemAddr": "0xH000004=99",
                        "Title": "Cart IWRAM Hit",
                        "Description": "IWRAM[4] == 99",
                        "Points": 10,
                        "Author": "GemDev",
                        "Modified": 1700000000,
                        "Created": 1700000000,
                        "BadgeName": "00701",
                        "Flags": 3
                    }],
                    "Leaderboards": []
                }]
            })JSON");
        } else if (req.find("r=startsession") != std::string::npos) {
            done(200, R"({"Success":true,"HardcoreUnlocks":[],"Unlocks":[],"ServerNow":1700000100})");
        } else if (req.find("r=awardachievement") != std::string::npos) {
            done(200, R"({"Success":true,"Score":0,"SoftcoreScore":110,"AchievementID":701,"AchievementsRemaining":0})");
        } else {
            done(200, R"({"Success":true})");
        }
    });

    ra.set_enabled(true);
    bool logged = false;
    ra.begin_login_with_password("CartTester", "pw", [&](bool ok, const std::string&) { logged = ok; });
    ra.poll_responses();
    CHECK(logged, "Physical cart RA test signed in");

    std::vector<uint8_t> iwram(0x8000, 0);
    auto gba_bus = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        if (addr == ra_tap::MAGIC_ADDR && len == 4) {
            uint32_t m = ra_tap::MAGIC_GBA;
            std::memcpy(out, &m, 4);
            return true;
        }
        if (addr >= ra_tap::BASE && addr + len <= ra_tap::BASE + iwram.size()) {
            std::memcpy(out, iwram.data() + (addr - ra_tap::BASE), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };

    CHECK(ra.begin_game_session(core::SystemType::GBA, "", "", "", /*rom_path=*/"",
                                /*is_physical_cart=*/true, gba_bus, {},
                                padded_hash, trimmed_hash),
          "Physical GBA cart RA session starts with precomputed + fallback MD5 (empty rom_path)");
    for (int i = 0; i < 8; ++i) ra.poll_responses();

    if (gameid_primary_calls != 1 || gameid_fallback_calls != 1) {
        std::cerr << "  DEBUG gameid calls: primary=" << gameid_primary_calls
                  << " fallback=" << gameid_fallback_calls
                  << " status='" << ra.game_summary().status_text << "'\n";
    }
    CHECK(gameid_primary_calls == 1 && gameid_fallback_calls == 1,
          "Primary padded hash tried first, then trimmed fallback hash retried automatically");
    auto sum = ra.game_summary();
    CHECK(sum.identified && sum.game_id == 7777 && sum.rom_hash == trimmed_hash,
          "Physical GBA cart identified via fallback hash");

    RaToast t{};
    while (ra.pop_toast(t)) {} // Drain info toast

    // Frame 1: condition false (activates achievement runtime)
    ra.do_frame();
    ra.poll_responses();
    CHECK(!ra.pop_toast(t), "No premature unlock on physical GBA cart");

    // Frame 2: IWRAM[4] = 99 -> triggers unlock via live BRAM tap!
    iwram[4] = 99;
    ra.do_frame();
    ra.poll_responses();
    CHECK(ra.pop_toast(t) && (t.kind == RaToastKind::Unlock || t.kind == RaToastKind::Mastered),
          "Physical GBA cart unlocks achievement via live IWRAM BRAM tap!");

    ra.end_game_session();
    ra.shutdown();
}

static void test_large_nes_multiset_and_client_error() {
    std::cout << "[7/7] Testing 80-achievement NES multiset streaming compactor & explicit client error propagation...\n";

    // Build a realistic >80 KiB r=achievementsets payload like Super Mario Bros. (NES):
    // - 80 official (Flags=3) core achievements + 2 unofficial (Flags=5)
    // - 10 leaderboards
    // - A 6 KiB RichPresencePatch
    // - A second "bonus" subset with 20 achievements that must be dropped to save SRAM
    std::string raw;
    raw.reserve(100000);
    raw += R"JSON({"Success":true,"GameId":1446,"Title":"Super Mario Bros.","ConsoleId":7,)JSON";
    raw += R"JSON("ImageIconUrl":"https://media.retroachievements.org/Images/097827.png","RichPresenceGameId":1446,)JSON";
    raw += "\"RichPresencePatch\":\"";
    for (int i = 0; i < 200; ++i) raw += "Lookup:Area\\n0x00=World 1-1\\n";
    raw += "\",\"Sets\":[";
    // Core subset
    raw += R"JSON({"AchievementSetId":1446,"GameId":1446,"Title":"","Type":"core","ImageIconUrl":"https://media.retroachievements.org/Images/097827.png","Achievements":[)JSON";
    for (int i = 0; i < 82; ++i) {
        if (i > 0) raw += ",";
        const int flags = (i < 80) ? 3 : 5;
        char buf[640];
        std::snprintf(buf, sizeof(buf),
            "{\"ID\":%d,\"MemAddr\":\"0xH075F=%d_0xH075C=%d\",\"Title\":\"SMB Core Ach %d\","
            "\"Description\":\"Complete challenge %d in Super Mario Bros. without taking damage\","
            "\"Points\":5,\"Author\":\"DevSMB\",\"AuthorULID\":\"01ABCDEF\",\"Modified\":1700000000,"
            "\"Created\":1600000000,\"BadgeName\":\"%05d\","
            "\"BadgeURL\":\"https://media.retroachievements.org/Badge/%05d.png\","
            "\"BadgeLockedURL\":\"https://media.retroachievements.org/Badge/%05d_lock.png\","
            "\"Rarity\":25.5,\"RarityHardcore\":10.1,\"TrueRatio\":15,\"DisplayOrder\":%d,"
            "\"Flags\":%d,\"Type\":\"progression\"}",
            1000 + i, i & 7, (i >> 3) & 7, i + 1, i + 1, 1000 + i, 1000 + i, 1000 + i, i, flags);
        raw += buf;
    }
    raw += "],\"Leaderboards\":[";
    for (int i = 0; i < 10; ++i) {
        if (i > 0) raw += ",";
        char buf[256];
        std::snprintf(buf, sizeof(buf),
            "{\"ID\":%d,\"Mem\":\"STA:0xH075F=0::CAN:0xH0770=0::SUB:0xH075F=7::VAL:0xH07F8\","
            "\"Title\":\"LB %d\",\"Description\":\"Fastest run %d\",\"Format\":\"TIME\",\"LowerIsBetter\":true}",
            5000 + i, i, i);
        raw += buf;
    }
    raw += "]},";
    // Bonus subset (should be stripped!)
    raw += R"JSON({"AchievementSetId":9999,"GameId":28491,"Title":"Super Mario Bros. [Subset - Bonus]","Type":"bonus","ImageIconUrl":"https://media.retroachievements.org/Images/097827.png","Achievements":[)JSON";
    for (int i = 0; i < 20; ++i) {
        if (i > 0) raw += ",";
        char buf[384];
        std::snprintf(buf, sizeof(buf),
            "{\"ID\":%d,\"MemAddr\":\"0xH0000=%d\",\"Title\":\"Bonus Ach %d\","
            "\"Description\":\"Bonus subset achievement %d\",\"Points\":10,\"Author\":\"SubDev\","
            "\"Modified\":1700000000,\"Created\":1600000000,\"BadgeName\":\"99000\",\"Flags\":3,\"Type\":\"\"}",
            9000 + i, i, i, i);
        raw += buf;
    }
    raw += "],\"Leaderboards\":[]}]}";

    const std::string raw_path  = "/tmp/gemos_ra_smb_raw.json";
    const std::string comp_path = "/tmp/gemos_ra_smb_comp.json";
    {
        std::ofstream f(raw_path, std::ios::binary | std::ios::trunc);
        f.write(raw.data(), static_cast<std::streamsize>(raw.size()));
    }

    CHECK(compact_ra_patch_file(raw_path, comp_path), "compact_ra_patch_file succeeds on >60 KiB multiset JSON");
    std::string comp;
    {
        std::ifstream f(comp_path, std::ios::binary);
        comp.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
    std::remove(raw_path.c_str());
    std::remove(comp_path.c_str());

    CHECK(!comp.empty() && comp.size() < raw.size() / 2,
          "Streaming compactor shrinks 80-ach multiset + LBs + RP by >50%");
    CHECK(comp.find("Bonus Ach 0") == std::string::npos && comp.find("Subset - Bonus") == std::string::npos,
          "Non-core bonus subset stripped cleanly");
    CHECK(comp.find("SMB Core Ach 81") == std::string::npos,
          "Unofficial (Flags=5) core achievements stripped");
    CHECK(comp.find("Fastest run") == std::string::npos,
          "Leaderboards stripped");
    CHECK(comp.find("\"RichPresencePatch\":\"\"") != std::string::npos,
          "Large (>24 KiB) set automatically strips RichPresencePatch");

    // Feed compacted JSON into real rcheevos rc_client!
    std::vector<uint8_t> nes_rom(16 + 16384, 0xEA);
    nes_rom[0] = 'N'; nes_rom[1] = 'E'; nes_rom[2] = 'S'; nes_rom[3] = 0x1A;
    nes_rom[4] = 1; nes_rom[5] = 0;
    const std::string nes_path = write_temp_file("/tmp/gemos_ra_smb_test.nes", nes_rom);

    RetroAchievementsClient ra;
    bool inject_client_err = false;
    ra.init_host([&](const std::string& url, const std::string& post,
                     const std::string&, const std::string&,
                     std::function<void(int, std::string)> done) {
        const std::string req = url + "&" + post;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"SmbTester","Token":"TOKS","Score":0,"SoftcoreScore":0,"Messages":0})");
        } else if (req.find("r=achievementsets") != std::string::npos) {
            if (inject_client_err) {
                done(-1, "Low RAM (32/16KB)"); // RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR = -1
            } else {
                done(200, comp);
            }
        } else if (req.find("r=startsession") != std::string::npos) {
            done(200, R"({"Success":true,"HardcoreUnlocks":[],"Unlocks":[],"ServerNow":1700000100})");
        } else {
            done(200, R"({"Success":true})");
        }
    });
    ra.set_enabled(true);
    bool logged = false;
    ra.begin_login_with_password("SmbTester", "pw", [&](bool ok, const std::string&) { logged = ok; });
    ra.poll_responses();
    CHECK(logged, "SMB multiset test signed in");

    std::vector<uint8_t> ram(0x800, 0);
    auto nes_bus = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        if (addr >= 0x30380000u && addr + len <= 0x30380800u) {
            std::memcpy(out, ram.data() + (addr - 0x30380000u), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };

    // 1. Verify compacted 80-achievement multiset loads cleanly in real rcheevos
    CHECK(ra.begin_game_session(core::SystemType::NES, "jeremy.NES", "", "0.5.0", nes_path, false, nes_bus),
          "NES SMB session starts");
    for (int i = 0; i < 6; ++i) ra.poll_responses();
    auto sum = ra.game_summary();
    CHECK(sum.identified && sum.game_id == 1446 && sum.num_core == 80,
          "Real rcheevos parsed compacted 80-achievement NES set cleanly");
    CHECK(ra.list_achievements().size() == 80, "All 80 core achievements listed");
    ra.end_game_session();

    // 2. Verify explicit client error message propagates instead of generic "Failed to load RA set"
    inject_client_err = true;
    CHECK(ra.begin_game_session(core::SystemType::NES, "jeremy.NES", "", "0.5.0", nes_path, false, nes_bus),
          "NES session starts for client-error propagation check");
    for (int i = 0; i < 6; ++i) ra.poll_responses();
    auto err_sum = ra.game_summary();
    CHECK(!err_sum.identified && err_sum.status_text == "Low RAM (32/16KB)",
          "Explicit client error body propagates to session_status_ instead of generic fallback");

    ra.end_game_session();
    ra.shutdown();
    std::remove(nes_path.c_str());
}

static void test_suppress_unknown_emulator_warning() {
    std::cout << "[8/8] Testing suppression of synthetic Warning: Unknown Emulator (ID 101000001)...\n";
    std::vector<uint8_t> nes_rom(16 + 16384, 0xEA);
    nes_rom[0] = 'N'; nes_rom[1] = 'E'; nes_rom[2] = 'S'; nes_rom[3] = 0x1A;
    nes_rom[4] = 1; nes_rom[5] = 0;
    const std::string nes_path = write_temp_file("/tmp/gemos_ra_warn_test.nes", nes_rom);

    const std::string patch_with_warning = R"JSON({
        "Success": true,
        "GameId": 1446,
        "Title": "Super Mario Bros.",
        "ConsoleId": 7,
        "ImageIconUrl": "https://media.retroachievements.org/Images/097827.png",
        "RichPresencePatch": "",
        "Sets": [{
            "AchievementSetId": 1446,
            "GameId": 1446,
            "Title": "",
            "Type": "core",
            "ImageIconUrl": "https://media.retroachievements.org/Images/097827.png",
            "Achievements": [
                {
                    "ID": 101000001,
                    "MemAddr": "1=1",
                    "Title": "Warning: Unknown Emulator",
                    "Description": "Hardcore unlocks cannot be earned using this emulator.",
                    "Points": 0,
                    "Author": "RetroAchievements",
                    "Modified": 1700000000,
                    "Created": 1600000000,
                    "BadgeName": "00000",
                    "Flags": 3,
                    "Type": ""
                },
                {
                    "ID": 2001,
                    "MemAddr": "0xH0010=7",
                    "Title": "First Coin",
                    "Description": "Collect your first coin",
                    "Points": 5,
                    "Author": "DevSMB",
                    "Modified": 1700000000,
                    "Created": 1600000000,
                    "BadgeName": "02001",
                    "Flags": 3,
                    "Type": "progression"
                }
            ],
            "Leaderboards": []
        }]
    })JSON";

    int haptic_count = 0;
    RetroAchievementsClient ra;
    ra.init_host([&](const std::string& url, const std::string& post,
                     const std::string&, const std::string&,
                     std::function<void(int, std::string)> done) {
        const std::string req = url + "&" + post;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"WarnTester","Token":"TOKW","Score":0,"SoftcoreScore":10,"Messages":0})");
        } else if (req.find("r=achievementsets") != std::string::npos) {
            done(200, patch_with_warning);
        } else if (req.find("r=startsession") != std::string::npos) {
            done(200, R"({"Success":true,"HardcoreUnlocks":[],"Unlocks":[],"ServerNow":1700000100})");
        } else if (req.find("r=awardachievement") != std::string::npos) {
            done(200, R"({"Success":true,"Score":0,"SoftcoreScore":15,"AchievementID":2001,"AchievementsRemaining":0})");
        } else {
            done(200, R"({"Success":true})");
        }
    });
    ra.set_enabled(true);
    ra.set_unlock_haptic(true);
    ra.set_haptic_callback([&]() { ++haptic_count; });

    bool logged = false;
    ra.begin_login_with_password("WarnTester", "pw", [&](bool ok, const std::string&) { logged = ok; });
    ra.poll_responses();
    CHECK(logged, "Warning-suppression test signed in");

    std::vector<uint8_t> ram(0x800, 0);
    auto nes_bus = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        if (addr >= 0x30380000u && addr + len <= 0x30380800u) {
            std::memcpy(out, ram.data() + (addr - 0x30380000u), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };

    CHECK(ra.begin_game_session(core::SystemType::NES, "jeremy.NES", "", "0.5.0", nes_path, false, nes_bus),
          "Warning-suppression NES session started");
    for (int i = 0; i < 6; ++i) ra.poll_responses();

    // Drain the normal game-loaded Info toast
    RaToast t{};
    bool saw_load_info = false;
    while (ra.pop_toast(t)) {
        if (t.kind == RaToastKind::Info && t.title == "Super Mario Bros.") saw_load_info = true;
    }
    CHECK(saw_load_info, "Normal game-loaded Softcore info toast still displayed");

    // Step several frames: ID 101000001 ("1=1") triggers immediately inside rcheevos
    for (int i = 0; i < 5; ++i) {
        ra.do_frame();
        ra.poll_responses();
    }
    CHECK(!ra.pop_toast(t), "Warning achievement 101000001 does NOT pop any toast");
    CHECK(haptic_count == 0, "Warning achievement 101000001 does NOT trigger haptics");
    auto listed = ra.list_achievements();
    CHECK(listed.size() == 1 && listed[0].id == 2001,
          "Warning achievement 101000001 excluded from list_achievements()");

    // Verify real achievement 2001 still unlocks cleanly with toast + haptics
    ram[0x10] = 7;
    ra.do_frame();
    ra.poll_responses();
    bool saw_real_unlock = false;
    while (ra.pop_toast(t)) {
        if (t.kind == RaToastKind::Unlock && t.title == "First Coin" && t.points == 5) {
            saw_real_unlock = true;
        }
    }
    CHECK(saw_real_unlock && haptic_count == 1,
          "Real achievement still unlocks with toast and haptics after suppressing 101000001");

    ra.end_game_session();
    ra.shutdown();
    std::remove(nes_path.c_str());
}

static void test_streaming_rom_hashers() {
    std::cout << "[9/9] Testing streaming 8 KiB ROM hashers (SNES/NES/N64/GB/headered) & yield/error hooks...\n";

    // Helper: fill deterministic non-repeating bytes so any offset/chunk mismatch fails immediately
    auto make_pattern = [](size_t n, uint32_t seed) {
        std::vector<uint8_t> v(n);
        uint32_t s = seed;
        for (size_t i = 0; i < n; ++i) {
            s = s * 1664525u + 1013904223u;
            v[i] = static_cast<uint8_t>(s >> 24);
        }
        return v;
    };

    // 1. SNES 512 KiB (Super Mario World size): unheadered .sfc vs 512-byte copier-headered .smc
    {
        auto sfc = make_pattern(512u * 1024u, 0x534D5731u);
        std::vector<uint8_t> smc(512u + sfc.size(), 0xAA);
        std::memcpy(smc.data() + 512u, sfc.data(), sfc.size());

        const std::string sfc_path = write_temp_file("/tmp/gemos_ra_smw.sfc", sfc);
        const std::string smc_path = write_temp_file("/tmp/gemos_ra_smw.smc", smc);

        char h_sfc_file[33]{}, h_sfc_buf[33]{};
        char h_smc_file[33]{}, h_smc_buf[33]{};
        CHECK(rc_hash_generate_from_file(h_sfc_file, RC_CONSOLE_SUPER_NINTENDO, sfc_path.c_str()) != 0,
              "SNES 512 KiB .sfc streaming file hash succeeds");
        CHECK(rc_hash_generate_from_buffer(h_sfc_buf, RC_CONSOLE_SUPER_NINTENDO, sfc.data(), sfc.size()) != 0,
              "SNES 512 KiB .sfc reference buffer hash succeeds");
        CHECK(std::strcmp(h_sfc_file, h_sfc_buf) == 0,
              "SNES 512 KiB .sfc streaming hash matches reference buffer hash bit-for-bit");

        CHECK(rc_hash_generate_from_file(h_smc_file, RC_CONSOLE_SUPER_NINTENDO, smc_path.c_str()) != 0,
              "SNES 512 KiB + 512 B .smc streaming file hash succeeds");
        CHECK(rc_hash_generate_from_buffer(h_smc_buf, RC_CONSOLE_SUPER_NINTENDO, smc.data(), smc.size()) != 0,
              "SNES 512 KiB + 512 B .smc reference buffer hash succeeds");
        CHECK(std::strcmp(h_smc_file, h_smc_buf) == 0 && std::strcmp(h_smc_file, h_sfc_file) == 0,
              "SNES copier-headered .smc strips 512 B header and matches unheadered .sfc bit-for-bit");

        // End-to-end RetroAchievementsClient SNES session with yield hook verification
        int yield_hits = 0;
        std::string captured_hash;
        RetroAchievementsClient ra;
        ra.init_host([&](const std::string& url, const std::string& post,
                         const std::string&, const std::string&,
                         std::function<void(int, std::string)> done) {
            const std::string req = url + "&" + post;
            if (req.find("r=login2") != std::string::npos) {
                done(200, R"({"Success":true,"User":"SnesTester","Token":"TOKSNES","Score":0,"SoftcoreScore":0,"Messages":0})");
            } else if (req.find("r=gameid") != std::string::npos) {
                auto p = req.find("m=");
                if (p != std::string::npos && p + 34 <= req.size()) captured_hash = req.substr(p + 2, 32);
                done(200, R"({"Success":true,"GameID":228})");
            } else if (req.find("r=achievementsets") != std::string::npos) {
                auto p = req.find("m=");
                if (p != std::string::npos && p + 34 <= req.size()) captured_hash = req.substr(p + 2, 32);
                done(200, R"JSON({"Success":true,"GameId":228,"Title":"Super Mario World","ConsoleId":3,"ImageIconUrl":"https://media.retroachievements.org/Images/000001.png","RichPresencePatch":"","Sets":[{"AchievementSetId":228,"GameId":228,"Title":"","Type":"core","ImageIconUrl":"https://media.retroachievements.org/Images/000001.png","Achievements":[{"ID":1,"MemAddr":"0xH000019=1","Title":"Big Mario","Description":"Power up","Points":5,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00001","Flags":3}],"Leaderboards":[]}]})JSON");
            } else if (req.find("r=startsession") != std::string::npos) {
                done(200, R"({"Success":true,"HardcoreUnlocks":[],"Unlocks":[],"ServerNow":1700000100})");
            } else {
                done(200, R"({"Success":true})");
            }
        });
        ra.set_enabled(true);
        ra.begin_login_with_password("SnesTester", "pw", nullptr);
        ra.poll_responses();
        auto dummy_bus = [](uint32_t, uint8_t* out, size_t len) { std::memset(out, 0, len); return true; };
        CHECK(ra.begin_game_session(core::SystemType::SNES, "jeremy.SNES", "", "1.0.0", smc_path, false,
                                    dummy_bus, [&]() { ++yield_hits; }),
              "RetroAchievementsClient starts SNES 512 KiB session cleanly");
        for (int i = 0; i < 6; ++i) ra.poll_responses();
        CHECK(yield_hits >= 2, "Yielding filereader fires periodically (>=2 yields for 512 KiB ROM)");
        CHECK(ra.game_summary().identified && ra.game_summary().rom_hash == h_sfc_file,
              "SNES session identified with bit-exact streaming MD5");

        // Error capture on missing file
        ra.end_game_session();
        CHECK(!ra.begin_game_session(core::SystemType::SNES, "jeremy.SNES", "", "1.0.0",
                                     "/tmp/gemos_nonexistent_rom_999.sfc", false, dummy_bus),
              "Missing ROM fails begin_game_session cleanly");
        CHECK(ra.game_summary().status_text.find("Could not open") != std::string::npos,
              "Detailed rcheevos hash error propagates to status_text");

        ra.shutdown();
        std::remove(sfc_path.c_str());
        std::remove(smc_path.c_str());
    }

    // 2. Large 384 KiB NES ROM (SMB3 size) with 16-byte iNES header + headerless
    {
        auto prg = make_pattern(384u * 1024u, 0x4E455333u);
        std::vector<uint8_t> ines(16u + prg.size(), 0);
        ines[0] = 'N'; ines[1] = 'E'; ines[2] = 'S'; ines[3] = 0x1A;
        std::memcpy(ines.data() + 16u, prg.data(), prg.size());

        const std::string ines_path = write_temp_file("/tmp/gemos_ra_smb3.nes", ines);
        const std::string raw_path  = write_temp_file("/tmp/gemos_ra_smb3_raw.nes", prg);
        char h_file[33]{}, h_buf[33]{}, h_raw[33]{};
        CHECK(rc_hash_generate_from_file(h_file, RC_CONSOLE_NINTENDO, ines_path.c_str()) != 0,
              "NES 384 KiB iNES streaming hash succeeds");
        CHECK(rc_hash_generate_from_buffer(h_buf, RC_CONSOLE_NINTENDO, ines.data(), ines.size()) != 0,
              "NES 384 KiB iNES buffer hash succeeds");
        CHECK(rc_hash_generate_from_file(h_raw, RC_CONSOLE_NINTENDO, raw_path.c_str()) != 0,
              "NES 384 KiB headerless streaming hash succeeds");
        CHECK(std::strcmp(h_file, h_buf) == 0 && std::strcmp(h_file, h_raw) == 0,
              "NES 384 KiB streaming hash strips 16 B header and matches reference bit-for-bit");
        std::remove(ines_path.c_str());
        std::remove(raw_path.c_str());
    }

    // 3. N64 multi-chunk (> 8 KiB) .z64 / .v64 (swap16) / .n64 (swap32) equivalence
    {
        auto z64 = make_pattern(32u * 1024u, 0x4E363421u);
        z64[0] = 0x80; z64[1] = 0x37; z64[2] = 0x12; z64[3] = 0x40;
        std::vector<uint8_t> v64(z64.size()), n64(z64.size());
        for (size_t i = 0; i < z64.size(); i += 4) {
            v64[i + 0] = z64[i + 1]; v64[i + 1] = z64[i + 0];
            v64[i + 2] = z64[i + 3]; v64[i + 3] = z64[i + 2];
            n64[i + 0] = z64[i + 3]; n64[i + 1] = z64[i + 2];
            n64[i + 2] = z64[i + 1]; n64[i + 3] = z64[i + 0];
        }
        const std::string p_z64 = write_temp_file("/tmp/gemos_ra_test.z64", z64);
        const std::string p_v64 = write_temp_file("/tmp/gemos_ra_test.v64", v64);
        const std::string p_n64 = write_temp_file("/tmp/gemos_ra_test.n64", n64);
        char hz[33]{}, hv[33]{}, hn[33]{}, href[33]{};
        CHECK(rc_hash_generate_from_file(hz, RC_CONSOLE_NINTENDO_64, p_z64.c_str()) != 0 &&
              rc_hash_generate_from_file(hv, RC_CONSOLE_NINTENDO_64, p_v64.c_str()) != 0 &&
              rc_hash_generate_from_file(hn, RC_CONSOLE_NINTENDO_64, p_n64.c_str()) != 0 &&
              rc_hash_generate_from_buffer(href, RC_CONSOLE_NINTENDO_64, z64.data(), z64.size()) != 0,
              "N64 32 KiB .z64/.v64/.n64 streaming hashes succeed across 8 KiB boundaries");
        CHECK(std::strcmp(hz, href) == 0 && std::strcmp(hv, href) == 0 && std::strcmp(hn, href) == 0,
              "N64 .z64, .v64, and .n64 8 KiB streaming hashes all match reference bit-for-bit");
        std::remove(p_z64.c_str());
        std::remove(p_v64.c_str());
        std::remove(p_n64.c_str());
    }

    // 4. Whole-file streaming (GBA / MegaDrive) & headered PCE/7800/Lynx/SCV equivalence
    {
        auto gba = make_pattern(40u * 1024u + 13u, 0x47424139u);
        const std::string p_gba = write_temp_file("/tmp/gemos_ra_test.gba", gba);
        char hf[33]{}, hb[33]{};
        CHECK(rc_hash_generate_from_file(hf, RC_CONSOLE_GAMEBOY_ADVANCE, p_gba.c_str()) != 0 &&
              rc_hash_generate_from_buffer(hb, RC_CONSOLE_GAMEBOY_ADVANCE, gba.data(), gba.size()) != 0 &&
              std::strcmp(hf, hb) == 0,
              "GBA unaligned multi-chunk whole-file 8 KiB streaming hash matches reference");
        std::remove(p_gba.c_str());

        auto pce_body = make_pattern(32u * 1024u, 0x50434531u);
        std::vector<uint8_t> pce_hdr(512u + pce_body.size(), 0x55);
        std::memcpy(pce_hdr.data() + 512u, pce_body.data(), pce_body.size());
        const std::string p_pce = write_temp_file("/tmp/gemos_ra_test.pce", pce_hdr);
        CHECK(rc_hash_generate_from_file(hf, RC_CONSOLE_PC_ENGINE, p_pce.c_str()) != 0 &&
              rc_hash_generate_from_buffer(hb, RC_CONSOLE_PC_ENGINE, pce_hdr.data(), pce_hdr.size()) != 0 &&
              std::strcmp(hf, hb) == 0,
              "PC Engine headered 8 KiB streaming hash matches reference");
        std::remove(p_pce.c_str());
    }
}

static void test_streamed_large_smw_game_set() {
    std::cout << "[10/10] Testing 96-achievement (>95 KB) Super Mario World-scale @@RC_FILE: SD streaming...\n";

    // Build a realistic >130 KB raw / >95 KB compacted r=achievementsets payload with:
    //  - 96 core achievements (each with multi-clause SNES MemAddr ~650 B + escaped quotes/brackets)
    //  - 1 unofficial achievement (Flags:5) inside core set (dropped by compactor)
    //  - 25 bonus subset achievements + leaderboards + 6 KB RichPresencePatch (dropped by compactor)
    std::string big_json;
    big_json.reserve(160 * 1024);
    big_json += R"JSON({"Success":true,"GameId":228,"Title":"Super Mario World","ConsoleId":3,"ImageIconUrl":"https://media.retroachievements.org/Images/042001.png","RichPresencePatch":")JSON";
    for (int i = 0; i < 120; ++i) big_json += "Display:\\nYoshi Island Stage Lookup Table Entry 0123456789\\n";
    big_json += R"JSON(","Sets":[{"AchievementSetId":228,"GameId":228,"Title":"","Type":"core","ImageIconUrl":"https://media.retroachievements.org/Images/042001.png","Achievements":[)JSON";

    for (int i = 1; i <= 96; ++i) {
        if (i > 1) big_json += ",";
        std::string memaddr;
        // First & last achievements have clean trigger bytes on SNES WRAM offsets 0x0019 / 0x0096
        // plus 30 extra guard clauses (~650 bytes total) to exercise realistic SMW trigger density!
        if (i == 1) {
            memaddr = "0xH000100=20_0xH000019=1";
        } else if (i == 96) {
            memaddr = "0xH000100=20_0xH000096=96";
        } else {
            char head[64];
            std::snprintf(head, sizeof(head), "0xH000100=20_0xH%06x=%u", 0x200u + static_cast<unsigned>(i), static_cast<unsigned>((i % 200) + 1));
            memaddr = head;
        }
        for (int c = 0; c < 45; ++c) {
            char clause[32];
            std::snprintf(clause, sizeof(clause), "_0xH%06x=0", 0x1000u + static_cast<unsigned>((i * 7 + c) & 0x3FFu));
            memaddr += clause;
        }
        char hdr[2048];
        std::snprintf(hdr, sizeof(hdr),
                      R"JSON({"ID":%d,"MemAddr":"%s","Title":"Stage %d: \"Star\" [Exit]","Description":"Clear stage #%d with {100%%} dragon coins","Points":10,"Author":"SMWDev","Modified":1700000000,"Created":1700000000,"BadgeName":"%05d","BadgeURL":"https://media.retroachievements.org/Badge/%05d.png","BadgeLockedURL":"https://media.retroachievements.org/Badge/%05d_lock.png","Flags":3,"Type":"progression"})JSON",
                      5000 + i, memaddr.c_str(), i, i, 20000 + i, 20000 + i, 20000 + i);
        big_json += hdr;
    }
    // Add an unofficial achievement (Flags:5) that must be filtered out
    big_json += R"JSON(,{"ID":5999,"MemAddr":"0xH000100=99","Title":"Unofficial Test","Description":"Should be dropped","Points":5,"Author":"SMWDev","Modified":1700000000,"Created":1700000000,"BadgeName":"29999","Flags":5})JSON";
    big_json += R"JSON(],"Leaderboards":[{"ID":9001,"Mem":"STA:0xH000100=1::CAN:0=1::SUB:0xH000100=2::VAL:0xH000100","Format":"SCORE","Title":"Speedrun","Description":"Fastest run"}]},)JSON";

    // Bonus subset (should be stripped by compactor)
    big_json += R"JSON({"AchievementSetId":9999,"GameId":228,"Title":"Bonus [Kaizo]","Type":"bonus","ImageIconUrl":"https://media.retroachievements.org/Images/042002.png","Achievements":[)JSON";
    for (int i = 1; i <= 25; ++i) {
        if (i > 1) big_json += ",";
        char item[320];
        std::snprintf(item, sizeof(item),
                      R"JSON({"ID":%d,"MemAddr":"0xH000100=20_0xH0013bf=%d_0xH001493=1","Title":"Bonus %d","Description":"Bonus challenge %d","Points":25,"Author":"Kaizo","Modified":1700000000,"Created":1700000000,"BadgeName":"30001","Flags":3})JSON",
                      8000 + i, i, i, i);
        big_json += item;
    }
    big_json += R"JSON(],"Leaderboards":[]}]} )JSON";

    CHECK(big_json.size() > 100u * 1024u, "Synthetic SMW r=achievementsets payload exceeds 100 KB");

    // 64 KiB synthetic SNES ROM
    std::vector<uint8_t> smw_rom(64u * 1024u, 0xEA);
    smw_rom[0] = 0x78; smw_rom[1] = 0x18;
    const std::string smw_path = write_temp_file("/tmp/gemos_ra_smw_stream.sfc", smw_rom);

    // Simulated 128 KiB SNES WRAM mapped at jeremy.SNES 0x4004_0000
    std::vector<uint8_t> wram(128u * 1024u, 0);
    auto bus_read = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        if (addr >= 0x40040000u && addr + len <= 0x40040000u + wram.size()) {
            std::memcpy(out, wram.data() + (addr - 0x40040000u), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };

    std::vector<uint32_t> awarded_ids;
    std::string last_user_agent;
    RetroAchievementsClient ra;
    ra.init_host([&](const std::string& url, const std::string& post,
                     const std::string&, const std::string& ua,
                     std::function<void(int, std::string)> done) {
        last_user_agent = ua;
        const std::string req = url + "&" + post;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"MarioFan","Token":"TOKSMW","Score":0,"SoftcoreScore":100,"Messages":0})");
        } else if (req.find("r=gameid") != std::string::npos) {
            done(200, R"({"Success":true,"GameID":228})");
        } else if (req.find("r=achievementsets") != std::string::npos) {
            done(200, big_json);
        } else if (req.find("r=startsession") != std::string::npos) {
            done(200, R"({"Success":true,"HardcoreUnlocks":[],"Unlocks":[],"ServerNow":1700000100})");
        } else if (req.find("r=awardachievement") != std::string::npos) {
            auto p = req.find("a=");
            if (p != std::string::npos) awarded_ids.push_back(static_cast<uint32_t>(std::strtoul(req.c_str() + p + 2, nullptr, 10)));
            done(200, R"({"Success":true,"Score":0,"SoftcoreScore":110,"AchievementID":5001,"AchievementsRemaining":95})");
        } else {
            done(200, R"({"Success":true})");
        }
    });

    int reclaim_calls = 0;
    ra.set_reclaim_ram_callback([&]() { ++reclaim_calls; });
    ra.set_enabled(true);
    ra.begin_login_with_password("MarioFan", "pw", nullptr);
    ra.poll_responses();
    CHECK(ra.begin_game_session(core::SystemType::SNES, "jeremy.SNES", "", "1.0.0", smw_path, false, bus_read),
          "SMW-scale streamed SNES session starts cleanly");
    for (int i = 0; i < 8; ++i) ra.poll_responses();
    CHECK(reclaim_calls >= 1, "Reclaim RAM callback fires before streaming large r=achievementsets");

    auto sum = ra.game_summary();
    CHECK(sum.identified && sum.game_id == 228 && sum.game_title == "Super Mario World",
          "Streamed >95 KB SMW set identifies GameId 228 (Super Mario World)");
    CHECK(sum.num_core == 96 && sum.points_core == 960,
          "Streamed SMW set loads all 96 core achievements (960 pts) and drops bonus/unofficial");

    auto achs = ra.list_achievements();
    CHECK(achs.size() == 96, "list_achievements() returns all 96 streamed achievements");
    auto views = ra.list_achievements_view();
    CHECK(views.size() == achs.size(), "list_achievements_view() returns all 96 zero-copy views");
    bool view_matches = (views.size() == achs.size());
    for (size_t i = 0; view_matches && i < achs.size(); ++i) {
        if (views[i].id != achs[i].id ||
            views[i].points != achs[i].points ||
            views[i].unlocked != achs[i].unlocked ||
            views[i].missable != achs[i].missable ||
            views[i].progression != achs[i].progression ||
            views[i].win_condition != achs[i].win_condition ||
            std::strcmp(views[i].title, achs[i].title.c_str()) != 0 ||
            std::strcmp(views[i].description, achs[i].description.c_str()) != 0 ||
            std::strcmp(views[i].measured_progress, achs[i].measured_progress.c_str()) != 0) {
            view_matches = false;
        }
    }
    CHECK(view_matches, "Zero-copy list_achievements_view() matches list_achievements() field-for-field across all 96 items");
    const uint32_t gen_loaded = ra.game_generation();

    bool found_first = false, found_last = false;
    for (const auto& a : achs) {
        if (a.id == 5001 && a.title == "Stage 1: \"Star\" [Exit]" &&
            a.description == "Clear stage #1 with {100%} dragon coins") {
            found_first = true;
        }
        if (a.id == 5096 && a.title == "Stage 96: \"Star\" [Exit]" &&
            a.description == "Clear stage #96 with {100%} dragon coins") {
            found_last = true;
        }
    }
    CHECK(found_first && found_last,
          "First (#5001) and last (#5096) streamed achievements preserve escaped quotes and braces");

    // Temp files must be cleaned up after streaming completes
    FILE* f_resp = std::fopen("/tmp/gemos_ra_resp_test.tmp", "rb");
    FILE* f_comp = std::fopen("/tmp/gemos_ra_comp_test.tmp", "rb");
    if (f_resp) std::fclose(f_resp);
    if (f_comp) std::fclose(f_comp);
    CHECK(!f_resp && !f_comp, "SD/tmp spill and compacted files cleaned up after streaming load");

    // Step initial idle frame (all WRAM zeros -> triggers become ACTIVE)
    ra.do_frame();
    ra.poll_responses();
    CHECK(awarded_ids.empty(), "No premature unlocks while WRAM is idle");

    // Trigger BOTH achievement #1 (5001) and achievement #96 (5096) live via SNES WRAM
    wram[0x0100] = 20;
    wram[0x0019] = 1;
    wram[0x0096] = 96;
    ra.do_frame();
    ra.poll_responses();
    ra.poll_responses();

    bool awarded_1 = false, awarded_96 = false;
    for (uint32_t id : awarded_ids) {
        if (id == 5001) awarded_1 = true;
        if (id == 5096) awarded_96 = true;
    }
    CHECK(awarded_1 && awarded_96,
          "Both first (#5001) and last (#5096) streamed triggers evaluate and unlock live on SNES WRAM");
    CHECK(ra.game_generation() > gen_loaded,
          "game_generation() advances on achievement unlock so zero-copy UI views refresh");
    const uint32_t gen_after_unlock = ra.game_generation();
    auto views_after = ra.list_achievements_view();
    int unlocked_views = 0;
    for (const auto& v : views_after) {
        if (v.unlocked) ++unlocked_views;
    }
    CHECK(unlocked_views == 2, "Refreshed zero-copy view reflects both unlocked achievements");

    views.clear();
    views_after.clear();
    ra.end_game_session();
    CHECK(ra.game_generation() > gen_after_unlock && ra.list_achievements_view().empty(),
          "end_game_session() advances game_generation() and clears list_achievements_view()");
    ra.shutdown();
    std::remove(smw_path.c_str());
}

static void test_streamed_mega_triggers_and_disabled_safety() {
    std::cout << "[11/11] Testing mega-trigger streaming (obj_buf shrink + preparse scratch release) & disabled achievement safety...\n";

    // Build a giant ~650-condition MemAddr (> 8 KiB JSON, > 20 KiB compiled rc_trigger_t)
    // to exercise obj_buf > 2 KiB freeing/reallocation and preparse scratch destruction.
    auto make_mega_memaddr = [](uint32_t base_off, uint8_t target_val) {
        std::string m;
        m.reserve(10000);
        for (uint32_t i = 0; i < 650; ++i) {
            if (i > 0) m.push_back('_');
            char cond[32];
            std::snprintf(cond, sizeof(cond), "0xH%06X=%u",
                          static_cast<unsigned>(base_off + (i & 0xFFu)),
                          static_cast<unsigned>(target_val));
            m += cond;
        }
        return m;
    };

    std::string json = R"({"Success":true,"GameId":229,"Title":"Super Mario All-Stars + SMW","ConsoleId":3,"ImageIconUrl":"https://media.retroachievements.org/Images/000229.png","RichPresencePatch":"","Sets":[{"AchievementSetId":229,"GameId":229,"Title":"","Type":"core","ImageIconUrl":"https://media.retroachievements.org/Images/000229.png","Achievements":[)";

    // #1: Normal small achievement
    json += R"({"ID":524920,"MemAddr":"0xH000010=1","Title":"Small First","Description":"First normal achievement","Points":5,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00001","Flags":3},)";
    // #2: Giant 650-condition achievement (> 8 KiB JSON, > 20 KiB compiled trigger)
    json += R"({"ID":524923,"MemAddr":")" + make_mega_memaddr(0x0200u, 3u) +
            R"(","Title":"Mega Achievement 1","Description":"650 conditions","Points":25,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00002","Flags":3},)";
    // #3: Second giant 650-condition achievement (verifies obj_buf realloc after free)
    json += R"({"ID":524924,"MemAddr":")" + make_mega_memaddr(0x0400u, 4u) +
            R"(","Title":"Mega Achievement 2","Description":"650 more conditions","Points":25,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00003","Flags":3},)";
    // #4: Disabled/unsupported achievement (invalid syntax -> trigger == NULL, state == DISABLED, locked)
    json += R"({"ID":524925,"MemAddr":"INVALID_TRIGGER_SYNTAX","Title":"Unsupported Locked","Description":"Trigger disabled","Points":10,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00004","Flags":3},)";
    // #5: Disabled/unsupported achievement that user ALREADY unlocked on RA (trigger == NULL, unlocked)
    json += R"({"ID":524926,"MemAddr":"INVALID_TRIGGER_SYNTAX","Title":"Unsupported Unlocked","Description":"Already earned","Points":10,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00005","Flags":3},)";
    // #6: Normal trailing achievement after oversized + disabled entries
    json += R"({"ID":524929,"MemAddr":"0xH000011=9","Title":"Small Last","Description":"Trailing normal achievement","Points":5,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00006","Flags":3})";
    json += R"(],"Leaderboards":[]}]})";

    std::vector<uint8_t> rom(64u * 1024u, 0xEA);
    rom[0] = 0x78; rom[1] = 0x18;
    const std::string rom_path = write_temp_file("/tmp/gemos_ra_mega_test.sfc", rom);

    std::vector<uint8_t> wram(128u * 1024u, 0);
    auto bus_read = [&](uint32_t addr, uint8_t* out, size_t len) -> bool {
        if (addr >= 0x40040000u && addr + len <= 0x40040000u + wram.size()) {
            std::memcpy(out, wram.data() + (addr - 0x40040000u), len);
            return true;
        }
        std::memset(out, 0, len);
        return true;
    };

    std::vector<uint32_t> awarded;
    RetroAchievementsClient ra;
    ra.init_host([&](const std::string& url, const std::string& post,
                     const std::string&, const std::string&,
                     std::function<void(int, std::string)> done) {
        const std::string req = url + "&" + post;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"MegaTester","Token":"TOKMEGA","Score":0,"SoftcoreScore":10,"Messages":0})");
        } else if (req.find("r=gameid") != std::string::npos) {
            done(200, R"({"Success":true,"GameID":229})");
        } else if (req.find("r=achievementsets") != std::string::npos) {
            done(200, json);
        } else if (req.find("r=startsession") != std::string::npos) {
            // Mark #524926 (disabled trigger) as already unlocked in softcore
            done(200, R"({"Success":true,"HardcoreUnlocks":[],"Unlocks":[{"ID":524926,"When":1700000050}],"ServerNow":1700000100})");
        } else if (req.find("r=awardachievement") != std::string::npos) {
            auto p = req.find("a=");
            if (p != std::string::npos) awarded.push_back(static_cast<uint32_t>(std::strtoul(req.c_str() + p + 2, nullptr, 10)));
            done(200, R"({"Success":true,"Score":0,"SoftcoreScore":35,"AchievementID":524923,"AchievementsRemaining":3})");
        } else {
            done(200, R"({"Success":true})");
        }
    });

    ra.set_enabled(true);
    ra.begin_login_with_password("MegaTester", "pw", nullptr);
    ra.poll_responses();
    CHECK(ra.begin_game_session(core::SystemType::SNES, "jeremy.SNES", "", "1.0.0", rom_path, false, bus_read),
          "Mega-trigger streamed SNES session starts cleanly");
    for (int i = 0; i < 8; ++i) ra.poll_responses();
    CHECK(ra.game_summary().identified && ra.game_summary().game_id == 229,
          "Mega-trigger set identifies GameId 229 cleanly");

    auto views = ra.list_achievements_view();
    CHECK(views.size() == 6, "All 6 achievements (mega + disabled + small) present in zero-copy view");
    bool saw_unsup_locked = false, saw_unsup_unlocked = false, saw_mega1 = false, saw_last = false;
    for (const auto& v : views) {
        if (v.id == 524923 && !v.unsupported && !v.unlocked) saw_mega1 = true;
        if (v.id == 524925 && v.unsupported && !v.unlocked)  saw_unsup_locked = true;
        if (v.id == 524926 && !v.unsupported && v.unlocked)  saw_unsup_unlocked = true;
        if (v.id == 524929 && !v.unsupported && !v.unlocked) saw_last = true;
    }
    CHECK(saw_mega1 && saw_last, "Both 650-condition mega-trigger and trailing small trigger compiled cleanly");
    CHECK(saw_unsup_locked, "Locked disabled achievement (trigger==NULL) sets RaAchievementView::unsupported=true");
    CHECK(saw_unsup_unlocked, "Already-unlocked disabled achievement keeps unlocked=true and unsupported=false");

    // Step frames with idle WRAM, reset_game(), then satisfy the 650-condition mega-trigger + trailing small trigger
    ra.do_frame();
    ra.poll_responses();
    ra.reset_game();
    ra.do_frame();
    ra.poll_responses();
    CHECK(awarded.empty(), "No spurious unlocks before WRAM matches mega-trigger");

    std::memset(wram.data() + 0x0200u, 3, 256);
    wram[0x0011] = 9;
    ra.do_frame();
    ra.poll_responses();
    ra.poll_responses();

    bool got_mega1 = false, got_last = false;
    for (uint32_t id : awarded) {
        if (id == 524923) got_mega1 = true;
        if (id == 524929) got_last = true;
    }
    CHECK(got_mega1 && got_last,
          "650-condition mega-trigger (#524923) and trailing trigger (#524929) both evaluate and unlock cleanly");

    views.clear();
    ra.end_game_session();
    ra.shutdown();
    std::remove(rom_path.c_str());
}

static void test_mid_load_exit_abort_no_leak() {
    std::cout << "[12/12] Testing mid-load end_game_session() abort (no background set allocation or leak)...\n";

    std::vector<uint8_t> rom(64u * 1024u, 0xEA);
    rom[0] = 0x78; rom[1] = 0x18;
    const std::string rom_path = write_temp_file("/tmp/gemos_ra_abort_test.sfc", rom);

    std::function<void(int, std::string)> deferred_sets_cb;
    RetroAchievementsClient ra;
    ra.init_host([&](const std::string& url, const std::string& post,
                     const std::string&, const std::string&,
                     std::function<void(int, std::string)> done) {
        const std::string req = url + "&" + post;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"AbortTester","Token":"TOKABT","Score":0,"SoftcoreScore":0,"Messages":0})");
        } else if (req.find("r=gameid") != std::string::npos) {
            done(200, R"({"Success":true,"GameID":230})");
        } else if (req.find("r=achievementsets") != std::string::npos) {
            // Hold r=achievementsets in flight until AFTER user exits the game!
            deferred_sets_cb = std::move(done);
        } else {
            done(200, R"({"Success":true})");
        }
    });

    ra.set_enabled(true);
    ra.begin_login_with_password("AbortTester", "pw", nullptr);
    ra.poll_responses();
    auto dummy_bus = [](uint32_t, uint8_t* out, size_t len) { std::memset(out, 0, len); return true; };
    CHECK(ra.begin_game_session(core::SystemType::SNES, "jeremy.SNES", "", "1.0.0", rom_path, false, dummy_bus),
          "Mid-load abort test session starts cleanly");
    ra.poll_responses();
    CHECK(static_cast<bool>(deferred_sets_cb), "r=achievementsets request is in flight");

    // User exits game back to launcher BEFORE r=achievementsets responds
    ra.end_game_session();

    // Now the delayed response finally arrives over Wi-Fi
    deferred_sets_cb(200, R"JSON({"Success":true,"GameId":230,"Title":"Delayed Game","ConsoleId":3,"ImageIconUrl":"https://media.retroachievements.org/Images/000230.png","RichPresencePatch":"","Sets":[{"AchievementSetId":230,"GameId":230,"Title":"","Type":"core","ImageIconUrl":"https://media.retroachievements.org/Images/000230.png","Achievements":[{"ID":9001,"MemAddr":"0xH000010=1","Title":"Should Abort","Description":"Must not stay loaded","Points":5,"Author":"Dev","Modified":1700000000,"Created":1700000000,"BadgeName":"00001","Flags":3}],"Leaderboards":[]}]})JSON");
    ra.poll_responses();
    ra.idle();

    CHECK(!ra.game_summary().identified && !ra.game_summary().active && ra.list_achievements_view().empty(),
          "Delayed r=achievementsets after end_game_session() is cleanly aborted with zero residual loaded game");

    ra.shutdown();
    std::remove(rom_path.c_str());
}

int main() {
    test_profiles_and_frame_reader();
    test_patch_compactor();
    test_rc_hash_gb_and_nes();
    test_end_to_end_softcore_unlock_and_offline_queue();
    test_megadrive_ra_map_json_file();
    test_physical_cart_maps_and_fallback_hash();
    test_large_nes_multiset_and_client_error();
    test_suppress_unknown_emulator_warning();
    test_streaming_rom_hashers();
    test_streamed_large_smw_game_set();
    test_streamed_mega_triggers_and_disabled_safety();
    test_mid_load_exit_abort_no_leak();

    std::cout << "\nSummary: " << g_pass << " passed, " << g_fail << " failed.\n";
    return (g_fail == 0) ? 0 : 1;
}
