// SPDX-License-Identifier: GPL-3.0-or-later
// NV2A register model on the MMIO device bus (ADR 0018): PMC, PFIFO, PGRAPH and PCRTC interrupt status/enable
// pairs, a PFIFO DMA pusher and puller that consume the guest's pushbuffer from guest RAM, a stub PGRAPH that
// handles the synchronisation methods (object binding and context switch, software-method NOP, flip
// counters, semaphores, reference counter), instance memory (RAMIN), and the line to the interrupt path. It draws
// nothing: every method reaches a MethodSink, and in this port drawing comes from the D3D hooks (RENDERER.md
// section 4). Design and sources: docs/architecture/RENDERER.md section 18.3.
//
// Facts come from xemu (hw/xbox/nv2a/nv2a_regs.h, nv2a.c, pmc.c, pfifo.c, user.c, pgraph/pgraph.c at
// 9896f073e739; LGPL-2.1-or-later, read for facts only, no code copied) and envytools (docs/hw/fifo/dma-pusher.rst,
// puller.rst; MIT). docs/ATTRIBUTION.md. Labels in comments: (1) single source, (U) unverified.
//
// Threading (ADR 0033). One device lock (SpinLock mu_) guards all model state; every public entry point takes it
// (MMIO reads and writes for the whole access, raise_*, reg, idle, dma_get/put, dma_map in async mode) and private
// helpers assume the caller holds it. Two pusher modes:
//   sync  (default, deterministic): the push-buffer parse runs inside the guest's DMA_PUT (or other unblocking)
//         register write, on the thread executing guest code, exactly as before ADR 0033. The lock is uncontended.
//   async (set_pusher, opt-in, not deterministic): the guest write only rings a doorbell; the model's own pusher thread
//         parses in chunks under the lock. Guest-visible effects follow the rules of ADR 0033 section 3 (GET implies
//         effects, stream order, chunk granularity) and the acquire/release points of section 4.
// raise_*() run on the guest thread (the vblank is a scheduler device timer, KSHIM_SCHED_GLUE.md sections 5 and 8) or
// the pusher thread; update_irq() runs under the lock, so IRQ levels reported to the sink are never reordered.
// IrqSink::set_level, MethodSink::method and MethodTap::method run with the lock held and must not call back into the
// model. Counters are atomic so diagnostics may read them without the lock. The only allocation after construction is
// the pusher thread's own stack.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

#include "access_log.hpp"
#include "irq.hpp"
#include "mmio_bus.hpp"
#include "ram_view.hpp"
#include "spin_lock.hpp"

