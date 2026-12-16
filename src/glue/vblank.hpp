// SPDX-License-Identifier: GPL-3.0-or-later
// The display's vertical blank as a scheduler device timer (KSHIM_SCHED_GLUE.md section 5b, RENDERER.md section
// 18.4). Each expiry calls Nv2a::raise_vblank() in dispatch context: the NV2A model sets PCRTC_INTR_0 bit 0 and, if
// the guest enabled PCRTC and PMC interrupts, asserts its line; SchedAdapter then calls the connected guest ISR in the
// same service pass. The timer is part of the scheduler's clock, so on the simulated clock a run (vblank times, ISR
// and DPC order) is a pure function of the program and replays bit for bit.
//
// Cadence: vblank k (k = 1, 2, ...) is due at t0 + floor(k * 1e9 * den / num) ns, t0 = the clock at start(), so the
// period never drifts (60 Hz: 16666666 or 16666667 ns, exactly 60 per second). A vblank is never queued twice: if the
// clock jumped past a due time (host clock, long stall), the missed ones are counted in skipped() and not raised,
// as a display would not raise them either.
//
// Real-time anchor (frame pacing, ADR 0031): the runtime's scheduler runs on a simulated clock, so a guest that is
// faster than the console would see its vblanks arrive faster than 60 per wall-clock second. With the process-wide
// hooks below (set by the game NRO only; off for the host harness and every replay test) each vblank first waits until
// the wall clock reaches the guest time it is due at, so the guest's vblank is exactly 60 Hz of wall time whenever the
// guest keeps up, and simply later (never skipped, never in a catch-up burst) when it does not (TIMING_AND_THREADS.md
// section 7.2). Guest time itself is never scaled. The `before` hook then runs right before the vblank is raised: the
// game NRO samples the pad there, the latest point before the guest's frame reads it.
#pragma once
#include <atomic>
#include <cstdint>

#include "nv2a.hpp"
#include "scheduler.hpp"

namespace ngb::glue {

struct VblankConfig {
    uint32_t rate_num = 60, rate_den = 1;  // Hz as a fraction: 60/1 (the default AV region is NTSC-M 60 Hz)
};

// Maps guest time to wall time for the real-time anchor. Pure: tests drive it with a fake clock.
// wait_ns() returns how long to wait so that guest time `guest_ns` is not shown before its wall time. A guest that fell
// more than max_lag_ns behind is re-anchored at the current wall time (the debt is dropped, so it never catches up with
// a burst of fast vblanks); a guest that is ahead waits. The first call anchors.
class RealtimeAnchor {
public:
    explicit RealtimeAnchor(int64_t max_lag_ns = 2 * 16'666'667) : max_lag_(max_lag_ns) {}
    int64_t wait_ns(int64_t guest_ns, int64_t wall_ns);
    int64_t wall_for(int64_t guest_ns) const { return offset_ + guest_ns; }  // wall time guest_ns is due at
    bool anchored() const { return anchored_; }
    uint64_t reanchors() const { return reanchors_; }  // times the guest fell behind by more than max_lag_ns
    void reset() { anchored_ = false; }

private:
    int64_t max_lag_;
    int64_t offset_ = 0;  // wall - guest
    bool anchored_ = false;
    uint64_t reanchors_ = 0;
};

// Process-wide vblank hooks (game NRO). Set before the boot creates its VblankSource; read on every vblank.
struct VblankHooks {
    bool realtime = false;                    // wait for the wall clock (RealtimeAnchor) before raising each vblank
    void (*before)(void* user) = nullptr;     // runs right before the vblank is raised (dispatch context, guest thread)
    void* user = nullptr;
    int64_t (*wall_now_ns)() = nullptr;       // nullptr: std::chrono::steady_clock
    void (*sleep_ns)(int64_t ns) = nullptr;   // nullptr: std::this_thread::sleep_for
};
void set_vblank_hooks(const VblankHooks& h);
VblankHooks vblank_hooks();

// What the presenter side may read about the guest's vblank (any thread, lock-free).
struct VblankClock {
    uint64_t count = 0;           // vblanks raised by the running source
    int64_t last_wall_ns = -1;    // wall clock when the last one was raised (-1: none yet)
    int64_t next_wall_ns = -1;    // wall time the next one is due at (real-time anchor only, else -1)
    int64_t period_ns = 16'666'667;
    uint64_t reanchors = 0;       // the guest fell behind real time (RealtimeAnchor::reanchors)
    int64_t waited_ns = 0;        // total time vblanks waited for the wall clock
};
VblankClock vblank_clock();

class VblankSource {
public:
    VblankSource(sched::Scheduler& s, dev::Nv2a& gpu, const VblankConfig& cfg = VblankConfig());
    ~VblankSource();
    VblankSource(const VblankSource&) = delete;
    VblankSource& operator=(const VblankSource&) = delete;

    // Starts the cadence at the current clock (before run() or from guest code). False if no scheduler timer.
    bool start();
    void stop();  // cancels and closes the timer; safe to call twice and from the scheduler's dispatch context
    bool running() const { return timer_ != 0; }

    // Called after each vblank is raised, in the scheduler's dispatch context (device service ticks).
    void set_on_vblank(void (*fn)(void*), void* user) {
        hook_ = fn;
        hook_user_ = user;
    }

    uint64_t count() const { return count_; }      // vblanks raised
    uint64_t skipped() const { return skipped_; }  // due times the clock passed without a vblank
    int64_t due_ns(uint64_t k) const;              // due time of vblank k (k >= 1)
    int64_t last_ns() const { return last_ns_; }   // clock when the last vblank was raised

private:
    static void fired(void* self);
    void on_fire();
    void arm();

    sched::Scheduler& s_;
    dev::Nv2a& gpu_;
    VblankConfig cfg_;
    uint32_t timer_ = 0;
    void (*hook_)(void*) = nullptr;
    void* hook_user_ = nullptr;
    int64_t t0_ = 0, last_ns_ = -1;
    uint64_t next_ = 1, count_ = 0, skipped_ = 0;
    RealtimeAnchor anchor_;
};

}  // namespace ngb::glue
