// SPDX-License-Identifier: GPL-3.0-or-later
#include "rate_selector.hpp"

#include <algorithm>

namespace ngb::gfx {

AdaptiveRateSelector::AdaptiveRateSelector(const RateSelectorConfig& cfg, RateMode initial)
    : cfg_(cfg), mode_(initial), window_(static_cast<std::size_t>(std::max(8, cfg.window_frames))) {}

RateMode AdaptiveRateSelector::update(const FrameCostSample& s) {
    since_switch_s_ += s.dt_s;
    if (!s.compile_hitch) {
        const int ticks = std::max(1, s.ticks);
        window_.push(s.logic_ms / ticks + s.render_ms);
    }
    if (++frames_in_window_ < cfg_.window_frames) return mode_;
    frames_in_window_ = 0;
    if (window_.size() < static_cast<std::size_t>(cfg_.window_frames / 2)) {  // mostly hitches: no decision
        window_.clear();
        return mode_;
    }
    last_pct_ = window_.percentile(cfg_.percentile);
    window_.clear();

    if (mode_ == RateMode::Fps60) {
        bad_ = last_pct_ > cfg_.down_ms ? bad_ + 1 : 0;
        good_ = 0;
        if (bad_ >= cfg_.down_windows && since_switch_s_ >= cfg_.min_dwell_s) {
            mode_ = cfg_.low_mode;
            ++switches_;
            since_switch_s_ = 0;
            bad_ = 0;
        }
    } else {
        good_ = last_pct_ < cfg_.up_ms ? good_ + 1 : 0;
        bad_ = 0;
        if (good_ >= cfg_.up_windows && since_switch_s_ >= cfg_.min_dwell_s) {
            mode_ = RateMode::Fps60;
            ++switches_;
            since_switch_s_ = 0;
            good_ = 0;
        }
    }
    return mode_;
}

}  // namespace ngb::gfx
