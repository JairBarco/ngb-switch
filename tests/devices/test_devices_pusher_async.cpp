// SPDX-License-Identifier: GPL-3.0-or-later
// Acceptance tests for ADR 0033 (PERF-10): the NV2A push-buffer parse on its own host thread. Synthetic push buffers
// in a synthetic guest RAM; the test's main thread plays the guest (MMIO reads and writes, RAM stores), the model's
// pusher thread parses. All values are synthetic.
//
// `sync_trace_hash_matches_golden` pins the method trace and final state of the synchronous path, which deterministic
// mode (NGB_PUSHER=sync, the default) must keep bit for bit; the async tests hold the pusher thread to the same
// results and to the guest-visible rules of ADR 0033. They run under ASan+UBSan (`make -C src/devices test`) and TSan
// (`make -C src/devices tsan`). A test may be tightened, never weakened (ADR 0033 "Acceptance").
#include "nv2a.hpp"
#include "pusher_guard.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

#include "../platform/check.hpp"

using namespace ngb::dev;
using namespace ngb::dev::nv2a;

namespace {

// Layout. RAMIN: RAMHT 0x10000 (4 KiB), objects 0x20000, DMA objects 0x30000. Guest RAM (4 MiB): semaphores at
// 0x80000, pushbuffer at 0x100000 (DMA limit 1 MiB).
constexpr uint32_t kRamht = 0x10000, kObj = 0x20000, kObj2 = 0x20100, kDmaPb = 0x30000, kDmaSem = 0x30010;
constexpr uint32_t kSemPhys = 0x80000, kPbPhys = 0x100000, kPbLimit = 0xFFFFF;
constexpr uint32_t kHandleKelvin = 0x97, kHandleOther = 0x62, kHandleSem = 0x15E;

uint32_t hdr(uint32_t subch, uint32_t method, uint32_t count) { return (count << 18) | (subch << 13) | method; }
uint32_t hdr_ni(uint32_t subch, uint32_t method, uint32_t count) { return 0x40000000u | hdr(subch, method, count); }
uint32_t jmp(uint32_t to) { return to | 1; }
uint32_t call(uint32_t to) { return to | 2; }
constexpr uint32_t kRet = 0x00020000;

// FNV-1a over every method the puller hands to its sink, in order. The "method trace hash" of ADR 0033.
struct HashSink final : MethodSink {
    uint64_t h = 1469598103934665603ull, n = 0;
    void mix(uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h ^= (v >> (8 * i)) & 0xFF;
            h *= 1099511628211ull;
        }
    }
    void method(const Nv2aMethod& m) override {
        mix(m.subchannel);
        mix(m.grclass);
        mix(m.method);
        mix(m.param);
        mix(m.non_inc ? 1 : 0);
        ++n;
    }
};

// NGB_TEST_PUSHER_FAST=1: the same with NGB_PUSHER_FAST's runs of plain methods (also run both ways, also under TSan).
bool fast_all() {
    static const bool on = [] { const char* e = std::getenv("NGB_TEST_PUSHER_FAST"); return e && e[0] == '1'; }();
    return on;
}

struct Rig {
    // Declared before the model so they outlive it: ~Nv2a joins the pusher, which may still touch RAM and sinks.
    std::vector<uint8_t> ram = std::vector<uint8_t>(4u << 20);
    HashSink hash;
    IrqLatch irq;
    uint32_t pb_end = 0;
    Nv2a n;

    static uint8_t* map(void* u, uint32_t phys, uint32_t len) {
        auto* v = static_cast<std::vector<uint8_t>*>(u);
        return phys < v->size() && len <= v->size() - phys ? v->data() + phys : nullptr;
    }
    void w(uint32_t off, uint32_t v) { CHECK(Nv2a::mmio_write(&n, off, 4, v)); }
    uint32_t r(uint32_t off) {
        uint64_t v = 0;
        CHECK(Nv2a::mmio_read(&n, off, 4, v));
        return uint32_t(v);
    }
    // Guest RAM as the device writes it (release stores, ADR 0033 "Memory ordering"): read with acquire.
    uint32_t ram32(uint32_t phys) {
        return __atomic_load_n(reinterpret_cast<uint32_t*>(&ram[phys]), __ATOMIC_ACQUIRE);
    }
    void set_ram32(uint32_t phys, uint32_t v) {
        __atomic_store_n(reinterpret_cast<uint32_t*>(&ram[phys]), v, __ATOMIC_RELEASE);
    }
    void ramht(uint32_t handle, uint32_t inst, uint32_t engine) {
        uint32_t hh = 0;
        for (uint32_t x = handle; x; x >>= 11) hh ^= x & 0x7FF;
        w(kPramin + kRamht + hh * 8, handle);
        w(kPramin + kRamht + hh * 8 + 4, 0x80000000u | (engine << 16) | (inst >> 4));
    }
    void dma(uint32_t inst, uint32_t base, uint32_t limit) {
        w(kPramin + inst, 0x0000003D);
        w(kPramin + inst + 4, limit);
        w(kPramin + inst + 8, base & 0xFFFFF000u);
    }
    // Guest writes push-buffer words with plain stores; the DMA_PUT write that follows is the release point.
    void push(std::initializer_list<uint32_t> words) {
        for (uint32_t v : words) {
            std::memcpy(&ram[kPbPhys + pb_end], &v, 4);
            pb_end += 4;
        }
    }
    void push_at(uint32_t off, uint32_t v) { std::memcpy(&ram[kPbPhys + off], &v, 4); }
    void put() { w(USER_DMA_PUT, pb_end); }

