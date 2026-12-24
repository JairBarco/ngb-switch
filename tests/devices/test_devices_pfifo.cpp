// SPDX-License-Identifier: GPL-3.0-or-later
// NV2A PFIFO DMA pusher, puller and stub PGRAPH (RENDERER.md section 18.3) on handmade pushbuffers in a synthetic
// guest RAM: method headers (increasing, non-increasing), jump, call/return and their errors, object binding through
// RAMHT with the context-switch interrupt, the reference counter, PFIFO and Kelvin semaphores, the software-method
// NOP interrupt, FLIP_STALL, and the idle status the guest's wait loops read. All values are synthetic.
#include "nv2a.hpp"

#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "../platform/check.hpp"

using namespace ngb::dev;
using namespace ngb::dev::nv2a;

namespace {

// Synthetic layout. RAMIN: RAMHT at 0x10000 (4 KiB), objects at 0x20000, DMA objects at 0x30000.
// Guest RAM: pushbuffer at physical 0x40000, semaphores at 0x80000.
constexpr uint32_t kRamht = 0x10000, kObj = 0x20000, kObj2 = 0x20100, kDmaPb = 0x30000, kDmaSem = 0x30010;
constexpr uint32_t kPbPhys = 0x40000, kSemPhys = 0x80000;
// Small handles: xemu's hash keeps (log2(size) - 1) bits, so only handles that fold below size / 8 fit the table.
constexpr uint32_t kHandleKelvin = 0x97, kHandleOther = 0x62, kHandleSem = 0x15E;

uint32_t hdr(uint32_t subch, uint32_t method, uint32_t count) { return (count << 18) | (subch << 13) | method; }
uint32_t hdr_ni(uint32_t subch, uint32_t method, uint32_t count) { return 0x40000000u | hdr(subch, method, count); }
uint32_t jmp(uint32_t to) { return to | 1; }
uint32_t call(uint32_t to) { return to | 2; }
constexpr uint32_t kRet = 0x00020000;

// NGB_TEST_PUSHER_FAST=1 runs every test with NGB_PUSHER_FAST's runs of plain methods (the Makefile runs this binary
// both ways): the registers, counters and method order the tests check are the same in both modes.
bool fast_all() {
    static const bool on = [] { const char* e = std::getenv("NGB_TEST_PUSHER_FAST"); return e && e[0] == '1'; }();
    return on;
}

struct Rig {
    Nv2a n;
    MethodRecorder rec;
    IrqLatch irq;
    std::vector<uint8_t> ram = std::vector<uint8_t>(1u << 20);
    uint32_t pb_end = 0;  // byte offset of the next pushbuffer word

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
    uint32_t ram32(uint32_t phys) { uint32_t v; std::memcpy(&v, &ram[phys], 4); return v; }
    void set_ram32(uint32_t phys, uint32_t v) { std::memcpy(&ram[phys], &v, 4); }

    // RAMHT entry, written through the PRAMIN window as a driver does. Hash for a 4 KiB table (11-bit fold, channel
    // 0): the table layout of xemu pfifo.c ramht_hash.
    void ramht(uint32_t handle, uint32_t inst, uint32_t engine) {
        uint32_t h = 0;
        for (uint32_t x = handle; x; x >>= 11) h ^= x & 0x7FF;
        w(kPramin + kRamht + h * 8, handle);
        w(kPramin + kRamht + h * 8 + 4, 0x80000000u | (engine << 16) | (inst >> 4));
    }
    void dma(uint32_t inst, uint32_t base, uint32_t limit) {
        w(kPramin + inst, 0x0000003D);  // class: in-memory DMA object, adjust 0
        w(kPramin + inst + 4, limit);
        w(kPramin + inst + 8, base & 0xFFFFF000u);
    }
    // Appends words to the pushbuffer (does not move put).
    void push(std::initializer_list<uint32_t> words) {
        for (uint32_t v : words) {
            set_ram32(kPbPhys + pb_end, v);
            pb_end += 4;
        }
    }
    void put() { w(USER_DMA_PUT, pb_end); }

