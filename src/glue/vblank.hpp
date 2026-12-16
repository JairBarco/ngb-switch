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
#pragma once
#include <cstdint>

#include "nv2a.hpp"
#include "scheduler.hpp"

namespace ngb::glue {

struct VblankConfig {
    uint32_t rate_num = 60, rate_den = 1;  // Hz as a fraction: 60/1 (the default AV region is NTSC-M 60 Hz)
};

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
};

}  // namespace ngb::glue