namespace ngb::dev {

namespace nv2a {
// Block offsets inside the 16 MiB register window (xemu nv2a.c block table, (1)).
constexpr uint32_t kPmc = 0x000000;     // size 0x1000
constexpr uint32_t kPfifo = 0x002000;   // size 0x2000
constexpr uint32_t kPfb = 0x100000;     // size 0x1000
constexpr uint32_t kPgraph = 0x400000;  // size 0x2000
constexpr uint32_t kPcrtc = 0x600000;   // size 0x1000
constexpr uint32_t kPramin = 0x700000;  // size 0x100000 (instance memory window)
constexpr uint32_t kUser = 0x800000;    // size 0x800000, one 64 KiB page per channel (user.c: channel = addr >> 16)
constexpr uint32_t kPfbSize = 0x1000, kPfifoSize = 0x2000, kPgraphSize = 0x2000, kRaminSize = 0x100000;

// Registers, as offsets inside the window (block offset + register offset from nv2a_regs.h, (1)).
constexpr uint32_t PMC_BOOT_0 = kPmc + 0x000;
constexpr uint32_t PMC_INTR_0 = kPmc + 0x100;
constexpr uint32_t PMC_INTR_EN_0 = kPmc + 0x140;
constexpr uint32_t PFIFO_INTR_0 = kPfifo + 0x100;
constexpr uint32_t PFIFO_INTR_EN_0 = kPfifo + 0x140;
constexpr uint32_t PFIFO_RAMHT = kPfifo + 0x210;
constexpr uint32_t PFIFO_RUNOUT_STATUS = kPfifo + 0x400;
constexpr uint32_t PFIFO_MODE = kPfifo + 0x504;
constexpr uint32_t PFIFO_CACHE1_PUSH0 = kPfifo + 0x1200;
constexpr uint32_t PFIFO_CACHE1_PUSH1 = kPfifo + 0x1204;
constexpr uint32_t PFIFO_CACHE1_STATUS = kPfifo + 0x1214;
constexpr uint32_t PFIFO_CACHE1_DMA_PUSH = kPfifo + 0x1220;
constexpr uint32_t PFIFO_CACHE1_DMA_STATE = kPfifo + 0x1228;
constexpr uint32_t PFIFO_CACHE1_DMA_INSTANCE = kPfifo + 0x122C;
constexpr uint32_t PFIFO_CACHE1_DMA_CTL = kPfifo + 0x1230;
constexpr uint32_t PFIFO_CACHE1_DMA_PUT = kPfifo + 0x1240;
constexpr uint32_t PFIFO_CACHE1_DMA_GET = kPfifo + 0x1244;
constexpr uint32_t PFIFO_CACHE1_REF = kPfifo + 0x1248;
constexpr uint32_t PFIFO_CACHE1_DMA_SUBROUTINE = kPfifo + 0x124C;
constexpr uint32_t PFIFO_CACHE1_PULL0 = kPfifo + 0x1250;
constexpr uint32_t PFIFO_CACHE1_PULL1 = kPfifo + 0x1254;
constexpr uint32_t PFIFO_CACHE1_ENGINE = kPfifo + 0x1280;
constexpr uint32_t PFIFO_CACHE1_DMA_DCOUNT = kPfifo + 0x12A0;
constexpr uint32_t PFIFO_CACHE1_DMA_GET_JMP_SHADOW = kPfifo + 0x12A4;
constexpr uint32_t PFIFO_CACHE1_DMA_RSVD_SHADOW = kPfifo + 0x12A8;
constexpr uint32_t PFIFO_CACHE1_DMA_DATA_SHADOW = kPfifo + 0x12AC;
constexpr uint32_t PGRAPH_INTR = kPgraph + 0x100;
constexpr uint32_t PGRAPH_NSOURCE = kPgraph + 0x108;
constexpr uint32_t PGRAPH_INTR_EN = kPgraph + 0x140;
constexpr uint32_t PGRAPH_CTX_CONTROL = kPgraph + 0x144;
constexpr uint32_t PGRAPH_CTX_USER = kPgraph + 0x148;
constexpr uint32_t PGRAPH_CTX_SWITCH1 = kPgraph + 0x14C;  // SWITCH1..5 at +0x14C..+0x15C
constexpr uint32_t PGRAPH_CTX_CACHE1 = kPgraph + 0x160;   // CACHE1..5 at +0x160/+0x180/+0x1A0/+0x1C0/+0x1E0, x8
constexpr uint32_t PGRAPH_STATUS = kPgraph + 0x700;       // envytools nv10 PGRAPH STATUS; 0 = idle (U)
constexpr uint32_t PGRAPH_TRAPPED_ADDR = kPgraph + 0x704;
constexpr uint32_t PGRAPH_TRAPPED_DATA_LOW = kPgraph + 0x708;
// Clear values: kept in PGRAPH registers, where the guest's software-method handler reads them back (the XDK uses
// them to pass a callback and its context with a software-method NOP). xemu nv2a_regs.h / pgraph.c, (1).
constexpr uint32_t PGRAPH_COLORCLEARVALUE = kPgraph + 0x186C;
constexpr uint32_t PGRAPH_ZSTENCILCLEARVALUE = kPgraph + 0x1A88;
constexpr uint32_t PGRAPH_SURFACE = kPgraph + 0x710;
constexpr uint32_t PGRAPH_PATT_COLOR0 = kPgraph + 0xB10;  // NV04 pattern colour 0 (xemu nv2a_regs.h NV_PGRAPH_PATT_COLOR0, (1))
constexpr uint32_t PGRAPH_INCREMENT = kPgraph + 0x71C;
constexpr uint32_t PGRAPH_FIFO = kPgraph + 0x720;
constexpr uint32_t PGRAPH_SEMAPHOREOFFSET = kPgraph + 0x19A0;
constexpr uint32_t PCRTC_INTR_0 = kPcrtc + 0x100;
constexpr uint32_t PCRTC_INTR_EN_0 = kPcrtc + 0x140;
constexpr uint32_t PCRTC_START = kPcrtc + 0x800;   // scan-out start address (stored)
constexpr uint32_t PCRTC_RASTER = kPcrtc + 0x808;  // current scan line; xemu returns a counter that advances per read
constexpr uint32_t PFB_CSTATUS = kPfb + 0x20C;     // memory size in bytes
constexpr uint32_t PFB_WBC = kPfb + 0x410;         // write-back cache; 0 = no flush pending
constexpr uint32_t USER_DMA_PUT = kUser + 0x40;  // channel 0
constexpr uint32_t USER_DMA_GET = kUser + 0x44;
constexpr uint32_t USER_REF = kUser + 0x48;

// PMC_INTR_0 bits (nv2a_regs.h, (1)).
constexpr uint32_t PMC_INTR_PFIFO = 1u << 8;
constexpr uint32_t PMC_INTR_PGRAPH = 1u << 12;
constexpr uint32_t PMC_INTR_PCRTC = 1u << 24;
constexpr uint32_t PCRTC_INTR_VBLANK = 1u << 0;

// PFIFO bits (nv2a_regs.h).
constexpr uint32_t PFIFO_INTR_CACHE_ERROR = 1u << 0;
constexpr uint32_t PFIFO_INTR_DMA_PUSHER = 1u << 12;
constexpr uint32_t PFIFO_INTR_SEMAPHORE = 1u << 20;
constexpr uint32_t RUNOUT_LOW_MARK = 1u << 4;
constexpr uint32_t CACHE1_STATUS_LOW_MARK = 1u << 4;  // cache empty
constexpr uint32_t PUSH0_ACCESS = 1u << 0;
constexpr uint32_t DMA_PUSH_ACCESS = 1u << 0;
constexpr uint32_t DMA_PUSH_STATE_BUSY = 1u << 4;
constexpr uint32_t DMA_PUSH_STATUS_SUSPENDED = 1u << 12;
constexpr uint32_t DMA_PUSH_ACQUIRE = 1u << 16;
constexpr uint32_t DMA_CTL_VALID = 1u << 31;
constexpr uint32_t PULL0_ACCESS = 1u << 0;
// CACHE1_DMA_STATE fields and error codes.
constexpr uint32_t DMA_STATE_NON_INC = 1u << 0;
constexpr uint32_t DMA_STATE_ERROR_SHIFT = 29;
enum PusherError : uint32_t { kErrNone = 0, kErrCall = 1, kErrReturn = 3, kErrReservedCmd = 4, kErrProtection = 6 };

// PGRAPH bits (nv2a_regs.h).
constexpr uint32_t PGRAPH_INTR_NOTIFY = 1u << 0;
constexpr uint32_t PGRAPH_INTR_CONTEXT_SWITCH = 1u << 12;
constexpr uint32_t PGRAPH_INTR_ERROR = 1u << 20;
constexpr uint32_t PGRAPH_NSOURCE_NOTIFICATION = 1u << 0;
constexpr uint32_t PGRAPH_CTX_CONTROL_CHID_VALID = 1u << 16;
constexpr uint32_t PGRAPH_FIFO_ACCESS = 1u << 0;

// Puller built-in methods (envytools puller.rst: NV10+ REF_CNT, NV1A+ old-style semaphores).
constexpr uint32_t M_SET_OBJECT = 0x0000;
constexpr uint32_t M_REF_CNT = 0x0050;
constexpr uint32_t M_DMA_SEMAPHORE = 0x0060;
constexpr uint32_t M_SEMAPHORE_OFFSET = 0x0064;
constexpr uint32_t M_SEMAPHORE_ACQUIRE = 0x0068;
constexpr uint32_t M_SEMAPHORE_RELEASE = 0x006C;

// Kelvin (class 0x97) methods the stub PGRAPH acts on (nv2a_regs.h).
constexpr uint32_t kPattern = 0x44;        // NV04 pattern; SET_COLOR0 (0x310) is the one method the stub PGRAPH acts on
constexpr uint32_t PAT_SET_COLOR0 = 0x0310;
constexpr uint32_t kKelvin = 0x97;
constexpr uint32_t K_NO_OPERATION = 0x0100;
constexpr uint32_t K_WAIT_FOR_IDLE = 0x0110;
constexpr uint32_t K_SET_FLIP_READ = 0x0120;
constexpr uint32_t K_SET_FLIP_WRITE = 0x0124;
constexpr uint32_t K_SET_FLIP_MODULO = 0x0128;
constexpr uint32_t K_FLIP_INCREMENT_WRITE = 0x012C;
constexpr uint32_t K_FLIP_STALL = 0x0130;
constexpr uint32_t K_SET_CONTEXT_DMA_SEMAPHORE = 0x01A4;
constexpr uint32_t K_SET_SEMAPHORE_OFFSET = 0x1D6C;
constexpr uint32_t K_BACK_END_WRITE_SEMAPHORE_RELEASE = 0x1D70;
constexpr uint32_t K_SET_ZSTENCIL_CLEAR_VALUE = 0x1D8C;
constexpr uint32_t K_SET_COLOR_CLEAR_VALUE = 0x1D90;

// PMC_BOOT_0 reset value: "chipset and stepping: NV2A, A03, Rev 0" (xemu pmc.c, (1)).
constexpr uint32_t kBoot0 = 0x02A000A3;
}  // namespace nv2a

// Legacy pushbuffer seam, used only while no RamView is attached: receives [get, put) on each put write and
// returns the new get. With no sink either, the model drains (get = put).
class PushbufferSink {
public:
    virtual ~PushbufferSink() = default;
    virtual uint32_t kick(uint32_t get, uint32_t put) = 0;
};

// One method as the puller hands it to an engine (after the RAMHT lookup for object parameters).
struct Nv2aMethod {
    uint32_t subchannel;  // 0..7
    uint32_t grclass;     // graphics class bound to the subchannel (0 if none)
    uint32_t method;      // byte offset, 0x0000..0x1FFC
    uint32_t param;
    bool non_inc;
};

// Receives every method the puller executes (puller built-ins included). Called from the MMIO callback: no
// blocking, no allocation. The planned gfx consumer records and hands work to the render thread.
class MethodSink {
public:
    virtual ~MethodSink() = default;
    virtual void method(const Nv2aMethod& m) = 0;
    // A run of `n` methods in pusher order (NGB_PUSHER_FAST hands a method header's data words over in one call). Must
    // behave exactly like method() on each in turn; the default does that.
    virtual void methods(const Nv2aMethod* m, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) method(m[i]);
    }
};

