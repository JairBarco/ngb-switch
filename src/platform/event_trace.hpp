// SPDX-License-Identifier: GPL-3.0-or-later
// RC12 event trace, producer side (docs/perf/EVENT_TRACE.md, RC12 spec 3.1). Header only, standard library only, so the
// scheduler, the kernel shim, the devices and the renderer can all include it without a link dependency.
//
// Off (the default): every hook is one relaxed load of g_on and a branch. On (the Profiler toggle on the console,
// --event-trace on the host harness): each thread that emits claims one ring of a fixed pool, allocated once when the
// trace is first enabled (never in a critical thread), and writes fixed-size events into it: no heap, no locks, no
// formatting, no file writes. One writer per ring; readers (the stall watchdog, event_trace.cpp) copy a window and drop
// what the writer may have overwritten meanwhile (seqlock-style: the writer announces the slot before filling it).
// Every word is a relaxed atomic, so the whole thing is data-race free for TSan.
//
// Timebase: steady_clock nanoseconds, shared by every thread (the sampler and the watchdog use the same clock).
// Content: counters, ids, durations, status codes and offsets only. No game data.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <new>

namespace ngb::etrace {

// Event kinds. `sub`, `a` and `b` per kind:
enum Kind : std::uint8_t {
    kNone = 0,
    kSched,       // scheduler record (sched::TraceKind in sub): a = guest thread id, x = the other thread (waker,
                  // previous), b = value; aux = guest time ns
    kZone,        // span: the guest thread in a profiler zone (prof::Guest in sub): flip/vblank/object/ring/io/zpack...
    kRender,      // span: a renderer phase (prof::Render in sub) on the decoding or the record thread
    kAuxWork,     // span: a helper thread busy (prof::Aux in sub): I/O worker read, read-ahead decode, pipeline compile
    kDevHold,     // span: the scheduler holding guest time while it waits for a busy device (device_wait_step)
    kKernelWait,  // span: a guest kernel wait call returned: a = kernel ordinal, b = NTSTATUS
    kAudio,       // audio ring underrun: a = missing frames, b = frames that were available
    kPresent,     // a frame presented: a = presents so far
    kGuestFlip,   // a guest flip (game frame) seen by the tap: a = flips so far
    kClock,       // clock sample: a = cpu MHz, b = gpu MHz | emc MHz << 32
    kFifo,        // pusher FIFO sample (watchdog): a = GET, b = PUT | busy << 63
    kMark,        // watchdog marker: sub 1 = stall start, 2 = stall end; a = stall number
    kReanchor,    // the real-time vblank anchor re-anchored (the guest fell behind the wall clock): a = count, b = guest ns
    kWaitArm,     // a guest thread blocks in the scheduler: sub = object type (0xff = delay), a = thread, x = mutant owner,
                  // b = computed deadline (guest ns, -1 = none), aux = requested timeout (48 bits, guest ns) | object slot << 48
    kKinds
};

constexpr unsigned kRingCap = 16384;  // events per thread (power of two); 32 bytes each: 8 MiB for the pool
constexpr unsigned kRings = 16;       // threads that can emit; later ones are counted in dropped
static_assert((kRingCap & (kRingCap - 1)) == 0, "ring capacity must be a power of two");

struct Ring {
    std::atomic<std::uint64_t> wpos{0};   // index the writer is filling (announced before the data)
    std::atomic<std::uint64_t> head{0};   // events completely written
    std::atomic<std::uint32_t> role{0};   // set_thread_role()
    std::atomic<std::uint64_t> w[kRingCap * 4];
};
struct Pool {
    Ring rings[kRings];
    std::atomic<unsigned> used{0};
    std::atomic<std::uint64_t> dropped{0};   // events of threads that found no free ring
};

// Thread roles (Ring::role), for the snapshot's thread column.
enum Role : std::uint32_t { kRoleOther = 0, kRoleGuest, kRolePusher, kRoleRecord, kRoleIo, kRoleCompile, kRoleAudio, kRolePresent };

inline std::atomic<bool> g_on{false};
inline std::atomic<Pool*> g_pool{nullptr};
inline std::atomic<std::int64_t> g_min_span_ns{100'000};   // spans shorter than this are not recorded (0.1 ms)
// State the watchdog samples directly (set only while the trace is on).
inline std::atomic<std::uint32_t> g_dev_hold{0};              // inside a scheduler device hold right now
inline std::atomic<std::int64_t> g_sched_lat_max_ns{0};      // largest readied-to-running latency since the last tick
inline std::atomic<std::uint64_t> g_underruns{0};            // audio ring underrun events
inline std::atomic<std::uint64_t> g_kernel_waits{0};         // guest kernel wait calls completed
inline std::atomic<std::uint64_t> g_reanchors{0};            // real-time vblank re-anchors
inline std::atomic<std::uint32_t> g_render_queue_depth{0};   // render split queue depth at the last flip (commands)
// The guest host thread's CPU time in ns (cumulative, -1 = unknown), read by the watchdog every tick to tell on-CPU from
// off-CPU time. Set by the platform (console: svcGetInfo thread tick count; host: Mach thread_info).
inline std::atomic<std::int64_t (*)()> g_guest_cpu_ns{nullptr};
inline std::atomic<bool> g_paused{false};
// Host harness CPU-speed model (--cpu-slow): wall ns the sampler kept the guest thread stopped. That time is the model's,
// not off-CPU time the host took, so the watchdog leaves it out of the on-CPU share.
inline std::atomic<std::int64_t> g_model_hold_ns{0};                     // the host paused the game (overlay, applet): no stall detection

inline thread_local Ring* t_ring = nullptr;
inline thread_local bool t_no_ring = false;
inline thread_local std::uint32_t t_role = kRoleOther;

inline std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline bool on() { return g_on.load(std::memory_order_relaxed); }

// Allocates the pool on first use (call from a non-critical thread: boot, the Profiler toggle) and turns tracing on.
inline bool enable() {
    if (!g_pool.load(std::memory_order_acquire)) {
        Pool* p = new (std::nothrow) Pool();
        if (!p) return false;
        Pool* expected = nullptr;
        if (!g_pool.compare_exchange_strong(expected, p, std::memory_order_acq_rel)) delete p;
    }
    g_on.store(true, std::memory_order_release);
    return true;
}
// Stops recording. The pool stays (threads keep their ring pointers), so a later enable() reuses it.
inline void disable() { g_on.store(false, std::memory_order_release); }

inline Ring* ring() {
    if (Ring* r = t_ring) return r;
    if (t_no_ring) return nullptr;
    Pool* p = g_pool.load(std::memory_order_acquire);
    if (!p) return nullptr;
    const unsigned i = p->used.fetch_add(1, std::memory_order_relaxed);
    if (i >= kRings) {
        t_no_ring = true;
        return nullptr;
    }
    t_ring = &p->rings[i];
    t_ring->role.store(t_role, std::memory_order_relaxed);
    return t_ring;
}
// Names this thread's role in snapshots (cheap; call once per thread, before or after the first event).
inline void set_thread_role(Role r) {
    t_role = r;
    if (t_ring) t_ring->role.store(r, std::memory_order_relaxed);
}

inline std::uint64_t pack(Kind k, std::uint8_t sub, std::uint32_t a, std::uint16_t x = 0) {
    return std::uint64_t(k) | (std::uint64_t(sub) << 8) | (std::uint64_t(x) << 16) | (std::uint64_t(a) << 32);
}
inline void put(std::int64_t t, std::uint64_t w1, std::uint64_t w2, std::uint64_t w3) {
    Ring* r = ring();
    if (!r) {
        if (Pool* p = g_pool.load(std::memory_order_relaxed)) p->dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const std::uint64_t h = r->head.load(std::memory_order_relaxed);
    r->wpos.store(h + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);   // a reader that sees the new data also sees wpos
    std::atomic<std::uint64_t>* e = &r->w[(h & (kRingCap - 1)) * 4];
    e[0].store(static_cast<std::uint64_t>(t), std::memory_order_relaxed);
    e[1].store(w1, std::memory_order_relaxed);
    e[2].store(w2, std::memory_order_relaxed);
    e[3].store(w3, std::memory_order_relaxed);
    r->head.store(h + 1, std::memory_order_release);
}

// A point event (aux = the second word: a duration for spans, the guest time for scheduler records).
inline void event(Kind k, std::uint8_t sub, std::uint32_t a, std::uint64_t b, std::uint64_t aux = 0, std::uint16_t x = 0) {
    if (!on()) return;
    put(now_ns(), aux, pack(k, sub, a, x), b);
}
// Spans: begin returns 0 while off; end records only spans of at least g_min_span_ns.
inline std::int64_t span_begin() { return on() ? now_ns() : 0; }
inline void span_end(Kind k, std::uint8_t sub, std::int64_t t0, std::uint32_t a = 0, std::uint64_t b = 0) {
    if (!t0 || !on()) return;
    const std::int64_t t = now_ns();
    if (t - t0 < g_min_span_ns.load(std::memory_order_relaxed)) return;
    put(t, static_cast<std::uint64_t>(t - t0), pack(k, sub, a), b);
}

// The scheduler's device hold (ADR 0033 device_wait_step): flag for the watchdog plus a span.
struct HoldScope {
    std::int64_t t0;
    HoldScope() : t0(span_begin()) {
        if (t0) g_dev_hold.store(1, std::memory_order_relaxed);
    }
    ~HoldScope() {
        if (!t0) return;
        g_dev_hold.store(0, std::memory_order_relaxed);
        span_end(kDevHold, 0, t0);
    }
    HoldScope(const HoldScope&) = delete;
    HoldScope& operator=(const HoldScope&) = delete;
};

inline void note_sched_latency(std::int64_t ns) {
    if (!on()) return;
    std::int64_t cur = g_sched_lat_max_ns.load(std::memory_order_relaxed);
    while (ns > cur && !g_sched_lat_max_ns.compare_exchange_weak(cur, ns, std::memory_order_relaxed)) {}
}

// Pusher probes for the watchdog (set by the boot while the NV2A exists). The watchdog calls them under a user count,
// and clear_probes() waits for it, so the device can be destroyed right after.
struct Probes {
    void* user = nullptr;
    std::uint64_t (*progress)(void*) = nullptr;   // changes on pusher progress (atomic read)
    bool (*busy)(void*) = nullptr;                // the pusher has work queued (atomic read)
    std::uint32_t (*get)(void*) = nullptr;        // FIFO GET (may take the device lock: read once per stall)
    std::uint32_t (*put)(void*) = nullptr;        // FIFO PUT (same)
};
inline std::atomic<const Probes*> g_probes{nullptr};
inline std::atomic<int> g_probe_users{0};
inline void set_probes(const Probes* p) { g_probes.store(p, std::memory_order_release); }
inline void clear_probes() {
    g_probes.store(nullptr, std::memory_order_seq_cst);
    while (g_probe_users.load(std::memory_order_seq_cst) != 0) {}
}

}  // namespace ngb::etrace