    Rig() {
        n.set_ram(RamView{&ram, &Rig::map}, uint32_t(ram.size()));
        n.set_method_sink(&hash);
        n.set_fast_pull(fast_all());
        n.set_irq_sink(&irq);
        w(PMC_INTR_EN_0, 1);
        w(PGRAPH_INTR_EN, PGRAPH_INTR_ERROR | PGRAPH_INTR_CONTEXT_SWITCH);
        w(PFIFO_INTR_EN_0, PFIFO_INTR_DMA_PUSHER | PFIFO_INTR_CACHE_ERROR);
        w(PFIFO_RAMHT, (kRamht >> 12) << 4);
        w(kPramin + kObj, kKelvin);
        w(kPramin + kObj2, 0x62);
        ramht(kHandleKelvin, kObj, 1);
        ramht(kHandleOther, kObj2, 1);
        ramht(kHandleSem, kDmaSem, 1);
        dma(kDmaPb, kPbPhys, kPbLimit);
        dma(kDmaSem, kSemPhys, 0xFFF);
        w(PFIFO_CACHE1_DMA_INSTANCE, kDmaPb >> 4);
        w(USER_DMA_GET, 0);
        w(PGRAPH_CTX_CONTROL, PGRAPH_CTX_CONTROL_CHID_VALID);
        w(PGRAPH_CTX_USER, 0);
        w(PGRAPH_FIFO, PGRAPH_FIFO_ACCESS);
        w(PFIFO_CACHE1_PULL0, PULL0_ACCESS);
        w(PFIFO_CACHE1_DMA_PUSH, DMA_PUSH_ACCESS);
        w(PFIFO_CACHE1_PUSH0, PUSH0_ACCESS);
    }

    // Final guest-visible state folded into the trace hash: what deterministic mode must reproduce.
    uint64_t state_hash() {
        HashSink s;
        s.h = hash.h;
        for (uint32_t off : {PFIFO_CACHE1_DMA_GET, PFIFO_CACHE1_DMA_PUT, PFIFO_CACHE1_REF, PFIFO_CACHE1_DMA_STATE,
                             PFIFO_CACHE1_DMA_SUBROUTINE, PFIFO_CACHE1_DMA_DCOUNT, PFIFO_CACHE1_DMA_GET_JMP_SHADOW,
                             PFIFO_CACHE1_ENGINE, PFIFO_INTR_0, PGRAPH_INTR, PGRAPH_SURFACE,
                             PGRAPH_COLORCLEARVALUE, PGRAPH_SEMAPHOREOFFSET})
            s.mix(n.reg(off));
        for (uint32_t a = 0; a < 0x40; a += 4) s.mix(ram32(kSemPhys + a));
        const Nv2aStats st = n.stats();
        for (uint64_t v : {st.words, st.methods, st.jumps, st.calls, st.returns, st.ref_writes, st.semaphore_releases,
                           st.flips, st.pusher_errors})
            s.mix(uint32_t(v));
        return s.h;
    }
};

// Stream S1: no guest interaction needed, so sync and async must agree exactly. Binds on two subchannels,
// increasing and non-increasing methods, REF, PFIFO and Kelvin semaphores, flip counters, clear value, a forward
// jump, a call and its return, an old-style jump. Kicked in four pieces (PUT moves four times).
void stream_s1(Rig& g, void (*after_put)(Rig&)) {
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(1, M_SET_OBJECT, 1), kHandleOther,
            hdr(0, 0x0300, 3), 0x11, 0x22, 0x33, hdr_ni(0, 0x1818, 2), 0xA0, 0xA1,
            hdr(1, 0x0400, 2), 0xB0, 0xB1});
    g.put();
    after_put(g);
    g.push({hdr(0, M_REF_CNT, 1), 0x1001,
            hdr(0, M_DMA_SEMAPHORE, 1), kHandleSem, hdr(0, M_SEMAPHORE_OFFSET, 1), 0x10,
            hdr(0, M_SEMAPHORE_RELEASE, 1), 0xCAFE0001,
            hdr(0, K_SET_CONTEXT_DMA_SEMAPHORE, 1), kHandleSem, hdr(0, K_SET_SEMAPHORE_OFFSET, 1), 0x20,
            hdr(0, K_BACK_END_WRITE_SEMAPHORE_RELEASE, 1), 0xBEEF0002,
            hdr(0, K_SET_FLIP_MODULO, 1), 3, hdr(0, K_FLIP_INCREMENT_WRITE, 1), 0,
            hdr(0, K_SET_COLOR_CLEAR_VALUE, 1), 0xFF102030});
    g.put();
    after_put(g);
    // Forward jump over garbage, then a call into a subroutine at 0x8000 that returns.
    const uint32_t skip_to = g.pb_end + 4 * 4;
    g.push({jmp(skip_to), 0xDEADDEAD, 0xDEADDEAD, 0xDEADDEAD});
    const uint32_t sub = 0x8000;
    g.push({call(sub)});
    const uint32_t after_call = g.pb_end;
    g.push_at(sub + 0, hdr(0, 0x0500, 2));
    g.push_at(sub + 4, 0x51);
    g.push_at(sub + 8, 0x52);
    g.push_at(sub + 12, kRet);
    (void)after_call;
    g.push({hdr(0, M_REF_CNT, 1), 0x1002});
    g.put();
    after_put(g);
    // Old-style (NV04) jump to a block at 0x9000, which ends the stream; PUT points there.
    g.push({0x20000000u | 0x9000});
    g.pb_end = 0x9000;
    g.push({hdr(0, M_REF_CNT, 1), 0x1003, hdr(0, M_SEMAPHORE_RELEASE, 1), 0xCAFE0004});
    g.put();
    after_put(g);
}

void nothing(Rig&) {}

// Golden values of the synchronous path at the commit that introduced this file (main 7933e3b). Deterministic mode
// must reproduce them exactly. They change only with a deliberate, reviewed change to the device model, never as a
// side effect of the PERF-10 refactor.
constexpr uint64_t kS1Methods = 24;
constexpr uint64_t kS1TraceHash = 0x07bf71ead52938ccull;
constexpr uint64_t kS1StateHash = 0x582672f28f6aab49ull;

}  // namespace

TEST(sync_trace_hash_matches_golden) {
    Rig g;
    stream_s1(g, nothing);
    CHECK(g.n.idle());
    CHECK(g.hash.n == kS1Methods);
    CHECK(g.n.reg(PFIFO_CACHE1_REF) == 0x1003);
    CHECK(g.ram32(kSemPhys + 0x10) == 0xCAFE0004 && g.ram32(kSemPhys + 0x20) == 0xBEEF0002);
    const uint64_t th = g.hash.h, sh = g.state_hash();
    if (std::getenv("NGB_PRINT_GOLDEN"))  // after a deliberate model change: print, review, update the constants
        std::printf("  golden: methods %llu trace 0x%016llx state 0x%016llx\n", (unsigned long long)g.hash.n,
                    (unsigned long long)th, (unsigned long long)sh);
    CHECK(th == kS1TraceHash);
    CHECK(sh == kS1StateHash);
}