// Fixed-size recorder: counts and a ring of recent methods (tests and the host harness's counts).
class MethodRecorder final : public MethodSink {
public:
    static constexpr unsigned kRing = 256;
    void method(const Nv2aMethod& m) override { record(m); }
    // A run of methods in one update (RC13 C1 follow-up): the same state as record() on each in turn. Only the last
    // kRing methods reach the ring, the per-subchannel and Kelvin counts are summed in locals, and the distinct-method
    // bitmap is set without a branch (distinct_methods() counts its bits when read, diagnostics only).
    void methods(const Nv2aMethod* m, std::size_t n) override {
        if (n == 0) return;
        const std::size_t first = n > kRing ? n - kRing : 0;
        for (std::size_t i = first; i < n; ++i) ring_[(total_ + i) % kRing] = m[i];
        uint64_t sub[8] = {}, kel = 0;
        for (std::size_t i = 0; i < n; ++i) {
            ++sub[m[i].subchannel & 7];
            kel += m[i].grclass == nv2a::kKelvin;
            const uint32_t k = (m[i].method >> 2) & 0x7FF;
            seen_[k >> 5] |= 1u << (k & 31);
        }
        for (unsigned s = 0; s < 8; ++s) per_subch_[s] += sub[s];
        kelvin_ += kel;
        total_ += n;
    }
    uint64_t total() const { return total_; }
    uint64_t kelvin() const { return kelvin_; }
    uint64_t subchannel(unsigned s) const { return per_subch_[s & 7]; }
    unsigned distinct_methods() const {
        unsigned d = 0;
        for (uint32_t w : seen_) d += unsigned(__builtin_popcount(w));
        return d;
    }
    // k-th most recent (0 = newest); valid for k < min(total, kRing).
    const Nv2aMethod& recent(unsigned k) const { return ring_[(total_ - 1 - k) % kRing]; }

private:
    void record(const Nv2aMethod& m) {
        ring_[total_ % kRing] = m;
        ++total_;
        ++per_subch_[m.subchannel & 7];
        if (m.grclass == nv2a::kKelvin) ++kelvin_;
        const uint32_t i = (m.method >> 2) & 0x7FF;
        seen_[i >> 5] |= 1u << (i & 31);
    }
    Nv2aMethod ring_[kRing] = {};
    uint64_t total_ = 0, kelvin_ = 0, per_subch_[8] = {};
    uint32_t seen_[64] = {};
};

