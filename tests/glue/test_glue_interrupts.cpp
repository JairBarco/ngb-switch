// SPDX-License-Identifier: GPL-3.0-or-later
// Device interrupts end to end on the real scheduler (KSHIM_SCHED_GLUE.md sections 5a/5b): the NV2A model's line
// (src/devices) -> SchedAdapter::set_line -> the guest ISR connected with KeConnectInterrupt, run at a scheduler
// service point -> the KDPC it queued -> a guest thread woken by that DPC. Plus disconnect, masking, the storm guard,
// latched mode and the 60 Hz vblank timer under replay. Guest code is synthetic (C++ lambdas at fake guest VAs);
// guest MMIO stores are modelled by calling the device's bus callbacks, as the MMIO slow path or fault handler would.
#include <string>
#include <vector>

#include "glue_test.hpp"
#include "nv2a.hpp"
#include "trace.hpp"
#include "vblank.hpp"

using namespace gt;
using ngb::dev::Nv2a;
namespace nv = ngb::dev::nv2a;

namespace {

uint32_t mmio_rd(Nv2a& g, uint32_t off) {
    uint64_t v = 0;
    Nv2a::mmio_read(&g, off, 4, v);
    return static_cast<uint32_t>(v);
}
void mmio_wr(Nv2a& g, uint32_t off, uint32_t v) { Nv2a::mmio_write(&g, off, 4, v); }

constexpr uint32_t kNv2aLevel = 3;  // GPU IRQ (Cxbx-Reloaded IRQNames, (1))

// A guest "driver" for the NV2A vblank: KINTERRUPT + KDPC + a synchronization KEVENT the DPC sets.
struct Driver {
    Env& e;
    Nv2a& gpu;
    uint32_t intr = 0, dpc = 0, ev = 0, irql_va = 0, isr_va = 0, dpc_va = 0;
    uint8_t irql = 0;
    bool ack = true;           // the ISR acknowledges PCRTC (write-1-to-clear)
    uint32_t isr_calls = 0, dpc_calls = 0;
    std::vector<int64_t> isr_ns;

    Driver(Env& env, Nv2a& g) : e(env), gpu(g) {
        intr = e.buf(0x70);
        dpc = e.buf(0x20);
        ev = e.buf(0x10);
        irql_va = e.buf(4);
        isr_va = e.g.add([this](ngb_guest_ctx& ctx, const uint32_t* a, uint32_t n) -> uint32_t {
            ++isr_calls;
            isr_ns.push_back(e.s.now_ns());
            CHECK(n == 2 && a[0] == intr && a[1] == 0x1234);  // (Interrupt, ServiceContext)
            CHECK(ctx.kind == 1 && &ctx == e.a.dpc_context());
            // Its own KPCR block (fs), with KPCR.Irql = the ISR's IRQL, below the stack top and above esp.
            CHECK(ctx.fs_base && ctx.fs_base < ctx.stack_base && ctx.esp <= ctx.fs_base);
            CHECK(e.k.mem.rd32(ctx.fs_base + 0x1C) == ctx.fs_base && e.k.mem.rd32(ctx.fs_base) == 0xFFFFFFFFu);
            CHECK(e.k.mem.rd8(ctx.fs_base + 0x24) == e.k.KeGetCurrentIrql());
            e.note("isr irql=" + std::to_string(e.k.KeGetCurrentIrql()) + " in_dpc=" +
                   std::to_string(e.k.KeIsExecutingDpc()) + " pmc=" + ngb::kshim::hex32(mmio_rd(gpu, nv::PMC_INTR_0)));
            if (!(mmio_rd(gpu, nv::PMC_INTR_0) & nv::PMC_INTR_PCRTC)) return 0;  // not ours
            if (ack) mmio_wr(gpu, nv::PCRTC_INTR_0, nv::PCRTC_INTR_VBLANK);
            e.note("isr queued=" + std::to_string(e.k.KeInsertQueueDpc(dpc, 7, 8)) + " dpcs_run=" +
                   std::to_string(dpc_calls));
            return 1;
        });
        dpc_va = e.g.add([this](ngb_guest_ctx& ctx, const uint32_t* a, uint32_t n) -> uint32_t {
            ++dpc_calls;
            CHECK(ctx.fs_base && e.k.mem.rd8(ctx.fs_base + 0x24) == 2);  // KPCR.Irql: DISPATCH_LEVEL
            CHECK(n == 4 && a[0] == dpc && a[1] == 0x55 && a[2] == 7 && a[3] == 8);
            e.note("dpc irql=" + std::to_string(e.k.KeGetCurrentIrql()) + " in_dpc=" +
                   std::to_string(e.k.KeIsExecutingDpc()));
            e.k.KeSetEvent(ev, 0, 0);
            return 0;
        });
    }
    // Guest set-up, from a guest thread: what a D3D-style init does (vector, KINTERRUPT, DPC, enable bits).
    void init(uint32_t mode = 0) {
        const uint32_t vec = e.k.HalGetInterruptVector(kNv2aLevel, irql_va);
        irql = e.k.mem.rd8(irql_va);
        CHECK(vec == 0x33 && irql == 24);
        e.k.KeInitializeInterrupt(intr, isr_va, 0x1234, vec, irql, mode, 0);
        e.k.KeInitializeDpc(dpc, dpc_va, 0x55);
        e.k.KeInitializeEvent(ev, 1, 0);  // SynchronizationEvent
        mmio_wr(gpu, nv::PCRTC_INTR_EN_0, nv::PCRTC_INTR_VBLANK);
        mmio_wr(gpu, nv::PMC_INTR_EN_0, 1);
    }
    uint32_t wait() { return e.k.KeWaitForSingleObject(ev, 0, 0, 0, 0); }
};

}  // namespace

