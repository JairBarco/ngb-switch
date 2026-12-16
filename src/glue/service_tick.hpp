// SPDX-License-Identifier: GPL-3.0-or-later
// A periodic host service point on the scheduler's clock (OVERLAY_MENU.md section 9, follow-up F1). A scheduler timer
// fires every `period_ns` of guest time and calls `fn(user)` in dispatch context, on the scheduler's single thread of
// control: no guest thread runs while it executes, so a callback that blocks holds the whole guest there. The game NRO
// uses it to call overlay::PauseGate::service_point() while the settings menu is open.
//
// Clock: on the simulated clock (the boot default) guest time advances only with guest work, so host time spent
// blocked inside the callback is invisible to the guest. On the host clock the time passes; the next tick is then
// re-armed one period after the clock at return (no burst of catch-up ticks), and VblankSource already drops the
// vblanks the clock jumped over. Not installed unless someone asks for it: replays of runs without it are unchanged.
// Header-only, so every build that compiles the boot sequence (src/recomp_rt/rt_boot.cpp) gets it without a new
// source file in its list.
#pragma once
#include <cstdint>

#include "scheduler.hpp"

namespace ngb::glue {

class ServiceTick {
public:
    using Fn = void (*)(void* user);
    ServiceTick(sched::Scheduler& s, int64_t period_ns, Fn fn, void* user)
        : s_(s), period_(period_ns > 0 ? period_ns : 16'666'667), fn_(fn), user_(user) {}
    ~ServiceTick() { stop(); }
    ServiceTick(const ServiceTick&) = delete;
    ServiceTick& operator=(const ServiceTick&) = delete;

    // False when the scheduler has no timer left.
    bool start() {
        stop();
        if (s_.create_timer(false, &timer_) != NGB_STATUS_SUCCESS) {
            timer_ = 0;
            return false;
        }
        arm();
        return true;
    }
    // Idempotent; also safe from dispatch context.
    void stop() {
        if (!timer_) return;
        s_.cancel_timer(timer_, nullptr);
        s_.close(timer_);
        timer_ = 0;
    }
    bool running() const { return timer_ != 0; }
    uint64_t ticks() const { return ticks_; }
    int64_t period_ns() const { return period_; }

private:
    // One-shot, re-armed after the callback returns: the next tick is a period after the clock at return.
    void arm() { s_.set_timer_ns(timer_, period_, 0, &ServiceTick::fired, this); }
    static void fired(void* self) {
        ServiceTick* t = static_cast<ServiceTick*>(self);
        if (!t->timer_) return;  // stopped after this expiry was queued
        ++t->ticks_;
        if (t->fn_) t->fn_(t->user_);
        if (t->timer_) t->arm();
    }

    sched::Scheduler& s_;
    int64_t period_;
    Fn fn_;
    void* user_;
    uint32_t timer_ = 0;
    uint64_t ticks_ = 0;
};

}  // namespace ngb::glue