class Nv2a;

// Process-wide observer (host harness only, tools/host-boot --frames): every Nv2a with guest RAM attached also hands
// each executed method to the tap, after its own sink. attach() runs inside set_ram(), so the tap can read guest
// memory through the model's DMA objects (Nv2a::dma_map). Set before the model is used; null removes it. Same
// thread and allocation rules as MethodSink.
//
// ADR 0033, async pusher: the pusher thread calls reserve() before each chunk (outside the device lock), so method()
// never blocks while the lock is held, and after_flip() after a chunk that executed FLIP_INCREMENT_WRITE (also outside
// the lock). set_deferred_flip(true) moves the flip wait from method() to after_flip(). The defaults do nothing, so a
// tap that predates the async pusher keeps working in sync mode.
class MethodTap : public MethodSink {
public:
    virtual void attach(Nv2a& n) { (void)n; }
    // Make room for `n` more methods. true: there is room; false: cancelled, or the consumer is hung and method() will
    // drop. Must return promptly once `cancel` is set.
    virtual bool reserve(std::size_t n, const std::atomic<bool>& cancel) {
        (void)n;
        (void)cancel;
        return true;
    }
    virtual void after_flip(const std::atomic<bool>& cancel) { (void)cancel; }
    virtual void set_deferred_flip(bool deferred) { (void)deferred; }
    // Cumulative wall time the consumer (the render thread) spent decoding and rendering, in us; 0 when unknown. The
    // async pusher's "slower" fallback reads it (pusher_guard.hpp).
    virtual std::uint64_t consumer_busy_us() const { return 0; }
};
void set_method_tap(MethodTap* t);
MethodTap* method_tap();

struct Nv2aStats {
    uint64_t kicks = 0;          // put writes
    uint64_t bytes_drained = 0;  // legacy path: bytes skipped because neither RAM nor sink is attached
    uint64_t vblanks = 0;
    uint64_t unmodelled = 0;     // accesses to registers this model does not know (see unmodelled_log())
    // Pusher/puller (RamView attached).
    uint64_t words = 0;          // pushbuffer words fetched and consumed
    uint64_t methods = 0;        // methods executed by the puller
    uint64_t jumps = 0, calls = 0, returns = 0;
    uint64_t pusher_errors = 0;  // DMA_STATE errors (pusher suspended)
    uint64_t stalls = 0;         // runs that stopped with get != put (puller stalled or acquire pending)
    uint64_t sw_methods = 0;     // NOP with a parameter: PGRAPH ERROR interrupt (software method)
    uint64_t ctx_switches = 0;   // PGRAPH CONTEXT_SWITCH interrupts
    uint64_t ref_writes = 0, semaphore_releases = 0, flips = 0;
    uint64_t runaways = 0;       // runs that hit the per-run word cap without a stall (a jump cycle); async parks
    uint64_t fast_words = 0;     // NGB_PUSHER_FAST: data words pulled as runs of plain methods (part of words)
};