    explicit Rig(bool context_ok = true) {
        n.set_ram(RamView{&ram, &Rig::map}, uint32_t(ram.size()));
        n.set_method_sink(&rec);
        n.set_fast_pull(fast_all());
        n.set_irq_sink(&irq);
        w(PMC_INTR_EN_0, 1);
        w(PGRAPH_INTR_EN, PGRAPH_INTR_ERROR | PGRAPH_INTR_CONTEXT_SWITCH);
        w(PFIFO_INTR_EN_0, PFIFO_INTR_DMA_PUSHER | PFIFO_INTR_CACHE_ERROR);
        w(PFIFO_RAMHT, (kRamht >> 12) << 4);  // base, 4 KiB
        w(kPramin + kObj, kKelvin);           // object instance word 0: class
        w(kPramin + kObj2, 0x62);
        ramht(kHandleKelvin, kObj, 1);
        ramht(kHandleOther, kObj2, 1);
        ramht(kHandleSem, kDmaSem, 1);
        dma(kDmaPb, kPbPhys, 0xFFFF);
        dma(kDmaSem, kSemPhys, 0xFFF);
        w(PFIFO_CACHE1_DMA_INSTANCE, kDmaPb >> 4);
        w(USER_DMA_GET, 0);
        if (context_ok) {
            w(PGRAPH_CTX_CONTROL, PGRAPH_CTX_CONTROL_CHID_VALID);
            w(PGRAPH_CTX_USER, 0);  // channel 0
        }
        w(PGRAPH_FIFO, PGRAPH_FIFO_ACCESS);
        w(PFIFO_CACHE1_PULL0, PULL0_ACCESS);
        w(PFIFO_CACHE1_DMA_PUSH, DMA_PUSH_ACCESS);
        w(PFIFO_CACHE1_PUSH0, PUSH0_ACCESS);  // last: enables the pusher
    }
    bool drained() { return r(USER_DMA_GET) == r(USER_DMA_PUT) && n.idle(); }
};

TEST(increasing_and_non_increasing_methods_reach_the_sink) {
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin,
            hdr(0, 0x0300, 3), 0x11, 0x22, 0x33,       // increasing: 0x300, 0x304, 0x308
            hdr_ni(0, 0x1818, 2), 0xA0, 0xA1});        // non-increasing: 0x1818 twice
    g.put();
    CHECK(g.drained());
    CHECK(g.n.stats().words == 9 && g.n.stats().methods == 6);
    CHECK(g.rec.total() == 6 && g.rec.kelvin() == 6 && g.rec.subchannel(0) == 6);
    CHECK(g.rec.recent(5).method == 0 && g.rec.recent(5).param == kObj);  // bind carries the instance
    CHECK(g.rec.recent(4).method == 0x300 && g.rec.recent(4).param == 0x11 && !g.rec.recent(4).non_inc);
    CHECK(g.rec.recent(2).method == 0x308 && g.rec.recent(2).param == 0x33);
    CHECK(g.rec.recent(1).method == 0x1818 && g.rec.recent(0).method == 0x1818 && g.rec.recent(0).non_inc);
    CHECK(g.rec.recent(0).param == 0xA1 && g.rec.recent(0).grclass == kKelvin);
    // Idle as the guest's wait loops read it: cache empty, pusher not busy, PGRAPH idle, runout empty.
    CHECK(g.r(PFIFO_CACHE1_STATUS) & CACHE1_STATUS_LOW_MARK);
    CHECK(!(g.r(PFIFO_CACHE1_DMA_PUSH) & DMA_PUSH_STATE_BUSY));
    CHECK(g.r(PGRAPH_STATUS) == 0 && (g.r(PFIFO_RUNOUT_STATUS) & RUNOUT_LOW_MARK));
    CHECK(!g.irq.asserted(IrqSource::Nv2a));
}

TEST(method_tap_sees_methods_and_maps_dma_objects) {
    // The process-wide tap (ADR 0025, host harness) is attached when RAM is attached and sees every method after the
    // model's own sink; dma_map resolves a DMA object and refuses ranges past its limit.
    struct Tap final : MethodTap {
        Nv2a* attached = nullptr;
        unsigned n = 0;
        void attach(Nv2a& m) override { attached = &m; }
        void method(const Nv2aMethod&) override { ++n; }
    } tap;
    set_method_tap(&tap);
    {
        Rig g;
        CHECK(tap.attached == &g.n);
        g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, 0x0300, 2), 1, 2});
        g.put();
        CHECK(g.drained() && tap.n == 3 && g.rec.total() == 3);
        g.set_ram32(kSemPhys + 8, 0xC0FFEE);
        const uint8_t* p = g.n.dma_map(kDmaSem, 8, 4);
        uint32_t v = 0;
        if (p) std::memcpy(&v, p, 4);
        CHECK(p != nullptr && v == 0xC0FFEE);
        CHECK(g.n.dma_map(kDmaSem, 0xFFE, 4) == nullptr);  // crosses the 0xFFF limit
        CHECK(g.n.dma_map(kDmaSem, 0, 0) == nullptr);
    }
    set_method_tap(nullptr);
    CHECK(method_tap() == nullptr);
}