namespace {
using clk = std::chrono::steady_clock;
constexpr int64_t kSec = 1'000'000'000;

// NGB_TEST_PUSHER_PARK=1 runs every async test with the adaptive spin-then-park of PusherOptions::park (the Makefile
// runs this binary both ways, also under TSan): the guest-visible rules are the same in both modes.
bool park_all() {
    static const bool on = [] { const char* e = std::getenv("NGB_TEST_PUSHER_PARK"); return e && e[0] == '1'; }();
    return on;
}
PusherOptions async_opts(uint32_t chunk_words = 512) {
    PusherOptions o;
    o.mode = PusherMode::Async;
    o.chunk_words = chunk_words;
    o.park = park_all();
    return o;
}
template <class F>
bool eventually(F f, int ms = 2000) {
    const auto end = clk::now() + std::chrono::milliseconds(ms);
    while (clk::now() < end) {
        if (f()) return true;
        std::this_thread::yield();
    }
    return f();
}
}  // namespace

TEST(pusher_fast_from_env_defaults_to_on) {
    CHECK(parse_pusher_fast(nullptr));
    CHECK(parse_pusher_fast(""));
    CHECK(parse_pusher_fast("1"));
    CHECK(!parse_pusher_fast("0"));
    CHECK(!parse_pusher_fast("on"));  // exact "1" only; any other set value is off
}

TEST(pusher_fast_diag_line_shows_both_states) {
    char b[96];
    CHECK(std::strcmp(pusher_fast_diag(nullptr, b, sizeof b), "PUSHER_FAST on (default)") == 0);
    CHECK(std::strcmp(pusher_fast_diag("", b, sizeof b), "PUSHER_FAST on (default)") == 0);
    CHECK(std::strcmp(pusher_fast_diag("1", b, sizeof b), "PUSHER_FAST on (env)") == 0);
    CHECK(std::strcmp(pusher_fast_diag("0", b, sizeof b), "PUSHER_FAST off (env NGB_PUSHER_FAST=0)") == 0);
}

TEST(pusher_mode_from_env_defaults_to_sync) {
    CHECK(parse_pusher_mode(nullptr) == PusherMode::Sync);
    CHECK(parse_pusher_mode("") == PusherMode::Sync);
    CHECK(parse_pusher_mode("sync") == PusherMode::Sync);
    CHECK(parse_pusher_mode("async") == PusherMode::Async);
    CHECK(parse_pusher_mode("ASYNC") == PusherMode::Sync);  // exact spelling only; anything else is deterministic
    CHECK(parse_pusher_mode("1") == PusherMode::Sync);
    Rig g;
    CHECK(g.n.pusher_mode() == PusherMode::Sync);  // a new model is synchronous until set_pusher() says otherwise
}

// The pattern object's SET_COLOR0 lands in PGRAPH PATT_COLOR0, in both modes: the title polls it as a progress marker, and
// with the async pusher a wait on it is taken while GET lags PUT (found on the host gameplay A/B, docs/perf/FRAME_BUDGET.md).
TEST(pattern_set_color0_stores_patt_color0_in_both_modes) {
    for (bool async : {false, true}) {
        Rig g;
        if (async) g.n.set_pusher(async_opts());
        constexpr uint32_t kObjPat = 0x20200, kHandlePat = 0x63;
        g.w(kPramin + kObjPat, kPattern);
        g.ramht(kHandlePat, kObjPat, 1);
        g.push({hdr(2, M_SET_OBJECT, 1), kHandlePat, hdr(2, PAT_SET_COLOR0, 1), 0xA5A50001});
        g.put();
        CHECK(g.n.wait_quiescent(kSec));
        CHECK(g.r(PGRAPH_PATT_COLOR0) == 0xA5A50001);
        CHECK(g.hash.n == 2);
    }
}

TEST(async_trace_hash_equals_sync) {
    Rig g;
    g.n.set_pusher(async_opts());
    CHECK(g.n.pusher_mode() == PusherMode::Async);
    stream_s1(g, nothing);  // no waiting between kicks: PUT moves while the pusher is still parsing
    CHECK(g.n.wait_quiescent(2 * kSec));
    CHECK(g.hash.n == kS1Methods);
    CHECK(g.hash.h == kS1TraceHash);
    CHECK(g.state_hash() == kS1StateHash);
    g.n.stop_pusher();
}

TEST(pusher_phase_and_cpu_time_counters_do_not_change_the_trace) {
    // RC13 C2 (counters only): the phase word and the optional thread CPU clock leave the trace and the state as they were.
    Rig g;
    g.n.set_cpu_time(true);
    g.n.set_pusher(async_opts());
    CHECK(g.n.pusher_phase() == Nv2a::kPhaseOther || g.n.pusher_phase() <= Nv2a::kPhaseRun);
    stream_s1(g, nothing);
    CHECK(g.n.wait_quiescent(2 * kSec));
    CHECK(g.hash.n == kS1Methods);
    CHECK(g.hash.h == kS1TraceHash);
    CHECK(g.state_hash() == kS1StateHash);
    CHECK(g.n.run_wall_ns() > 0);                      // chunks ran under the lock
    CHECK(g.n.run_cpu_ns() <= g.n.run_wall_ns() * 2);  // thread CPU time cannot much exceed the wall time of the same spans
    g.n.stop_pusher();
    CHECK(g.n.pusher_phase() == Nv2a::kPhaseOther);    // idle after the last chunk (the thread has stopped)
}

TEST(async_trace_hash_equals_sync_for_every_chunk_size) {
    // Jumps, the call, the return and method headers land on every possible chunk boundary.
    for (uint32_t chunk : {1u, 2u, 3u, 5u, 7u, 64u}) {
        Rig g;
        g.n.set_pusher(async_opts(chunk));
        stream_s1(g, [](Rig& r) { (void)r.n.wait_quiescent(0); });  // a non-blocking probe between kicks
        CHECK(g.n.wait_quiescent(2 * kSec));
        CHECK(g.hash.h == kS1TraceHash);
        CHECK(g.state_hash() == kS1StateHash);
    }
}