TEST(isr_runs_at_a_service_point_then_its_dpc_in_order) {
    std::string first;
    uint64_t first_hash = 0;
    FOR_EACH_BACKEND(b) {
        Env e(b);
        Nv2a gpu;
        gpu.set_irq_sink(&e.a.irq_sink());
        Driver d(e, gpu);
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            d.init();
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            CHECK(e.k.KeConnectInterrupt(d.intr) == 0);  // already connected
            e.note("raise");
            gpu.raise_vblank();  // device side, on the guest thread (as the MMIO fault handler would)
            CHECK(e.a.line(kNv2aLevel));
            CHECK(d.isr_calls == 0);  // never from the device's own call: only at a service point
            e.note("wait");
            CHECK(d.wait() == st::WAIT_0);
            e.note("woke isr=" + std::to_string(d.isr_calls) + " dpc=" + std::to_string(d.dpc_calls));
            CHECK(!e.a.line(kNv2aLevel) && !gpu.irq_line());  // acknowledged by the ISR
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            return 0;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(d.isr_calls == 1 && d.dpc_calls == 1);
        const std::string expect = "raise\nwait\nisr irql=24 in_dpc=0 pmc=0x01000000\nisr queued=1 dpcs_run=0\n"
                                   "dpc irql=2 in_dpc=1\nwoke isr=1 dpc=1\n";
        std::string got;
        for (const auto& l : e.log) got += l.substr(l.find(' ') + 1) + "\n";
        CHECK(got == expect);
        if (got != expect) std::printf("%s", e.joined().c_str());
        CHECK(e.a.stats().isrs_run == 1 && e.a.stats().isrs_unclaimed == 0 && e.a.stats().dpcs_run == 1);
        CHECK(e.k.KeGetCurrentIrql() == 0);
        CHECK(e.g.ctx_mismatch == 0 && e.g.bad_calls == 0);
        CHECK(e.fatals.empty() && e.errors.empty());
        // The ISR and the DPC are in the trace, ISR first; same trace on every backend.
        const auto& recs = e.s.trace().records();
        int isr_at = -1, dpc_at = -1;
        for (size_t i = 0; i < recs.size(); ++i) {
            if (recs[i].kind == ngb::sched::TraceKind::Isr && isr_at < 0) isr_at = static_cast<int>(i);
            if (recs[i].kind == ngb::sched::TraceKind::Dpc && dpc_at < 0) dpc_at = static_cast<int>(i);
        }
        CHECK(isr_at >= 0 && dpc_at > isr_at);
        const uint64_t h = ngb::sched::trace_hash(recs);
        if (first.empty()) { first = e.joined(); first_hash = h; }
        CHECK(e.joined() == first && h == first_hash);
    }
}

