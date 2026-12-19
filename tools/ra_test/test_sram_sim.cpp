// Capped ESP32-S3 internal SRAM heap simulator for RetroAchievements streaming.
// Links with -DRC_TEST_MEM_CAP -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free
// so EVERY rcheevos + RetroAchievementsClient allocation during streaming comes out of a real
// multi-region first-fit + coalescing heap matching exact Game Bub Rev 4 hardware SRAM metrics:
//   Pre-guard: Region A = 108,544 B, Region B = 69,912 B (178,456 B total)
//   After 24,576 B tls_guard: free = 153,880 B, largest contiguous = 83,968 B
//   (Exact numbers from real-hardware Super Mario World Serial Monitor log!)

#include "net/ra_client.hpp"
#include "net/ra_mem.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

extern "C" {
void* __real_malloc(size_t sz);
void* __real_calloc(size_t nmemb, size_t sz);
void* __real_realloc(void* ptr, size_t sz);
void  __real_free(void* ptr);
}

namespace {

// ---------------------------------------------------------------------------
// Realistic multi-region first-fit + coalescing heap simulator (models ESP-IDF
// internal DRAM regions + 16-byte block header alignment overhead).
// ---------------------------------------------------------------------------
struct BlockHdr {
    size_t    size;    // payload size (multiple of 16)
    uint32_t  magic;
    uint32_t  used;
    BlockHdr* next;
    BlockHdr* prev;
};
static_assert(sizeof(BlockHdr) == 32, "Expected 32-byte aligned block header");

constexpr uint32_t kBlkMagic   = 0x5352414Du; // "SRAM"
constexpr size_t   kMaxRegions = 6;
constexpr size_t   kMaxPool    = 160 * 1024;

alignas(16) uint8_t g_pools[kMaxRegions][kMaxPool];

struct Region {
    uint8_t*  base = nullptr;
    size_t    cap  = 0;
    BlockHdr* head = nullptr;
};

Region g_regions[kMaxRegions];
bool   g_sim_active   = false;
bool   g_use_firstfit = false;

struct SimStats {
    size_t malloc_calls   = 0;
    size_t calloc_calls   = 0;
    size_t realloc_calls  = 0;
    size_t free_calls     = 0;
    size_t failed_allocs  = 0;
    size_t failed_realloc = 0;
    size_t live_bytes     = 0;
    size_t peak_bytes     = 0;
    size_t min_free_bytes = SIZE_MAX;
    size_t min_largest    = SIZE_MAX;
};
SimStats g_stats;

bool in_sim_pool(const void* p) {
    if (!p) return false;
    auto a = reinterpret_cast<uintptr_t>(p);
    for (const auto& r : g_regions) {
        if (!r.base || r.cap == 0) continue;
        auto b = reinterpret_cast<uintptr_t>(r.base);
        if (a >= b && a < b + r.cap) return true;
    }
    return false;
}

size_t sim_free_bytes() {
    size_t total = 0;
    for (const auto& r : g_regions) {
        for (BlockHdr* b = r.head; b; b = b->next) {
            if (!b->used) total += b->size;
        }
    }
    return total;
}

size_t sim_largest_block() {
    size_t best = 0;
    for (const auto& r : g_regions) {
        for (BlockHdr* b = r.head; b; b = b->next) {
            if (!b->used && b->size > best) best = b->size;
        }
    }
    return best;
}

void sim_record_watermarks() {
    size_t f = sim_free_bytes();
    size_t l = sim_largest_block();
    if (f < g_stats.min_free_bytes) g_stats.min_free_bytes = f;
    if (l < g_stats.min_largest)    g_stats.min_largest    = l;
    if (g_stats.live_bytes > g_stats.peak_bytes) g_stats.peak_bytes = g_stats.live_bytes;
}

void sim_init_regions(const std::vector<size_t>& sizes, bool first_fit) {
    g_sim_active   = false;
    g_use_firstfit = first_fit;
    g_stats        = SimStats{};

    for (size_t i = 0; i < kMaxRegions; ++i) {
        Region& r = g_regions[i];
        size_t usable = (i < sizes.size()) ? sizes[i] : 0;
        usable = (usable + 15u) & ~15u;
        r.base = g_pools[i];
        r.cap  = (usable > 0) ? (usable + sizeof(BlockHdr)) : 0;
        if (r.cap > kMaxPool) {
            std::fprintf(stderr, "FATAL: simulated region %zu exceeds kMaxPool\n", r.cap);
            std::abort();
        }
        if (usable > 0) {
            auto* h = reinterpret_cast<BlockHdr*>(r.base);
            h->size  = usable;
            h->magic = kBlkMagic;
            h->used  = 0;
            h->next  = nullptr;
            h->prev  = nullptr;
            r.head   = h;
        } else {
            r.head = nullptr;
        }
    }
    sim_record_watermarks();
}

void* sim_malloc(size_t sz) {
    if (sz == 0) sz = 16;
    size_t need = (sz + 15u) & ~15u;
    ++g_stats.malloc_calls;

    BlockHdr* chosen = nullptr;
    for (auto& r : g_regions) {
        for (BlockHdr* b = r.head; b; b = b->next) {
            if (!b->used && b->size >= need) {
                if (g_use_firstfit) {
                    chosen = b;
                    break;
                }
                if (!chosen || b->size < chosen->size) chosen = b;
            }
        }
        if (chosen && g_use_firstfit) break;
    }
    if (!chosen) {
        ++g_stats.failed_allocs;
        return nullptr;
    }

    // Split if enough room remains for another header + at least 32 bytes payload
    if (chosen->size >= need + sizeof(BlockHdr) + 32u) {
        auto* split = reinterpret_cast<BlockHdr*>(
            reinterpret_cast<uint8_t*>(chosen) + sizeof(BlockHdr) + need);
        split->size  = chosen->size - need - sizeof(BlockHdr);
        split->magic = kBlkMagic;
        split->used  = 0;
        split->prev  = chosen;
        split->next  = chosen->next;
        if (chosen->next) chosen->next->prev = split;
        chosen->next = split;
        chosen->size = need;
    }

    chosen->used = 1;
    g_stats.live_bytes += chosen->size;
    sim_record_watermarks();
    return reinterpret_cast<uint8_t*>(chosen) + sizeof(BlockHdr);
}

void sim_free(void* ptr) {
    if (!ptr) return;
    ++g_stats.free_calls;
    auto* b = reinterpret_cast<BlockHdr*>(reinterpret_cast<uint8_t*>(ptr) - sizeof(BlockHdr));
    if (b->magic != kBlkMagic || !b->used) {
        std::fprintf(stderr, "FATAL: sim_free corrupt/double-free at %p\n", ptr);
        std::abort();
    }
    b->used = 0;
    g_stats.live_bytes -= b->size;

    // Coalesce with next free block
    if (b->next && !b->next->used) {
        BlockHdr* nxt = b->next;
        b->size += sizeof(BlockHdr) + nxt->size;
        b->next = nxt->next;
        if (nxt->next) nxt->next->prev = b;
        nxt->magic = 0;
    }
    // Coalesce with previous free block
    if (b->prev && !b->prev->used) {
        BlockHdr* prv = b->prev;
        prv->size += sizeof(BlockHdr) + b->size;
        prv->next = b->next;
        if (b->next) b->next->prev = prv;
        b->magic = 0;
    }
}

void* sim_realloc(void* ptr, size_t sz) {
    if (!ptr) return sim_malloc(sz);
    if (sz == 0) {
        sim_free(ptr);
        return nullptr;
    }
    ++g_stats.realloc_calls;
    auto* b = reinterpret_cast<BlockHdr*>(reinterpret_cast<uint8_t*>(ptr) - sizeof(BlockHdr));
    if (b->magic != kBlkMagic || !b->used) {
        std::fprintf(stderr, "FATAL: sim_realloc corrupt block at %p\n", ptr);
        std::abort();
    }
    size_t need = (sz + 15u) & ~15u;
    if (b->size >= need) return ptr;

    // Try expanding in-place into next free neighbor
    if (b->next && !b->next->used && (b->size + sizeof(BlockHdr) + b->next->size) >= need) {
        BlockHdr* nxt = b->next;
        size_t combined = b->size + sizeof(BlockHdr) + nxt->size;
        g_stats.live_bytes -= b->size;
        b->next = nxt->next;
        if (nxt->next) nxt->next->prev = b;
        nxt->magic = 0;
        b->size = combined;
        if (b->size >= need + sizeof(BlockHdr) + 32u) {
            auto* split = reinterpret_cast<BlockHdr*>(
                reinterpret_cast<uint8_t*>(b) + sizeof(BlockHdr) + need);
            split->size  = b->size - need - sizeof(BlockHdr);
            split->magic = kBlkMagic;
            split->used  = 0;
            split->prev  = b;
            split->next  = b->next;
            if (b->next) b->next->prev = split;
            b->next = split;
            b->size = need;
        }
        g_stats.live_bytes += b->size;
        sim_record_watermarks();
        return ptr;
    }

    void* np = sim_malloc(sz);
    if (!np) {
        ++g_stats.failed_realloc;
        return nullptr;
    }
    std::memcpy(np, ptr, b->size);
    sim_free(ptr);
    return np;
}

} // namespace

