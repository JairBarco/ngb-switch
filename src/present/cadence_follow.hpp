// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch present: the presenter follows the game's cadence (rc12, opt-in: NGB_PACE_FOLLOW=1 in ngb-env.txt).
//
// With a 60 fps target the presenter shows a frame on every vblank. In heavy scenes the game itself runs at 30 (ADR 0040:
// two ticks a frame, a flip every second guest vblank), and its flips do not land on a fixed display vblank: a frame is
// on screen for one, two or three vblanks (16.7 / 33.3 / 50 ms), which reads as stutter at a steady 30 flips a second.
// The rc11b console log (diag-007) has 85 % of the level's game frames at the 30 cadence under a 60 target.
//
// This class watches the game's flips per second, as the presenter sees them, and asks for swap interval two (a new
// frame every second vblank, each shown for exactly two) while the game holds the 30 cadence, and for interval one again
// when the game is back at 60. Pure logic: one call per presenter cycle with the flips since the previous call.
//
// Hysteresis: interval two after `to_two_windows` one-second windows in a row inside the 30 band; back to one after
// `to_one_windows` in a row at 60, and never sooner than `dwell_ms` after the last change. A return to two within
// `bounce_ms` of leaving it doubles the windows the next step to one needs (up to `to_one_max`), so a scene at the edge
// settles at 30 instead of switching every few seconds. Windows outside both bands (loading, a paused game, a stall)
// decide nothing. The caller turns it off (reset) while the menu is open or the guest is parked.
#pragma once
#include <cstdint>

namespace ngb::present {

struct CadenceFollowConfig {
    double window_ms = 1000;
    double band30_lo = 24, band30_hi = 36;   // flips per second that count as "the game is at 30"
    double band60_lo = 50;                   // at or above: "the game is at 60"
    int to_two_windows = 2;
    int to_one_windows = 1, to_one_max = 16;
    double dwell_ms = 3000;
    double bounce_ms = 10000;
};

class CadenceFollow {
public:
    explicit CadenceFollow(CadenceFollowConfig c = CadenceFollowConfig()) : cfg_(c), need_one_(c.to_one_windows) {}
    void set_enabled(bool on) {
        on_ = on;
        reset();
    }
    bool enabled() const { return on_; }
    // The profile, the dock state or the backend changed, the menu opened, the guest parked: interval one, clean streaks.
    // The bounce back-off stays (the scene did not change).
    void reset() {
        interval_ = 1;
        in30_ = in60_ = 0;
        win_start_ = -1;
        win_flips_ = 0;
    }
    // One presenter cycle at now_ms with the guest flips since the previous call. True when interval() changed.
    bool update(double now_ms, std::uint64_t flips) {
        if (!on_) return false;
        if (win_start_ < 0) {
            win_start_ = now_ms;
            win_flips_ = 0;
            return false;
        }
        win_flips_ += flips;
        const double span = now_ms - win_start_;
        if (span < cfg_.window_ms) return false;
        const double fps = static_cast<double>(win_flips_) * 1000.0 / span;
        win_start_ = now_ms;
        win_flips_ = 0;
        last_fps_ = fps;
        const bool at30 = fps >= cfg_.band30_lo && fps <= cfg_.band30_hi;
        const bool at60 = fps >= cfg_.band60_lo;
        in30_ = at30 ? in30_ + 1 : 0;
        in60_ = at60 ? in60_ + 1 : 0;
        if (now_ms - last_change_ < cfg_.dwell_ms) return false;
        if (interval_ == 1 && in30_ >= cfg_.to_two_windows) {
            if (now_ms - last_to_one_ < cfg_.bounce_ms) {   // 60 did not hold: wait longer before trying it again
                need_one_ = need_one_ * 2 > cfg_.to_one_max ? cfg_.to_one_max : need_one_ * 2;
                ++bounces_;
            } else {
                need_one_ = cfg_.to_one_windows;
            }
            return change(2, now_ms);
        }
        if (interval_ == 2 && in60_ >= need_one_) {
            last_to_one_ = now_ms;
            return change(1, now_ms);
        }
        return false;
    }
    int interval() const { return interval_; }
    double last_fps() const { return last_fps_; }
    std::uint64_t changes() const { return changes_; }
    std::uint64_t bounces() const { return bounces_; }
    int need_one_windows() const { return need_one_; }

private:
    bool change(int to, double now_ms) {
        interval_ = to;
        last_change_ = now_ms;
        in30_ = in60_ = 0;
        ++changes_;
        return true;
    }
    CadenceFollowConfig cfg_;
    bool on_ = false;
    int interval_ = 1, in30_ = 0, in60_ = 0, need_one_ = 1;
    double win_start_ = -1, last_change_ = -1e18, last_to_one_ = -1e18, last_fps_ = 0;
    std::uint64_t win_flips_ = 0, changes_ = 0, bounces_ = 0;
};

}  // namespace ngb::present
