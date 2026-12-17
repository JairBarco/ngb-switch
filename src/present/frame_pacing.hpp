// SPDX-License-Identifier: GPL-3.0-or-later
// Frame pacing on the presenter side (ADR 0031). Portable and clock-free: every call takes the time as an argument, so
// the host tests drive it with a fake clock and the game NRO with the system tick.
//
//   - Swap-interval selection: the fps target from settings ([graphics.*] fps_mode) becomes the FIFO swap interval of
//     the display (1 = 60 fps, 2 = a 30 lock). The guest's vblank stays 60 Hz in both (glue/vblank.hpp); a 30 lock holds
//     each presented frame for two display vblanks and shows the newest guest frame at each present. Guest time is never
//     slowed (ADR 0031 decision 1).
//   - PresentPacer: the cadence state machine. With a hardware swap interval (FIFO interval N on NXVK or the
//     framebuffer's NWindow) the display holds the frame and the pacer only measures. Without one (a backend that cannot
//     set the interval) it holds the frame itself: it never presents earlier than the previous present plus N periods
//     minus a small latch margin. It never drops a frame: a late present re-phases the cadence from where it landed.
//   - Vsync lock (low latency): with the display's vsync event, the presenter starts each frame right after a vsync and
//     only on every Nth one, so at most one frame waits in the FIFO queue. Without it the presenter blocks on the
//     swapchain's acquire, which keeps two frames queued ahead of the newest (one display frame more input latency per
//     presented frame, measured by the host harness, docs/perf/FRAME_PACING.md).
//   - FrameTimeStats: mean, standard deviation (the jitter figure), P99 and late/early counts of the present intervals.
//   - WorkMeter: per presented frame, the busiest thread's CPU time and the GPU's busy time, kept apart (frame-time HUD,
//     ADR 0029: the Enhanced gate needs both measured).
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "../settings/settings.hpp"

namespace ngb::present {

constexpr std::int64_t kVblankNs = 16'666'667;   // 60 Hz display and guest vblank

// FIFO swap interval for an fps target: 1 for 60, 2 for either 30 mode. FIFO only: Horizon also has IMMEDIATE (0), which
// would need our own pacer against tearing-free but unthrottled presents; ADR 0031 keeps FIFO (decision 2).
int swap_interval_for(settings::FpsMode m);

struct PacingPlan {
    int target_fps = 60;
    int swap_interval = 1;        // display vblanks each presented frame is held for
    int guest_hz = 60;            // the guest's vblank: always 60, a 30 lock never slows guest time
    bool two_tick_requested = false;   // fps_mode "30_2tick": this build cannot force the game's 2-tick mode, so it
                                       // runs as the 30 lock (present every second guest frame) and says so
    const char* label = "60";     // for the milestone log
};
PacingPlan plan_pacing(settings::FpsMode m);

// Present-interval statistics over a sliding window (P99) and since the last reset (mean, deviation, counts).
class FrameTimeStats {
public:
    static constexpr std::size_t kWindow = 600;   // 10 s at 60 fps

    void reset();
    void add(double ms, double cadence_ms);
    std::uint64_t count() const { return n_; }
    double mean() const { return n_ ? mean_ : 0; }
    double stddev() const;                // population standard deviation of the intervals (the jitter figure)
    double max() const { return max_; }
    double percentile(double p) const;    // nearest rank over the last kWindow intervals
    std::uint64_t late() const { return late_; }     // longer than the cadence by more than half a vblank
    std::uint64_t early() const { return early_; }   // shorter than the cadence by more than half a vblank
    // Intervals by length in vblanks (rounded): [0] unused, [1..5], [6] = 6 or more.
    const std::uint64_t* vblank_histogram() const { return hist_; }

private:
    std::uint64_t n_ = 0, late_ = 0, early_ = 0;
    double mean_ = 0, m2_ = 0, max_ = 0;
    std::uint64_t hist_[7] = {};
    std::vector<double> ring_;
    std::size_t head_ = 0;
};

class PresentPacer {
public:
    enum class State : std::uint8_t { Idle, Rephase, Steady };
    enum class Slot : std::uint8_t { None, OnTime, Late, Early };

