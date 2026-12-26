// SPDX-License-Identifier: GPL-3.0-or-later
#include "dyn_res.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ngb::gfx {

std::vector<double> dyn_res_steps(double ceiling, double floor_scale) {
    static const double kLadder[] = {2.25, 2.0, 1.75, 1.5, 1.25, 1.0, 0.875, 0.75, 0.6};
    floor_scale = std::max(floor_scale, kDynResHardFloor);   // never below the renderer's smallest scale
    if (!(ceiling > 0)) ceiling = 1.0;
    std::vector<double> s{ceiling};
    if (ceiling <= floor_scale) return s;
    for (double l : kLadder) {
        if (l < floor_scale - 1e-9) break;
        if (l < s.back() - 1e-3) s.push_back(l);   // strictly below the previous step
    }
    return s;
}

void DynResController::reset(double ceiling) { reset(ceiling, cfg_.floor_scale, ceiling); }

void DynResController::reset(double ceiling, double floor_scale, double start) {
    steps_ = dyn_res_steps(ceiling, floor_scale);
    idx_ = 0;
    // Start at the highest step at or below `start` (the ceiling when start >= ceiling).
    while (idx_ + 1 < steps_.size() && steps_[idx_] > start + 1e-9) ++idx_;
    last_feed_ = -1;
    over_ = under_ = 0;
    last_change_ = last_up_ = lock_until_ = -1e18;
    lockout_ = 0;
    last_was_up_ = false;
}

bool DynResController::restart_at_floor(double now_ms) {
    if (steps_.empty()) return false;
    const std::size_t before = idx_;
    idx_ = steps_.size() - 1;
    over_ = under_ = 0;
    last_change_ = now_ms;
    last_was_up_ = false;
    if (idx_ == before) return false;
    ++changes_;
    return true;
}

double DynResController::time_at_ms(double scale) const {
    for (const auto& e : time_at_)
        if (std::fabs(e.first - scale) < 1e-6) return e.second;
    return 0;
}

std::string DynResController::time_at_summary() const {
    std::string out;
    char b[48];
    for (const auto& e : time_at_) {
        if (e.second <= 0) continue;
        std::snprintf(b, sizeof b, "%s%.3f:%.1f", out.empty() ? "" : ",", e.first, e.second / 1000.0);
        out += b;
    }
    return out.empty() ? "none" : out;
}

bool DynResController::feed(double gpu_ms, double now_ms, double fence_ms) {
    // Time at the scale in force since the previous window (also on windows without data: the scale was still shown).
    if (last_feed_ >= 0 && now_ms > last_feed_ && idx_ < steps_.size()) {
        const double sc = steps_[idx_];
        auto it = time_at_.begin();
        while (it != time_at_.end() && it->first > sc + 1e-6) ++it;
        if (it == time_at_.end() || std::fabs(it->first - sc) > 1e-6) it = time_at_.insert(it, {sc, 0.0});
        it->second += now_ms - last_feed_;
    }
    last_feed_ = now_ms;
    if (!(gpu_ms > 0) || steps_.size() < 2) return false;
    const double budget = cfg_.budget_ms;
    const bool gpu_over = gpu_ms > budget * cfg_.down_at;
    const bool fence_over = cfg_.fence_at_ms > 0 && fence_ms >= cfg_.fence_at_ms;
    over_ = gpu_over || fence_over ? over_ + 1 : 0;
    if (cfg_.panic_at > 0 && gpu_ms > budget * cfg_.panic_at && over_ < cfg_.down_windows) over_ = cfg_.down_windows;
    bool up_ok = false;
    if (idx_ > 0) {
        const double r = steps_[idx_ - 1] / steps_[idx_];
        up_ok = gpu_ms * r * r < budget * cfg_.up_at;   // GPU time about proportional to pixels
        if (cfg_.fence_at_ms > 0 && fence_ms >= cfg_.fence_at_ms * 0.5) up_ok = false;   // already waiting on the GPU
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
        if (!gpu_over) ++fence_downs_;   // one step: the fence wait says "over", not by how much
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
