// SPDX-License-Identifier: GPL-3.0-or-later
// rc11b shadow PCF budget (NGB_PGRAPH_SHADOW_PCF_BUDGET=<draws>, 0 = off, the default). The rc11 console log (diag-006)
// drew 40-70 thousand shadow-map stages a minute in the level 2 fights (many enemies, each with its own projected
// shadow), where the frames ran late. Shadow maps sample with a 2x2 PCF (four compares) on Shadows Medium and up. With
// a budget, a frame that follows one with more shadow-map draws than the budget samples them with one compare, as
// Shadows Low does, and keeps doing so until a frame draws at most 3/4 of the budget (no flicker at the threshold).
// Off, nothing changes. The renderer counts in draw() and ends the frame at each flip.
#pragma once

#include <cstdint>

namespace ngb::gfx {

class ShadowPcfBudget {
public:
    void set_budget(unsigned draws) { budget_ = draws; }
    unsigned budget() const { return budget_; }
    // One shadow-map stage drawn in the current frame.
    void draw() { ++frame_draws_; }
    // False while the PCF is shed (the frame samples with one compare).
    bool pcf() const { return !shed_; }
    // At a flip: decides the next frame, counts shed frames, starts a new count.
    void end_frame() {
        if (budget_) {
            if (frame_draws_ > budget_) shed_ = true;
            else if (static_cast<std::uint64_t>(frame_draws_) * 4u <= static_cast<std::uint64_t>(budget_) * 3u) shed_ = false;
        } else {
            shed_ = false;
        }
        if (shed_) ++shed_frames_;
        frame_draws_ = 0;
    }
    std::uint64_t shed_frames() const { return shed_frames_; }

private:
    unsigned budget_ = 0, frame_draws_ = 0;
    bool shed_ = false;
    std::uint64_t shed_frames_ = 0;
};

}  // namespace ngb::gfx
