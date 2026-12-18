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

int main() {
    test_profiles_and_frame_reader();
    test_patch_compactor();
    test_rc_hash_gb_and_nes();
    test_end_to_end_softcore_unlock_and_offline_queue();
    test_megadrive_ra_map_json_file();
    test_physical_cart_maps_and_fallback_hash();
    test_large_nes_multiset_and_client_error();
    test_suppress_unknown_emulator_warning();

    std::cout << "\nSummary: " << g_pass << " passed, " << g_fail << " failed.\n";
    return (g_fail == 0) ? 0 : 1;
}
