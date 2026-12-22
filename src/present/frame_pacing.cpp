// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_pacing.hpp"

#include <algorithm>
#include <cmath>

namespace ngb::present {

int swap_interval_for(settings::FpsMode m) { return m == settings::FpsMode::Fps60 ? 1 : 2; }

PacingPlan plan_pacing(settings::FpsMode m) {
    PacingPlan p;
    p.swap_interval = swap_interval_for(m);
    p.target_fps = 60 / p.swap_interval;
    p.guest_hz = 60;
    p.two_tick_requested = m == settings::FpsMode::TwoTick30;
    p.label = m == settings::FpsMode::Fps60 ? "60" : p.two_tick_requested ? "30 full speed (2-tick)" : "30-lock";
    return p;
}

// ---- FrameTimeStats ----

void FrameTimeStats::reset() {
    n_ = late_ = early_ = 0;
    mean_ = m2_ = max_ = 0;
    for (auto& h : hist_) h = 0;
    ring_.clear();
    head_ = 0;
}

void FrameTimeStats::add(double ms, double cadence_ms) {
    ++n_;
    const double d = ms - mean_;   // Welford
    mean_ += d / static_cast<double>(n_);
    m2_ += d * (ms - mean_);
    max_ = std::max(max_, ms);
    const double half = 1000.0 / 120.0;
    if (ms > cadence_ms + half) ++late_;
    if (ms < cadence_ms - half) ++early_;
    const long vb = std::lround(ms / (1000.0 / 60.0));
    ++hist_[std::min<long>(std::max<long>(vb, 1), 6)];
    if (ring_.size() < kWindow) {
        ring_.push_back(ms);
    } else {
        ring_[head_] = ms;
        head_ = (head_ + 1) % kWindow;
    }
}

double FrameTimeStats::stddev() const { return n_ ? std::sqrt(m2_ / static_cast<double>(n_)) : 0; }

double FrameTimeStats::percentile(double p) const {
    if (ring_.empty()) return 0;
    std::vector<double> v = ring_;
    std::sort(v.begin(), v.end());
    std::size_t k = static_cast<std::size_t>(p / 100.0 * static_cast<double>(v.size()) + 0.999999);
    k = std::min(std::max<std::size_t>(k, 1), v.size());
    return v[k - 1];
}

// ---- PresentPacer ----

void PresentPacer::configure(int swap_interval, bool hw_interval, std::int64_t period_ns) {
    interval_ = swap_interval < 1 ? 1 : swap_interval;
    hw_ = hw_interval;
    period_ = period_ns > 0 ? period_ns : kVblankNs;
    state_ = state_ == State::Idle ? State::Idle : State::Rephase;
    slot_ = Slot::None;
    fresh_ = false;
    vsyncs_ = 0;
}

std::int64_t PresentPacer::wait_before_present(std::int64_t now) const {
    if (hw_ || state_ == State::Idle) return 0;
    const std::int64_t target = last_present_ + cadence_ns() - kLatchMarginNs;
    return target > now ? target - now : 0;
}

bool PresentPacer::on_vsync(std::int64_t t) {
    // The presenter sees every vsync while it waits. One that comes more than 1.5 periods after the previous means
    // vsyncs passed while it was busy (a slow frame). The event is auto-clearing, so what the presenter then sees is the
    // stale signal, at an arbitrary time and not on a vsync.
    const bool gap = last_vsync_ >= 0 && t - last_vsync_ > period_ + period_ / 2;
    last_vsync_ = t;
    vsync_timeouts_ = 0;
    if (gap) {
        vsyncs_ = 0;
        // 60: start a frame at once (the FIFO shows it at the next vsync). One vblank of queue depth stays after a late frame
        // (the catch-up frame queues behind it); the alternative, waiting for the next vsync, would drop a run that just
        // misses 60 to 30 fps. A 30 lock must not start at once: a frame presented at a random phase right after the late
        // one waits a whole hold behind it, and the presenter then keeps the display's rate, so those two vblanks of extra
        // latency never drain (host model, tests/present/test_render_pacing.cpp). It waits for the next real vsync, which
        // restarts the count there.
        return interval_ <= 1;
    }
    return vsyncs_++ % static_cast<std::uint64_t>(interval_) == 0;
}

bool PresentPacer::on_vsync_timeout() {
    if (!vsync_locked_) return false;
    if (++vsync_timeouts_ < kVsyncSilentLimit) return false;
    vsync_locked_ = false;
    vsyncs_ = 0;
    return true;
}

void PresentPacer::on_presented(std::int64_t now) {
    if (state_ == State::Idle || state_ == State::Rephase) {
        // First present of a cadence: nothing to compare with (a mode change or the first frame).
        state_ = State::Steady;
        slot_ = Slot::None;
        last_present_ = now;
        last_interval_ = 0;
        last_vblanks_ = 0;
        fresh_ = false;
        return;
    }
    last_interval_ = now - last_present_;
    last_present_ = now;
    last_vblanks_ = static_cast<int>((last_interval_ + period_ / 2) / period_);
    const std::int64_t cad = cadence_ns();
    slot_ = last_interval_ > cad + period_ / 2 ? Slot::Late : last_interval_ < cad - period_ / 2 ? Slot::Early : Slot::OnTime;
    stats_.add(static_cast<double>(last_interval_) / 1e6, static_cast<double>(cad) / 1e6);
    fresh_ = true;
}

// ---- GraceWindow ----

int grace_ms_from_env(const char* value) {
    if (!value || !*value) return 0;
    int v = 0;
    for (const char* c = value; *c; ++c) {
        if (*c < '0' || *c > '9') return 0;   // digits only: a sign, a unit or a typo leaves it off
        if (v <= GraceWindow::kMaxMs) v = v * 10 + (*c - '0');
    }
    return std::min(v, GraceWindow::kMaxMs);
}

// ---- WorkMeter ----

WorkSample WorkMeter::on_frame(const std::vector<std::int64_t>& cpu, double gpu_busy, double frame_ms) {
    WorkSample s;
    if (!cpu.empty() && prev_.size() == cpu.size()) {
        double busiest = 0;
        bool all = true;
        for (std::size_t i = 0; i < cpu.size() && all; ++i) {
            all = cpu[i] >= 0 && prev_[i] >= 0 && cpu[i] >= prev_[i];   // unreadable, or went backwards (handle reused)
            if (all) busiest = std::max(busiest, static_cast<double>(cpu[i] - prev_[i]) / 1e6);
        }
        if (all) s.cpu_ms = busiest;
    }
    prev_ = cpu;
    if (gpu_busy >= 0 && frame_ms > 0) s.gpu_ms = std::min(gpu_busy, 1.0) * frame_ms;
    return s;
}

}  // namespace ngb::present