TEST(async_ref_before_semaphore_as_the_guest_reads_them) {
    // N pairs [REF = i][SEMAPHORE_RELEASE i]. Whatever the guest samples, in whatever order: a semaphore value it
    // sees is never ahead of REF read after it, and REF/the semaphore never go backwards. GET read first implies the
    // semaphore of every pair wholly before GET is visible.
    Rig g;
    g.n.set_pusher(async_opts(64));
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, M_DMA_SEMAPHORE, 1), kHandleSem,
            hdr(0, M_SEMAPHORE_OFFSET, 1), 0x0});
    const uint32_t base = g.pb_end;
    constexpr uint32_t kPairs = 30000;  // 120,000 words: longer than one gameplay frame
    for (uint32_t i = 1; i <= kPairs; ++i) g.push({hdr(0, M_REF_CNT, 1), i, hdr(0, M_SEMAPHORE_RELEASE, 1), i});
    g.put();
    uint32_t last_ref = 0, last_sem = 0;
    uint64_t samples = 0;
    while (true) {
        const uint32_t sem = g.ram32(kSemPhys);
        const uint32_t ref = g.r(USER_REF);
        CHECK(ref >= sem);
        CHECK(ref >= last_ref && sem >= last_sem);
        last_ref = ref;
        last_sem = sem;
        const uint32_t get = g.r(USER_DMA_GET);
        const uint32_t sem2 = g.ram32(kSemPhys);
        if (get >= base) CHECK(sem2 >= (get - base) / 16);
        ++samples;
        if (ref == kPairs && sem2 == kPairs) break;
        if (samples > 50'000'000) {
            CHECK(!"pusher made no progress");
            break;
        }
    }
    CHECK(g.n.wait_quiescent(2 * kSec));
    CHECK(g.n.stats().ref_writes == kPairs && g.n.stats().semaphore_releases == kPairs);
}

TEST(async_get_progresses_monotonically_under_polling) {
    // The guest appends in pieces and polls GET until it equals PUT (the XDK's wait-for-space pattern). GET only
    // moves forward (no jumps here), never past PUT, always on a word boundary, and the methods before it are done.
    Rig g;
    g.n.set_pusher(async_opts(32));
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
    g.put();
    uint32_t prev = 0;
    for (uint32_t k = 0; k < 200; ++k) {
        for (uint32_t i = 0; i < 50; ++i) g.push({hdr(0, 0x0300, 3), k, i, 0});
        g.put();
        const uint32_t put = g.pb_end;
        bool reached = false;
        for (uint64_t spin = 0; spin < 100'000'000; ++spin) {
            const uint32_t get = g.r(USER_DMA_GET);
            CHECK(get >= prev && get <= put && (get & 3) == 0);
            prev = get;
            if (get == put) {
                reached = true;
                break;
            }
        }
        CHECK(reached);
        CHECK(!(g.r(PFIFO_CACHE1_DMA_PUSH) & DMA_PUSH_STATE_BUSY));
    }
    CHECK(g.n.wait_quiescent(kSec));
    CHECK(g.hash.n == 1 + 200 * 50 * 3);
}

TEST(async_put_moves_while_parsing_and_ring_wrap) {
    // A 16 KiB ring with a jump back to 0 at its end. The guest rewrites ring words only after GET has passed them
    // (CPU writes to push-buffer memory), as the XDK does. The trace equals the same logical stream run synchronously.
    auto run = [](bool async) {
        Rig g;
        if (async) g.n.set_pusher(async_opts(16));
        constexpr uint32_t kRing = 0x4000, kNeed = 4 * 9;
        g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
        for (uint32_t blk = 0; blk < 400; ++blk) {
            if (g.pb_end + kNeed + 4 > kRing) {
                // Wrap as the XDK does: wait until the lap is consumed, write the jump, PUT = 0, and reuse the ring
                // only once GET has taken the jump.
                while (g.r(USER_DMA_GET) != g.r(USER_DMA_PUT)) std::this_thread::yield();
                g.push({jmp(0)});
                g.pb_end = 0;
                g.put();
                while (g.r(USER_DMA_GET) != 0) std::this_thread::yield();
            }
            g.push({hdr(0, 0x0300, 8), blk, 1, 2, 3, 4, 5, 6, 7});
            g.put();  // PUT moves while the pusher may still be parsing the previous blocks
        }
        CHECK(!async || g.n.wait_quiescent(2 * kSec));
        return g.hash.h;
    };
    const uint64_t s = run(false), a = run(true);
    CHECK(s == a);
}

TEST(async_software_method_interrupt_round_trip) {
    // NOP with a parameter: the pusher stops, raises PGRAPH ERROR from its own thread; the model is quiescent (only
    // the guest can continue); the guest's ISR reads the trapped data and clears the interrupt; the pusher resumes.
    Rig g;
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, K_NO_OPERATION, 1), 0x5A5A, hdr(0, M_REF_CNT, 1), 7});
    g.put();
    CHECK(eventually([&] { return g.irq.asserted(IrqSource::Nv2a); }));
    CHECK(g.n.wait_quiescent(kSec));
    CHECK(g.r(USER_REF) != 7);
    CHECK(g.r(PGRAPH_TRAPPED_DATA_LOW) == 0x5A5A);
    CHECK(g.r(PMC_INTR_0) & PMC_INTR_PGRAPH);
    g.w(PGRAPH_INTR, PGRAPH_INTR_ERROR);
    CHECK(eventually([&] { return g.r(USER_REF) == 7; }));
    CHECK(g.n.wait_quiescent(kSec) && !g.irq.asserted(IrqSource::Nv2a));
}

TEST(async_semaphore_acquire_sees_a_guest_ram_write) {
    // SEMAPHORE_ACQUIRE stalls until the value appears in guest RAM. The guest writes RAM only (no register write):
    // the pusher must notice by itself within PusherOptions::acquire_poll_us (plus scheduling slack).
    Rig g;
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_DMA_SEMAPHORE, 1), kHandleSem, hdr(0, M_SEMAPHORE_OFFSET, 1), 0x30,
            hdr(0, M_SEMAPHORE_ACQUIRE, 1), 5, hdr(0, M_REF_CNT, 1), 9});
    g.put();
    CHECK(g.n.wait_quiescent(kSec));  // stalled on the acquire: quiescent
    CHECK(g.r(USER_REF) != 9);
    CHECK(g.r(PFIFO_CACHE1_DMA_PUSH) & DMA_PUSH_ACQUIRE);
    g.set_ram32(kSemPhys + 0x30, 5);
    CHECK(eventually([&] { return g.r(USER_REF) == 9; }, 500));
}