TEST(disconnect_stops_delivery_and_reconnect_delivers_a_held_line) {
    FOR_EACH_BACKEND(b) {
        Env e(b);
        Nv2a gpu;
        gpu.set_irq_sink(&e.a.irq_sink());
        Driver d(e, gpu);
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            d.init();
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            gpu.raise_vblank();
            CHECK(d.wait() == st::WAIT_0);
            CHECK(d.isr_calls == 1);

            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 0);
            gpu.raise_vblank();  // line rises, nobody is connected
            e.s.yield();         // a service point
            CHECK(d.isr_calls == 1 && e.a.stats().irqs_masked == 1);
            mmio_wr(gpu, nv::PCRTC_INTR_0, nv::PCRTC_INTR_VBLANK);  // the guest acknowledges by polling instead
            gpu.raise_vblank();
            e.s.yield();
            CHECK(d.isr_calls == 1 && e.a.stats().irqs_masked == 2);

            // Line still held (not acknowledged): connecting again delivers it at the next service point.
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            CHECK(d.isr_calls == 1);
            CHECK(d.wait() == st::WAIT_0);
            CHECK(d.isr_calls == 2);

            // HalDisableSystemInterrupt masks without disconnecting; HalEnableSystemInterrupt delivers a held line.
            e.k.HalDisableSystemInterrupt(kNv2aLevel);
            gpu.raise_vblank();
            e.s.yield();
            CHECK(d.isr_calls == 2);
            e.k.HalEnableSystemInterrupt(kNv2aLevel, 0);
            CHECK(d.wait() == st::WAIT_0);
            CHECK(d.isr_calls == 3);

            // The line dropped before the service point (guest acked first): nothing runs (level semantics).
            gpu.raise_vblank();
            mmio_wr(gpu, nv::PCRTC_INTR_0, nv::PCRTC_INTR_VBLANK);
            e.s.yield();
            CHECK(d.isr_calls == 3 && e.a.stats().irqs_spurious == 1);
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            return 0;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(d.dpc_calls == 3);
        CHECK(e.fatals.empty() && e.errors.empty());
    }
}

TEST(level_sensitive_storm_is_bounded_and_latched_mode_runs_once_per_edge) {
    FOR_EACH_BACKEND(b) {
        Env e(b);
        Nv2a gpu;
        gpu.set_irq_sink(&e.a.irq_sink());
        Driver d(e, gpu);
        d.ack = false;  // a broken ISR: claims the interrupt but never acknowledges the device
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            d.init(0);  // LevelSensitive
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            gpu.raise_vblank();
            e.s.yield();
            CHECK(d.isr_calls == SchedAdapter::kStormLimit);
            CHECK(e.a.stats().irq_storms == 1);
            CHECK(e.saw_error("interrupt storm on bus level 3"));
            e.s.yield();
            CHECK(d.isr_calls == SchedAdapter::kStormLimit);  // not re-delivered while the line stays up
            // A new edge (acknowledged, raised again) is a fresh delivery.
            d.ack = true;
            mmio_wr(gpu, nv::PCRTC_INTR_0, nv::PCRTC_INTR_VBLANK);
            gpu.raise_vblank();
            e.s.yield();
            CHECK(d.isr_calls == SchedAdapter::kStormLimit + 1);
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);

            // Latched (edge) mode: one call per rising edge even if the ISR leaves the line asserted.
            d.ack = false;
            e.k.KeInitializeInterrupt(d.intr, d.isr_va, 0x1234, 0x33, 24, 1, 0);
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            gpu.raise_vblank();
            e.s.yield();
            CHECK(d.isr_calls == SchedAdapter::kStormLimit + 2);
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            mmio_wr(gpu, nv::PCRTC_INTR_0, nv::PCRTC_INTR_VBLANK);
            return 0;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(e.a.stats().irq_storms == 1);
        CHECK(e.fatals.empty());
    }
}

