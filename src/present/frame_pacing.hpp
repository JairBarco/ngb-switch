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
    bool two_tick_requested = false;   // fps_mode "30_2tick": the 30 lock plus the title's own 2-tick mode, forced by
                                       // the game-speed controller (ADR 0040): 30 fps at full game speed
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

// Phase lock (opt-in, NGB_PACE_PHASE_LOCK=1; rc6 pacing review). The guest's vblank is 60 Hz of wall time (the
// real-time anchor) but its phase against the display's vsync is arbitrary. When a guest frame becomes ready close to
// the vsync the presenter wakes on, small timing noise alternates "just in time" and "just missed": a repeated frame
// followed by a skipped one, which is judder although the guest makes every frame (rc4: 3,172 guest frames never shown).
// The lock measures, for each fresh frame the presenter takes, its slack: the time from the frame being ready to the
// vsync that starts its present. It steers that slack toward `margin` by nudging the anchor's phase (later when frames
// wait long, which also cuts latency; earlier when they are close to missing), at most `max_step` per frame. Slack is
// taken modulo the cadence (swap interval x vblank), so a frame that just missed a vsync counts as "too late", not
// "very early". Guest time is not touched; only when the guest's vblank sleep ends. With a guest that cannot keep up
// the anchor never waits and the nudges have no effect (the 30 lock then holds exact 33.3 ms by the swap interval).
class PhaseLock {
public:
    void configure(std::int64_t cadence_ns, std::int64_t margin_ns = 8'000'000, std::int64_t max_step_ns = 500'000) {
        cadence_ = cadence_ns > 0 ? cadence_ns : kVblankNs;
        margin_ = margin_ns;
        max_step_ = max_step_ns;
        locked_run_ = 0;
    }
    // A fresh frame that became ready at ready_ns was taken by the present started at vsync_ns. Returns the nudge for
    // glue::vblank_phase_nudge (ns, positive = the guest's vblank later).
    std::int64_t on_frame(std::int64_t ready_ns, std::int64_t vsync_ns) {
        std::int64_t slack = (vsync_ns - ready_ns) % cadence_;
        if (slack < 0) slack += cadence_;
        std::int64_t e = slack - margin_;
        if (e > cadence_ / 2) e -= cadence_;   // waited almost a whole cadence: it just missed the vsync before
        last_slack_ = slack;
        ++frames_;
        if (e > -1'000'000 && e < 1'000'000) ++locked_run_;
        else locked_run_ = 0;
        std::int64_t step = e / 4;
        if (step > max_step_) step = max_step_;
        if (step < -max_step_) step = -max_step_;
        total_nudge_ += step;
        return step;
    }
    bool locked() const { return locked_run_ >= 60; }   // a second of frames within 1 ms of the margin
    std::int64_t last_slack_ns() const { return last_slack_; }
    std::int64_t total_nudge_ns() const { return total_nudge_; }
    std::uint64_t frames() const { return frames_; }

private:
    std::int64_t cadence_ = kVblankNs, margin_ = 8'000'000, max_step_ = 500'000;
    std::int64_t last_slack_ = 0, total_nudge_ = 0;
    std::uint64_t frames_ = 0, locked_run_ = 0;
};

// Grace window (opt-in, NGB_PACE_GRACE_MS=1..8 in ngb-env.txt; 0 or unset = off, the presenter is unchanged). With
// the vsync lock the presenter wakes on a display vsync and shows the newest finished game frame. A frame that
// finishes just after that wake waits a whole cadence (16.7 ms at 60, 33.3 ms at the 30 lock) while the previous one is
// shown again: a repeat followed by a late frame, the "60 -> 30" hiccup of a tiny overrun. With a grace of G ms the
// presenter, finding no fresh frame at the wake, waits up to G ms for one and then presents it for the same vblank it
// would have shown the repeat at (FIFO: a frame queued before the next vblank is shown at it). Nothing else moves: guest
// time, the swap interval, the pacer's statistics and the hitch counters are as before.
//   - Armed only after kArmStreak cycles in a row that had a fresh frame (the game is keeping the cadence), so a game
//     running at half the present rate (a fresh frame every other wake) never waits, and one wait that ends without a
//     frame (a real miss) disarms it until the game is back on the cadence.
//   - The wait is bounded by the grace counted from the vsync wake, and the grace is clamped to kMaxMs (half a vblank),
//     so composition and the present call keep at least half a vblank before the next one.
// Pure and clock-free like the rest of this file: the caller passes the time since the wake.
int grace_ms_from_env(const char* value);   // "0".."8" -> the value; larger -> 8; unset, empty, negative, not a number -> 0

class GraceWindow {
public:
    static constexpr int kMaxMs = 8;
    static constexpr int kArmStreak = 2;

    void configure(int grace_ms) {
        grace_ns_ = static_cast<std::int64_t>(grace_ms < 0 ? 0 : grace_ms > kMaxMs ? kMaxMs : grace_ms) * 1'000'000;
        streak_ = 0;
        waiting_ = false;
    }
    bool enabled() const { return grace_ns_ > 0; }
    int grace_ms() const { return static_cast<int>(grace_ns_ / 1'000'000); }
    bool armed() const { return enabled() && streak_ >= kArmStreak; }

    // Once per present cycle, at the vsync wake. `live`: a game frame can be shown this cycle (the game draws, is not
    // parked, the wake was a real vsync). `fresh`: a new frame is already waiting. True: wait for one, polling
    // left_ns(), then call end(). False: present now (a fresh frame, not armed, not live or off).
    bool begin(bool live, bool fresh) {
        waiting_ = false;
        if (!enabled()) return false;
        if (!live) {
            streak_ = 0;
            return false;
        }
        if (fresh) {
            if (streak_ < kArmStreak) ++streak_;
            return false;
        }
        if (streak_ < kArmStreak) {
            streak_ = 0;
            return false;
        }
        waiting_ = true;
        ++waits_;
        return true;
    }
    // While waiting: how much of the grace is left `since_wake_ns` after the vsync wake (0: stop waiting).
    std::int64_t left_ns(std::int64_t since_wake_ns) const {
        if (!waiting_ || since_wake_ns < 0) return 0;
        return since_wake_ns < grace_ns_ ? grace_ns_ - since_wake_ns : 0;
    }
    // The wait ended: with a fresh frame (a grace hit, the cadence holds) or without one (a miss: disarmed).
    void end(bool fresh) {
        if (!waiting_) return;
        waiting_ = false;
        if (fresh) {
            ++hits_;
        } else {
            ++misses_;
            streak_ = 0;
        }
    }
    std::uint64_t waits() const { return waits_; }     // cycles that waited
    std::uint64_t hits() const { return hits_; }       // a frame arrived within the grace and was presented on time
    std::uint64_t misses() const { return misses_; }   // the grace ran out: the previous frame was shown again

private:
    std::int64_t grace_ns_ = 0;
    int streak_ = 0;
    bool waiting_ = false;
    std::uint64_t waits_ = 0, hits_ = 0, misses_ = 0;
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