TEST(async_flip_stall_is_quiescent_until_increment) {
    Rig g;
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, K_SET_FLIP_MODULO, 1), 2, hdr(0, K_FLIP_STALL, 1), 0,
            hdr(0, M_REF_CNT, 1), 3});
    g.put();
    CHECK(g.n.wait_quiescent(kSec));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(g.r(USER_REF) != 3);
    g.w(PGRAPH_INCREMENT, 2);  // the guest's vblank handler advances the read counter
    CHECK(eventually([&] { return g.r(USER_REF) == 3; }));
}

TEST(async_context_switch_waits_for_the_guest) {
    // SET_OBJECT on a channel PGRAPH does not hold: CONTEXT_SWITCH interrupt, quiescent until the guest loads the
    // context and clears it.
    Rig g;
    g.w(PGRAPH_CTX_CONTROL, 0);
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, M_REF_CNT, 1), 4});
    g.put();
    CHECK(eventually([&] { return (g.r(PGRAPH_INTR) & PGRAPH_INTR_CONTEXT_SWITCH) != 0; }));
    CHECK(g.n.wait_quiescent(kSec) && g.r(USER_REF) != 4);
    g.w(PGRAPH_CTX_CONTROL, PGRAPH_CTX_CONTROL_CHID_VALID);
    g.w(PGRAPH_CTX_USER, 0);
    g.w(PGRAPH_INTR, PGRAPH_INTR_CONTEXT_SWITCH);
    CHECK(eventually([&] { return g.r(USER_REF) == 4; }));
}

TEST(async_runaway_jump_loop_parks) {
    // A jump to itself never reaches PUT. The pusher parses at most the per-run cap, then parks (counted) until the
    // guest writes an NV2A register; it must not burn its core, and the model reports quiescent.
    Rig g;
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
    const uint32_t loop = g.pb_end;
    g.push({jmp(loop), 0});
    g.put();
    CHECK(g.n.wait_quiescent(5 * kSec));
    CHECK(g.n.stats().runaways == 1);
    CHECK(g.n.watchdog_reason(3000) != nullptr && std::string(g.n.watchdog_reason(3000)) == "runaway");  // ADR 0041
    const uint64_t p0 = g.n.progress();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(g.n.progress() == p0);  // parked, not spinning
    g.w(PGRAPH_FIFO, PGRAPH_FIFO_ACCESS);  // any register write resumes it once more
    CHECK(g.n.wait_quiescent(5 * kSec));
    CHECK(g.n.stats().runaways == 2);
}

TEST(async_irq_levels_never_reorder_with_vblank) {
    // The guest thread raises vblanks and acknowledges interrupts while the pusher raises PGRAPH ERROR for software
    // methods. The sink must see strictly alternating levels, and its final level must equal the model's line.
    struct SeqSink final : IrqSink {
        std::atomic<int> last{-1};
        std::atomic<uint64_t> bad{0}, calls{0};
        void set_level(IrqSource, bool a) override {
            const int prev = last.exchange(a ? 1 : 0);
            if (prev == (a ? 1 : 0)) bad.fetch_add(1);
            calls.fetch_add(1);
        }
    } seq;
    Rig g;
    g.n.set_irq_sink(&seq);
    g.w(PCRTC_INTR_EN_0, PCRTC_INTR_VBLANK);
    g.n.set_pusher(async_opts(1));
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
    constexpr uint32_t kNops = 2000;
    for (uint32_t i = 0; i < kNops; ++i) g.push({hdr(0, K_NO_OPERATION, 1), i + 1});
    g.put();
    for (uint64_t it = 0; g.n.stats().sw_methods < kNops || !g.n.idle(); ++it) {
        g.n.raise_vblank();
        const uint32_t pmc = g.r(PMC_INTR_0);
        if (pmc & PMC_INTR_PCRTC) g.w(PCRTC_INTR_0, PCRTC_INTR_VBLANK);
        if (pmc & PMC_INTR_PGRAPH) g.w(PGRAPH_INTR, PGRAPH_INTR_ERROR);
        if (it > 100'000'000) {
            CHECK(!"no progress");
            break;
        }
    }
    CHECK(g.n.wait_quiescent(kSec));
    CHECK(seq.bad.load() == 0);
    CHECK(seq.calls.load() > 0);
    CHECK((seq.last.load() == 1) == g.n.irq_line());
}

TEST(async_teardown_under_load) {
    // stop_pusher() while a long stream is mid-parse returns promptly, after which the pusher writes nothing to
    // guest RAM and the model is synchronous (a later PUT write parses on the caller's thread). Calling it twice is
    // harmless.
    Rig g;
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, M_DMA_SEMAPHORE, 1), kHandleSem,
            hdr(0, M_SEMAPHORE_OFFSET, 1), 0x0});
    for (uint32_t i = 1; i <= 60000; ++i) g.push({hdr(0, M_SEMAPHORE_RELEASE, 1), i});
    g.put();
    const auto t0 = clk::now();
    g.n.stop_pusher();
    CHECK(clk::now() - t0 < std::chrono::milliseconds(500));
    CHECK(g.n.pusher_mode() == PusherMode::Sync);
    const uint32_t sem = g.ram32(kSemPhys);
    const Nv2aStats s0 = g.n.stats();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(g.ram32(kSemPhys) == sem && g.n.stats().words == s0.words);
    g.n.stop_pusher();
    g.w(PGRAPH_FIFO, PGRAPH_FIFO_ACCESS);  // synchronous again: this write finishes the stream on this thread
    CHECK(g.n.idle() && g.ram32(kSemPhys) == 60000);
}

