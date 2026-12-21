// SPDX-License-Identifier: GPL-3.0-or-later
#include "dyn_res.hpp"

#include <algorithm>
#include <cmath>

namespace ngb::gfx {

std::vector<double> dyn_res_steps(double ceiling, double floor_scale) {
    static const double kLadder[] = {2.25, 2.0, 1.75, 1.5, 1.25, 1.0};
    floor_scale = std::max(floor_scale, kDynResHardFloor);   // never below native, whatever the config says
    if (!(ceiling > 0)) ceiling = 1.0;
    std::vector<double> s{ceiling};
    if (ceiling <= floor_scale) return s;
    for (double l : kLadder) {
        if (l < floor_scale - 1e-9) break;
        if (l < s.back() - 1e-3) s.push_back(l);   // strictly below the previous step
    }
    return s;
}

void DynResController::reset(double ceiling) {
    steps_ = dyn_res_steps(ceiling, cfg_.floor_scale);
    idx_ = 0;
    over_ = under_ = 0;
    last_change_ = last_up_ = lock_until_ = -1e18;
    lockout_ = 0;
    last_was_up_ = false;
}

bool DynResController::feed(double gpu_ms, double now_ms) {
    if (!(gpu_ms > 0) || steps_.size() < 2) return false;
    const double budget = cfg_.budget_ms;
    over_ = gpu_ms > budget * cfg_.down_at ? over_ + 1 : 0;
    bool up_ok = false;
    if (idx_ > 0) {
        const double r = steps_[idx_ - 1] / steps_[idx_];
        up_ok = gpu_ms * r * r < budget * cfg_.up_at;   // GPU time about proportional to pixels
    }
    under_ = up_ok ? under_ + 1 : 0;
    if (now_ms - last_change_ < cfg_.cooldown_ms) return false;
    if (over_ >= cfg_.down_windows && idx_ + 1 < steps_.size()) {
        // A step up that did not hold: back off and make the next try wait longer.
        if (last_was_up_ && now_ms - last_up_ < cfg_.up_lockout_ms) {
            lockout_ = std::min(cfg_.max_lockout_ms, lockout_ > 0 ? lockout_ * 2 : cfg_.up_lockout_ms);
            lock_until_ = now_ms + lockout_;
        }
        ++idx_;
        if (gpu_ms > budget * cfg_.jump_at && idx_ + 1 < steps_.size()) ++idx_;
        // rc10: straight to the step the pixel model predicts fits (GPU time about proportional to pixels), instead of
        // one step per cooldown: every step re-creates the render targets, so 2.0 -> 1.0 at 23 ms of 16.7 was four
        // rebuilds where one or two do. Never further than the step that fits; the floor still holds.
        const double fit = steps_[idx_ - 1] * std::sqrt(budget * cfg_.down_at / gpu_ms);
        while (idx_ + 1 < steps_.size() && steps_[idx_] > fit + 1e-9) ++idx_;
        last_was_up_ = false;
        last_change_ = now_ms;
        over_ = under_ = 0;
        ++changes_;
        return true;
    }
    if (under_ >= cfg_.up_windows && idx_ > 0 && now_ms >= lock_until_) {
        --idx_;
        last_was_up_ = true;
        last_up_ = last_change_ = now_ms;
        over_ = under_ = 0;
        ++changes_;
        return true;
    }
    return false;
}

}  // namespace ngb::gfx