TEST(methods_split_across_kicks_and_subchannels) {
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(3, M_SET_OBJECT, 1), kHandleOther, hdr(3, 0x0304, 2), 7});
    g.put();  // stops in the middle of a two-word method
    CHECK(g.drained() && g.rec.total() == 3);
    g.push({8});
    g.put();
    CHECK(g.drained() && g.rec.total() == 4);
    CHECK(g.rec.recent(0).subchannel == 3 && g.rec.recent(0).method == 0x308 && g.rec.recent(0).param == 8);
    CHECK(g.rec.recent(0).grclass == 0x62 && g.rec.subchannel(3) == 3);
    CHECK((g.r(PFIFO_CACHE1_ENGINE) >> 12 & 3) == 1);  // subchannel 3 bound to the graphics engine
}

// RC12 section 8: pgraph_method copies a subchannel's cached context into CTX_SWITCH1..5 only when the subchannel
// changes. The registers must still read as if it copied on every method: switching subchannels, rebinding one, and a
// guest write to a CTX_CACHE1 / CTX_SWITCH1 word in between each show up on the next method.
TEST(ctx_switch_follows_subchannel_rebind_and_register_writes) {
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(1, M_SET_OBJECT, 1), kHandleOther});
    g.put();
    CHECK(g.drained());
    auto method_on = [&](uint32_t subch) {
        g.push({hdr(subch, 0x0304, 1), 1});
        g.put();
        CHECK(g.drained());
        return g.r(PGRAPH_CTX_SWITCH1) & 0xFF;
    };
    CHECK(method_on(0) == kKelvin);
    CHECK(method_on(0) == kKelvin);
    CHECK(method_on(1) == 0x62);
    CHECK(method_on(0) == kKelvin);
    // The guest overwrites subchannel 0's cached class word: the next subchannel-0 method copies it.
    g.w(PGRAPH_CTX_CACHE1 + 4 * 0, 0x1234);
    CHECK(method_on(0) == 0x34);
    // The guest overwrites CTX_SWITCH1 itself: the next method restores it from the cache.
    g.w(PGRAPH_CTX_CACHE1 + 4 * 0, kKelvin);
    CHECK(method_on(0) == kKelvin);
    g.w(PGRAPH_CTX_SWITCH1, 0x55);
    CHECK(method_on(0) == kKelvin);
    // Rebinding subchannel 0 to the other object.
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleOther});
    g.put();
    CHECK(g.drained());
    CHECK(method_on(0) == 0x62);
    for (uint32_t i = 1; i < 5; ++i)   // the other four words follow the cache too
        CHECK(g.r(PGRAPH_CTX_SWITCH1 + 4 * i) == g.r(PGRAPH_CTX_CACHE1 + 0x20 * i + 4 * 0));
}

TEST(jump_call_and_return) {
    Rig g;
    // 0x000: jump 0x100 | 0x100: call 0x200; method; jump 0x300 | 0x200: method; return | 0x300: (put)
    g.push({jmp(0x100)});
    g.pb_end = 0x100;
    g.push({call(0x200), hdr(0, 0x0400, 1), 2, jmp(0x300)});
    g.pb_end = 0x200;
    g.push({hdr(0, 0x0500, 1), 1, kRet});
    g.pb_end = 0x300;
    g.put();
    CHECK(g.drained());
    const Nv2aStats s = g.n.stats();
    CHECK(s.jumps == 2 && s.calls == 1 && s.returns == 1 && s.pusher_errors == 0);
    CHECK(g.rec.total() == 2 && g.rec.recent(1).method == 0x500 && g.rec.recent(0).method == 0x400);
    CHECK((g.r(PFIFO_CACHE1_DMA_SUBROUTINE) & 1) == 0);
    CHECK(g.r(PFIFO_CACHE1_DMA_GET_JMP_SHADOW) == 0x110);  // address after the last jump word
}