    // Swap interval N (1 or 2), whether the display enforces it (hardware FIFO interval) and the vblank period.
    // Resets the phase: the next present starts a new cadence and is not counted.
    void configure(int swap_interval, bool hw_interval, std::int64_t period_ns = kVblankNs);
    int swap_interval() const { return interval_; }
    bool hw_interval() const { return hw_; }
    std::int64_t cadence_ns() const { return period_ * interval_; }
    State state() const { return state_; }

    // Vsync lock: the presenter waits for the display's vsync event and calls on_vsync() for each; true means "build and
    // present the next frame now" (every swap-interval-th vsync). Without the event the pacer never asks for it.
    void set_vsync_locked(bool on) { vsync_locked_ = on; vsyncs_ = 0; vsync_timeouts_ = 0; }
    bool vsync_locked() const { return vsync_locked_; }
    bool on_vsync(std::int64_t t);
    // A vsync wait timed out (the presenter presents anyway). After kVsyncSilentLimit timeouts in a row the event is
    // treated as dead: the lock turns off (the presenter falls back to blocking on the acquire, queue depth 2) and this
    // returns true once, so the caller can log it and release the event. A vsync in between resets the count.
    bool on_vsync_timeout();
    static constexpr int kVsyncSilentLimit = 3;
    std::uint64_t vsyncs() const { return vsyncs_; }

    // How long to sleep before presenting at `now`. 0 with a hardware interval (the display holds the frame) or before
    // the first present; otherwise last present + N periods - latch margin, never negative.
    std::int64_t wait_before_present(std::int64_t now) const;
    // After the present call returned at `now` (the frame is queued). Records the interval and classifies it.
    void on_presented(std::int64_t now);
    Slot last_slot() const { return slot_; }
    int last_vblanks() const { return last_vblanks_; }   // last interval in display vblanks (rounded)
    std::int64_t last_interval_ns() const { return last_interval_; }
    // The frame-time readout (HUD, work meter, per-preset histograms) takes its sample from here, not from a clock of its
    // own: the present-to-present interval of the latest present, handed out once. False when no present has finished since
    // the last call, and for the first present of a cadence (start, mode change, backend change), which has no interval.
    // This is the same number FrameTimeStats counts, so the readout and PACING_STATS cannot disagree (Q-05).
    bool take_interval_ms(double* ms) {
        if (!fresh_) return false;
        fresh_ = false;
        *ms = static_cast<double>(last_interval_) / 1e6;
        return true;
    }
    const FrameTimeStats& stats() const { return stats_; }
    void reset_stats() { stats_.reset(); }

    static constexpr std::int64_t kLatchMarginNs = 1'500'000;   // soft hold presents this early (design value)

private:
    int interval_ = 1;
    bool hw_ = true;
    std::int64_t period_ = kVblankNs;
    State state_ = State::Idle;
    Slot slot_ = Slot::None;
    std::int64_t last_present_ = 0, last_interval_ = 0;
    int last_vblanks_ = 0;
    bool fresh_ = false;   // an interval was recorded and not yet taken by take_interval_ms()
    FrameTimeStats stats_;
    bool vsync_locked_ = false;
    std::uint64_t vsyncs_ = 0;
    std::int64_t last_vsync_ = -1;
    int vsync_timeouts_ = 0;
};

// CPU and GPU work per presented frame. CPU: the largest CPU-time delta among the measured threads (guest, render,
// presenter) since the previous frame, and only when every listed thread was read this frame and the previous one (a
// missing thread could be the busiest one, so a partial reading is "not measured", never an understated time); GPU: the GPU's busy fraction over the frame times its length. -1 = not measured.
struct WorkSample {
    double cpu_ms = -1, gpu_ms = -1;
};

class WorkMeter {
public:
    // thread_cpu_ns: cumulative CPU time of each measured thread (-1 when that thread cannot be read this frame).
    // gpu_busy: GPU busy fraction 0..1 over the frame, -1 when unknown. frame_ms: the present interval.
    WorkSample on_frame(const std::vector<std::int64_t>& thread_cpu_ns, double gpu_busy, double frame_ms);
    void reset() { prev_.clear(); }

private:
    std::vector<std::int64_t> prev_;
};

}  // namespace ngb::present
