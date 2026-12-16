// SPDX-License-Identifier: GPL-3.0-or-later
#include "vblank.hpp"

namespace ngb::glue {

VblankSource::VblankSource(sched::Scheduler& s, dev::Nv2a& gpu, const VblankConfig& cfg) : s_(s), gpu_(gpu), cfg_(cfg) {
    if (!cfg_.rate_num) cfg_.rate_num = 60;
    if (!cfg_.rate_den) cfg_.rate_den = 1;
}

VblankSource::~VblankSource() { stop(); }

int64_t VblankSource::due_ns(uint64_t k) const {
    // k * 1e9 * den / num without overflow for any realistic run (k < 2^63 / 1e9 / den: 292 years at 60 Hz, den 1).
    return t0_ + static_cast<int64_t>(k * 1'000'000'000ull * cfg_.rate_den / cfg_.rate_num);
}

bool VblankSource::start() {
    stop();
    if (s_.create_timer(false, &timer_) != NGB_STATUS_SUCCESS) {
        timer_ = 0;
        return false;
    }
    t0_ = s_.now_ns();
    next_ = 1;
    arm();
    return true;
}

void VblankSource::stop() {
    if (!timer_) return;
    s_.cancel_timer(timer_, nullptr);
    s_.close(timer_);
    timer_ = 0;
}

void VblankSource::arm() {
    const int64_t now = s_.now_ns(), due = due_ns(next_);
    // A device timer: the vblank is hardware, its line rises whatever the guest's IRQL (only its ISR is masked).
    s_.set_device_timer_ns(timer_, due > now ? due - now : 0, 0, &VblankSource::fired, this);
}

void VblankSource::fired(void* self) { static_cast<VblankSource*>(self)->on_fire(); }

void VblankSource::on_fire() {
    if (!timer_) return;  // stopped after this expiry was queued
    const int64_t now = s_.now_ns();
    ++count_;
    last_ns_ = now;
    gpu_.raise_vblank();  // PCRTC vblank pending; the line goes to SchedAdapter::set_line (posted, ISR this pass)
    if (hook_) hook_(hook_user_);
    ++next_;
    while (due_ns(next_) <= now) {  // the clock jumped over whole periods: do not queue a burst
        ++skipped_;
        ++next_;
    }
    arm();
}

}  // namespace ngb::glue