extern "C" {

size_t rc_test_sram_free(void) {
    return sim_free_bytes();
}

size_t rc_test_sram_largest(void) {
    return sim_largest_block();
}

void* __wrap_malloc(size_t sz) {
    if (!g_sim_active) return __real_malloc(sz);
    return sim_malloc(sz);
}

void* __wrap_calloc(size_t nmemb, size_t sz) {
    if (!g_sim_active) return __real_calloc(nmemb, sz);
    ++g_stats.calloc_calls;
    size_t total = nmemb * sz;
    void* p = sim_malloc(total);
    if (p) std::memset(p, 0, total);
    return p;
}

void* __wrap_realloc(void* ptr, size_t sz) {
    if (ptr && in_sim_pool(ptr)) return sim_realloc(ptr, sz);
    if (!ptr && g_sim_active) {
        ++g_stats.realloc_calls;
        return sim_malloc(sz);
    }
    return __real_realloc(ptr, sz);
}

void __wrap_free(void* ptr) {
    if (!ptr) return;
    if (in_sim_pool(ptr)) {
        sim_free(ptr);
        return;
    }
    __real_free(ptr);
}

} // extern "C"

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

// Build a realistic condition chain of `n_conds` conditions referencing SNES WRAM addresses
// (`0xH000019=1_0xH00001a=2_...`) matching real Super Mario World rcheevos triggers.
std::string make_memaddr(uint32_t base_addr, int n_conds, int alt_groups = 1) {
    std::string s;
    s.reserve(static_cast<size_t>(n_conds) * 14u);
    int per_group = std::max(1, n_conds / alt_groups);
    int emitted = 0;
    for (int g = 0; g < alt_groups && emitted < n_conds; ++g) {
        if (g > 0) s.push_back('S');
        for (int c = 0; c < per_group && emitted < n_conds; ++c, ++emitted) {
            if (c > 0) s.push_back('_');
            char buf[32];
            uint32_t addr = (base_addr + static_cast<uint32_t>(emitted % 64)) & 0x1FFF;
            std::snprintf(buf, sizeof(buf), "0xH%06x=%u", addr, static_cast<unsigned>((emitted % 7) + 1));
            s += buf;
        }
    }
    return s;
}

