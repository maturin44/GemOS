// Differential fidelity test suite comparing stock rcheevos vs RC_COMPACT_CONDITIONS.
// Compiled twice (once without -DRC_TEST_MEM_CAP, once with -DRC_TEST_MEM_CAP) and diffed
// line-by-line to prove 100.0% bit-for-bit identical trigger/value/runtime evaluation!

#include "rc_runtime.h"
#include "rc_runtime_types.h"
#include "rcheevos/rc_internal.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef RC_TEST_MEM_CAP
extern "C" {
size_t rc_test_sram_free(void)    { return 1024u * 1024u; }
size_t rc_test_sram_largest(void) { return 512u * 1024u; }
}
#endif

namespace {

constexpr size_t kRamSize = 0x4000;
uint8_t g_ram[kRamSize];

uint32_t peek_ram(uint32_t address, uint32_t num_bytes, void* /*ud*/) {
    if (address >= kRamSize) return 0;
    uint32_t val = 0;
    for (uint32_t i = 0; i < num_bytes && (address + i) < kRamSize; ++i) {
        val |= static_cast<uint32_t>(g_ram[address + i]) << (i * 8u);
    }
    return val;
}

void wr8(uint32_t a, uint8_t v) { if (a < kRamSize) g_ram[a] = v; }
void wr16(uint32_t a, uint16_t v) { wr8(a, v & 0xFF); wr8(a + 1, (v >> 8) & 0xFF); }
void wr32(uint32_t a, uint32_t v) {
    wr8(a, v & 0xFF); wr8(a + 1, (v >> 8) & 0xFF);
    wr8(a + 2, (v >> 16) & 0xFF); wr8(a + 3, (v >> 24) & 0xFF);
}
void wr16be(uint32_t a, uint16_t v) { wr8(a, (v >> 8) & 0xFF); wr8(a + 1, v & 0xFF); }
void wr32be(uint32_t a, uint32_t v) {
    wr8(a, (v >> 24) & 0xFF); wr8(a + 1, (v >> 16) & 0xFF);
    wr8(a + 2, (v >> 8) & 0xFF); wr8(a + 3, v & 0xFF);
}
void wrf32(uint32_t a, float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    wr32(a, u);
}
void wrf32be(uint32_t a, float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    wr32be(a, u);
}

int g_checks = 0;
int g_fails  = 0;

void assert_eq(bool ok, const char* msg) {
    ++g_checks;
    if (!ok) {
        ++g_fails;
        std::fprintf(stderr, "ASSERT FAIL: %s\n", msg);
    }
}

struct TriggerRunner {
    std::vector<uint8_t> buf;
    rc_trigger_t* trig = nullptr;

    bool init(const char* memaddr) {
        int sz = rc_trigger_size(memaddr);
        if (sz <= 0) return false;
        buf.assign(static_cast<size_t>(sz), 0);
        trig = rc_parse_trigger(buf.data(), memaddr, nullptr, 0);
        return trig != nullptr;
    }

    int step() {
        return rc_evaluate_trigger(trig, peek_ram, nullptr, nullptr);
    }

    void reset() {
        rc_reset_trigger(trig);
    }
};

struct ValueRunner {
    std::vector<uint8_t> buf;
    rc_value_t* val = nullptr;

    bool init(const char* memaddr) {
        int sz = rc_value_size(memaddr);
        if (sz <= 0) return false;
        buf.assign(static_cast<size_t>(sz), 0);
        val = rc_parse_value(buf.data(), memaddr, nullptr, 0);
        return val != nullptr;
    }

