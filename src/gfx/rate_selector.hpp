// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: adaptive 60 / 30-full-speed target selection with hysteresis.
//
// Not a player-facing setting: ADR 0004 Q3 was decided "No: user-chosen only" (docs/DECISIONS_LOG.md, 2026-12-15),
// so players pick 60 or 30-full-speed themselves. This class is a measurement tool (RatePolicy::Auto in the
// simulator and benches) that tells perf-engineer which mode a scene could hold; it can also drive a menu hint.
//
// Input per frame: the projected cost of a 1-tick frame, cost60 = logic_ms / ticks + render_ms, so the same
// signal is available while running in either mode. Shader-compile hitches are excluded (they are transient and
// handled by the uber-shader fallback, RENDERER.md §6.3), and decisions use a percentile over a window, so a
// few spikes never flip the mode.
#pragma once
#include "frame_pacer.hpp"
#include "frame_stats.hpp"

#include <cstdint>

namespace ngb::gfx {

struct RateSelectorConfig {
    int window_frames = 120;      // one decision per window (2 s at 60 fps)
    double percentile = 95.0;
    double down_ms = 16.0;        // cost60 percentile above this: 60 cannot be held (16.67 minus margin)
    double up_ms = 13.5;          // must be below this to go back to 60 (gap = hysteresis band)
    int down_windows = 2;         // consecutive bad windows before leaving 60
    int up_windows = 5;           // consecutive good windows before returning to 60 (slower on purpose)
    double min_dwell_s = 10.0;    // minimum time between two switches
    RateMode low_mode = RateMode::FullSpeed30;  // the 30 mode to fall back to (ADR 0004 MVP)
};

struct FrameCostSample {
    double logic_ms = 0;   // game-thread logic for the whole frame (all ticks)
    int ticks = 1;
    double render_ms = 0;  // render-thread recording + submit
    bool compile_hitch = false;
    double dt_s = 1.0 / 60.0;  // wall time this frame took (for the dwell timer)
};

class AdaptiveRateSelector {
public:
    explicit AdaptiveRateSelector(const RateSelectorConfig& cfg = {}, RateMode initial = RateMode::Fps60);
    // Returns the mode to use from the next frame on.
    RateMode update(const FrameCostSample& s);
    RateMode mode() const { return mode_; }
    std::uint64_t switches() const { return switches_; }
    double last_window_percentile() const { return last_pct_; }

private:
    RateSelectorConfig cfg_;
    RateMode mode_;
    FrameTimeHistory window_;
    int frames_in_window_ = 0;
    int bad_ = 0, good_ = 0;
    double since_switch_s_ = 1e9;
    std::uint64_t switches_ = 0;
    double last_pct_ = 0;
};

}  // namespace ngb::gfx