#define NGB_HAVE_ASYNC_PUSHER 1  // the pusher thread API below exists (tests/devices/test_devices_pusher_async.cpp)

// ADR 0033 (PERF-10): where the push-buffer parse runs. Sync is deterministic and the default everywhere.
enum class PusherMode : uint8_t { Sync, Async };
// Exactly "sync" or "async"; nullptr, empty or anything else is Sync (the caller logs an unknown value).
PusherMode parse_pusher_mode(const char* s);
// NGB_PUSHER_FAST (RC13 C1): nullptr or empty is the default (on); "1" is on; anything else, "0" included, is off.
bool parse_pusher_fast(const char* s);
// The one boot diag line for NGB_PUSHER_FAST (console logs show which path ran): "PUSHER_FAST on (default)",
// "PUSHER_FAST on (env)" or "PUSHER_FAST off (env NGB_PUSHER_FAST=<value>)".
const char* pusher_fast_diag(const char* s, char* buf, std::size_t cap);

struct PusherOptions {
    PusherMode mode = PusherMode::Sync;
    uint32_t chunk_words = 512;      // words parsed per lock hold (the guest waits at most one chunk)
    uint32_t acquire_poll_us = 200;  // re-check period of a SEMAPHORE_ACQUIRE the guest satisfies with a RAM store
    uint32_t idle_spins = 256;       // yields before the pusher sleeps
    uint32_t idle_sleep_us = 100;    // length of an idle sleep (also bounds the wait for a doorbell from a fault handler)
    // Adaptive spin-then-park (NGB_PUSHER_PARK=1; off = the fixed spins and timed idle sleeps above). The device lock
    // spins for about as long as a park costs before it parks (spin_lock.hpp SpinBudget, measured at run time), and
    // the idle pusher yields by the same rule (at most idle_spins times), then parks on the doorbell word until a kick wakes it (an address
    // wait, so a kick from the MMIO fault handler wakes it too) or idle_sleep_us x 16 pass.
    bool park = false;
    // Runs first on the pusher thread (the game NRO pins it to core 1, priority 0x2C). null = nothing.
    void (*on_thread_start)(void* user) = nullptr;
    // Called on the pusher thread after the device lock is released, when the chunk changed the interrupt line: the
    // boot points it at Scheduler::wake_idle so a host-clock dispatcher notices (src/devices does not depend on the
    // scheduler). null = nothing.
    void (*on_irq_changed)(void* irq_user) = nullptr;
    void* user = nullptr;      // argument of on_thread_start
    void* irq_user = nullptr;  // argument of on_irq_changed
};

class Nv2a {
public:
    static constexpr uint32_t kWindowSize = 0x1000000;  // 16 MiB BAR0 (xemu nv2a.c; xboxdevwiki Memory)

    Nv2a();
    ~Nv2a();
    Nv2a(const Nv2a&) = delete;
    Nv2a& operator=(const Nv2a&) = delete;

    void reset();
    void set_irq_sink(IrqSink* s);
    void set_pushbuffer_sink(PushbufferSink* s) { pb_ = s; }
    // Attaching guest RAM switches the pushbuffer path from drain/sink to the DMA pusher.
    void set_ram(RamView r, uint32_t ram_size = 64u << 20);
    void set_method_sink(MethodSink* s) { ms_ = s; }
    // NGB_PUSHER_FAST (RC13 C1): data words of one method header that need nothing from the stub PGRAPH (plain engine
    // methods, see pull_run_l) are pulled as one run and handed to the sink and the tap in one call each. Same registers,
    // counters and method order as the per-word path; off = the per-word path only. Set with the model quiet.
    void set_fast_pull(bool on) { fast_pull_ = on; }
    bool fast_pull() const { return fast_pull_; }

    mem::MmioOps ops() { return mem::MmioOps{this, &Nv2a::mmio_read, &Nv2a::mmio_write}; }

    // Interrupt sources (device side). Each sets pending bits and re-evaluates the line.
    void raise_vblank();
    void raise_pfifo(uint32_t bits);
    void raise_pgraph(uint32_t bits);

    // Runs the pusher until get == put or it stalls (also run after every register write that can unblock it). In
    // async mode this rings the doorbell instead.
    void run_pusher();
    // True when the pusher has nothing left (get == put) and the cache is empty.
    bool idle() const;
    // Same, without the device lock (racy): for crash logs and live summaries, which may run on another thread or in a
    // signal handler while the lock is held.
    bool idle_racy() const;
    bool drained_racy() const { return get_() == put_(); }