    int32_t step() {
        return rc_evaluate_value(val, peek_ram, nullptr, nullptr);
    }
};

void emit_trig(const char* tag, int frame, const TriggerRunner& r, int st) {
    std::printf("TRG %s f=%d st=%d mv=%u mt=%u pct=%u hits=%u\n",
                tag, frame, st,
                static_cast<unsigned>(r.trig->measured_value),
                static_cast<unsigned>(r.trig->measured_target),
                static_cast<unsigned>(r.trig->measured_as_percent),
                static_cast<unsigned>(r.trig->has_hits));
}

void emit_val(const char* tag, int frame, int32_t v) {
    std::printf("VAL %s f=%d v=%d\n", tag, frame, static_cast<int>(v));
}

void run_trigger_trace(const char* tag, const char* memaddr, int frames,
                       void (*mutate_frame)(int f)) {
    std::memset(g_ram, 0, sizeof(g_ram));
    TriggerRunner r;
    assert_eq(r.init(memaddr), tag);
    if (!r.trig) return;
    for (int f = 0; f < frames; ++f) {
        if (mutate_frame) mutate_frame(f);
        int st = r.step();
        emit_trig(tag, f, r, st);
    }
}

void run_value_trace(const char* tag, const char* memaddr, int frames,
                     void (*mutate_frame)(int f)) {
    std::memset(g_ram, 0, sizeof(g_ram));
    ValueRunner r;
    assert_eq(r.init(memaddr), tag);
    if (!r.val) return;
    for (int f = 0; f < frames; ++f) {
        if (mutate_frame) mutate_frame(f);
        int32_t v = r.step();
        emit_val(tag, f, v);
    }
}

} // namespace

