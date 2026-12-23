// SPDX-License-Identifier: GPL-3.0-or-later
// rc11b shadow PCF budget (NGB_PGRAPH_SHADOW_PCF_BUDGET=<draws>, 0 = off, the default). The rc11 console log (diag-006)
// drew 40-70 thousand shadow-map stages a minute in the level 2 fights (many enemies, each with its own projected
// shadow), where the frames ran late. Shadow maps sample with a 2x2 PCF (four compares) on Shadows Medium and up. With
// a budget, a frame that follows one with more shadow-map draws than the budget samples them with one compare, as
// Shadows Low does, and keeps doing so until a frame draws at most 3/4 of the budget (no flicker at the threshold).
// Off, nothing changes. The renderer counts in draw() and ends the frame at each flip.
//
// rc12 (still off by default: no measured gain, and the Mac routes never engage it): with an overrun threshold the
// shed starts only when, besides the draw count, the GPU time of the most recent measured frame is at least that many
// ms, so a scene that fits its frame keeps the 2x2 PCF however many shadows it draws. The release is by draw count
// only (GPU time falls once the PCF is shed; releasing on it would flicker). kShadowPcfBudgetDraws and
// kShadowPcfOverrunMs are the suggested values for a console A/B (NGB_PGRAPH_SHADOW_PCF_BUDGET=24; the gate defaults to
// 25 ms once a budget is set, NGB_PGRAPH_SHADOW_PCF_OVERRUN_MS=0 is the rc11b rule, draw count only). The 24 draws are
// an estimate from console per-minute totals (40-70 thousand shadow-map stages a minute in the level 2 fights); 25 ms
// is three quarters of the 33.3 ms slot.
#pragma once

#include <cstdint>

namespace ngb::gfx {

constexpr unsigned kShadowPcfBudgetDraws = 24;
constexpr double kShadowPcfOverrunMs = 25.0;
// rc12 spike step: a measured frame with at least this much GPU time (a missed 30 fps slot on the GPU alone) and any
// shadow-map draw sheds the PCF for the next kShadowPcfSpikeHold frames, whatever the draw count; another such frame
// starts the hold again. A reaction to one frame, not to a window mean (the fight spikes of the rc11b console log are
// one to three frames of 42-75 ms at a mean of 11-14 ms). Off by default; NGB_PGRAPH_SHADOW_PCF_SPIKE_MS=33.3 turns it on.
constexpr double kShadowPcfSpikeMs = 33.3;
constexpr unsigned kShadowPcfSpikeHold = 60;

class ShadowPcfBudget {
public:
    void set_budget(unsigned draws) { budget_ = draws; }
    // 0: the draw count alone decides (rc11b). Otherwise the shed also needs a recent frame with this much GPU time.
    void set_overrun_ms(double ms) { overrun_ms_ = ms > 0 ? ms : 0; }
    double overrun_ms() const { return overrun_ms_; }
    // 0 ms: no spike step.
    void set_spike(double ms, unsigned hold_frames) {
        spike_ms_ = ms > 0 ? ms : 0;
        spike_frames_ = hold_frames;
        if (spike_ms_ <= 0) spike_hold_ = 0;
    }
    double spike_ms() const { return spike_ms_; }
    std::uint64_t spikes() const { return spikes_; }   // frames that started or renewed a spike hold
    unsigned budget() const { return budget_; }
    // One shadow-map stage drawn in the current frame.
    void draw() { ++frame_draws_; }
    // False while the PCF is shed (the frame samples with one compare).
    bool pcf() const { return !shed_ && spike_hold_ == 0; }
    // At a flip: decides the next frame, counts shed frames, starts a new count.
    // gpu_ms: GPU time of the most recent measured frame (below 0: unknown, which never starts a shed under an overrun
    // threshold).
    void end_frame(double gpu_ms = -1) {
        if (budget_) {
            if (frame_draws_ > budget_ && (overrun_ms_ <= 0 || gpu_ms >= overrun_ms_)) shed_ = true;
            else if (static_cast<std::uint64_t>(frame_draws_) * 4u <= static_cast<std::uint64_t>(budget_) * 3u) shed_ = false;
        } else {
            shed_ = false;
        }
        if (spike_hold_ > 0) --spike_hold_;
        if (spike_ms_ > 0 && frame_draws_ > 0 && gpu_ms >= spike_ms_) {
            spike_hold_ = spike_frames_;
            ++spikes_;
        }
        if (shed_ || spike_hold_ > 0) ++shed_frames_;
        frame_draws_ = 0;
    }
    std::uint64_t shed_frames() const { return shed_frames_; }

private:
    unsigned budget_ = 0, frame_draws_ = 0;
    double overrun_ms_ = 0, spike_ms_ = 0;
    unsigned spike_frames_ = 0, spike_hold_ = 0;
    std::uint64_t spikes_ = 0;
    bool shed_ = false;
    std::uint64_t shed_frames_ = 0;
};

}  // namespace ngb::gfx
