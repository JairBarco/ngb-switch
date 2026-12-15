// SPDX-License-Identifier: GPL-3.0-or-later
// Performance overlay widgets: FPS, frame time, CPU/GPU milliseconds, P95/P99, late-frame counter and a frame-time graph.
// Fed through the frame statistics interface of src/gfx (gfx::FrameTimeHistory for the percentile maths, gfx::FramePacer for the
// late-frame counter and the rate mode). Drawing goes through the DrawList like the menu, so it works in any backend.
#pragma once
#include <cstdint>
#include <vector>

#include "../gfx/frame_pacer.hpp"
#include "../gfx/frame_stats.hpp"
#include "drawlist.hpp"
#include "loc.hpp"

namespace ngb::overlay {

struct PerfSample {
    double frame_ms = 0;  // present-to-present interval
    double cpu_ms = 0;    // game thread work for this frame
    double gpu_ms = 0;    // GPU time for this frame (timestamp queries; 0 when unavailable)
};

class PerfOverlay {
public:
    static constexpr std::size_t kGraphSamples = 120;  // 2 s at 60 fps
    PerfOverlay();

    void push(const PerfSample& s);
    // Counters and rate mode of the frame pacer (gfx/frame_pacer.hpp).
    void set_pacer(const gfx::FramePacer& p);
    void set_pacer_counters(std::uint64_t late, std::uint64_t presented, gfx::RateMode mode);
    void clear();

    std::size_t size() const { return graph_.size(); }
    gfx::FrameStats stats() const { return history_.stats(); }  // over the last 600 frames
    double fps() const;                                         // from the mean of the last 30 frames
    double cpu_avg() const;                                     // mean of the last 30 frames
    double gpu_avg() const;
    std::uint64_t late_frames() const { return late_; }

    // Top-left panel. scale 0 picks 1 below 1000 px height, else 2. Returns the panel size in pixels.
    void draw(DrawList& dl, int surface_w, int surface_h, Lang lang, bool high_contrast, int scale = 0) const;

private:
    gfx::FrameTimeHistory history_;
    std::vector<PerfSample> graph_;  // last kGraphSamples, oldest first
    std::uint64_t late_ = 0, presented_ = 0;
    gfx::RateMode mode_ = gfx::RateMode::Fps60;
    bool have_pacer_ = false;
};

// Bar colour by frame time: <= 17.5 ms green, <= 34.5 ms yellow, above red (60 / 30 fps budgets plus jitter).
Color frame_time_color(double ms, bool high_contrast);

}  // namespace ngb::overlay