// Build a realistic Super Mario World 96-achievement JSON payload:
//  - Ach 1: simple live trigger `0xH000019=1` (Big Mario) so we can verify real triggering!
//  - Ach 2..90: realistic 10-condition SMW achievements (89 x ~700-900 B compiled on x86-64
//               + 96-entry achievements[] array -> ~84 KiB total permanent heap before mega-triggers!)
//  - Ach 91..96 (IDs 524923..524928): 6 mega-triggers with 520..420 conditions each
//               (~6-9 KiB MemAddr JSON each, compiling to ~24,832 B..19,968 B triggers each!).
std::string build_smw_json(bool include_22kb_monster, size_t rp_pad_bytes) {
    std::string j;
    j.reserve(140 * 1024 + rp_pad_bytes);
    j += R"JSON({"Success":true,"GameId":228,"Title":"Super Mario World","ConsoleId":3,"ImageIconUrl":"https://media.retroachievements.org/Images/042001.png","RichPresencePatch":")JSON";
    for (size_t i = 0; i < rp_pad_bytes; ++i) j.push_back('A');
    j += R"JSON(","Sets":[{"AchievementSetId":228,"GameId":228,"Title":"","Type":"core","ImageIconUrl":"https://media.retroachievements.org/Images/042001.png","Achievements":[)JSON";

    // Achievement 1: simple trigger on SNES WRAM 0x0019 == 1
    j += R"JSON({"ID":1001,"MemAddr":"0xH000019=1","Title":"Super Mario","Description":"Grab a Super Mushroom and power up","Points":5,"BadgeName":"00001","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":92.1,"RarityHardcore":88.4})JSON";

    // Achievements 2..90: normal SMW achievements (10 conditions each)
    for (int i = 2; i <= 90; ++i) {
        char hdr[256];
        std::snprintf(hdr, sizeof(hdr),
            R"JSON(,{"ID":%d,"MemAddr":")JSON", 1000 + i);
        j += hdr;
        j += make_memaddr(static_cast<uint32_t>(0x100 + (i * 11) % 0x800), 10, 1);
        char tail[256];
        std::snprintf(tail, sizeof(tail),
            R"JSON(","Title":"Yoshi Island Clear #%d","Description":"Complete stage %d and defeat the boss without taking damage","Points":10,"BadgeName":"%05d","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":45.0,"RarityHardcore":35.0})JSON",
            i, i, i);
        j += tail;
    }

    if (include_22kb_monster) {
        // Hypothetical 22 KiB JSON achievement (> 16 KiB scratch cap)
        j += R"JSON(,{"ID":599999,"MemAddr":")JSON";
        j += make_memaddr(0x0200, 1850, 8);
        j += R"JSON(","Title":"Impossible 22KB Monster","Description":"Exceeds 16 KiB single-object JSON cap","Points":50,"BadgeName":"99999","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":0.1,"RarityHardcore":0.1})JSON";
    }

    // Achievements 91..96: 6 SMW mega-triggers (IDs 524923..524928), ~9-11 KiB JSON (> 8 KiB!)
    // & ~20-25 KiB compiled each (reproduces the exact testing-19 realloc(16384) failure!).
    const int mega_conds[6] = { 760, 740, 720, 700, 680, 660 };
    for (int m = 0; m < 6; ++m) {
        char hdr[128];
        std::snprintf(hdr, sizeof(hdr), R"JSON(,{"ID":%d,"MemAddr":")JSON", 524923 + m);
        j += hdr;
        j += make_memaddr(static_cast<uint32_t>(0x0500 + m * 64), mega_conds[m], 4);
        char tail[256];
        std::snprintf(tail, sizeof(tail),
            R"JSON(","Title":"SMW Mega Mastery #%d","Description":"Collect every Dragon Coin and secret exit in World %d","Points":25,"BadgeName":"5249%d","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":5.2,"RarityHardcore":3.1})JSON",
            m + 1, m + 1, 23 + m);
        j += tail;
    }

    j += R"JSON(],"Leaderboards":[]}],"Unlocks":[]})JSON";
    return j;
}

