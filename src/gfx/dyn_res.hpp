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
#include <vector>

namespace ngb::gfx {

struct DynResConfig {
    double budget_ms = 16.7;       // frame budget: 1000 / presented fps cap
    double down_at = 0.95;         // step down when the window mean is above budget * down_at ...
    int down_windows = 2;          // ... for this many windows in a row
    double jump_at = 1.5;          // far over (mean above budget * jump_at): two steps at once
    double up_at = 0.75;           // step up when the predicted cost at the next scale is below budget * up_at ...
    int up_windows = 8;            // ... for this many windows in a row
    double cooldown_ms = 2000;     // no change sooner than this after the previous one
    double up_lockout_ms = 10000;  // after a step up undone within this time, step-ups wait this long (doubles, capped)
    double max_lockout_ms = 120000;
    double floor_scale = 1.0;      // never below the guest's own 480 lines
};

class DynResController {
public:
    explicit DynResController(DynResConfig c = DynResConfig()) : cfg_(c) { reset(1.0); }
    // A new ceiling (preset change, dock change, settings applied): starts at the ceiling with clean history.
    void reset(double ceiling);
    void set_budget_ms(double b) { cfg_.budget_ms = b; }
    double budget_ms() const { return cfg_.budget_ms; }
    // One window: mean GPU ms per flip (ignored when <= 0, e.g. no flips or no timestamps) at time now_ms. True when the
    // scale changed; scale() is the one to apply.
    bool feed(double gpu_ms_per_flip, double now_ms);
    double scale() const { return steps_.empty() ? 1.0 : steps_[idx_]; }
    double ceiling() const { return steps_.empty() ? 1.0 : steps_.front(); }
    const std::vector<double>& steps() const { return steps_; }
    int changes() const { return changes_; }
    double lockout_ms() const { return lockout_; }

private:
    DynResConfig cfg_;
    std::vector<double> steps_;   // descending; [0] is the ceiling
    std::size_t idx_ = 0;
    int over_ = 0, under_ = 0, changes_ = 0;
    double last_change_ = -1e18, last_up_ = -1e18, lockout_ = 0, lock_until_ = -1e18;
    bool last_was_up_ = false;
};

// The discrete scales tried below a ceiling: the ceiling, then each of the fixed ladder 2.25 / 2.0 / 1.75 / 1.5 / 1.25 / 1.0
// below it, never under floor. Few steps on purpose: every change re-creates the render targets.
std::vector<double> dyn_res_steps(double ceiling, double floor_scale = 1.0);
// Hard floor: the guest's own 480 lines. A lower floor_scale in the config is raised to it.
constexpr double kDynResHardFloor = 1.0;

}  // namespace ngb::gfx