TEST(nested_call_and_stray_return_suspend_the_pusher) {
    {
        Rig g;
        g.push({call(0x100)});
        g.pb_end = 0x100;
        g.push({call(0x200)});  // second level: CALL error
        g.put();
        CHECK(g.n.stats().pusher_errors == 1);
        CHECK((g.r(PFIFO_CACHE1_DMA_STATE) >> DMA_STATE_ERROR_SHIFT) == kErrCall);
        CHECK(g.r(PFIFO_CACHE1_DMA_PUSH) & DMA_PUSH_STATUS_SUSPENDED);
        CHECK(g.r(PFIFO_INTR_0) & PFIFO_INTR_DMA_PUSHER);
        CHECK(g.irq.asserted(IrqSource::Nv2a) && (g.r(PMC_INTR_0) & PMC_INTR_PFIFO));
        CHECK(g.r(USER_DMA_GET) != g.r(USER_DMA_PUT));
    }
    {
        Rig g;
        g.push({kRet});
        g.put();
        CHECK((g.r(PFIFO_CACHE1_DMA_STATE) >> DMA_STATE_ERROR_SHIFT) == kErrReturn);
    }
    {
        Rig g;
        g.push({0x00030000u});  // reserved command form
        g.put();
        CHECK((g.r(PFIFO_CACHE1_DMA_STATE) >> DMA_STATE_ERROR_SHIFT) == kErrReservedCmd);
    }
    {
        Rig g;
        g.push({jmp(0x20000)});  // beyond the DMA object's limit
        g.put();
        CHECK((g.r(PFIFO_CACHE1_DMA_STATE) >> DMA_STATE_ERROR_SHIFT) == kErrProtection);
    }
}

TEST(jump_to_self_and_out_of_range_put_terminate) {
    {
        Rig g;
        g.push({jmp(0)});  // jump to itself while get != put: bounded by the per-run word cap, no hang
        g.pb_end = 0x10;
        g.put();
        CHECK(g.n.stats().jumps > 0 && g.n.stats().pusher_errors == 0);
        CHECK(g.r(USER_DMA_GET) == 0);
    }
    {
        Rig g;
        g.push({hdr(0, 0x0400, 1), 1});
        g.w(USER_DMA_PUT, 0x20000);  // put beyond the DMA object's limit: get runs off the end, protection error
        CHECK((g.r(PFIFO_CACHE1_DMA_STATE) >> DMA_STATE_ERROR_SHIFT) == kErrProtection);
    }
}

TEST(reference_counter_reports_progress) {
    Rig g;
    g.push({hdr(0, M_REF_CNT, 1), 1});
    g.put();
    CHECK(g.r(USER_REF) == 1 && g.r(PFIFO_CACHE1_REF) == 1);
    // A guest that waits for "ref >= N, then idle" sees both after each batch.
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, 0x0300, 1), 5, hdr(0, M_REF_CNT, 1), 2});
    g.put();
    CHECK(g.r(USER_REF) == 2 && g.drained() && g.n.stats().ref_writes == 2);
}

TEST(semaphores_release_and_acquire) {
    Rig g;
    // PFIFO old-style semaphore: release writes the value; acquire waits for it.
    g.push({hdr(0, M_DMA_SEMAPHORE, 1), kHandleSem, hdr(0, M_SEMAPHORE_OFFSET, 1), 0x10,
            hdr(0, M_SEMAPHORE_RELEASE, 1), 0x1234, hdr(0, M_SEMAPHORE_ACQUIRE, 1), 0x99,
            hdr(0, M_REF_CNT, 1), 7});
    g.put();
    CHECK(g.ram32(kSemPhys + 0x10) == 0x1234);
    CHECK(!g.drained() && g.r(USER_REF) == 0);  // waiting on the acquire
    CHECK(g.r(PFIFO_CACHE1_DMA_PUSH) & DMA_PUSH_ACQUIRE);
    CHECK(!(g.r(PFIFO_CACHE1_STATUS) & CACHE1_STATUS_LOW_MARK));
    g.set_ram32(kSemPhys + 0x10, 0x99);  // the CPU releases it
    g.put();                             // any kick retries
    CHECK(g.drained() && g.r(USER_REF) == 7);
    // Kelvin back-end semaphore (what a D3D fence uses on NV2A).
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, K_SET_CONTEXT_DMA_SEMAPHORE, 1), kHandleSem,
            hdr(0, K_SET_SEMAPHORE_OFFSET, 1), 0x20, hdr(0, K_BACK_END_WRITE_SEMAPHORE_RELEASE, 1), 0xCAFE});
    g.put();
    CHECK(g.drained() && g.ram32(kSemPhys + 0x20) == 0xCAFE);
    CHECK(g.n.stats().semaphore_releases == 2);
}