    // ---- ADR 0033: the pusher thread ----
    // Selects the mode. Async starts the pusher thread (joined by stop_pusher and the destructor); Sync stops it.
    // Call it with the model quiet (boot, tests), not from inside a sink.
    void set_pusher(const PusherOptions& o);
    // Cancels tap waits, joins the pusher thread and leaves the model in Sync mode with any unparsed words pending (a
    // later register write parses them synchronously). Idempotent.
    void stop_pusher();
    PusherMode pusher_mode() const { return async_.load(std::memory_order_acquire) ? PusherMode::Async : PusherMode::Sync; }
    // True when the pusher has no runnable work: get == put, or it is stopped on something only the guest or the vblank
    // can change (software-method or context-switch interrupt, FLIP_STALL, an unsatisfied SEMAPHORE_ACQUIRE, FIFO
    // access off, suspended, parked after a runaway). Always true in sync mode.
    bool quiescent() const;
    // True while the async pusher waits for the renderer to take a flip (MethodTap::after_flip, outside the device
    // lock), runnable_ still set. Counters only (RC13 C2: what a device wait is waiting on); always false in sync mode.
    bool in_flip_wait() const { return in_flip_wait_.load(std::memory_order_relaxed); }
    // What the async pusher thread is doing right now (racy, any thread, counters only; RC13 C2 decode split): Other =
    // idle, between chunks or waking; Reserve = waiting in the tap's reserve() for ring room; LockWait = waiting for the
    // device lock; Run = inside run_pusher_l holding the lock. Flip waits are in_flip_wait() (phase Other then).
    enum PusherPhase : uint8_t { kPhaseOther = 0, kPhaseReserve = 1, kPhaseLockWait = 2, kPhaseRun = 3 };
    uint8_t pusher_phase() const { return phase_.load(std::memory_order_relaxed); }
    // Thread CPU time vs wall time of the chunks run under the device lock (off by default: two clock reads per chunk).
    // run_cpu_ns < run_wall_ns means the pusher was descheduled or spinning inside a chunk. Counters only.
    void set_cpu_time(bool on) { cpu_time_ = on; }
    bool cpu_time() const { return cpu_time_; }
    uint64_t run_wall_ns() const { return run_wall_ns_.load(std::memory_order_relaxed); }
    uint64_t run_cpu_ns() const { return run_cpu_ns_.load(std::memory_order_relaxed); }
    // Waits up to max_wall_ns of wall time for quiescent(); acquire ordering on success (every sink call and RAM store
    // of the work done happens-before the return). max_wall_ns <= 0 only probes.
    bool wait_quiescent(int64_t max_wall_ns);
    // Chunk epoch: changes whenever the pusher consumed words or changed its runnable state.
    uint64_t progress() const { return progress_.load(std::memory_order_acquire); }
    // One line (mode, GET/PUT, flags, ms since the last progress) for live_summary and crash logs; racy, no lock.
    int pusher_summary(char* buf, std::size_t n) const;
    // ADR 0041 safeguards. Device-lock contention totals (racy, any thread).
    SpinLockStats lock_stats() const { return mu_.stats(); }
    uint64_t lock_yields() const { return lock_yields_.load(std::memory_order_relaxed); }  // async chunks cut for a waiter
    // The idle pusher (async; racy, any thread): yields before a sleep, sleeps, and how long after a kick it ran again.
    struct IdleStats {
        uint64_t spins = 0;        // yields while idle
        uint64_t parks = 0;        // idle sleeps (timed sleeps, or parks on the doorbell with PusherOptions::park)
        uint64_t wakes = 0;        // sleeps ended by a kick that found the pusher asleep
        uint64_t wake_ns = 0;      // those: total time from the kick to the pusher running again
        uint64_t max_wake_ns = 0;  // the longest
        uint32_t spin_bound = 0;   // yields before the next sleep (idle_spins unless park)
        bool park = false;         // PusherOptions::park is on
    };
    IdleStats idle_stats() const;
    // Watchdog view (any thread, no lock): async on, runnable work pending, and the wall time since the pusher last
    // made progress. A hung async pusher shows runnable with a growing stall.
    bool async_mode() const { return async_.load(std::memory_order_acquire); }
    bool runnable() const { return runnable_.load(std::memory_order_acquire); }
    int64_t ms_since_progress() const;
    // Falls back to the synchronous parse (ADR 0041 watchdog): stops and joins the pusher (stop_pusher) and parses any
    // words left between GET and PUT on the calling thread, as the guest's next register write would. Idempotent;
    // counted in fallbacks(). Never call it from a sink, an IRQ callback or the pusher thread.
    void fallback_to_sync();
    uint64_t fallbacks() const { return fallbacks_.load(std::memory_order_relaxed); }
    // Why the watchdog should fall back now, or nullptr: "runaway" (a jump cycle parked the async pusher since it
    // started) or "stall" (runnable work and no progress for stall_ms of wall time). Any thread, no lock.
    const char* watchdog_reason(int64_t stall_ms) const;