std::string build_rpg_250_json() {
    std::string j;
    j.reserve(180 * 1024);
    j += R"JSON({"Success":true,"GameId":500,"Title":"Mega RPG 250","ConsoleId":3,"ImageIconUrl":"","RichPresencePatch":"","Sets":[{"AchievementSetId":500,"GameId":500,"Title":"","Type":"core","ImageIconUrl":"","Achievements":[)JSON";
    for (int i = 1; i <= 250; ++i) {
        if (i > 1) j.push_back(',');
        char buf[320];
        if (i == 1) {
            std::snprintf(buf, sizeof(buf),
                R"JSON({"ID":1001,"MemAddr":"0xH000019=1","Title":"RPG Start","Description":"Begin quest","Points":5,"BadgeName":"00001","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":90.0,"RarityHardcore":80.0})JSON");
            j += buf;
        } else {
            std::snprintf(buf, sizeof(buf), R"JSON({"ID":%d,"MemAddr":")JSON", 2000 + i);
            j += buf;
            j += make_memaddr(static_cast<uint32_t>(0x100 + (i * 5) % 0x800), 8, 1);
            std::snprintf(buf, sizeof(buf),
                R"JSON(","Title":"Quest #%d","Description":"Defeat boss #%d in dungeon","Points":10,"BadgeName":"%05d","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":20.0,"RarityHardcore":10.0})JSON",
                i, i, i);
            j += buf;
        }
    }
    j += R"JSON(],"Leaderboards":[]}],"Unlocks":[]})JSON";
    return j;
}

struct ScenarioResult {
    bool   identified     = false;
    std::string status;
    uint32_t total_achs   = 0;
    uint32_t active_achs  = 0;
    uint32_t unsup_achs   = 0;
    bool   unlocked_ach1  = false;
    size_t post_free      = 0;
    size_t post_largest   = 0;
    size_t min_free_live  = 0;
    size_t reallocs_load  = 0;
    size_t failed_allocs  = 0;
    size_t leaked_after   = 0;
};

ScenarioResult run_scenario(const char* name,
                            const std::vector<size_t>& regions,
                            bool first_fit,
                            const std::string& json_payload,
                            bool bypass_compactor_direct_file) {
    ScenarioResult res{};
    std::cout << "\n=== " << name << " ===\n";

    // Write raw JSON if bypassing compactor directly via @@RC_FILE:
    const std::string direct_path = "/tmp/gemos_sram_sim_direct.json";
    if (bypass_compactor_direct_file) {
        std::ofstream ofs(direct_path, std::ios::binary);
        ofs.write(json_payload.data(), static_cast<std::streamsize>(json_payload.size()));
    }

    // 64 KiB synthetic SNES ROM
    const std::string fake_rom = "/tmp/gemos_sram_sim_smw.sfc";
    {
        std::vector<uint8_t> rom(64 * 1024, 0xEA);
        rom[0] = 0x78; rom[1] = 0x18;
        std::ofstream ofs(fake_rom, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(rom.data()), static_cast<std::streamsize>(rom.size()));
    }

    // Simulated 128 KiB SNES WRAM mapped at jeremy.SNES 0x4004_0000
    std::vector<uint8_t> snes_wram(128 * 1024, 0);
    auto bus_read = [&](uint32_t addr, uint8_t* dst, size_t len) -> bool {
        if (addr >= 0x40040000u && addr + len <= 0x40040000u + snes_wram.size()) {
            std::memcpy(dst, snes_wram.data() + (addr - 0x40040000u), len);
            return true;
        }
        std::memset(dst, 0, len);
        return true;
    };

    std::function<void(int, std::string)> deferred_sets_done;
    std::function<void(int, std::string)> deferred_start_done;
    bool award_1001_sent = false;

    gamebub::net::RetroAchievementsClient ra;
    ra.init_host([&](const std::string& url,
                     const std::string& post,
                     const std::string& /*ctype*/,
                     const std::string& /*ua*/,
                     std::function<void(int, std::string)> done) {
        const std::string req = url + "&" + post;
        if (req.find("r=login2") != std::string::npos) {
            done(200, R"({"Success":true,"User":"Tester","Token":"tok123","Score":100,"SoftcoreScore":250,"Messages":0})");
        } else if (req.find("r=gameid") != std::string::npos) {
            done(200, R"({"Success":true,"GameID":228})");
        } else if (req.find("r=achievementsets") != std::string::npos) {
            deferred_sets_done = std::move(done);
        } else if (req.find("r=startsession") != std::string::npos) {
            deferred_start_done = std::move(done);
        } else if (req.find("r=awardachievement") != std::string::npos) {
            if (req.find("a=1001") != std::string::npos) award_1001_sent = true;
            done(200, R"({"Success":true,"Score":100,"SoftcoreScore":255,"AchievementID":1001,"AchievementsRemaining":95})");
        } else {
            done(200, R"({"Success":true})");
        }
    });

    ra.set_enabled(true);
    ra.begin_login_with_password("Tester", "pw", nullptr);
    for (int i = 0; i < 4; ++i) ra.poll_responses();

    bool started = ra.begin_game_session(gamebub::core::SystemType::SNES, "jeremy.SNES", "", "1.0.0",
                                         fake_rom, false, bus_read);
    check(started, "begin_game_session started cleanly");
    for (int i = 0; i < 4; ++i) ra.poll_responses();
    check(static_cast<bool>(deferred_sets_done), "r=achievementsets request issued");

    // Deliver the HTTP payload (runs SD spill + compactor on the worker BEFORE streaming,
    // matching real hardware where ra_http closes mbedTLS and compacts before ui_task streams!)
    if (deferred_sets_done) {
        if (bypass_compactor_direct_file) {
            deferred_sets_done(200, std::string("@@RC_FILE:") + direct_path);
        } else {
            deferred_sets_done(200, json_payload);
        }
    }

    // NOW activate the EXACT capped ESP32-S3 SRAM heap pool for the streaming parse!
    sim_init_regions(regions, first_fit);
    g_sim_active = true;

    // Pin 24 KiB tls_guard exactly like main/net/ra_client.cpp:1332!
    void* tls_guard = std::malloc(24u * 1024u);
    check(tls_guard != nullptr, "24 KiB tls_guard allocated in simulated SRAM");

    const size_t pre_free    = sim_free_bytes();
    const size_t pre_largest = sim_largest_block();
    std::cout << "  Pre-stream SRAM (after 24KB tls_guard): free=" << pre_free
              << " B, largest=" << pre_largest << " B"
              << " (mode=" << (first_fit ? "first-fit" : "best-fit") << ")\n";

    // Stream & compile the entire achievement set strictly inside the capped SRAM pool!
    const size_t reallocs_before = g_stats.realloc_calls;
    ra.poll_responses();

    // Release tls_guard immediately after streaming (exact ra_client.cpp:1437 lifecycle)
    std::free(tls_guard);
    tls_guard = nullptr;

    res.post_free     = sim_free_bytes();
    res.post_largest  = sim_largest_block();
    res.min_free_live = g_stats.min_free_bytes;
    res.reallocs_load = g_stats.realloc_calls - reallocs_before;
    res.failed_allocs = g_stats.failed_allocs;

    // Pause simulator while delivering the small startsession HTTP body on host queue, then poll inside sim
    g_sim_active = false;
    if (deferred_start_done) {
        deferred_start_done(200, R"({"Success":true,"Unlocks":[],"HardcoreUnlocks":[],"ServerNow":1700000100})");
    }
    g_sim_active = true;
    ra.poll_responses();
    const size_t after_session_free    = sim_free_bytes();
    const size_t after_session_largest = sim_largest_block();
    g_sim_active = false;

    auto sum = ra.game_summary();
    res.identified = sum.identified;
    res.status     = sum.status_text;

    auto views = ra.list_achievements_view();
    res.total_achs = static_cast<uint32_t>(views.size());
    for (const auto& v : views) {
        if (v.unsupported) ++res.unsup_achs;
        else ++res.active_achs;
    }

    // Live trigger check: idle frames (WRAM[0x19]=0), then set WRAM[0x19]=1!
    for (int f = 0; f < 5; ++f) {
        ra.do_frame();
        ra.poll_responses();
    }
    snes_wram[0x0019] = 1;
    for (int f = 0; f < 5; ++f) {
        ra.do_frame();
        ra.poll_responses();
    }
    auto views_after = ra.list_achievements_view();
    for (const auto& v : views_after) {
        if (v.id == 1001 && v.unlocked) res.unlocked_ach1 = true;
    }
    if (award_1001_sent) res.unlocked_ach1 = true;

    // Unload session and verify zero leaked bytes in our simulated SRAM pool!
    g_sim_active = true;
    ra.end_game_session();
    ra.shutdown();
    g_sim_active = false;

    res.leaked_after = g_stats.live_bytes;

    std::cout << "  Result: identified=" << (res.identified ? "YES" : "NO")
              << " status=\"" << res.status << "\"\n"
              << "  Achievements: total=" << res.total_achs
              << " active=" << res.active_achs
              << " skipped_sram=" << res.unsup_achs
              << " live_trigger_ach1=" << (res.unlocked_ach1 ? "UNLOCKED" : "no") << "\n"
              << "  Post-stream SRAM: free=" << res.post_free
              << " B, largest=" << res.post_largest << " B"
              << " (after startsession: free=" << after_session_free
              << " B, largest=" << after_session_largest << " B)\n"
              << "  Min free during load=" << res.min_free_live
              << " B, peak_used=" << g_stats.peak_bytes
              << " B, reallocs=" << res.reallocs_load
              << ", failed_allocs=" << res.failed_allocs
              << ", leaked_after_unload=" << res.leaked_after << " B\n";

    std::remove(direct_path.c_str());
    std::remove(fake_rom.c_str());
    return res;
}

} // namespace

