// SPDX-License-Identifier: GPL-3.0-or-later
// rc13 dyn-res cadence fix (RC12 console analysis fix 2, F3 + F4), opt-in: NGB_DYN_RES_CADENCE=1 (unset or 0: off,
// the default; the Lab's "Dyn-res cadence (test)" row sets it). Pure policy over DynResController; no libnx, no Vulkan.
//  (a) Stable 30 step back to level 0: dynamic resolution restarts at its floor and climbs, instead of resuming the
//      step it had before the pin (the RC12 log: every step up brought back 2.0, then GPU hitch bursts and a step
//      back down within seconds).
//  (b) While the game runs two ticks per frame (30 fps under a 60 target), the controller budgets against the game's
//      own frame (1000 * ticks / 60 = 33.3 ms) and steps up a little more readily (kDynResCadenceUpAt), so the scale
//      can sit at 1.5-2.0 instead of being pinned to 1.0 by a 16.7 ms budget the game never runs at. Back at one tick
//      per frame, the plan's own budget and step-up rule return.
// Changes the image (resolution) and GPU timing when set: founder's OK before any default.
#pragma once
#include <algorithm>
#include <cstdlib>

#include "dyn_res.hpp"

namespace ngb::gfx {

// Step-up threshold in cadence mode: the predicted cost at the next step must stay under 90 % of the game's frame
// (the default 0.75 is tuned for a 16.7 ms budget; the RC12 console's GPU time barely follows the scale, 18.8 ms at
// 1.0 and 23.7 ms at 1.5, so the pixel model over-predicts). [estimate, for the console A/B]
constexpr double kDynResCadenceUpAt = 0.9;

inline bool dyn_res_cadence_from_env() {
    const char* e = std::getenv("NGB_DYN_RES_CADENCE");
    return e && *e && *e != '0';
}

class DynResCadence {
public:
    explicit DynResCadence(bool on = dyn_res_cadence_from_env()) : on_(on) {}
    bool on() const { return on_; }
    void set_on(bool on) { on_ = on; }

    // (a) After a Stable 30 step from `before` to `after`: true when dynamic resolution was moved to its floor (the
    // caller re-applies the quality). Only a step back to level 0 (the pin released) does anything.
    bool on_stable30_step(int before, int after, DynResController& d, double now_ms) const {
        if (!on_ || before <= 0 || after != 0) return false;
        return d.restart_at_floor(now_ms);
    }

    // (b) The budget and step-up rule for the current cadence: `plan_budget_ms` (the preset plan's) at one tick per
    // frame or with the policy off, else at least the game's frame time.
    double budget_ms(double plan_budget_ms, unsigned ticks_per_frame) const {
        if (!on_ || ticks_per_frame < 2) return plan_budget_ms;
        return std::max(plan_budget_ms, 1000.0 * ticks_per_frame / 60.0);
    }
    double up_at(unsigned ticks_per_frame) const { return on_ && ticks_per_frame >= 2 ? kDynResCadenceUpAt : kDynResUpAt; }
    // Applies (b) to the controller; true when the budget changed (for a diag line). Off: never touches it.
    bool apply(DynResController& d, double plan_budget_ms, unsigned ticks_per_frame) const {
        if (!on_) return false;
        const double b = budget_ms(plan_budget_ms, ticks_per_frame);
        const bool changed = b != d.budget_ms();
        d.set_budget_ms(b);
        d.set_up_at(up_at(ticks_per_frame));
        return changed;
    }

private:
    bool on_;
};

}  // namespace ngb::gfx