TEST(software_method_nop_raises_pgraph_error_and_waits) {
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, K_NO_OPERATION, 1), 0, hdr(0, K_NO_OPERATION, 1), 0x55,
            hdr(0, 0x0300, 1), 9});
    g.put();
    CHECK(g.n.stats().sw_methods == 1);  // NOP 0 is a plain no-op
    CHECK(g.r(PGRAPH_INTR) & PGRAPH_INTR_ERROR);
    CHECK(g.irq.asserted(IrqSource::Nv2a) && (g.r(PMC_INTR_0) & PMC_INTR_PGRAPH));
    CHECK((g.r(PGRAPH_TRAPPED_ADDR) & 0x1FFF) == K_NO_OPERATION && ((g.r(PGRAPH_TRAPPED_ADDR) >> 16) & 7) == 0);
    CHECK(g.r(PGRAPH_TRAPPED_DATA_LOW) == 0x55 && g.r(PGRAPH_NSOURCE) == PGRAPH_NSOURCE_NOTIFICATION);
    CHECK(!g.drained() && g.rec.recent(0).method == K_NO_OPERATION);  // the method after it waits
    g.w(PGRAPH_INTR, PGRAPH_INTR_ERROR);  // the guest's ISR acknowledges
    CHECK(g.drained() && g.rec.recent(0).method == 0x300 && !g.irq.asserted(IrqSource::Nv2a));
}

// The clear values land in their PGRAPH registers, so a software-method handler can read the values the pushbuffer
// set just before the trapping NOP (synthetic values).
TEST(clear_values_reach_pgraph_registers_before_a_software_method) {
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, K_SET_ZSTENCIL_CLEAR_VALUE, 2), 0x00112233, 0x44556677,
            hdr(0, K_NO_OPERATION, 1), 0x8});
    g.put();
    CHECK(g.r(PGRAPH_ZSTENCILCLEARVALUE) == 0x00112233 && g.r(PGRAPH_COLORCLEARVALUE) == 0x44556677);
    CHECK(g.n.stats().sw_methods == 1 && g.r(PGRAPH_TRAPPED_DATA_LOW) == 0x8);
}

TEST(object_bind_raises_context_switch_until_the_guest_loads_the_channel) {
    Rig g(false);
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, 0x0300, 1), 1});
    g.put();
    CHECK(g.n.stats().ctx_switches == 1 && g.rec.total() == 0);
    CHECK((g.r(PGRAPH_INTR) & PGRAPH_INTR_CONTEXT_SWITCH) && g.irq.asserted(IrqSource::Nv2a));
    CHECK(((g.r(PGRAPH_TRAPPED_ADDR) >> 20) & 0x1F) == 0);  // channel being switched to
    // The ISR loads channel 0 into PGRAPH and acknowledges; the bind is retried and goes through.
    g.w(PGRAPH_CTX_USER, 0);
    g.w(PGRAPH_CTX_CONTROL, PGRAPH_CTX_CONTROL_CHID_VALID);
    g.w(PGRAPH_INTR, PGRAPH_INTR_CONTEXT_SWITCH);
    CHECK(g.drained() && g.rec.total() == 2);
}

TEST(unknown_handle_reports_cache_error) {
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), 0x12345678});
    g.put();
    CHECK(g.drained() && (g.r(PFIFO_INTR_0) & PFIFO_INTR_CACHE_ERROR) && g.rec.total() == 0);
}

TEST(flip_stall_waits_for_the_read_counter) {
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin, hdr(0, K_SET_FLIP_MODULO, 1), 3, hdr(0, K_SET_FLIP_READ, 1), 0,
            hdr(0, K_SET_FLIP_WRITE, 1), 1, hdr(0, K_FLIP_INCREMENT_WRITE, 1), 0, hdr(0, K_FLIP_STALL, 1), 0,
            hdr(0, 0x0300, 1), 1});
    g.put();
    CHECK(((g.r(PGRAPH_SURFACE) >> 20) & 7) == 2 && g.n.stats().flips == 1);
    // Read 0, write 2: FLIP_STALL completes at once (xemu: done while read != write).
    CHECK(g.drained());
    g.push({hdr(0, K_SET_FLIP_READ, 1), 2, hdr(0, K_FLIP_STALL, 1), 0, hdr(0, 0x0304, 1), 1});
    g.put();
    CHECK(!g.drained() && g.rec.recent(0).method == K_FLIP_STALL);
    g.w(PGRAPH_INCREMENT, 2);  // vblank handler: read counter 2 -> 0 (modulo 3)
    CHECK(g.drained() && g.rec.recent(0).method == 0x304);
    CHECK(((g.r(PGRAPH_SURFACE) >> 24) & 7) == 0);
}

