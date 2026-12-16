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