// 60 Hz vblank from a scheduler device timer: exact cadence on the simulated clock, ISR -> DPC -> waiting render
// thread every frame, and the same trace and guest log on repeat and on every backend (the replay checker's notion).
TEST(vblank_cadence_holds_under_replay) {
    constexpr int kFrames = 120;
    std::string first_log;
    uint64_t first_hash = 0;
    int runs = 0;
    for (int rep = 0; rep < 2; ++rep) {
        FOR_EACH_BACKEND(b) {
            Env e(b);
            Nv2a gpu;
            gpu.set_irq_sink(&e.a.irq_sink());
            ngb::glue::VblankSource vbl(e.s, gpu);
            Driver d(e, gpu);
            std::vector<int64_t> woke;
            const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
                d.init();
                CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
                CHECK(vbl.start());
                for (int f = 0; f < kFrames; ++f) {
                    CHECK(d.wait() == st::WAIT_0);
                    woke.push_back(e.s.now_ns());
                    e.s.consume(2'000'000);  // 2 ms of "game work" per frame
                }
                vbl.stop();
                CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
                return 0;
            });
            CHECK(r == RunResult::AllExited);
            CHECK(vbl.count() == static_cast<uint64_t>(kFrames) && vbl.skipped() == 0);
            CHECK(d.isr_calls == static_cast<uint32_t>(kFrames) && d.dpc_calls == static_cast<uint32_t>(kFrames));
            CHECK(woke.size() == static_cast<size_t>(kFrames));
            bool exact = true;
            for (int k = 0; k < kFrames && k < static_cast<int>(d.isr_ns.size()); ++k) {
                // ISR k at due time k+1: t0 + floor((k+1) * 1e9 / 60). The thread wakes at the same instant.
                exact = exact && d.isr_ns[k] == vbl.due_ns(k + 1) && woke[k] == d.isr_ns[k];
                if (k) {
                    const int64_t dt = d.isr_ns[k] - d.isr_ns[k - 1];
                    exact = exact && (dt == 16666666 || dt == 16666667);
                }
            }
            CHECK(exact);
            CHECK(d.isr_ns[59] - vbl.due_ns(0) == 1'000'000'000);  // 60 vblanks = exactly 1 s
            CHECK(e.a.stats().irq_storms == 0 && e.a.stats().isrs_unclaimed == 0);
            CHECK(e.fatals.empty() && e.errors.empty());
            const uint64_t h = ngb::sched::trace_hash(e.s.trace().records());
            if (!runs++) { first_log = e.joined(); first_hash = h; }
            CHECK(e.joined() == first_log);
            CHECK(h == first_hash);
        }
    }
    CHECK(runs >= 2);
}

// ---------------------------------------------------------------------------------------------------------------------
// Real-time anchor and the pre-vblank hook (frame pacing, ADR 0031). A fake wall clock that only moves when a vblank
// waits: every vblank waits exactly the guest time since the previous one, the hook runs once per vblank right before
// the line rises, and the guest's own vblank times are unchanged (guest time is never scaled).
// ---------------------------------------------------------------------------------------------------------------------
namespace {
int64_t g_fake_wall = 0;
int64_t fake_wall_now() { return g_fake_wall; }
void fake_sleep(int64_t ns) { g_fake_wall += ns; }
struct HookProbe {
    Nv2a* gpu = nullptr;
    int calls = 0;
    bool before_raise = true;
    uint64_t vblanks_seen = 0;
};
void probe_hook(void* u) {
    HookProbe* p = static_cast<HookProbe*>(u);
    ++p->calls;
    // Runs before this vblank is raised: the model has counted exactly the previous ones.
    p->before_raise = p->before_raise && p->gpu->stats().vblanks == static_cast<uint64_t>(p->calls - 1);
}
}  // namespace

TEST(vblank_realtime_anchor_waits_for_the_wall_clock_and_samples_before_the_line) {
    constexpr int kFrames = 60;
    FOR_EACH_BACKEND(b) {
        Env e(b);
        Nv2a gpu;
        gpu.set_irq_sink(&e.a.irq_sink());
        HookProbe probe;
        probe.gpu = &gpu;
        g_fake_wall = 5'000'000'000;
        ngb::glue::VblankHooks h;
        h.realtime = true;
        h.before = &probe_hook;
        h.user = &probe;
        h.wall_now_ns = &fake_wall_now;
        h.sleep_ns = &fake_sleep;
        ngb::glue::set_vblank_hooks(h);
        const ngb::glue::VblankClock c0 = ngb::glue::vblank_clock();
        ngb::glue::VblankSource vbl(e.s, gpu);
        Driver d(e, gpu);
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            d.init();
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            CHECK(vbl.start());
            for (int f = 0; f < kFrames; ++f) {
                CHECK(d.wait() == st::WAIT_0);
                e.s.consume(3'000'000);  // 3 ms of "game work": the guest is far ahead of the (frozen) wall clock
            }
            vbl.stop();
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            return 0;
        });
        ngb::glue::set_vblank_hooks(ngb::glue::VblankHooks());
        CHECK(r == RunResult::AllExited);
        CHECK(probe.calls == kFrames && probe.before_raise);
        CHECK(vbl.count() == static_cast<uint64_t>(kFrames) && vbl.skipped() == 0);
        bool exact = true;   // guest time untouched: ISR k still at due time k+1
        for (int k = 0; k < kFrames && k < static_cast<int>(d.isr_ns.size()); ++k) exact = exact && d.isr_ns[k] == vbl.due_ns(k + 1);
        CHECK(exact);
        // The first vblank anchors; each later one waited for its guest period: wall advanced by vblank 1 -> 60.
        const ngb::glue::VblankClock c = ngb::glue::vblank_clock();
        CHECK(g_fake_wall - 5'000'000'000 == vbl.due_ns(kFrames) - vbl.due_ns(1));
        CHECK(c.waited_ns - c0.waited_ns == vbl.due_ns(kFrames) - vbl.due_ns(1));
        CHECK(c.reanchors == c0.reanchors);
        CHECK(c.last_wall_ns == g_fake_wall);
        CHECK(c.next_wall_ns - c.last_wall_ns >= 16'666'666 && c.next_wall_ns - c.last_wall_ns <= 16'666'667);
        CHECK(e.fatals.empty() && e.errors.empty());
    }
}