TEST(pusher_waits_for_access_bits) {
    Rig g;
    g.w(PGRAPH_FIFO, 0);  // PGRAPH refuses FIFO access
    g.push({hdr(0, M_REF_CNT, 1), 3});
    g.put();
    CHECK(g.r(USER_DMA_GET) == 0 && (g.r(PFIFO_CACHE1_DMA_PUSH) & DMA_PUSH_STATE_BUSY));
    g.w(PGRAPH_FIFO, PGRAPH_FIFO_ACCESS);
    CHECK(g.drained() && g.r(USER_REF) == 3);
    g.w(PFIFO_CACHE1_PUSH0, 0);  // pusher off
    g.push({hdr(0, M_REF_CNT, 1), 4});
    g.put();
    CHECK(g.r(USER_REF) == 3);
    g.w(PFIFO_CACHE1_PUSH0, PUSH0_ACCESS);  // any PFIFO write kicks
    CHECK(g.drained() && g.r(USER_REF) == 4);
}

TEST(ramin_pfb_and_pcrtc_registers) {
    Rig g;
    g.w(kPramin + 0x1234 * 4, 0xDEADBEEF);
    CHECK(g.r(kPramin + 0x1234 * 4) == 0xDEADBEEF && g.n.reg(kPramin + 0x1234 * 4) == 0xDEADBEEF);
    g.w(kPfb + 0x240, 0x00ABC001);  // a tile register reads back
    CHECK(g.r(kPfb + 0x240) == 0x00ABC001);
    CHECK(g.r(PFB_CSTATUS) == (1u << 20) && g.r(PFB_WBC) == 0);
    g.w(PCRTC_START, 0x00100000);
    CHECK(g.r(PCRTC_START) == 0x00100000);
    const uint32_t a = g.r(PCRTC_RASTER), b = g.r(PCRTC_RASTER);
    CHECK(a != b);
}

TEST(pusher_reads_across_pages_and_up_to_the_dma_limit) {
    // The pusher reads the pushbuffer one 4 KiB page at a time (one RAM-view lookup per page): methods that straddle
    // page boundaries, a jump back into an earlier page, and a DMA limit that ends inside a page must give exactly
    // the per-word result.
    Rig g;
    g.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
    while (g.pb_end < 0x1000 - 8) g.push({0});  // NOPs (method 0, count 0) up to the page end
    g.push({hdr(0, 0x0300, 4), 0x11, 0x22, 0x33, 0x44});  // header and data cross into the second page
    g.put();
    CHECK(g.drained());
    CHECK(g.rec.recent(0).method == 0x030C && g.rec.recent(0).param == 0x44);
    CHECK(g.rec.recent(3).method == 0x0300 && g.rec.recent(3).param == 0x11);
    const uint64_t words = g.n.stats().words, methods = g.n.stats().methods;
    CHECK(words == g.pb_end / 4 && methods == 5);
    // Jump back to a word of the first page that was rewritten after the pusher read that page.
    const uint32_t back = 0x0800;
    g.set_ram32(kPbPhys + back, hdr(0, 0x0400, 1));
    g.set_ram32(kPbPhys + back + 4, 0x55);
    g.set_ram32(kPbPhys + back + 8, jmp(g.pb_end + 4));
    g.push({jmp(back)});  // at the old end; the jump at back + 8 returns right after it, to the new end
    g.put();
    CHECK(g.drained());
    CHECK(g.rec.recent(0).method == 0x0400 && g.rec.recent(0).param == 0x55);
    CHECK(g.n.stats().methods == methods + 1 && g.n.stats().words == words + 4);

    // DMA limit 0x1005 (inside the second page): words up to offset 0x1004 are read, the next one is a protection
    // error, as with the per-word check.
    Rig h;
    h.dma(kDmaPb, kPbPhys, 0x1005);
    h.push({hdr(0, M_SET_OBJECT, 1), kHandleKelvin});
    while (h.pb_end < 0x1000) h.push({0});
    h.push({hdr(0, 0x0300, 2), 0x66, 0x77});  // the header at 0x1000 and the first data word at 0x1004 are in range
    h.put();
    CHECK(h.rec.recent(0).method == 0x0300 && h.rec.recent(0).param == 0x66);
    CHECK(h.r(USER_DMA_GET) == 0x1008);
    CHECK((h.r(PFIFO_CACHE1_DMA_STATE) >> DMA_STATE_ERROR_SHIFT) == kErrProtection);
}

}  // namespace