    // Register state for tests and diagnostics.
    uint32_t pmc_pending() const;  // the value PMC_INTR_0 reads as
    bool irq_line() const { return line_.load(std::memory_order_acquire); }
    uint32_t dma_put() const;
    uint32_t dma_get() const;
    uint32_t reg(uint32_t off) const;  // raw PFIFO/PGRAPH register file or RAMIN word
    // Guest RAM behind the DMA object at RAMIN offset `inst`: host pointer to [offset, offset + len) or nullptr when
    // the object, the range (past its limit) or the RAM view is missing. For engine consumers (PGRAPH sinks).
    uint8_t* dma_map(uint32_t inst, uint32_t offset, uint32_t len) const;
    // Frame capture (src/pgraph/frame_capture.hpp, a rare diagnostic on the render thread): a copy of RAMIN taken without
    // the lock (the guest may hold it while it waits for that thread; a DMA object written meanwhile may be torn), the
    // guest RAM size, and a host pointer to [phys, phys + len) of guest RAM (nullptr outside it or without a RAM view).
    void copy_ramin(uint8_t* out /* kRaminSize bytes */) const;
    uint32_t ram_bytes() const { return ram_size_.load(std::memory_order_relaxed); }
    const uint8_t* ram_map(uint32_t phys, uint32_t len) const {
        return ram_ && len && phys < ram_bytes() && len <= ram_bytes() - phys ? ram_.map(ram_.user, phys, len) : nullptr;
    }
    Nv2aStats stats() const;
    const AccessLog& unmodelled_log() const { return unknown_; }

    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

private:
    // Everything below assumes the caller holds mu_ unless it says otherwise.
    uint32_t get_() const { return fifo(nv2a::PFIFO_CACHE1_DMA_GET); }
    uint32_t put_() const { return fifo(nv2a::PFIFO_CACHE1_DMA_PUT); }
    uint32_t pmc_pending_l() const;
    void reset_l();
    void raise_pfifo_l(uint32_t bits);
    void raise_pgraph_l(uint32_t bits);
    uint32_t& fifo(uint32_t off) { return pfifo_[(off - nv2a::kPfifo) >> 2]; }
    uint32_t fifo(uint32_t off) const { return pfifo_[(off - nv2a::kPfifo) >> 2]; }
    uint32_t& gr(uint32_t off) { return pgraph_[(off - nv2a::kPgraph) >> 2]; }
    uint32_t gr(uint32_t off) const { return pgraph_[(off - nv2a::kPgraph) >> 2]; }
    uint32_t ramin32(uint32_t off) const;
    bool read32(uint32_t off, uint32_t& v);
    void write32(uint32_t off, uint32_t v);
    void write_access(uint32_t off, unsigned size, uint64_t value);  // a write of size 1, 2, 4 or 8 (mmio_write, locked)
    uint8_t* dma_map_l(uint32_t inst, uint32_t offset, uint32_t len) const;
    void legacy_kick();
    void update_irq();

    // Pusher/puller internals (nv2a.cpp).
    struct Dma { uint32_t base = 0, limit = 0; bool ok = false; };
    Dma dma_object(uint32_t inst) const;
    uint32_t* dma_word(const Dma& d, uint32_t offset);
    bool ramht_lookup(uint32_t handle, uint32_t& instance, uint32_t& engine, uint32_t* chid = nullptr) const;
    bool puller_stalled() const;
    bool pull(uint32_t subch, uint32_t method, uint32_t param, bool non_inc);  // false: stall, retry the word
    bool pgraph_method(uint32_t subch, uint32_t method, uint32_t param, bool non_inc);
    // NGB_PUSHER_FAST: pulls up to `max_words` data words of the current method header from host memory `wp` as one run
    // and updates `state`; returns the words taken (0: the per-word path must take the next word).
    uint32_t pull_run_l(const uint32_t* wp, uint32_t max_words, uint32_t& state);
    void pusher_error(uint32_t code);
    // How a run of the pusher ended.
    enum class RunEnd : uint8_t { Done, Blocked, Budget, Flip, Runaway };
    // Parses up to `budget` words. chunked (async): ends right after a FLIP_INCREMENT_WRITE, parks on a runaway.
    RunEnd run_pusher_l(uint64_t budget, bool chunked, uint64_t* words);
    // Replaces the old run_pusher() call of every write that can unblock the pusher: sync parses here, async rings.
    void resume();
    void pusher_main();
    void wake_pusher();
    bool pusher_runnable_l() const;