int main() {
    // 1. Basic 8-bit trigger: WAITING -> ACTIVE -> TRIGGERED
    run_trigger_trace("basic_eq", "0xH0010=5", 5, [](int f) {
        wr8(0x10, (f == 0) ? 5 : (f == 3 ? 5 : 0));
    });

    // 2. All 6 comparison operators + 16/24/32-bit
    run_trigger_trace("all_ops_sizes",
        "0xH0010=5_0x 0012!=100_0xW0014<50000_0xX0018<=100000_0xH001c>2_0xH001d>=7", 6,
        [](int f) {
            wr8(0x10, f >= 2 ? 5 : 4);
            wr16(0x12, f == 3 ? 100 : 99);
            wr32(0x14, f >= 4 ? 40000 : 60000);
            wr32(0x18, 100000);
            wr8(0x1c, 3);
            wr8(0x1d, 7);
        });

    // 3. Bit & nibble sizes (LOW, HIGH, BIT0..BIT7, BITCOUNT)
    run_trigger_trace("bits_nibbles",
        "0xL0010=10_0xU0010=5_0xM0011=1_0xN0011=0_0xO0011=1_0xT0011=1_0xK0012=4", 5,
        [](int f) {
            wr8(0x10, f >= 2 ? 0x5A : 0x00);
            wr8(0x11, f >= 3 ? 0x85 : 0x00);
            wr8(0x12, f >= 3 ? 0xAA : 0x01); // 0xAA has 4 bits set
        });

    // 4. Big-endian 16BE, 24BE, 32BE
    run_trigger_trace("big_endian",
        "0xI0010=0x1234_0xJ0012=0x010203_0xG0016=0xDEADBEEF", 4,
        [](int f) {
            if (f >= 2) {
                wr16be(0x10, 0x1234);
                wr8(0x12, 0x01); wr8(0x13, 0x02); wr8(0x14, 0x03);
                wr32be(0x16, 0xDEADBEEFu);
            }
        });

    // 5. Floats (FLOAT, FLOAT_BE, float const, float AddSource)
    run_trigger_trace("floats",
        "fF0020>=f2.5_fB0024<f10.0_A:fF0028*f1.5_fF002c=f12.5", 5,
        [](int f) {
            wrf32(0x20, f >= 2 ? 2.5f : 1.0f);
            wrf32be(0x24, 9.75f);
            wrf32(0x28, 5.0f); // 5.0 * 1.5 = 7.5
            wrf32(0x2c, f >= 3 ? 5.0f : 1.0f); // 7.5 + 5.0 = 12.5
        });

    // 6. DELTA self-compare & rising edge (optimized comparators!)
    run_trigger_trace("delta_edges",
        "d0xH0010=0_0xH0010=1_0xH0011>d0xH0011_d0xH0012<0xH0012_0xH0013=d0xH0013", 6,
        [](int f) {
            wr8(0x10, f >= 3 ? 1 : 0);
            wr8(0x11, static_cast<uint8_t>(f >= 3 ? 10 : 5));
            wr8(0x12, static_cast<uint8_t>(f >= 3 ? 20 : 10));
            wr8(0x13, 42);
        });

    // 7. Transformed DELTA & memref-to-memref
    run_trigger_trace("delta_transformed",
        "d0xM0010=0_0xM0010=1_0xN0010!=d0xN0010_0xL0011=0xU0011", 6,
        [](int f) {
            wr8(0x10, (f == 3) ? 0x03 : ((f > 3) ? 0x03 : 0x00));
            wr8(0x11, f >= 3 ? 0x77 : 0x12);
        });

    // 8. PRIOR staying true across duplicate frames
    run_trigger_trace("prior", "p0xH0010=3_0xH0010=5", 7, [](int f) {
        if (f == 1) wr8(0x10, 3);
        else if (f >= 2) wr8(0x10, 5);
    });

    // 9. BCD and INVERTED
    run_trigger_trace("bcd_inverted", "b0xH0010=42_~0xH0011=250", 4, [](int f) {
        wr8(0x10, f >= 2 ? 0x42 : 0x00);
        wr8(0x11, f >= 2 ? 5 : 0); // ~5 (8-bit) == 250
    });

    // 10. Multi-hit targets (1) and (5) + ResetIf
    run_trigger_trace("hits_and_reset",
        "0xH0010=1(1)_0xH0011=1(5)_R:0xH0012=1", 12,
        [](int f) {
            wr8(0x10, f == 2 ? 1 : 0);
            wr8(0x11, (f >= 2 && f <= 10) ? 1 : 0);
            wr8(0x12, f == 4 ? 1 : 0); // resets on f=4!
        });

    // 11. >16-bit hit target (70,000 hits -> exercises trailing rc_cond_ext_hits_t!)
    {
        std::memset(g_ram, 0, sizeof(g_ram));
        TriggerRunner r;
        assert_eq(r.init("0xH0010=1(70000)"), "ext_hits_70k_init");
        // Frame 0: false -> ACTIVE
        wr8(0x10, 0);
        int st0 = r.step();
        emit_trig("ext_hits_70k", 0, r, st0);
        // Run 69,999 true frames -> MUST NOT trigger yet (especially not at 65,535 or 4,464!)
        wr8(0x10, 1);
        int st_65535 = 0, st_65536 = 0, st_69999 = 0;
        for (int f = 1; f <= 69999; ++f) {
            int st = r.step();
            if (f == 65535) st_65535 = st;
            if (f == 65536) st_65536 = st;
            if (f == 69999) st_69999 = st;
        }
        std::printf("TRG ext_hits_70k milestones 65535=%d 65536=%d 69999=%d\n",
                    st_65535, st_65536, st_69999);
        assert_eq(st_65535 == RC_TRIGGER_STATE_ACTIVE, "ext_hits_70k not triggered at 65535");
        assert_eq(st_65536 == RC_TRIGGER_STATE_ACTIVE, "ext_hits_70k not triggered at 65536");
        assert_eq(st_69999 == RC_TRIGGER_STATE_ACTIVE, "ext_hits_70k not triggered at 69999");
        // Frame 70,000 -> MUST trigger NOW!
        int st_70000 = r.step();
        emit_trig("ext_hits_70k", 70000, r, st_70000);
        assert_eq(st_70000 == RC_TRIGGER_STATE_TRIGGERED, "ext_hits_70k triggers on EXACT frame 70000");
        // Test rc_reset_trigger clears ext_hits back to 0!
        r.reset();
        wr8(0x10, 0);
        int st_rst0 = r.step();
        wr8(0x10, 1);
        int st_rst1 = r.step();
        std::printf("TRG ext_hits_70k after_reset st0=%d st1=%d\n", st_rst0, st_rst1);
        assert_eq(st_rst1 == RC_TRIGGER_STATE_ACTIVE, "ext_hits_70k reset clears ext_hits");
    }

    // 12. PauseIf (normal and latched with hit target) + Alt group PauseIf
    run_trigger_trace("pause_if",
        "P:0xH0010=1_0xH0011=1(3)", 8,
        [](int f) {
            wr8(0x10, (f == 2 || f == 3) ? 1 : 0);
            wr8(0x11, f >= 1 ? 1 : 0);
        });

    run_trigger_trace("pause_lock_alt",
        "0xH0010=1SP:0xH0011=1(1)_0xH0012=1S0xH0013=1", 6,
        [](int f) {
            wr8(0x10, f >= 1 ? 1 : 0);
            wr8(0x11, f == 1 ? 1 : 0); // permanently pauses alt1
            wr8(0x12, f >= 2 ? 1 : 0); // alt1 stays paused!
            wr8(0x13, f >= 4 ? 1 : 0); // alt2 triggers on f=4
        });

    // 13. AndNext, OrNext, ResetNextIf chains
    run_trigger_trace("and_or_resetnext",
        "N:0xH0010=1_O:0xH0011=1_0xH0012=1(3)_Z:0xH0013=1_0xH0014=1(2)", 10,
        [](int f) {
            wr8(0x10, f >= 2 ? 1 : 0);
            wr8(0x11, (f % 2 == 0) ? 1 : 0);
            wr8(0x12, (f >= 2) ? 1 : 0);
            wr8(0x13, f == 4 ? 1 : 0); // ResetNextIf resets 0x14 hits on f=4
            wr8(0x14, f >= 3 ? 1 : 0);
        });

    // 14. AddHits + SubHits (including negative clamp & >65,535 frames!)
    run_trigger_trace("add_sub_hits",
        "C:0xH0010=1_D:0xH0011=1_0xH0012=1(4)", 10,
        [](int f) {
            wr8(0x10, (f >= 1 && f <= 6) ? 1 : 0);
            wr8(0x11, (f >= 1 && f <= 3) ? 1 : 0); // sub 3 hits
            wr8(0x12, f == 6 ? 1 : 0);
        });

    {
        // AddHits > 65,535 frames with required_hits=0 on AddHits + 70,000 target!
        std::memset(g_ram, 0, sizeof(g_ram));
        TriggerRunner r;
        assert_eq(r.init("C:0xH0010=1_0xH0011=1(70000)"), "addhits_70k_init");
        wr8(0x10, 0); wr8(0x11, 0);
        r.step();
        wr8(0x10, 1);
        for (int f = 1; f <= 69999; ++f) {
            int st = r.step();
            if (f == 65536 || f == 69999) {
                assert_eq(st == RC_TRIGGER_STATE_ACTIVE, "addhits_70k still active before 70000");
            }
        }
        int st_end = r.step();
        emit_trig("addhits_70k", 70000, r, st_end);
        assert_eq(st_end == RC_TRIGGER_STATE_TRIGGERED, "addhits_70k triggers at exact 70000");
    }

    // 15. Multi-level AddAddress pointer chains + modifier (*4)
    run_trigger_trace("add_address_3lvl",
        "I:0xX0020_I:0xX0004_I:0xX0008_0xH0002=77_I:0xH0030*4_0xH0100=42", 5,
        [](int f) {
            wr32(0x0020, 0x0200);          // ptr1 -> 0x200
            wr32(0x0200 + 0x04, 0x0400);   // ptr2 -> 0x400
            wr32(0x0400 + 0x08, 0x0600);   // ptr3 -> 0x600
            wr8(0x0600 + 0x02, f >= 2 ? 77 : 0);
            wr8(0x0030, 5);                // 5 * 4 = 20 = 0x14
            wr8(0x0100 + 0x14, f >= 3 ? 42 : 0);
        });

    // 16. AddSource & SubSource multi-term arithmetic + bitwise + mod
    run_trigger_trace("add_sub_source",
        "A:0xH0010_A:0xH0011_0xH0012=15_B:0xH0013_0xH0014=5_B:0xH0015_B:0xH0016_0xH0017=2_A:0xH0018*2_B:0xH0019/2_0xH001a=10_A:0xH001b&15_0xH001c^3=12", 5,
        [](int f) {
            wr8(0x10, 4); wr8(0x11, 5); wr8(0x12, f >= 2 ? 6 : 1); // 4+5+6=15
            wr8(0x13, 3); wr8(0x14, f >= 2 ? 8 : 3);               // 8-3=5
            wr8(0x15, 2); wr8(0x16, 3); wr8(0x17, f >= 3 ? 7 : 0); // 7-2-3=2
            wr8(0x18, 4); wr8(0x19, 6); wr8(0x1a, f >= 3 ? 5 : 0); // 4*2 - 6/2 + 5 = 10
            wr8(0x1b, 0xFA); // 0xFA & 15 = 10
            wr8(0x1c, f >= 3 ? 1 : 0); // (1 ^ 3) = 2; 10 + 2 = 12
        });

    // 17. Remember & Recall (including ALL PauseIf-Remember orderings!)
    run_trigger_trace("remember_basic",
        "K:0xH0010_0xH0011={recall}_A:0xH0012_K:0xH0013_0xH0014={recall}", 5,
        [](int f) {
            wr8(0x10, 9); wr8(0x11, f >= 2 ? 9 : 0);
            wr8(0x12, 3); wr8(0x13, 4); wr8(0x14, f >= 3 ? 7 : 0);
        });

    // PauseIf Remember #1: pause Remember feeds non-pause Recall after it
    run_trigger_trace("pause_remember_1",
        "K:0xH0010_P:0xH0011=1_{recall}=5", 5,
        [](int f) {
            wr8(0x10, f >= 2 ? 5 : 1);
            wr8(0x11, f == 1 ? 1 : 0);
        });

    // PauseIf Remember #2: non-pause Recall BEFORE pause Remember in source order!
    run_trigger_trace("pause_remember_2",
        "{recall}=5_K:0xH0010_P:0xH0011=1", 5,
        [](int f) {
            wr8(0x10, f >= 2 ? 5 : 1);
            wr8(0x11, f == 1 ? 1 : 0);
        });

    // PauseIf Remember #3: non-pause Remember must be DISCARDED by PauseIf before any pause Remember!
    run_trigger_trace("pause_remember_3",
        "K:0xH0010_0xH0012={recall}_P:{recall}=9", 5,
        [](int f) {
            wr8(0x10, 9); // non-pause remember = 9, MUST NOT pause P:{recall}=9 (recall is 0!)
            wr8(0x12, f >= 2 ? 9 : 0);
        });

    // PauseIf Remember #4: Recall inside indirect AddSource before pause Remember!
    run_trigger_trace("pause_remember_4",
        "A:{recall}_0xH0012=10_K:0xH0010_P:0xH0011=1", 5,
        [](int f) {
            wr8(0x10, 4);
            wr8(0x12, f >= 2 ? 6 : 1); // 4 + 6 == 10
            wr8(0x11, 0);
        });

    // PauseIf Remember #5: BOTH non-pause Remember and pause Remember!
    run_trigger_trace("pause_remember_5",
        "{recall}=4_K:0xH0013_0xH0014={recall}_K:0xH0010_P:0xH0011=1", 5,
        [](int f) {
            wr8(0x10, 4); // pause remember -> feeds first {recall}=4
            wr8(0x13, 8); // non-pause remember -> feeds 0x14={recall}
            wr8(0x14, f >= 2 ? 8 : 0);
            wr8(0x11, 0);
        });

    // 18. Measured (value, percent, hitcount, MeasuredIf, ResetIf clearing measured)
    run_trigger_trace("measured_value",
        "Q:0xH0015=1_M:0xH0010=10", 6,
        [](int f) {
            wr8(0x15, f >= 2 ? 1 : 0);
            wr8(0x10, static_cast<uint8_t>(f * 2));
        });

    run_trigger_trace("measured_percent",
        "G:0xH0010=20", 6,
        [](int f) { wr8(0x10, static_cast<uint8_t>(f * 4)); });

    run_trigger_trace("measured_hits_reset",
        "M:0xH0010=1(4)_R:0xH0011=1", 9,
        [](int f) {
            wr8(0x10, f >= 1 ? 1 : 0);
            wr8(0x11, f == 3 ? 1 : 0);
        });

    // 19. Trigger challenge indicator (PRIMED vs ACTIVE vs TRIGGERED)
    run_trigger_trace("trigger_primed",
        "0xH0010=1_T:0xH0011=1", 6,
        [](int f) {
            wr8(0x10, f >= 2 ? 1 : 0);
            wr8(0x11, f >= 4 ? 1 : 0);
        });

    // 20. Measured in paused alt group (exercises rc_condset_is_measured_from_hitcount!)
    run_trigger_trace("measured_paused_alt",
        "0xH0010=1SP:0xH0011=1_M:0xH0012=1(5)S0xH0013=1", 8,
        [](int f) {
            wr8(0x10, f >= 1 ? 1 : 0);
            wr8(0x12, f >= 1 ? 1 : 0);
            wr8(0x11, (f >= 3 && f <= 5) ? 1 : 0); // pause alt1 while hits=2
            wr8(0x13, f >= 7 ? 1 : 0);
        });

    // 21. Values (legacy, negative mult, max-of '$', modern cond-value tally 0xFFFFFFFF, float)
    run_value_trace("val_legacy", "0xH0010*10_0xH0011", 4, [](int f) {
        wr8(0x10, static_cast<uint8_t>(f));
        wr8(0x11, static_cast<uint8_t>(f * 3));
    });
    run_value_trace("val_legacy_neg", "0xH0010*-2_0xH0011", 4, [](int f) {
        wr8(0x10, static_cast<uint8_t>(f));
        wr8(0x11, 20);
    });
    run_value_trace("val_legacy_max", "0xH0010$0xH0011", 4, [](int f) {
        wr8(0x10, static_cast<uint8_t>(f * 5));
        wr8(0x11, static_cast<uint8_t>(12 - f * 2));
    });
    run_value_trace("val_cond_tally", "M:0xH0010=1_R:0xH0011=1", 8, [](int f) {
        wr8(0x10, f >= 1 ? 1 : 0);
        wr8(0x11, f == 4 ? 1 : 0);
    });
    run_value_trace("val_cond_addsrc", "Q:0xH0015=1_A:0xH0010_M:0xH0011", 5, [](int f) {
        wr8(0x15, f >= 2 ? 1 : 0);
        wr8(0x10, 10);
        wr8(0x11, static_cast<uint8_t>(f * 5));
    });
    run_value_trace("val_float", "M:fF0020*f2.5", 4, [](int f) {
        wrf32(0x20, static_cast<float>(f) * 2.0f);
    });

    // 22. rc_runtime_validate_addresses through direct, AddAddress, AddSource, and SubSource!
    {
        rc_runtime_t rt;
        rc_runtime_init(&rt);
        assert_eq(rc_runtime_activate_achievement(&rt, 1, "0xH00010=1", nullptr, 0) == RC_OK, "valaddr_1");
        assert_eq(rc_runtime_activate_achievement(&rt, 2, "0xH099999=1", nullptr, 0) == RC_OK, "valaddr_2");
        assert_eq(rc_runtime_activate_achievement(&rt, 3, "I:0xX099999_0xH0000=1", nullptr, 0) == RC_OK, "valaddr_3");
        assert_eq(rc_runtime_activate_achievement(&rt, 4, "A:0xH099999_0xH0010=5", nullptr, 0) == RC_OK, "valaddr_4");
        assert_eq(rc_runtime_activate_achievement(&rt, 5, "A:0xH0010_B:0xH099999_0xH0011=5", nullptr, 0) == RC_OK, "valaddr_5");

        uint32_t disabled_mask = 0;
        auto event_cb = [](const rc_runtime_event_t* /*ev*/) {};
        rc_runtime_validate_addresses(&rt, event_cb, [](uint32_t addr) -> int {
            return (addr < kRamSize) ? 1 : 0;
        });

        for (uint32_t id = 1; id <= 5; ++id) {
            rc_trigger_t* t = rc_runtime_get_achievement(&rt, id);
            bool dis = (t && t->state == RC_TRIGGER_STATE_DISABLED);
            if (dis) disabled_mask |= (1u << id);
            std::printf("VALADDR id=%u state=%d\n", id, t ? t->state : -1);
        }
        assert_eq(disabled_mask == ((1u << 2) | (1u << 3) | (1u << 4) | (1u << 5)),
                  "All invalid direct + AddAddress + AddSource + SubSource triggers disabled!");
        rc_runtime_destroy(&rt);
    }

    // 23. Progress serialization round-trip (inline hits + 32-bit ext_hits!)
    {
        std::memset(g_ram, 0, sizeof(g_ram));
        rc_runtime_t rt1, rt2;
        rc_runtime_init(&rt1);
        rc_runtime_init(&rt2);
        const char* m1 = "0xH0010=1(10)_0xH0011=1(70000)";
        rc_runtime_activate_achievement(&rt1, 100, m1, nullptr, 0);
        rc_runtime_activate_achievement(&rt2, 100, m1, nullptr, 0);

        auto noop_ev = [](const rc_runtime_event_t*) {};
        // Frame 0: false -> ACTIVE
        rc_runtime_do_frame(&rt1, noop_ev, peek_ram, nullptr, nullptr);
        rc_runtime_do_frame(&rt2, noop_ev, peek_ram, nullptr, nullptr);

        // Advance rt1 by 6 frames with 0x10=1, 0x11=1
        wr8(0x10, 1); wr8(0x11, 1);
        for (int f = 0; f < 6; ++f) {
            rc_runtime_do_frame(&rt1, noop_ev, peek_ram, nullptr, nullptr);
        }

        // Serialize rt1 -> deserialize into rt2
        int psize = rc_runtime_progress_size(&rt1, nullptr);
        assert_eq(psize > 0, "progress_size > 0");
        std::vector<uint8_t> pbuf(static_cast<size_t>(psize), 0);
        assert_eq(rc_runtime_serialize_progress_sized(pbuf.data(), static_cast<uint32_t>(pbuf.size()), &rt1, nullptr) == RC_OK,
                  "serialize_progress ok");
        assert_eq(rc_runtime_deserialize_progress_sized(&rt2, pbuf.data(), static_cast<uint32_t>(pbuf.size()), nullptr) == RC_OK,
                  "deserialize_progress ok");

        // Advance both 4 more frames (0x10 hits should reach 10 on frame 4!)
        for (int f = 0; f < 4; ++f) {
            rc_runtime_do_frame(&rt1, noop_ev, peek_ram, nullptr, nullptr);
            rc_runtime_do_frame(&rt2, noop_ev, peek_ram, nullptr, nullptr);
            rc_trigger_t* t1 = rc_runtime_get_achievement(&rt1, 100);
            rc_trigger_t* t2 = rc_runtime_get_achievement(&rt2, 100);
            std::printf("SERDES f=%d rt1=%d/%u rt2=%d/%u\n", f,
                        t1->state, t1->has_hits, t2->state, t2->has_hits);
            assert_eq(t1->state == t2->state && t1->has_hits == t2->has_hits, "serdes matches");
        }
        rc_runtime_destroy(&rt1);
        rc_runtime_destroy(&rt2);
    }

    if (g_fails != 0) {
        std::fprintf(stderr, "DIFF TEST FAILED (%d/%d failures)\n", g_fails, g_checks);
        return 1;
    }
    return 0;
}