// Determinism (#87): without the game NRO's pacing hooks (host harness, host-boot, every replay test) a vblank never
// reads the wall clock or sleeps, so two runs give the same trace. A wall clock left in the hooks without `realtime`
// or `before` is not consulted either.
namespace {
int g_wall_reads = 0;
int64_t trap_wall_now() { ++g_wall_reads; return 0; }
void trap_sleep(int64_t) { ++g_wall_reads; }
}  // namespace

TEST(vblank_without_pacing_hooks_never_reads_the_wall_clock) {
    uint64_t first_hash = 0;
    int runs = 0;
    for (int rep = 0; rep < 2; ++rep) {
        FOR_EACH_BACKEND(b) {
            Env e(b);
            Nv2a gpu;
            gpu.set_irq_sink(&e.a.irq_sink());
            ngb::glue::VblankHooks h;   // realtime off, no before hook: the deterministic default
            h.wall_now_ns = &trap_wall_now;
            h.sleep_ns = &trap_sleep;
            ngb::glue::set_vblank_hooks(h);
            g_wall_reads = 0;
            ngb::glue::VblankSource vbl(e.s, gpu);
            Driver d(e, gpu);
            const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
                d.init();
                CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
                CHECK(vbl.start());
                for (int f = 0; f < 30; ++f) {
                    CHECK(d.wait() == st::WAIT_0);
                    e.s.consume(3'000'000);
                }
                vbl.stop();
                CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
                return 0;
            });
            ngb::glue::set_vblank_hooks(ngb::glue::VblankHooks());
            CHECK(r == RunResult::AllExited);
            CHECK(g_wall_reads == 0);
            CHECK(ngb::glue::vblank_clock().last_wall_ns == -1 && ngb::glue::vblank_clock().next_wall_ns == -1);
            const uint64_t hash = ngb::sched::trace_hash(e.s.trace().records());
            if (!runs++) first_hash = hash;
            CHECK(hash == first_hash);
        }
    }
    CHECK(runs >= 2);
}