    IrqSink* irq_ = nullptr;
    PushbufferSink* pb_ = nullptr;
    MethodSink* ms_ = nullptr;
    RamView ram_;
    std::atomic<uint32_t> ram_size_{64u << 20};  // PFB_CSTATUS (64 MiB retail); read without the lock (pfb_read)
    uint32_t pmc_en_ = 0, pcrtc_intr_ = 0, pcrtc_en_ = 0, pcrtc_start_ = 0, raster_ = 0;
    // PFB: a register file only the guest writes, with no pusher state behind it, so 4-byte guest accesses skip the
    // device lock (pfb_read/pfb_write). The title flushes the write-back cache through PFB_WBC (a write, then a read
    // poll) around its push-buffer kicks: on the host gameplay run that was a quarter of all contended lock takes.
    std::atomic<uint32_t> pfb_[nv2a::kPfbSize / 4] = {};
    uint32_t pfb_read(uint32_t off) const;     // off in PFB, 4-byte aligned; any thread, no lock
    void pfb_write(uint32_t off, uint32_t v);  // off in PFB, 4-byte aligned; any thread, no lock
    uint32_t pfifo_[nv2a::kPfifoSize / 4] = {};
    uint32_t pgraph_[nv2a::kPgraphSize / 4] = {};
    // The subchannel whose CTX_CACHE1 words CTX_SWITCH1..5 hold (pgraph_method), or kNoCtxSubch after anything that can
    // change them.
    static constexpr uint32_t kNoCtxSubch = ~0u;
    uint32_t ctx_switch_subch_ = kNoCtxSubch;
    std::unique_ptr<uint8_t[]> ramin_;
    // Puller and PGRAPH state that has no register of its own.
    uint32_t sem_dma_ = 0, sem_offset_ = 0;  // PFIFO old-style semaphore (instance offset in RAMIN, offset)
    uint32_t kelvin_sem_dma_ = 0;            // NV097_SET_CONTEXT_DMA_SEMAPHORE (instance offset)
    bool waiting_nop_ = false, waiting_ctx_ = false, waiting_flip_ = false, running_ = false;
    bool fast_pull_ = false;  // NGB_PUSHER_FAST (set_fast_pull)
    uint64_t methods_run_ = 0;  // methods pulled in the current pusher run (added to methods_ at its end)
    uint64_t fast_run_ = 0;     // of those, pulled by pull_run_l (added to fast_words_)
    // ADR 0033. mu_ guards the model; the atomics below are readable without it.
    mutable SpinLock mu_;
    PusherOptions popt_;
    std::thread thread_;
    // Ready gate Id::Gpu (ready_gate.hpp): the first put-pointer write waits until the renderer's tap is installed.
    void await_gpu_gate();
    std::atomic<bool> gpu_gate_passed_{false};
    std::atomic<MethodTap*> attached_tap_{nullptr};   // the tap attach() was last called on
    std::atomic<bool> in_flip_wait_{false};  // see in_flip_wait()
    std::atomic<uint8_t> phase_{kPhaseOther};  // see pusher_phase()
    bool cpu_time_ = false;                    // set before the pusher starts (set_cpu_time)
    std::atomic<uint64_t> run_wall_ns_{0}, run_cpu_ns_{0};
    std::atomic<bool> async_{false};     // the pusher thread owns the parse (set by set_pusher, cleared by stop_pusher)
    std::atomic<bool> stop_{false};      // stop request; also the cancel flag the tap's reserve()/after_flip() watch
    std::atomic<bool> runnable_{false};  // async: the pusher has (or may have) work; written under mu_
    std::atomic<bool> sleeping_{false};  // the pusher waits on wake_cv_
    std::atomic<uint32_t> doorbell_{0};  // compared for change only; 32 bits so the idle pusher can park on it (addr_wait.hpp)
    std::atomic<uint64_t> progress_{0}, runaways_{0}, last_progress_ns_{0}, fallbacks_{0}, runaways_at_start_{0};
    // PusherOptions::park and the idle counters (IdleStats). kick_ns_: when wake_pusher last found the pusher asleep.
    std::atomic<bool> park_{false};
    SpinBudget idle_budget_;
    std::atomic<uint64_t> idle_spins_{0}, idle_parks_{0}, idle_wakes_{0}, idle_wake_ns_{0}, idle_max_wake_ns_{0}, kick_ns_{0};
    struct Idle;                       // the pusher thread's idle bookkeeping (nv2a.cpp)
    void idle_woke(Idle& st, uint32_t seen);   // after an idle sleep: wake latency, and what the adaptive bound learns
    // RAMIN sequence (ADR 0041): odd while a RAMIN word is being written (under mu_). dma_map() reads DMA objects with
    // it instead of the device lock, so the render thread never queues on the ticket lock in steady state.
    std::atomic<uint32_t> ramin_seq_{0};
    bool dma_object_seq(uint32_t inst, Dma* out) const;  // lock-free read; false: a writer raced, retry or lock
    std::atomic<int> waiters_{0};
    std::mutex wake_mu_, prog_mu_;
    std::condition_variable wake_cv_, prog_cv_;
    bool kicked_ = false;         // a guest write rang the doorbell (mu_): the writer wakes the pusher after unlocking
    bool parked_ = false;         // async: a runaway parked the pusher until the next guest register write
    bool flip_hit_ = false;       // the run executed FLIP_INCREMENT_WRITE
    bool stall_acquire_ = false;  // the run stopped on an unsatisfied SEMAPHORE_ACQUIRE
    bool polling_ = false;        // the run is an acquire re-check (a stall is not counted again)
    bool irq_changed_ = false;    // update_irq() changed the line since the pusher last looked
    uint64_t run_total_ = 0;      // async: words parsed since the last guest kick (runaway cap)
    std::atomic<bool> line_{false};
    std::atomic<uint64_t> kicks_{0}, drained_{0}, vblanks_{0}, words_{0}, methods_{0}, jumps_{0}, calls_{0},
        returns_{0}, errors_{0}, stalls_{0}, sw_{0}, ctxsw_{0}, refs_{0}, sems_{0}, flips_{0};
    std::atomic<uint64_t> fast_words_{0};   // NGB_PUSHER_FAST: data words pulled as runs
    std::atomic<uint64_t> lock_yields_{0};  // async chunks ended early because another thread waited for the lock
    AccessLog unknown_;
};

}  // namespace ngb::dev
