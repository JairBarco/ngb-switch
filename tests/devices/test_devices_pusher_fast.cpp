// SPDX-License-Identifier: GPL-3.0-or-later
// NGB_PUSHER_FAST (RC13 C1): runs of plain methods against the per-word pusher on the same synthetic pushbuffers. Two
// models parse each stream, one with Nv2a::set_fast_pull(true); after every kick both must hold the same PFIFO and
// PGRAPH registers, the same counters, the same method recorder contents and the same method stream at the tap. Covers
// every method offset on a Kelvin, a pattern and an other-class subchannel (increasing and non-increasing), random
// streams that cross 4 KiB pages and stop at PUT inside a header's data, and the async pusher with small chunks.
// All values are synthetic.
#include "nv2a.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <random>
#include <vector>

#include "../platform/check.hpp"

using namespace ngb::dev;
using namespace ngb::dev::nv2a;

namespace {

constexpr uint32_t kRamht = 0x10000, kObjK = 0x20000, kObjP = 0x20100, kObjO = 0x20200, kDmaPb = 0x30000, kDmaSem = 0x30010;
constexpr uint32_t kPbPhys = 0x40000, kSemPhys = 0xC0000, kPbLimit = 0x7FFFF;
constexpr uint32_t kHandleKelvin = 0x97, kHandlePattern = 0x44, kHandleOther = 0x62, kHandleSem = 0x15E;
constexpr int64_t kSec = 1'000'000'000;

uint32_t hdr(uint32_t subch, uint32_t method, uint32_t count, bool ni = false) {
    return (ni ? 0x40000000u : 0u) | (count << 18) | (subch << 13) | method;
}

// Every method the tap sees, folded into a running hash plus a count (order-sensitive).
struct HashTap final : MethodTap {
    uint64_t h = 1469598103934665603ull, n = 0;
    void method(const Nv2aMethod& m) override {
        for (uint32_t v : {m.subchannel, m.grclass, m.method, m.param, uint32_t(m.non_inc)}) {
            h ^= v;
            h *= 1099511628211ull;
        }
        ++n;
    }
};

struct Rig {
    Nv2a n;
    MethodRecorder rec;
    IrqLatch irq;
    HashTap tap;
    std::vector<uint8_t> ram = std::vector<uint8_t>(1u << 20);
    uint32_t pb_end = 0;

    static uint8_t* map(void* u, uint32_t phys, uint32_t len) {
        auto* v = static_cast<std::vector<uint8_t>*>(u);
        return phys < v->size() && len <= v->size() - phys ? v->data() + phys : nullptr;
    }
    void w(uint32_t off, uint32_t v) { CHECK(Nv2a::mmio_write(&n, off, 4, v)); }
    void ramht(uint32_t handle, uint32_t inst, uint32_t engine) {
        uint32_t h = 0;
        for (uint32_t x = handle; x; x >>= 11) h ^= x & 0x7FF;
        w(kPramin + kRamht + h * 8, handle);
        w(kPramin + kRamht + h * 8 + 4, 0x80000000u | (engine << 16) | (inst >> 4));
    }
    void dma(uint32_t inst, uint32_t base, uint32_t limit) {
        w(kPramin + inst, 0x0000003D);
        w(kPramin + inst + 4, limit);
        w(kPramin + inst + 8, base & 0xFFFFF000u);
    }
    void push(uint32_t v) {
        std::memcpy(&ram[kPbPhys + pb_end], &v, 4);
        pb_end += 4;
    }
    void put(uint32_t at) { w(USER_DMA_PUT, at); }

