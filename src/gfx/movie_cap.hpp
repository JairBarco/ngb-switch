// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: no supersampling while a movie plays (rc12; NGB_PGRAPH_MOVIE_SCALE_CAP=0 turns it off).
//
// A movie frame is 720x480. A preset above the panel's size (Quality handheld: 2.25 x = 1620x1080 on a 720-line panel)
// draws it into a target larger than the screen and scales it down again: GPU time for nothing. The rc11b console log
// (diag-007) has the prologue at 2.25 x with the render thread waiting 15 ms per flip on the GPU, 55 flips a second.
// While a movie plays, the render scale is capped at the scale whose height is the panel's (1.5 handheld, 2.25 docked):
// the movie upscaler (FSR 1) still has the whole panel to upscale to, and nothing above it is rendered.
//
// Pure logic: fed once per window with the movie frames and the flips of that window.
#pragma once
#include <cstdint>

namespace ngb::gfx {

struct MovieCapConfig {
    std::uint64_t min_movie_frames = 5;   // a window with fewer new movie frames is not a movie ...
    double min_share = 1.0 / 3.0;         // ... nor one where fewer than this share of the flips brought one
    int on_windows = 2;                   // windows in a row before the cap applies (about a second)
    int off_windows = 2;                  // and before it is lifted
};

class MovieCap {
public:
    explicit MovieCap(MovieCapConfig c = MovieCapConfig()) : cfg_(c) {}
    void set_enabled(bool on) {
        on_ = on;
        if (!on) active_ = false, yes_ = no_ = 0;
    }
    bool enabled() const { return on_; }
    // One window. True when active() changed.
    bool update(std::uint64_t movie_frames, std::uint64_t flips) {
        if (!on_) return false;
        const bool movie = movie_frames >= cfg_.min_movie_frames && flips > 0 &&
                           static_cast<double>(movie_frames) >= cfg_.min_share * static_cast<double>(flips);
        yes_ = movie ? yes_ + 1 : 0;
        no_ = movie ? 0 : no_ + 1;
        const bool was = active_;
        if (!active_ && yes_ >= cfg_.on_windows) active_ = true;
        else if (active_ && no_ >= cfg_.off_windows) active_ = false;
        if (active_ != was) ++changes_;
        return active_ != was;
    }
    bool active() const { return active_; }
    std::uint64_t changes() const { return changes_; }
    // The scale to render at: `scale` unless a movie plays and it is above the panel's (panel_lines / 480).
    double apply(double scale, int panel_lines) const {
        if (!active_ || panel_lines <= 0) return scale;
        const double cap = panel_lines / 480.0;
        return scale > cap ? cap : scale;
    }

private:
    MovieCapConfig cfg_;
    bool on_ = true, active_ = false;
    int yes_ = 0, no_ = 0;
    std::uint64_t changes_ = 0;
};

}  // namespace ngb::gfx