TEST(async_teardown_with_a_blocked_tap) {
    // The render side stops consuming (a hung render thread): the pusher blocks in MethodTap::reserve(), outside the
    // device lock. The guest can still read registers; stop_pusher() cancels the wait and joins.
    struct StuckTap final : MethodTap {
        std::atomic<bool> entered{false};
        void method(const Nv2aMethod&) override {}
        bool reserve(std::size_t, const std::atomic<bool>& cancel) override {
            entered.store(true);
            while (!cancel.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::microseconds(50));
            return false;
        }
    } tap;
    set_method_tap(&tap);
    {
        Rig g;
        g.n.set_pusher(async_opts());
        g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, M_REF_CNT, 1), 1});
        g.put();
        CHECK(eventually([&] { return tap.entered.load(); }));
        const auto t0 = clk::now();
        (void)g.r(USER_DMA_GET);  // the device lock is free while the pusher waits on the tap
        CHECK(clk::now() - t0 < std::chrono::milliseconds(50));
        g.n.stop_pusher();
        CHECK(clk::now() - t0 < std::chrono::milliseconds(500));
    }
    set_method_tap(nullptr);
}

TEST(async_destructor_joins_the_pusher) {
    for (int i = 0; i < 20; ++i) {
        Rig g;
        g.n.set_pusher(async_opts(8));
        g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
        for (uint32_t k = 0; k < 5000; ++k) g.push({hdr(0, 0x0300, 1), k});
        g.put();
        // ~Rig destroys the model while the pusher may still be parsing: no use-after-free (ASan), no race (TSan).
    }
    CHECK(true);
}



TEST(async_fallback_to_sync_finishes_the_stream_without_a_guest_write) {
    // ADR 0041 watchdog: fallback_to_sync() joins the pusher and parses what is left on the caller's thread, so a
    // guest that only polls GET (no register write) still sees the stream finish. Counted; idempotent.
    Rig g;
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, M_DMA_SEMAPHORE, 1), kHandleSem,
            hdr(0, M_SEMAPHORE_OFFSET, 1), 0x0});
    for (uint32_t i = 1; i <= 60000; ++i) g.push({hdr(0, M_SEMAPHORE_RELEASE, 1), i});
    g.put();
    CHECK(g.n.watchdog_reason(0) == nullptr);   // healthy: no runaway, stall check off
    g.n.fallback_to_sync();
    CHECK(g.n.pusher_mode() == PusherMode::Sync && !g.n.async_mode());
    CHECK(g.n.watchdog_reason(1) == nullptr);   // sync: never
    CHECK(g.n.fallbacks() == 1);
    CHECK(g.n.idle() && g.ram32(kSemPhys) == 60000);
    g.n.fallback_to_sync();
    CHECK(g.n.fallbacks() == 1);
    // Later kicks parse synchronously.
    g.push({hdr(0, M_SEMAPHORE_RELEASE, 1), 60001});
    g.put();
    CHECK(g.n.idle() && g.ram32(kSemPhys) == 60001);
}

TEST(dma_map_reads_ramin_without_the_lock_and_sees_rewrites) {
    // ADR 0041: dma_map() reads DMA objects under the RAMIN sequence, not the device lock, in both modes. A rewrite
    // of the object through PRAMIN is seen by the next call; racing rewrites never yield a torn object (TSan).
    for (PusherMode m : {PusherMode::Sync, PusherMode::Async}) {
        Rig g;
        if (m == PusherMode::Async) g.n.set_pusher(async_opts());
        const uint32_t inst = 0x3000;
        g.dma(inst, 0x10000, 0xFFF);
        CHECK(g.n.dma_map(inst, 0x10, 4) == g.ram.data() + 0x10010);
        CHECK(g.n.dma_map(inst, 0x1000, 4) == nullptr);   // past the limit
        g.dma(inst, 0x20000, 0x1FFF);
        CHECK(g.n.dma_map(inst, 0x1000, 4) == g.ram.data() + 0x21000);
        std::atomic<bool> stop{false}, torn{false};
        std::atomic<uint64_t> reads{0};
        std::thread reader([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                uint8_t* p = g.n.dma_map(inst, 0, 4);
                if (p != g.ram.data() + 0x20000 && p != g.ram.data() + 0x30000) torn.store(true);
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
        // Rewrite only once the reader runs: on a loaded machine the 20000 writes can finish before the thread starts,
        // which left the race untested and failed the read count. Then keep writing until it has read during them.
        while (reads.load() == 0) std::this_thread::yield();
        const uint64_t before = reads.load();
        for (int i = 0; i < 20000 || reads.load() < before + 100; ++i) {
            // Base only (limit unchanged), so every consistent snapshot maps to one of the two bases.
            g.w(kPramin + inst + 8, (i & 1) ? 0x30000u : 0x20000u);
        }
        stop.store(true);
        reader.join();
        CHECK(!torn.load());
        CHECK(reads.load() >= before + 100);
        const auto st = g.n.lock_stats();   // one snapshot: two calls may straddle a wait on the pusher thread
        CHECK(st.max_wait_ns <= st.wait_ns);
    }
}

// ASYNC-2 (ADR 0041 amendment 3): the "slower" fallback. Synthetic clock: one feed per 100 ms.
namespace {
struct SlowFeed {
    PusherSlowGuard g;
    int64_t t = 0;
    uint64_t flips = 0, busy_us = 0;
    // Feeds `secs` seconds at `fps` guest flips a second with the render thread busy `busy` of the wall time.
    const char* run(double secs, double fps, double busy) {
        const char* r = nullptr;
        double fcarry = 0;
        for (int i = 0; i < static_cast<int>(secs * 10 + 0.5); ++i) {
            t += 100'000'000;
            fcarry += fps / 10.0;
            const uint64_t nf = static_cast<uint64_t>(fcarry);
            fcarry -= static_cast<double>(nf);
            flips += nf;
            busy_us += static_cast<uint64_t>(busy * 100'000);
            if (const char* x = g.feed(t, flips, busy_us)) r = x;
        }
        return r;
    }
};
}  // namespace

TEST(slow_guard_fires_on_a_saturated_render_thread_and_a_low_frame_rate) {
    SlowFeed f;
    CHECK(f.run(30, 60, 0.3) == nullptr);        // warm-up plus healthy play
    CHECK(f.run(9, 20, 0.99) == nullptr);        // 9 bad windows: not yet
    const char* why = f.run(2, 20, 0.99);
    CHECK(why != nullptr && std::string(why) == "slower");
    CHECK(f.g.fired() && f.g.last_busy() > 0.95 && f.g.last_fps() < 27);
    CHECK(f.run(30, 20, 0.99) == nullptr);        // once only
}

TEST(slow_guard_ignores_warmup_heavy_moments_loads_and_a_busy_render_thread_at_speed) {
    {
        SlowFeed f;   // a 20 s loading crawl at boot: inside the warm-up
        CHECK(f.run(19, 10, 1.0) == nullptr);
    }
    {
        SlowFeed f;
        CHECK(f.run(25, 60, 0.4) == nullptr);
        for (int i = 0; i < 5; ++i) {   // 5 s heavy, 1 s fine, repeatedly: never 10 bad windows in a row
            CHECK(f.run(5, 20, 0.99) == nullptr);
            CHECK(f.run(1, 40, 0.99) == nullptr);
        }
        CHECK(f.run(30, 0, 1.0) == nullptr);      // no flips at all (a load or the overlay's pause): not a slowdown
        CHECK(f.run(30, 30, 0.99) == nullptr);    // saturated but at 30 fps: async is not making it slower
        CHECK(f.run(30, 20, 0.80) == nullptr);    // slow, but the render thread is not the limit (the guest is)
        CHECK(!f.g.fired());
    }
}

// The device lock parks a waiter on the ticket word (addr_wait.hpp) instead of sleeping in a loop: with holders that keep
// it longer than the bounded spin, waiters park, every one is woken by a release (no lost wake: the run would crawl on
// the 1 ms bound otherwise), and the ticket order keeps the critical sections exclusive.
TEST(device_lock_parks_waiters_and_wakes_them_on_release) {
    SpinLock l;
    uint64_t counter = 0;   // plain: only ever touched under the lock
    constexpr int kThreads = 3, kIters = 4000;
    std::atomic<int> go{0};
    const auto t0 = clk::now();
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t] {
            go.fetch_add(1);
            while (go.load() < kThreads) std::this_thread::yield();
            for (int i = 0; i < kIters; ++i) {
                SpinGuard g(l);
                ++counter;
                if ((i + t) % 64 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));  // a long hold
            }
        });
    }
    for (auto& t : ts) t.join();
    const double s = std::chrono::duration<double>(clk::now() - t0).count();
    CHECK(counter == uint64_t(kThreads) * kIters);
    const SpinLockStats st = l.stats();
    CHECK(st.contended > 0);
    CHECK(st.sleeps > 0);   // parks happened
    // 3 x 63 long holds of >= 200 us run one at a time: >= 38 ms. Lost wakes would add 1 ms per park on top; allow a
    // generous margin for a loaded machine, far under what a polled or lost-wake lock would need with thousands of parks.
    CHECK(s < 10.0);
}