    explicit Rig(bool fast) {
        n.set_ram(RamView{&ram, &Rig::map}, uint32_t(ram.size()));
        n.set_method_sink(&rec);
        n.set_fast_pull(fast);
        n.set_irq_sink(&irq);
        w(PMC_INTR_EN_0, 1);
        w(PGRAPH_INTR_EN, PGRAPH_INTR_ERROR | PGRAPH_INTR_CONTEXT_SWITCH);
        w(PFIFO_INTR_EN_0, PFIFO_INTR_DMA_PUSHER | PFIFO_INTR_CACHE_ERROR);
        w(PFIFO_RAMHT, (kRamht >> 12) << 4);
        w(kPramin + kObjK, kKelvin);
        w(kPramin + kObjP, kPattern);
        w(kPramin + kObjO, 0x62);
        ramht(kHandleKelvin, kObjK, 1);
        ramht(kHandlePattern, kObjP, 1);
        ramht(kHandleOther, kObjO, 1);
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
};

// The two models agree on everything the guest, the counters and the sinks can see.
bool same(Rig& a, Rig& b) {
    bool ok = true;
    for (uint32_t base : {kPfifo, kPgraph}) {
        for (uint32_t off = base; off < base + 0x2000; off += 4) {
            if (a.n.reg(off) == b.n.reg(off)) continue;
            if (ok) std::printf("  register 0x%06x: per-word 0x%08x, runs 0x%08x\n", off, a.n.reg(off), b.n.reg(off));
            ok = false;
        }
    }
    const Nv2aStats sa = a.n.stats(), sb = b.n.stats();
    ok &= sa.words == sb.words && sa.methods == sb.methods && sa.jumps == sb.jumps && sa.stalls == sb.stalls &&
          sa.sw_methods == sb.sw_methods && sa.ctx_switches == sb.ctx_switches && sa.semaphore_releases == sb.semaphore_releases &&
          sa.flips == sb.flips && sa.pusher_errors == sb.pusher_errors && sa.runaways == sb.runaways;
    ok &= a.rec.total() == b.rec.total() && a.rec.kelvin() == b.rec.kelvin() &&
          a.rec.distinct_methods() == b.rec.distinct_methods();
    for (unsigned s = 0; s < 8; ++s) ok &= a.rec.subchannel(s) == b.rec.subchannel(s);
    const uint64_t k = a.rec.total() < MethodRecorder::kRing ? a.rec.total() : MethodRecorder::kRing;
    for (unsigned i = 0; ok && i < k; ++i) {
        const Nv2aMethod &x = a.rec.recent(i), &y = b.rec.recent(i);
        ok &= x.subchannel == y.subchannel && x.grclass == y.grclass && x.method == y.method && x.param == y.param &&
              x.non_inc == y.non_inc;
    }
    ok &= a.tap.h == b.tap.h && a.tap.n == b.tap.n;
    ok &= std::memcmp(&a.ram[kSemPhys], &b.ram[kSemPhys], 0x1000) == 0;
    ok &= a.irq.lines() == b.irq.lines() && a.irq.rising_edges(IrqSource::Nv2a) == b.irq.rising_edges(IrqSource::Nv2a);
    return ok;
}

// Runs `fill` on both rigs, then kicks both at each PUT in `puts` (byte offsets), comparing after each kick. The tap is
// process-wide, so each model parses with its own tap installed.
template <class Fill>
void differential(Fill fill, const std::vector<uint32_t>& puts, bool async = false, uint32_t chunk = 512) {
    Rig slow(false), fast(true);
    fill(slow);
    fill(fast);
    CHECK(slow.pb_end == fast.pb_end);
    if (async) {
        PusherOptions o;
        o.mode = PusherMode::Async;
        o.chunk_words = chunk;
        slow.n.set_pusher(o);
        fast.n.set_pusher(o);
    }
    for (uint32_t p : puts) {
        for (Rig* r : {&slow, &fast}) {
            set_method_tap(&r->tap);
            r->put(p);
            if (async) CHECK(r->n.wait_quiescent(2 * kSec));
            set_method_tap(nullptr);
        }
        CHECK(same(slow, fast));
    }
    CHECK(slow.n.stats().fast_words == 0);
    CHECK(fast.n.stats().fast_words > fast.n.stats().words / 4);   // the runs did take most data words
    if (async) {
        slow.n.stop_pusher();
        fast.n.stop_pusher();
    }
}

void bind_all(Rig& r) {
    r.push(hdr(0, M_SET_OBJECT, 1));
    r.push(kHandleKelvin);
    r.push(hdr(1, M_SET_OBJECT, 1));
    r.push(kHandlePattern);
    r.push(hdr(2, M_SET_OBJECT, 1));
    r.push(kHandleOther);
    r.push(hdr(0, K_SET_CONTEXT_DMA_SEMAPHORE, 1));
    r.push(kHandleSem);
}

// Methods whose parameters would hold the puller for the guest (left to test_devices_pfifo): FLIP_STALL, a software
// NOP, and an unsatisfied PFIFO SEMAPHORE_ACQUIRE.
bool holds(uint32_t m) { return m == K_FLIP_STALL || m == K_NO_OPERATION || m == 0x68; }
bool holds_any(uint32_t m, uint32_t cnt, bool ni) {
    for (uint32_t i = 0; i < (ni ? 1 : cnt); ++i)
        if (holds((m + 4 * i) & 0x1FFC) || ((m + 4 * i) & 0x1FFC) == M_SET_OBJECT) return true;
    return false;
}

TEST(every_method_offset_matches_the_per_word_path) {
    for (uint32_t subch = 0; subch < 3; ++subch) {
        for (bool ni : {false, true}) {
            std::vector<uint32_t> puts;
            auto fill = [&](Rig& r) {
                bind_all(r);
                puts.clear();
                puts.push_back(r.pb_end);
                for (uint32_t m = 0; m < 0x2000; m += 4) {
                    const uint32_t cnt = (m & 0x40) ? 3 : 9;   // short and longer runs
                    if (holds_any(m, cnt, ni)) continue;
                    r.push(hdr(subch, m, cnt, ni));
                    for (uint32_t i = 0; i < cnt; ++i) r.push(m * 16 + i + 1);
                    if ((m & 0x3FC) == 0) puts.push_back(r.pb_end);
                }
                puts.push_back(r.pb_end);
            };
            std::vector<uint32_t> p;
            { Rig probe(false); fill(probe); p = puts; }
            differential(fill, p);
        }
    }
}

// A run that would pass the incrementing method across a special one stops there: SET_SEMAPHORE_OFFSET and the
// release follow plain Kelvin methods inside one header, and the pattern's SET_COLOR0 inside a run on subchannel 1.
TEST(runs_stop_at_special_methods_inside_one_header) {
    auto fill = [](Rig& r) {
        bind_all(r);
        r.push(hdr(0, K_SET_SEMAPHORE_OFFSET - 8, 4));   // 0x1D64, 0x1D68, SET_SEMAPHORE_OFFSET, RELEASE
        for (uint32_t v : {0x11u, 0x22u, 0x40u, 0xABCDu}) r.push(v);
        r.push(hdr(0, K_SET_ZSTENCIL_CLEAR_VALUE - 8, 5));   // ..., ZSTENCIL, COLOR clear values
        for (uint32_t v : {1u, 2u, 3u, 4u, 5u}) r.push(v);
        r.push(hdr(1, PAT_SET_COLOR0 - 12, 6));
        for (uint32_t v : {7u, 8u, 9u, 0xC0FFEEu, 10u, 11u}) r.push(v);
        r.push(hdr(0, 0x1FF0, 6));   // increments past 0x1FFC and wraps to 0 (SET_OBJECT with a bad handle)
        for (uint32_t v : {1u, 2u, 3u, 4u, 5u, 6u}) r.push(v);
    };
    Rig probe(false);
    fill(probe);
    differential(fill, {probe.pb_end});
}

// Random streams: headers of random counts on the three subchannels with a mix of plain and special methods, Kelvin
// flips, jumps and calls, across many 4 KiB pages; PUT stops at random words (inside a header's data too).
void random_stream(Rig& r, uint32_t seed, std::vector<uint32_t>* puts) {
    std::mt19937 g(seed);
    auto u = [&](uint32_t n) { return static_cast<uint32_t>(g() % n); };
    bind_all(r);
    if (puts) puts->clear();
    static const uint32_t special[] = {K_SET_SEMAPHORE_OFFSET, K_BACK_END_WRITE_SEMAPHORE_RELEASE, K_SET_ZSTENCIL_CLEAR_VALUE,
                                       K_SET_COLOR_CLEAR_VALUE, K_FLIP_INCREMENT_WRITE, K_SET_FLIP_WRITE, PAT_SET_COLOR0, 0x0180,
                                       0x0050, 0x0064};
    while (r.pb_end < 0x60000) {
        const uint32_t kind = u(100);
        if (kind < 3) {   // jump forward over a few words (also into another page)
            const uint32_t to = r.pb_end + 4 * (2 + u(1200));
            r.push(to | 1);
            while (r.pb_end < to) r.push(0xDEAD0000u | u(0xFFFF));
            continue;
        }
        if (kind < 5) {   // call a subroutine placed just behind, return, then skip it
            const uint32_t body = r.pb_end + 8, after = body + 4 * 5;
            r.push(body | 2);
            r.push(after | 1);
            r.push(hdr(0, 0x0300, 3));
            for (int i = 0; i < 3; ++i) r.push(u(1u << 30));
            r.push(0x00020000u);
            continue;
        }
        const uint32_t subch = u(3), cnt = 1 + (u(4) ? u(24) : u(300));
        uint32_t m = kind < 15 ? special[u(sizeof special / sizeof special[0])] : 0x200 + 4 * u(0x780);
        const bool ni = u(4) == 0;
        if (holds_any(m, cnt, ni)) m = 0x300;
        r.push(hdr(subch, m, cnt, ni));
        for (uint32_t i = 0; i < cnt; ++i) r.push(u(0x10000) | (u(16) << 24));
        if (puts && u(6) == 0) puts->push_back(r.pb_end - 4 * u(cnt + 1));
    }
    if (puts) puts->push_back(r.pb_end);
}

TEST(random_streams_match_the_per_word_path_sync) {
    for (uint32_t seed = 1; seed <= 12; ++seed) {
        std::vector<uint32_t> puts;
        { Rig probe(false); random_stream(probe, seed, &puts); }
        // PUT only moves forward in these streams' layout order; keep the sorted, distinct positions.
        std::vector<uint32_t> fwd;
        for (uint32_t p : puts) if (fwd.empty() || p > fwd.back()) fwd.push_back(p);
        differential([&](Rig& r) { random_stream(r, seed, nullptr); }, fwd);
    }
}

TEST(random_streams_match_the_per_word_path_async_small_chunks) {
    for (uint32_t seed = 21; seed <= 24; ++seed) {
        std::vector<uint32_t> puts;
        { Rig probe(false); random_stream(probe, seed, &puts); }
        std::vector<uint32_t> fwd;
        for (uint32_t p : puts) if (fwd.empty() || p > fwd.back()) fwd.push_back(p);
        differential([&](Rig& r) { random_stream(r, seed, nullptr); }, fwd, true, 37 + seed);
    }
}

// MethodRecorder::methods (one update per run) against method() on each in turn: every accessor and the whole ring.
TEST(recorder_bulk_update_equals_per_method) {
    std::mt19937 rng(0x5EED);
    MethodRecorder bulk, one;
    auto same = [&] {
        CHECK(bulk.total() == one.total());
        CHECK(bulk.kelvin() == one.kelvin());
        for (unsigned s = 0; s < 8; ++s) CHECK(bulk.subchannel(s) == one.subchannel(s));
        CHECK(bulk.distinct_methods() == one.distinct_methods());
        const uint64_t k = one.total() < MethodRecorder::kRing ? one.total() : MethodRecorder::kRing;
        for (unsigned i = 0; i < k; ++i) {
            const Nv2aMethod &a = bulk.recent(i), &b = one.recent(i);
            CHECK(a.subchannel == b.subchannel && a.grclass == b.grclass && a.method == b.method && a.param == b.param &&
                  a.non_inc == b.non_inc);
        }
    };
    same();
    bulk.methods(nullptr, 0);   // an empty run changes nothing
    same();
    const std::size_t sizes[] = {1, 2, 7, 63, 64, 255, 256, 257, 300, 1000, 5};
    for (int round = 0; round < 60; ++round) {
        const std::size_t n = round < 11 ? sizes[round] : 1 + rng() % 700;
        std::vector<Nv2aMethod> run(n);
        const bool mixed = rng() & 1;
        const uint32_t sub = rng() & 7, cls = (rng() & 1) ? 0x97 : 0x62;
        for (std::size_t i = 0; i < n; ++i)
            run[i] = Nv2aMethod{mixed ? uint32_t(rng() & 7) : sub, mixed ? ((rng() & 1) ? 0x97u : 0x44u) : cls,
                                uint32_t(rng() & 0x1FFC), uint32_t(rng()), bool(rng() & 1)};
        bulk.methods(run.data(), n);
        for (const Nv2aMethod& m : run) one.method(m);
        same();
        if (round % 7 == 3) {   // interleave single methods with runs
            bulk.method(run[0]);
            one.method(run[0]);
            same();
        }
    }
}

// The flag is off unless set.
TEST(fast_pull_is_off_by_default) {
    Nv2a n;
    CHECK(!n.fast_pull());
    n.set_fast_pull(true);
    CHECK(n.fast_pull());
}

}  // namespace