int main() {
    std::cout << "=== GemOS Capped ESP32-S3 Internal SRAM Simulator ===\n";

    // Exact hardware baseline: after 24,576 B tls_guard -> free = 153,880 B, largest = 83,968 B EXACT!
    // (Region 0 = 108,576 B gives 24,576 + 32 hdr + 83,968 B under first-fit; Region 1 = 69,920 B)
    const std::vector<size_t> kHwBaseline = { 108576u, 69920u };

    // 1) Exact Super Mario World real-hardware SRAM baseline (FIRST-FIT, exact 153,888 free / 83,968 largest!)
    {
        std::string smw = build_smw_json(/*include_22kb_monster=*/false, /*rp_pad_bytes=*/0);
        auto r = run_scenario("1. Exact SMW Hardware Baseline (first-fit: 153,888 B free / 83,968 B largest)",
                              kHwBaseline, /*first_fit=*/true, smw, /*bypass_compactor_direct_file=*/false);
        check(r.identified, "SMW identified cleanly (ZERO 'Out of memory loading RA set'!)");
        check(r.status.find("Out of memory") == std::string::npos, "No OOM status text");
        check(r.total_achs == 96, "All 96 SMW achievements visible in list");
        check(r.active_achs >= 88, "All normal SMW achievements active (>= 88)");
        check(r.unlocked_ach1, "Live SNES WRAM achievement #1001 triggered cleanly");
        check(r.post_free >= 44u * 1024u, "Post-load free SRAM >= 44 KiB for mbedTLS + menus");
        check(r.post_largest >= 24u * 1024u, "Post-load largest contiguous block >= 24 KiB");
        check(r.failed_allocs == 0, "Zero failed malloc/realloc calls during streaming");
        check(r.leaked_after == 0, "Zero bytes leaked after end_game_session()");
    }

    // 2) SMW + 22 KiB single-achievement monster JSON (now fits under 32 KiB scratch cap!)
    {
        std::string smw_monster = build_smw_json(/*include_22kb_monster=*/true, /*rp_pad_bytes=*/0);
        auto r = run_scenario("2. SMW + 22 KiB Monster Single-Achievement JSON (under 32 KiB cap)",
                              kHwBaseline, /*first_fit=*/true, smw_monster, /*bypass_compactor_direct_file=*/false);
        check(r.identified, "22KB monster JSON object handled cleanly without aborting game set");
        check(r.total_achs == 97, "All 97 achievements (including 22KB monster) listed cleanly");
        check(r.active_achs >= 88, "Normal achievements active alongside 22KB monster");
        check(r.unlocked_ach1, "Live trigger still works with 22KB monster present");
        check(r.post_free >= 44u * 1024u, "Post-load free SRAM >= 44 KiB");
        check(r.post_largest >= 24u * 1024u, "Post-load largest contiguous >= 24 KiB");
        check(r.leaked_after == 0, "Zero bytes leaked");
    }

    // 3) Extreme Tight & Fragmented SRAM (105 KiB free / 48 KiB largest after 24 KiB tls_guard)
    {
        std::string smw = build_smw_json(/*include_22kb_monster=*/false, /*rp_pad_bytes=*/0);
        const std::vector<size_t> kTight = { (24u + 48u) * 1024u + 32u, 20u * 1024u, 20u * 1024u, 17u * 1024u };
        auto r = run_scenario("3. Extreme Tight Fragmented SRAM (105 KiB free / 48 KiB largest, 4 regions)",
                              kTight, /*first_fit=*/true, smw, /*bypass_compactor_direct_file=*/false);
        check(r.identified, "Tight 105 KiB SRAM STILL loads SMW with zero OOM abort");
        check(r.total_achs == 96, "All 96 achievements listed even under 105 KiB SRAM");
        check(r.active_achs >= 40, "Significant subset of achievements active under tight SRAM");
        check(r.unlocked_ach1, "First achievement still triggers live under tight SRAM");
        check(r.post_free >= 44u * 1024u, "Tight SRAM still preserves >= 44 KiB free post-load");
        check(r.post_largest >= 24u * 1024u, "Tight SRAM still preserves >= 24 KiB largest post-load");
        check(r.leaked_after == 0, "Zero bytes leaked under tight SRAM");
    }

    // 4) Uncompacted 150 KiB RichPresencePatch fed straight to @@RC_FILE:
    {
        std::string smw_rp = build_smw_json(/*include_22kb_monster=*/false, /*rp_pad_bytes=*/150u * 1024u);
        auto r = run_scenario("4. Uncompacted 150 KiB RichPresencePatch direct @@RC_FILE:",
                              kHwBaseline, /*first_fit=*/true, smw_rp, /*bypass_compactor_direct_file=*/true);
        check(r.identified, "150 KiB RichPresencePatch skipped in O(1) RAM without OOM");
        check(r.total_achs == 96, "All 96 achievements parsed after skipping 150KB RP");
        check(r.active_achs >= 88, "Normal achievements active after skipping 150KB RP");
        check(r.post_free >= 44u * 1024u, "Post-load free SRAM >= 44 KiB");
        check(r.post_largest >= 24u * 1024u, "Post-load largest contiguous >= 24 KiB");
        check(r.leaked_after == 0, "Zero bytes leaked");
    }

    // 5) Full pipeline: escaped MemAddr (both \uXXXX fallback and normal in-place)
    {
        std::string esc_json = R"JSON({"Success":true,"GameId":228,"Title":"Escape Test","ConsoleId":3,"ImageIconUrl":"","RichPresencePatch":"","Sets":[{"AchievementSetId":228,"GameId":228,"Title":"","Type":"core","ImageIconUrl":"","Achievements":[{"ID":1001,"MemAddr":"\u0030xH000019=1","Title":"Unicode Escape MemAddr","Description":"Tests \\uXXXX fallback","Points":5,"BadgeName":"00001","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":50.0,"RarityHardcore":50.0},{"ID":1002,"MemAddr":"0xH000019=1_0xH00001a=0","Title":"Inplace MemAddr","Description":"Normal in-place parse","Points":10,"BadgeName":"00002","Flags":3,"Created":1700000000,"Modified":1700000000,"Rarity":50.0,"RarityHardcore":50.0}],"Leaderboards":[]}],"Unlocks":[]})JSON";
        auto r = run_scenario("5. In-Place & \\uXXXX MemAddr Escape Fidelity",
                              kHwBaseline, /*first_fit=*/true, esc_json, /*bypass_compactor_direct_file=*/true);
        check(r.identified, "Escape test set identified cleanly");
        check(r.total_achs == 2 && r.active_achs == 2, "Both unicode-escape and in-place achievements active");
        check(r.unlocked_ach1, "Unicode-escaped MemAddr (\\u0030xH000019=1) evaluated and unlocked cleanly");
        check(r.leaked_after == 0, "Zero bytes leaked");
    }

    // 6) Worst-Case 6-Region Fragmented Heap (first-fit: 83,968 B largest + 5 tiny 12-16 KiB islands!)
    {
        std::string smw = build_smw_json(/*include_22kb_monster=*/false, /*rp_pad_bytes=*/0);
        const std::vector<size_t> kFrag6 = { 108576u, 16u * 1024u, 15u * 1024u, 14u * 1024u, 13u * 1024u, 12u * 1024u };
        auto r = run_scenario("6. Worst-Case 6-Region Fragmented Heap (first-fit, 83,968 B largest + 5 small islands)",
                              kFrag6, /*first_fit=*/true, smw, /*bypass_compactor_direct_file=*/false);
        check(r.identified, "6-region fragmented heap loads SMW with ZERO OOM abort");
        check(r.total_achs == 96, "All 96 SMW achievements listed under 6-region fragmentation");
        check(r.active_achs >= 88, "All normal SMW achievements active under 6-region fragmentation");
        check(r.unlocked_ach1, "Live trigger works under 6-region fragmentation");
        check(r.post_free >= 44u * 1024u, "Post-load free SRAM >= 44 KiB");
        check(r.post_largest >= 24u * 1024u, "Post-load largest contiguous >= 24 KiB");
        check(r.leaked_after == 0, "Zero bytes leaked");
    }

    // 7) 250-Achievement Mega-RPG Set under exact hardware SRAM baseline
    {
        std::string rpg = build_rpg_250_json();
        auto r = run_scenario("7. 250-Achievement Mega-RPG Set (first-fit: 153,888 B free / 83,968 B largest)",
                              kHwBaseline, /*first_fit=*/true, rpg, /*bypass_compactor_direct_file=*/false);
        check(r.identified, "250-achievement RPG set loads cleanly with ZERO OOM abort");
        check(r.total_achs == 250, "All 250 RPG achievements visible in list");
        check(r.active_achs == 250, "ALL 250/250 RPG achievements active with compact conditions!");
        check(r.unlocked_ach1, "RPG achievement #1001 triggers live");
        check(r.post_free >= 44u * 1024u, "Post-load free SRAM >= 44 KiB after 250 achievements");
        check(r.post_largest >= 24u * 1024u, "Post-load largest contiguous >= 24 KiB");
        check(r.leaked_after == 0, "Zero bytes leaked after 250-achievement RPG");
    }

    // 8) Option 5 Pre-Launch SMW Load (230 KiB SRAM before FPGA launch!) + Deferred Bus Attach
    //    + 96/96 Active + SD-Paged Metadata Hydration + Hydrated Unlock Toast + Offline Sync!
    {
        std::cout << "\n=== 8. Pre-Launch 96/96 SMW + SD-Paged Metadata + Deferred Bus Attach + Offline Sync ===\n";
        std::string smw = build_smw_json(/*include_22kb_monster=*/false, /*rp_pad_bytes=*/0);
        const std::string fake_rom = "/tmp/gemos_sram_sim_prelaunch.sfc";
        {
            std::vector<uint8_t> rom(64 * 1024, 0xEA);
            rom[0] = 0x78; rom[1] = 0x18;
            std::ofstream ofs(fake_rom, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(rom.data()), static_cast<std::streamsize>(rom.size()));
        }
        std::vector<uint8_t> snes_wram(128 * 1024, 0);
        auto bus_read = [&](uint32_t addr, uint8_t* dst, size_t len) -> bool {
            if (addr >= 0x40040000u && addr + len <= 0x40040000u + snes_wram.size()) {
                std::memcpy(dst, snes_wram.data() + (addr - 0x40040000u), len);
                return true;
            }
            std::memset(dst, 0, len);
            return true;
        };

        bool fail_first_award = true;
        int  award_attempts   = 0;
        int  award_succeeded  = 0;
        std::function<void(int, std::string)> deferred_sets_done;
        std::function<void(int, std::string)> deferred_start_done;

        gamebub::net::RetroAchievementsClient ra;
        ra.init_host([&](const std::string& url,
                         const std::string& post,
                         const std::string& /*ctype*/,
                         const std::string& /*ua*/,
                         std::function<void(int, std::string)> done) {
            const std::string req = url + "&" + post;
            if (req.find("r=login2") != std::string::npos) {
                done(200, R"({"Success":true,"User":"Tester","Token":"tok123","Score":100,"SoftcoreScore":250,"Messages":0})");
            } else if (req.find("r=gameid") != std::string::npos) {
                done(200, R"({"Success":true,"GameID":228})");
            } else if (req.find("r=achievementsets") != std::string::npos) {
                deferred_sets_done = std::move(done);
            } else if (req.find("r=startsession") != std::string::npos) {
                deferred_start_done = std::move(done);
            } else if (req.find("r=awardachievement") != std::string::npos) {
                ++award_attempts;
                if (fail_first_award) {
                    fail_first_award = false;
                    done(0, "Simulated offline");
                } else {
                    ++award_succeeded;
                    done(200, R"({"Success":true,"Score":100,"SoftcoreScore":255,"AchievementID":1001,"AchievementsRemaining":95})");
                }
            } else {
                done(200, R"({"Success":true})");
            }
        });

        ra.set_enabled(true);
        ra.begin_login_with_password("Tester", "pw", nullptr);
        for (int i = 0; i < 4; ++i) ra.poll_responses();

        // Pre-launch begin_game_session with bus_read == nullptr!
        bool started = ra.begin_game_session(gamebub::core::SystemType::SNES, "jeremy.SNES", "", "1.0.0",
                                             fake_rom, false, /*bus_read=*/nullptr);
        check(started, "Pre-launch begin_game_session(bus_read=nullptr) succeeded");
        for (int i = 0; i < 4; ++i) ra.poll_responses();
        if (deferred_sets_done) deferred_sets_done(200, smw);

        // Pre-launch SRAM budget: 256 KiB across 2 regions (232 KiB after 24 KiB tls_guard)
        // Even on 64-bit host (32 B/cond vs 20 B/cond on 32-bit ESP32-S3!), ALL 96/96 SMW fit!
        sim_init_regions({ 156u * 1024u, 100u * 1024u }, /*first_fit=*/true);
        g_sim_active = true;
        void* tls_guard = std::malloc(24u * 1024u);
        ra.poll_responses();
        std::free(tls_guard);
        g_sim_active = false;

        if (deferred_start_done) {
            deferred_start_done(200, R"({"Success":true,"Unlocks":[],"HardcoreUnlocks":[],"ServerNow":1700000100})");
        }
        g_sim_active = true;
        ra.poll_responses();
        const size_t post_free = sim_free_bytes();
        g_sim_active = false;

        check(ra.game_summary().identified, "Pre-launch SMW identified with bus_read=nullptr");
        check(ra.achievement_count() == 96, "achievement_count() == 96");

        // Verify ALL 96/96 achievements are ACTIVE (zero skipped!) & SD metadata hydrates titles/descriptions!
        auto page0 = ra.read_achievements_window(0, 7);
        auto page_last = ra.read_achievements_window(90, 7);
        check(page0.size() == 7, "SD-paged window(0, 7) returned 7 items");
        check(page_last.size() == 6, "SD-paged window(90, 7) returned 6 items");
        check(!page0.empty() && page0[0].title == "Super Mario" &&
                  page0[0].description == "Grab a Super Mushroom and power up",
              "Window[0] title & description hydrated accurately from SD metadata");
        check(!page_last.empty() && page_last.back().title == "SMW Mega Mastery #6",
              "Window[95] mega-trigger title hydrated accurately from SD metadata");

        uint32_t unsup_cnt = 0;
        for (size_t off = 0; off < 96; off += 7) {
            auto w = ra.read_achievements_window(off, 7);
            for (const auto& e : w) {
                if (e.unsupported) ++unsup_cnt;
            }
        }
        check(unsup_cnt == 0, "ALL 96/96 SMW achievements ACTIVE (0 skipped!) in pre-launch SRAM budget");
        std::cout << "  Pre-launch SMW: 96/96 active (0 skipped), post_free=" << post_free << " B\n";

        // Release idle worker -> needs_live_network() drops to false immediately so Wi-Fi parks!
        ra.release_idle_worker();
        check(!ra.needs_live_network(), "needs_live_network() == false after pre-launch release_idle_worker()");

        // Pop pre-launch game-identified toast
        gamebub::net::RaToast info_toast{};
        check(ra.pop_toast(info_toast) && info_toast.title == "Super Mario World",
              "Pre-launch game summary toast queued cleanly for frame 1");

        // Attach live FPGA bus reader after FPGA boots!
        check(ra.attach_bus_reader(bus_read), "attach_bus_reader() succeeded after pre-launch");

        // Tick idle frames, then trigger achievement #1001!
        for (int f = 0; f < 3; ++f) ra.do_frame();
        snes_wram[0x0019] = 1;
        for (int f = 0; f < 3; ++f) ra.do_frame();

        // Check hydrated unlock toast!
        gamebub::net::RaToast unlock_toast{};
        bool got_unlock_toast = false;
        while (ra.pop_toast(unlock_toast)) {
            if (unlock_toast.kind == gamebub::net::RaToastKind::Unlock) {
                got_unlock_toast = true;
                break;
            }
        }
        check(got_unlock_toast && unlock_toast.title == "Super Mario" &&
                  unlock_toast.subtitle == "Grab a Super Mushroom and power up",
              "Unlock toast hydrated exact title & description from SD metadata!");

        // First award simulated offline -> persisted to offline queue -> has_unsynced_unlocks() == true!
        check(ra.has_unsynced_unlocks(), "Offline unlock flagged has_unsynced_unlocks() == true");

        // Sync on Exit/Power-Off with unload_game_first=true!
        bool status_shown = false;
        bool synced = ra.sync_pending_unlocks(5000, /*unload_game_first=*/true,
            [&](const char* /*t*/, const char* /*s*/) { status_shown = true; });
        check(status_shown, "sync_pending_unlocks displayed status banner when unsynced unlocks existed");
        check(synced && !ra.has_unsynced_unlocks() && award_succeeded == 1,
              "sync_pending_unlocks replayed offline unlock & cleared queue!");
        check(!ra.is_session_active(), "unload_game_first=true unloaded game session cleanly");

        g_sim_active = true;
        ra.shutdown();
        g_sim_active = false;
        check(g_stats.live_bytes == 0, "Zero bytes leaked after Scenario 8 shutdown");
        std::remove(fake_rom.c_str());
    }

    std::cout << "\n=============================================\n";
    std::cout << "SRAM Simulator: " << g_pass << " passed, " << g_fail << " failed.\n";
    return (g_fail == 0) ? 0 : 1;
}
