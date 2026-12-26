// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: GPU-time-driven dynamic resolution (docs/perf/QUALITY_KNOBS.md section 4). Pure logic, no Vulkan, no libnx.
//
// The preset's internal scale is the ceiling. The controller is fed the mean GPU time per presented flip over a window
// (about half a second) and picks one of a few discrete scales at or below the ceiling. It steps down quickly when the GPU
// is over the frame budget and steps up slowly, only when the predicted cost at the next scale (GPU time grows about with
// the pixel count) still leaves headroom. A scale change re-creates the render targets at their next use, so changes are
// rate-limited (cooldown) and a step up that has to be undone soon after locks further step-ups out for longer each time.
// On by default since rc7 (supervisor, DECISIONS_LOG 2026-12-19); NGB_DYN_RES=0 in ngb-env.txt turns it off.
#pragma once
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace ngb::gfx {

struct DynResConfig {
    double budget_ms = 16.7;       // frame budget: 1000 / presented fps cap
    double down_at = 0.95;         // step down when the window mean is above budget * down_at ...
    int down_windows = 2;          // ... for this many windows in a row
    double jump_at = 1.5;          // far over (mean above budget * jump_at): two steps at once
    double up_at = 0.75;           // (kDynResUpAt) step up when the predicted cost at the next scale is below budget * up_at ...
    int up_windows = 8;            // ... for this many windows in a row
    double cooldown_ms = 2000;     // no change sooner than this after the previous one
    double up_lockout_ms = 10000;  // after a step up undone within this time, step-ups wait this long (doubles, capped)
    double max_lockout_ms = 120000;
    double floor_scale = 1.0;      // default floor; a preset passes its own to reset() (rc10.1: Performance 0.6)
    // rc11c: one window this far over budget (budget * panic_at) steps down at once instead of after down_windows (the
    // cooldown still spaces changes). 0 = off (the struct default; the console plan sets kDynResPanicAt).
    double panic_at = 0;
    // rc11c (the console sets kDynResFenceMs; NGB_DYN_RES_FENCE_MS=0 in ngb-env.txt turns it off; 0 here = off): the render thread's
    // wait on the GPU fence per flip as a second "over budget" signal. The timestamp queries only cover the game's own
    // passes; the rc11b console log (diag-007) has a minute at scale 2.25 with gpu_ms 10.75 per flip (under 0.95 x 16.7)
    // and fence_ms 15.12: the GPU was the limit (55 flips a second, 36-47 presented) and the controller never saw it.
    // A window whose fence wait per flip is at least this counts as over budget; a step up needs it under half of this.
    double fence_at_ms = 0;
};

// rc10.1: the frame budget the controller aims at. The presented-frame budget (1000 / fps cap: 16.7 ms at 60, 33.3 ms at 30)
// capped by the console GPU knee: the rc6/rc10 console logs show the render thread's fence wait rising once the GPU passes
// about 20 ms per flip, so a 30 fps lock aims at 20 ms, not 33.3 (docs/perf/QUALITY_KNOBS.md section 4).
constexpr double kDynResGpuKneeMs = 20.0;
// rc11c defaults of the console plan (supervisor 2026-12-23; NGB_DYN_RES_HEADROOM=0 and NGB_DYN_RES_FENCE_MS=0 are the
// rc11b values): at a 60 fps target the GPU may use 85 % of the frame, not 95 % (0.8 ms was all that was left for what
// the timestamps do not cover); a window at 1.5 x budget steps at once; 4 ms of fence wait per flip counts as over.
constexpr double kDynResDownAt = 0.95, kDynResDownAt60 = 0.85, kDynResPanicAt = 1.5, kDynResFenceMs = 4.0;
constexpr double kDynResUpAt = 0.75;   // DynResConfig::up_at's default
inline double dyn_res_budget_ms(int fps_cap, double knee_ms = kDynResGpuKneeMs) {
    const double frame = 1000.0 / (fps_cap > 0 ? fps_cap : 60);
    return knee_ms > 0 && knee_ms < frame ? knee_ms : frame;
}

class DynResController {
public:
    explicit DynResController(DynResConfig c = DynResConfig()) : cfg_(c) { reset(1.0); }
    // A new ceiling (preset change, dock change, settings applied): starts at the ceiling with clean history.
    void reset(double ceiling);
    // rc10.1: the preset's own floor and starting scale. start below the ceiling means "supersample only with headroom": the
    // controller begins there and steps up through the ladder while the GPU has room (Quality starts at 1.0).
    void reset(double ceiling, double floor_scale, double start);
    void set_budget_ms(double b) { cfg_.budget_ms = b; }
    double budget_ms() const { return cfg_.budget_ms; }
    // One window: mean GPU ms per flip (ignored when <= 0, e.g. no flips or no timestamps) at time now_ms. True when the
    // scale changed; scale() is the one to apply.
    // fence_ms_per_flip: the render thread's fence wait per flip over the same window (only used with fence_at_ms > 0).
    bool feed(double gpu_ms_per_flip, double now_ms, double fence_ms_per_flip = 0);
    void set_fence_at_ms(double ms) { cfg_.fence_at_ms = ms > 0 ? ms : 0; }
    void set_down_at(double f) { cfg_.down_at = f > 0 ? f : kDynResDownAt; }
    void set_panic_at(double f) { cfg_.panic_at = f > 0 ? f : 0; }
    void set_up_at(double f) { cfg_.up_at = f > 0 ? f : kDynResUpAt; }
    double up_at() const { return cfg_.up_at; }
    // rc13 cadence fix (dyn_res_cadence.hpp, opt-in): back to the floor step with clean windows, as if a change had
    // just happened (the cooldown spaces the climb), keeping the ladder, the lockout and the time-at-scale history. For a
    // resume after a stretch the controller was not fed (a Stable 30 pin): its own step is stale by then. True when the
    // scale changed.
    bool restart_at_floor(double now_ms);
    double down_at() const { return cfg_.down_at; }
    double panic_at() const { return cfg_.panic_at; }
    double fence_at_ms() const { return cfg_.fence_at_ms; }
    int fence_downs() const { return fence_downs_; }   // steps down the fence signal alone asked for
    double scale() const { return steps_.empty() ? 1.0 : steps_[idx_]; }
    double ceiling() const { return steps_.empty() ? 1.0 : steps_.front(); }
    const std::vector<double>& steps() const { return steps_; }
    int changes() const { return changes_; }
    double floor() const { return steps_.empty() ? 1.0 : steps_.back(); }
    // Wall time spent at a scale since construction (across resets; ms), counted between feed() calls.
    double time_at_ms(double scale) const;
    // "1.000:12.5,0.750:3.0" (scale:seconds, highest scale first, scales with time only), for the RENDER_SCALE diag line.
    std::string time_at_summary() const;
    double lockout_ms() const { return lockout_; }

private:
    DynResConfig cfg_;
    std::vector<double> steps_;   // descending; [0] is the ceiling
    std::vector<std::pair<double, double>> time_at_;   // (scale, ms), highest scale first; survives reset()
    double last_feed_ = -1;
    std::size_t idx_ = 0;
    int over_ = 0, under_ = 0, changes_ = 0, fence_downs_ = 0;
    double last_change_ = -1e18, last_up_ = -1e18, lockout_ = 0, lock_until_ = -1e18;
    bool last_was_up_ = false;
};

// The discrete scales tried below a ceiling: the ceiling, then each of the fixed ladder 2.25 / 2.0 / 1.75 / 1.5 / 1.25 / 1.0 /
// 0.875 / 0.75 / 0.6 below it, never under floor. Few steps on purpose: every change re-creates the render targets.
std::vector<double> dyn_res_steps(double ceiling, double floor_scale = 1.0);
// Hard floor: the renderer's smallest scale (render_scale.hpp kMinCustomScale). rc10.1: below the guest's 480 lines is
// allowed for Performance (floor 0.6); a lower floor_scale is raised to this.
constexpr double kDynResHardFloor = 0.5;

}  // namespace ngb::gfx