TEST(realtime_anchor_waits_ahead_runs_late_behind_and_never_bursts) {
    ngb::glue::RealtimeAnchor a(33'000'000);
    CHECK(a.wait_ns(0, 1'000) == 0 && a.anchored());               // anchors: guest 0 = wall 1000
    CHECK(a.wait_ns(16'666'667, 1'000) == 16'666'667);              // guest ahead: wait the whole period
    CHECK(a.wait_ns(33'333'333, 1'000 + 33'333'333) == 0);           // on time
    CHECK(a.wait_ns(50'000'000, 1'000 + 60'000'000) == 0);           // 10 ms late: within the lag, keep the anchor
    CHECK(a.reanchors() == 0);
    CHECK(a.wait_ns(66'666'667, 1'000 + 66'666'667 - 2'000'000) == 2'000'000);   // caught up: waits again
    // 100 ms behind (a load, a pause): re-anchored at the current wall time; the next vblank waits a full period,
    // never a burst of zero-wait vblanks to catch the 100 ms up.
    CHECK(a.wait_ns(83'333'333, 1'000 + 183'333'333) == 0);
    CHECK(a.reanchors() == 1);
    CHECK(a.wait_ns(100'000'000, 1'000 + 183'333'333) == 16'666'667);
    a.reset();
    CHECK(!a.anchored());
    // Phase lock (opt-in): a nudge moves every later due time; before the anchor exists it does nothing.
    ngb::glue::RealtimeAnchor b2;
    b2.nudge(5'000'000);
    CHECK(b2.wait_ns(0, 0) == 0);
    CHECK(b2.wait_ns(16'666'667, 0) == 16'666'667);
    b2.nudge(-2'000'000);
    CHECK(b2.wait_ns(33'333'333, 16'666'667) == 33'333'333 - 2'000'000 - 16'666'667);
    b2.nudge(3'000'000);
    CHECK(b2.wall_for(50'000'000) == 50'000'000 + 1'000'000);
}

// ---------------------------------------------------------------------------------------------------------------------
// IRQL at service points (KINT-3, SCHEDULER.md section 4a): an interrupt is delivered only above the current IRQL,
// DPCs and thread switches only below DISPATCH_LEVEL, and what was held back is delivered when the IRQL is lowered.
// ---------------------------------------------------------------------------------------------------------------------
namespace {
constexpr uint8_t kDispatch = 2;

std::string log_tail(const Env& e) {  // the log without the time column
    std::string got;
    for (const auto& l : e.log) got += l.substr(l.find(' ') + 1) + "\n";
    return got;
}
}  // namespace

TEST(irql_holds_an_isr_back_and_lowering_delivers_it) {
    std::string first;
    uint64_t first_hash = 0;
    FOR_EACH_BACKEND(b) {
        Env e(b);
        Nv2a gpu;
        gpu.set_irq_sink(&e.a.irq_sink());
        Driver d(e, gpu);
        const RunResult r = e.boot([&](ngb_guest_ctx& c, const uint32_t*, uint32_t) -> uint32_t {
            d.init();
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            CHECK(e.s.interrupt_irql(kNv2aLevel) == d.irql);  // the vector masks at its KINTERRUPT's IRQL
            // Raised to the ISR's own IRQL (24): its line rises, service points pass, nothing runs.
            CHECK(e.k.KfRaiseIrql(d.irql) == 0);
            CHECK(e.k.mem.rd8(c.fs_base + 0x24) == d.irql);  // the thread's KPCR.Irql follows
            gpu.raise_vblank();
            e.k.KeStallExecutionProcessor(500);
            CHECK(e.s.yield() == 0x40000024);  // no yield at raised IRQL
            e.k.KeQueryInterruptTime();
            CHECK(d.isr_calls == 0 && e.a.line(kNv2aLevel));
            e.note("lower to dispatch");
            e.k.KfLowerIrql(kDispatch);  // 24 > 2: the ISR runs inside this call; its DPC does not
            CHECK(d.isr_calls == 1 && d.dpc_calls == 0);
            e.k.KeStallExecutionProcessor(500);
            CHECK(d.dpc_calls == 0);
            e.note("lower to passive");
            e.k.KfLowerIrql(0);  // the DPC runs inside this call
            CHECK(d.dpc_calls == 1);
            CHECK(e.k.mem.rd8(c.fs_base + 0x24) == 0);
            CHECK(d.wait() == st::WAIT_0);  // already set by the DPC
            // At DISPATCH_LEVEL an interrupt above it is not held back (only its DPC is).
            CHECK(e.k.KeRaiseIrqlToDpcLevel() == 0);
            gpu.raise_vblank();
            e.s.yield();
            CHECK(d.isr_calls == 2 && d.dpc_calls == 1);
            e.k.KfLowerIrql(0);
            CHECK(d.dpc_calls == 2 && d.wait() == st::WAIT_0);
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            return 0;
        });
        CHECK(r == RunResult::AllExited);
        const std::string expect = "lower to dispatch\nisr irql=24 in_dpc=0 pmc=0x01000000\nisr queued=1 dpcs_run=0\n"
                                   "lower to passive\ndpc irql=2 in_dpc=1\n"
                                   "isr irql=24 in_dpc=0 pmc=0x01000000\nisr queued=1 dpcs_run=1\ndpc irql=2 in_dpc=1\n";
        const std::string got = log_tail(e);
        CHECK(got == expect);
        if (got != expect) std::printf("%s", e.joined().c_str());
        const auto& ss = e.s.stats();
        CHECK(ss.irql_deferred_isrs >= 1 && ss.irql_deferred_dpcs >= 1 && ss.irql_lower_services >= 3);
        CHECK(e.k.KeGetCurrentIrql() == 0);
        CHECK(e.g.ctx_mismatch == 0 && e.g.bad_calls == 0 && e.fatals.empty() && e.errors.empty());
        const uint64_t h = ngb::sched::trace_hash(e.s.trace().records());
        if (first.empty()) { first = e.joined(); first_hash = h; }
        CHECK(e.joined() == first && h == first_hash);
    }
}

TEST(irql_dispatch_holds_dpcs_and_thread_switches_until_lowered) {
    std::string first;
    uint64_t first_hash = 0;
    FOR_EACH_BACKEND(b) {
        Env e(b);
        const uint32_t ready = e.buf(0x10), go = e.buf(0x10), dpc = e.buf(0x20);
        const uint32_t dpc_va = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            e.note("dpc irql=" + std::to_string(e.k.KeGetCurrentIrql()));
            return 0;
        });
        const uint32_t hi_va = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            e.k.KeSetPriorityThread(e.k.KeGetCurrentThread(), 20);
            e.k.KeSetEvent(ready, 0, 0);
            CHECK(e.k.KeWaitForSingleObject(go, 0, 0, 0, 0) == st::WAIT_0);
            e.note("high thread irql=" + std::to_string(e.k.KeGetCurrentIrql()));
            return 0;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            e.k.KeInitializeEvent(ready, 1, 0);
            e.k.KeInitializeEvent(go, 1, 0);
            e.k.KeInitializeDpc(dpc, dpc_va, 0);
            uint32_t h = 0;
            CHECK(e.a.start_thread(hi_va, 0, h) == st::SUCCESS);
            CHECK(e.k.KeWaitForSingleObject(ready, 0, 0, 0, 0) == st::WAIT_0);  // the high thread now waits on go
            CHECK(e.k.KeRaiseIrqlToDpcLevel() == 0);
            e.note("raised");
            CHECK(e.k.KeInsertQueueDpc(dpc, 1, 2) == 1);
            e.k.KeSetEvent(go, 0, 0);  // readies a priority-20 thread: no switch at DISPATCH_LEVEL
            e.k.KeStallExecutionProcessor(30'000);  // 30 ms: past a whole quantum
            e.s.yield();
            e.note("still here");
            e.k.KfLowerIrql(0);  // DPC first, then the held-back switch, both inside this call
            e.note("lowered");
            CHECK(e.k.NtClose(h) == st::SUCCESS);
            return 0;
        });
        CHECK(r == RunResult::AllExited);
        const std::string expect = "raised\nstill here\ndpc irql=2\nhigh thread irql=0\nlowered\n";
        const std::string got = log_tail(e);
        CHECK(got == expect);
        if (got != expect) std::printf("%s", e.joined().c_str());
        CHECK(e.s.stats().irql_deferred_switches >= 1 && e.s.stats().irql_deferred_dpcs >= 1);
        CHECK(e.fatals.empty() && e.errors.empty());
        const uint64_t h = ngb::sched::trace_hash(e.s.trace().records());
        if (first.empty()) { first = e.joined(); first_hash = h; }
        CHECK(e.joined() == first && h == first_hash);
    }
}

TEST(synchronize_execution_is_not_interrupted_by_its_own_isr) {
    FOR_EACH_BACKEND(b) {
        Env e(b);
        Nv2a gpu;
        gpu.set_irq_sink(&e.a.irq_sink());
        Driver d(e, gpu);
        e.k.guest_call = [&](uint32_t routine, const uint32_t* a, uint32_t n) {
            return e.g.call(*ngb_guest_cur, routine, a, n);
        };
        uint32_t spins = 0;
        const uint32_t sync_va = e.g.add([&](ngb_guest_ctx&, const uint32_t* a, uint32_t n) -> uint32_t {
            CHECK(n == 1 && a[0] == 0x77);
            CHECK(e.k.KeGetCurrentIrql() == d.irql);
            gpu.raise_vblank();  // the device interrupts while the routine owns its state
            e.k.KeStallExecutionProcessor(100);
            e.s.yield();
            // A spin at the ISR's IRQL waiting for that ISR would hang the console; here each pause returns.
            for (spins = 0; spins < 20 && d.isr_calls == 0; ++spins) CHECK(e.s.spin_wait(100'000) == 0);
            e.note("sync done isr=" + std::to_string(d.isr_calls));
            return 1;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            d.init();
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            CHECK(e.k.KeSynchronizeExecution(d.intr, sync_va, 0x77) == 1);
            e.note("returned isr=" + std::to_string(d.isr_calls));  // delivered on the way out
            CHECK(d.wait() == st::WAIT_0);
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            return 0;
        });
        CHECK(r == RunResult::AllExited);
        CHECK(spins == 20 && d.isr_calls == 1 && d.dpc_calls == 1);
        CHECK(e.s.stats().spin_waits_raised == 20);
        const std::string got = log_tail(e);
        CHECK(got.find("sync done isr=0\nisr irql=24") == 0);
        CHECK(got.find("returned isr=1\n") != std::string::npos);
        CHECK(e.fatals.empty() && e.errors.empty());
    }
}

// Busy-waits at raised IRQL (the #67 spin hook) never block forever: an ISR above the IRQL still ends the spin; a
// spin for a DPC or a lower thread keeps returning (the console would spin too) until the IRQL drops; a blocking wait
// at DISPATCH_LEVEL (a bug check on NT) is logged once and blocks, keeping the thread's IRQL across the switch.
TEST(raised_spin_waits_and_waits_never_deadlock) {
    std::string first;
    uint64_t first_hash = 0;
    FOR_EACH_BACKEND(b) {
        Env e(b);
        Nv2a gpu;
        gpu.set_irq_sink(&e.a.irq_sink());
        ngb::glue::VblankSource vbl(e.s, gpu);
        Driver d(e, gpu);
        const uint32_t dpc = e.buf(0x20), ev = e.buf(0x10);
        uint32_t flag = 0;
        const uint32_t dpc_va = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            flag = 1;
            return 0;
        });
        const uint32_t other_va = e.g.add([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            e.note("other irql=" + std::to_string(e.k.KeGetCurrentIrql()));
            e.k.KeSetEvent(ev, 0, 0);
            return 0;
        });
        const RunResult r = e.boot([&](ngb_guest_ctx&, const uint32_t*, uint32_t) -> uint32_t {
            d.init();
            CHECK(e.k.KeConnectInterrupt(d.intr) == 1);
            e.k.KeInitializeDpc(dpc, dpc_va, 0);
            e.k.KeInitializeEvent(ev, 1, 0);
            CHECK(vbl.start());
            // 1. At DISPATCH_LEVEL, spinning for the vblank ISR (IRQL 24): the device timer still fires.
            e.k.KeRaiseIrqlToDpcLevel();
            uint32_t n = 0;
            while (d.isr_calls == 0 && n < 1000) { e.s.spin_wait(100'000); ++n; }
            e.note("isr while raised: " + std::to_string(d.isr_calls) + " dpc " + std::to_string(d.dpc_calls));
            // 2. Spinning for a DPC at DISPATCH_LEVEL: bounded pauses, the DPC stays queued until the IRQL drops.
            CHECK(e.k.KeInsertQueueDpc(dpc, 0, 0) == 1);
            for (n = 0; n < 50 && !flag; ++n) e.s.spin_wait(100'000);
            e.note("spun " + std::to_string(n) + " flag " + std::to_string(flag));
            e.k.KfLowerIrql(0);
            e.note("lowered flag " + std::to_string(flag) + " dpc " + std::to_string(d.dpc_calls));
            vbl.stop();
            // 3. A blocking wait at DISPATCH_LEVEL for another thread: logged, blocks, resumes at its IRQL.
            uint32_t h = 0;
            CHECK(e.a.start_thread(other_va, 0, h) == st::SUCCESS);
            e.k.KeRaiseIrqlToDpcLevel();
            CHECK(e.k.KeWaitForSingleObject(ev, 0, 0, 0, 0) == st::WAIT_0);
            e.note("woke irql=" + std::to_string(e.k.KeGetCurrentIrql()));
            e.k.KfLowerIrql(0);
            CHECK(e.k.NtClose(h) == st::SUCCESS);
            CHECK(e.k.KeDisconnectInterrupt(d.intr) == 1);
            return 0;
        });
        CHECK(r == RunResult::AllExited);
        const std::string expect = "isr irql=24 in_dpc=0 pmc=0x01000000\nisr queued=1 dpcs_run=0\n"
                                   "isr while raised: 1 dpc 0\nspun 50 flag 0\n";
        const std::string got = log_tail(e);
        CHECK(got.find(expect) == 0);
        if (got.find(expect) != 0) std::printf("%s", e.joined().c_str());
        CHECK(got.find("lowered flag 1 dpc ") != std::string::npos);
        CHECK(got.find("other irql=0\nwoke irql=2\n") != std::string::npos);
        CHECK(e.a.stats().raised_waits == 1 && e.s.stats().raised_blocks == 1);
        CHECK(e.errors.size() == 1 && e.saw_error("blocks at IRQL 2"));
        CHECK(e.s.stats().spin_waits_raised >= 51);
        CHECK(e.fatals.empty());
        const uint64_t h = ngb::sched::trace_hash(e.s.trace().records());
        if (first.empty()) { first = e.joined(); first_hash = h; }
        CHECK(e.joined() == first && h == first_hash);
    }
}