// A guest polling GET while the pusher parses a long stream: the pusher ends its chunk at a word boundary when the guest
// waits for the lock (ADR 0033 G3: chunk boundaries may fall anywhere), so the guest waits a few words, not a whole
// chunk; GET stays monotonic and the trace is the synchronous one.
TEST(async_chunk_ends_early_for_a_waiting_guest) {
    uint64_t yields = 0;
    for (int round = 0; round < 20 && yields == 0; ++round) {
        Rig g;
        g.n.set_pusher(async_opts(4096));
        g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
        for (uint32_t i = 0; i < 4000; ++i) g.push({hdr(0, 0x0300, 3), i, uint32_t(round), 0});
        g.put();
        const uint32_t put = g.pb_end;
        uint32_t prev = 0;
        bool reached = false;
        for (uint64_t spin = 0; spin < 100'000'000 && !reached; ++spin) {
            const uint32_t get = g.r(USER_DMA_GET);
            CHECK(get >= prev && get <= put && (get & 3) == 0);
            prev = get;
            reached = get == put;
        }
        CHECK(reached);
        CHECK(g.n.wait_quiescent(kSec));
        CHECK(g.hash.n == 1 + 4000 * 3);
        yields = g.n.lock_yields();
    }
    CHECK(yields > 0);
}

// PFB takes no device lock (the title's write-back-cache flush and poll around its kicks): it reads back what the guest
// wrote, CSTATUS is the RAM size and WBC reads "no flush pending", also while the async pusher parses.
TEST(pfb_accesses_skip_the_lock_and_keep_their_values_while_the_pusher_runs) {
    Rig g;
    g.n.set_pusher(async_opts());
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
    for (uint32_t i = 0; i < 4000; ++i) g.push({hdr(0, 0x0300, 3), i, 0, 0});
    g.put();
    for (uint32_t i = 0; i < 2000; ++i) {
        g.w(kPfb + 0x240, 0x00ABC000 | i);
        CHECK(g.r(kPfb + 0x240) == (0x00ABC000 | i));
        g.w(PFB_WBC, 0x00010000);  // a flush request; the model has no cache, so it is never pending
        CHECK(g.r(PFB_WBC) == 0);
    }
    CHECK(g.r(PFB_CSTATUS) == 4u << 20);
    CHECK(g.n.wait_quiescent(kSec));
    CHECK(g.hash.n == 1 + 4000 * 3);
}

// ---- Adaptive spin-then-park (PusherOptions::park, NGB_PUSHER_PARK=1) ----

// The spin bound is the measured park cost at the measured spin rate, within [kMin, max]; the initial bound until
// both are known.
TEST(spin_budget_follows_the_park_cost_within_its_bounds) {
    SpinBudget b(256, 4096);
    CHECK(b.bound() == 256);   // starts at the fixed bound of the non-adaptive lock
    b.parked(256, 512);        // 2 ns a spin; no park cost yet
    CHECK(b.bound() == 256);
    b.woke(2000);              // a wake takes 2 us: 1000 spins
    CHECK(b.bound() == 1000);
    for (int i = 0; i < 200; ++i) b.woke(400);   // wakes get cheaper: the average follows (rounded up: 407 ns)
    CHECK(b.bound() >= 200 && b.bound() <= 204);
    for (int i = 0; i < 200; ++i) b.woke(1);     // never under kMin
    CHECK(b.bound() == SpinBudget::kMin);
    for (int i = 0; i < 200; ++i) b.woke(50000); // never over the cap
    CHECK(b.bound() == 4096);
    // One huge wake (a descheduled waiter) counts as kMaxWakeNs; the totals stay bounded over millions of waits.
    SpinBudget c(256, 1u << 30);
    c.parked(100, 100);        // 1 ns a spin
    c.woke(UINT64_MAX);
    CHECK(c.bound() == SpinBudget::kMaxWakeNs);
    for (int i = 0; i < 300000; ++i) c.parked(4096, 4096);
    CHECK(c.bound() == SpinBudget::kMaxWakeNs);
    // Nothing learned from a wait that did not spin, or while the clock is too coarse to time the spins.
    SpinBudget d(64, 64);
    d.woke(5000);
    d.parked(0, 1000);
    d.parked(16, 0);
    CHECK(d.bound() == 64 && d.max() == 64);
    d.parked(16, 16000);       // 1 us a spin (a yield system call): 5 of them, under kMin
    CHECK(d.bound() == SpinBudget::kMin);
    d.reset(4, 4);             // a cap under kMin is kMin
    CHECK(d.bound() == SpinBudget::kMin && d.max() == SpinBudget::kMin);
}

