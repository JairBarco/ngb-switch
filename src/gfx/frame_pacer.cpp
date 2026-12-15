// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_pacer.hpp"

#include <algorithm>

namespace ngb::gfx {

const char* to_string(RateMode m) {
    switch (m) {
        case RateMode::Fps60: return "60";
        case RateMode::PresentCap30: return "30-cap";
        case RateMode::FullSpeed30: return "30-full-speed";
    }
    return "?";
}

FramePacer::FramePacer(const PacerConfig& cfg) : cfg_(cfg) {
    if (cfg_.vblank_period <= 0) cfg_.vblank_period = 16666667;
    if (cfg_.latch_margin < 0) cfg_.latch_margin = 0;
    if (cfg_.latch_margin >= cfg_.vblank_period) cfg_.latch_margin = cfg_.vblank_period / 2;
}

void FramePacer::set_rate_mode(RateMode m) {
    if (m != cfg_.rate) applied_interval_ = -1;  // FIFO interval depends on the mode
    cfg_.rate = m;
}

void FramePacer::set_present_mode(PresentMode m) {
    if (m != cfg_.present_mode) applied_interval_ = -1;
    cfg_.present_mode = m;
}

bool FramePacer::should_submit(std::uint64_t guest_frame) const {
    if (cfg_.rate == RateMode::PresentCap30) return (guest_frame & 1u) == 0;
    return true;
}

int FramePacer::min_vblanks(int guest_flips) const {
    int n = std::max(1, guest_flips);
    if (cfg_.rate == RateMode::FullSpeed30 || cfg_.rate == RateMode::PresentCap30) n = std::max(n, 2);
    return n;
}

Nanos FramePacer::next_vblank_at_or_after(Nanos t) const {
    if (!have_phase_) return t;
    const Nanos p = cfg_.vblank_period;
    Nanos d = t - phase_;
    Nanos k = d >= 0 ? (d + p - 1) / p : -((-d) / p);
    return phase_ + k * p;
}

Nanos FramePacer::present_time(Nanos now, int guest_flips) {
    ++presented_;
    if (cfg_.present_mode == PresentMode::Fifo) {
        last_present_ = now;
        return now;  // the driver blocks on the interval
    }
    if (!have_shown_) {
        last_present_ = now;
        return now;
    }
    const Nanos target_vblank = last_shown_ + min_vblanks(guest_flips) * cfg_.vblank_period;
    const Nanos target = target_vblank - cfg_.latch_margin;
    Nanos t = now;
    if (now <= target) {
        t = target;
    } else {
        ++late_;  // present at once, never drop; cadence re-phases from the vblank it lands on
    }
    last_present_ = t;
    return t;
}

void FramePacer::on_frame_shown(Nanos vblank_time) {
    have_shown_ = true;
    last_shown_ = vblank_time;
    have_phase_ = true;
    phase_ = vblank_time;
}

void FramePacer::on_vblank(Nanos vblank_time) {
    have_phase_ = true;
    phase_ = vblank_time;
}

int FramePacer::swap_interval_to_apply(int guest_flips) {
    const int want = cfg_.present_mode == PresentMode::Immediate ? 0 : min_vblanks(guest_flips);
    if (want == applied_interval_) return -1;
    applied_interval_ = want;
    return want;
}

void FramePacer::on_swapchain_recreated() {
    applied_interval_ = -1;  // the WSI resets the interval on creation; re-apply ours on the next present
    have_shown_ = false;     // the new swapchain's first frame starts a new cadence
}

}  // namespace ngb::gfx
