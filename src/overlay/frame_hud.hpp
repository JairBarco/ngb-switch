// SPDX-License-Identifier: GPL-3.0-or-later
// Frame-time readout (ADR 0029): a compact HUD with the average frame time, P95/P99, a graph against the frame budget and a
// warning when the budget is missed. It only reports. It never changes a setting (no automatic switching, ADR 0004 Q3); the
// same samples feed headroom_proven(), the gate for the experimental Enhanced preset. Pure logic plus draw-list output, so the
// host tests drive it with synthetic frames.
#pragma once
#include <cstddef>
#include <vector>

#include "drawlist.hpp"
#include "loc.hpp"

namespace ngb::overlay {

struct FrameSample {
    double frame_ms = 0;  // present-to-present interval
    double work_ms = 0;   // busiest of CPU and GPU time for the frame; 0 = not measured (headroom can then not be proven)
    double cpu_ms = -1;   // busiest thread's CPU time (ADR 0031); negative = not measured
    double gpu_ms = -1;   // GPU busy time over the frame; negative = not measured
};

enum class HudVerdict { NoData, Ok, Over, Spikes };

// The frame budget of a graphics profile: 16.67 ms for 60 fps, 33.33 ms for the 30 fps modes.
inline double frame_budget_ms(bool fps60) { return fps60 ? 1000.0 / 60.0 : 1000.0 / 30.0; }

class FrameHud {
public:
    static constexpr std::size_t kWindow = 600;      // 10 s at 60 fps: the headroom window
    static constexpr std::size_t kGraphSamples = 60;
    static constexpr std::size_t kMeanWindow = 30;
    static constexpr std::size_t kSpikeWindow = 120;

    void push(const FrameSample& s);
    void clear() { ring_.clear(); head_ = 0; }
    std::size_t size() const { return ring_.size(); }

    double mean(std::size_t last_n) const;            // frame ms
    double percentile(double p, std::size_t last_n) const;
    // Mean CPU / GPU work of the last n samples that measured it; negative when none did.
    double mean_cpu(std::size_t last_n) const;
    double mean_gpu(std::size_t last_n) const;
    // Over: the mean of the last 30 frames is more than 5 % above the budget. Spikes: P99 of the last 120 is above twice the budget.
    HudVerdict verdict(double budget_ms) const;
    // True only after a full 10 s window in which every sample had a work time, the cadence held (mean within 3 % of the budget, P99
    // within 15 %) and the work stayed under 80 % of the budget on average and 95 % at P99. A hitch or a missing measurement
    // breaks it. Offering Enhanced is the only use.
    bool headroom_proven(double budget_ms) const;

    // The game's own frame rate (guest flips per second), which the presenter's interval does not show: the presenter
    // holds the display at 60 Hz whatever the game does. Negative = unknown (the panel then shows the presenter only).
    // When known it is the first line of the panel, it decides Over (the game below the profile's rate by more than 5 %),
    // and it must meet the profile's rate for headroom_proven().
    void set_game_fps(double fps) { game_fps_ = fps; }
    double game_fps() const { return game_fps_; }
    // Game speed (ADR 0040): the title's logic ticks per wall second / 60, 1.0 = real time; negative = unknown. When
    // known it is on the game line ("game 30.0 fps  100% speed"), and under 95 % the verdict is Over whatever the fps.
    void set_game_speed(double speed) { game_speed_ = speed; }
    double game_speed() const { return game_speed_; }
    // The internal render scale in force (dynamic resolution moves it); shown on the CPU/GPU line ("1.50x"). <= 0 hides it.
    void set_render_scale(double s) { render_scale_ = s; }
    double render_scale() const { return render_scale_; }

    // Top-right panel. scale 0 picks 1 below 1000 px height, else 2.
    void draw(DrawList& dl, int surface_w, int surface_h, Lang lang, bool high_contrast, double budget_ms, int scale = 0) const;

private:
    FrameSample at(std::size_t i) const;              // i-th oldest
    std::vector<FrameSample> ring_;
    std::size_t head_ = 0;
    double game_fps_ = -1;
    double game_speed_ = -1;
    double render_scale_ = -1;
};

}  // namespace ngb::overlay