// The adaptive lock keeps the lock's contract: exclusive critical sections, ticket order, every parked waiter woken by
// a release (a lost wake would crawl on the 1 ms bound), and the counters add up. Short and long holds mixed, so
// waiters spin and park while the bound adapts.
TEST(adaptive_device_lock_is_exclusive_and_wakes_every_parked_waiter) {
    SpinLock l;
    l.set_adaptive(true);
    CHECK(l.adaptive() && l.stats().spin_bound == 256);
    uint64_t counter = 0;   // plain: only ever touched under the lock
    constexpr int kThreads = 3, kIters = 4000;
    std::atomic<int> go{0};
    std::atomic<bool> bad_bound{false};
    const auto t0 = clk::now();
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t] {
            go.fetch_add(1);
            while (go.load() < kThreads) std::this_thread::yield();
            for (int i = 0; i < kIters; ++i) {
                SpinGuard g(l);
                ++counter;
                if ((i + t) % 64 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));  // a long hold
                const uint32_t b = l.stats().spin_bound;   // stats are readable at any time, also by the holder
                if (b < SpinBudget::kMin || b > 4096) bad_bound.store(true);
            }
        });
    }
    for (auto& t : ts) t.join();
    const double s = std::chrono::duration<double>(clk::now() - t0).count();
    CHECK(counter == uint64_t(kThreads) * kIters);
    CHECK(!bad_bound.load());
    const SpinLockStats st = l.stats();
    CHECK(st.contended > 0 && st.parks > 0);
    CHECK(st.parks <= st.contended && st.parks <= st.sleeps);   // every parked wait parked at least once
    CHECK(st.wakes <= st.parks);                                // a stamped release belongs to one parked wait
    CHECK(st.max_wake_ns <= st.wake_ns && st.max_wait_ns <= st.wait_ns);
    CHECK(st.wake_ns <= st.wait_ns);                            // a wake latency is part of that wait
    CHECK(s < 10.0);
}

// The parked pusher wakes on the kick, not on its timeout: with an idle sleep bound of 32 s, every kick after a pause
// (pusher parked on the doorbell) is parsed at once, and a guest that only polls GET (the title's wait loop,
// FRAME_BUDGET.md "What the A/B found") always sees it reach PUT. A lost wake would stall a round for 32 s.
TEST(parked_pusher_wakes_on_every_kick_and_get_polling_never_hangs) {
    Rig g;
    PusherOptions o = async_opts(64);
    o.park = true;
    o.idle_spins = 4;
    o.idle_sleep_us = 2'000'000;   // x 16 = the park bound
    g.n.set_pusher(o);
    CHECK(g.n.idle_stats().park);
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
    g.put();
    CHECK(g.n.wait_quiescent(kSec));
    constexpr uint32_t kRounds = 300;
    const auto t0 = clk::now();
    uint32_t reached = 0;
    for (uint32_t k = 0; k < kRounds; ++k) {
        // Every pause length from none (the kick races the pusher on its way to the park) to long (parked).
        if (k % 3 == 1) std::this_thread::yield();
        if (k % 3 == 2) std::this_thread::sleep_for(std::chrono::microseconds(300));
        for (uint32_t i = 0; i < 20; ++i) g.push({hdr(0, 0x0300, 3), k, i, 0});
        g.put();
        const uint32_t put = g.pb_end;
        const auto end = clk::now() + std::chrono::seconds(5);
        bool ok = false;
        while (!ok && clk::now() < end) ok = g.r(USER_DMA_GET) == put;   // polls only: no register write, no kick
        reached += ok ? 1 : 0;
        if (!ok) break;
    }
    CHECK(reached == kRounds);
    CHECK(std::chrono::duration<double>(clk::now() - t0).count() < 20.0);
    CHECK(g.n.wait_quiescent(kSec));
    CHECK(g.hash.n == 1 + kRounds * 20 * 3);
    g.n.stop_pusher();   // the stop wakes a parked pusher as well (the join would take 32 s otherwise)
    CHECK(std::chrono::duration<double>(clk::now() - t0).count() < 20.0);
    const Nv2a::IdleStats st = g.n.idle_stats();
    CHECK(st.parks > 0 && st.wakes > 0 && st.wakes <= st.parks);
    CHECK(st.max_wake_ns <= st.wake_ns);
    CHECK(st.spin_bound == SpinBudget::kMin);   // idle_spins 4: the cap is kMin; the pusher yields at most idle_spins times
}

// The same stream gives the synchronous trace and state with the adaptive spin-then-park on.
TEST(parked_pusher_trace_hash_equals_sync) {
    Rig g;
    PusherOptions o = async_opts();
    o.park = true;
    g.n.set_pusher(o);
    stream_s1(g, [](Rig& r) { CHECK(r.n.wait_quiescent(kSec)); });
    CHECK(g.hash.n == kS1Methods);
    CHECK(g.hash.h == kS1TraceHash);
    CHECK(g.state_hash() == kS1StateHash);
}

// Off by default: the fixed bounds, and the counters still count (the console A/B compares both modes).
TEST(pusher_park_is_off_by_default) {
    CHECK(!PusherOptions().park);
    SpinLock l;
    CHECK(!l.adaptive() && l.stats().spin_bound == 256);
    Rig g;
    PusherOptions o = async_opts();
    o.park = false;
    g.n.set_pusher(o);
    CHECK(!g.n.idle_stats().park && g.n.idle_stats().spin_bound == o.idle_spins);
}
