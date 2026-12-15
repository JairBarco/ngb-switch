// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: simulated-clock harness for the frame pacer.
//
// Feeds synthetic per-frame work traces (all generated from a seed; no game data) through a model of the
// Horizon presentation path and reports the ADR 0004 metrics: speed (logic ticks per wall second / 60, overall
// and worst 10 s window), cadence (share of shown intervals off their nominal interval) and the frame-time
// histogram of shown intervals.
//
// Display model (a model, not a measurement; to be checked on the console with RENDERER.md scene S15):
// - The panel has vblanks every `panel_period_ms` from t = 0.
// - IMMEDIATE (swap interval 0): the present never blocks; the compositor shows the newest frame on the first
//   vblank at or after present + compose_latch_ms. Horizon's compositor composes at 60 Hz, so IMMEDIATE does
//   not tear (nfsmw-nx vulkan_presenter.cpp comments, RENDERER.md §12). Two frames landing on the same vblank:
//   the older one is never shown ("compositor drop").
// - FIFO with interval N: a frame is shown at the first vblank >= ready that is also >= previous + N vblanks,
//   and the producer spends `fifo_present_block_ms` inside the present call (nfsmw measured the producer
//   5.54-6.82 ms inside presentation and a 6.3-7.8 ms GPU gap with FIFO; same source).
// - The CPU work of one frame is logic_ms_per_tick * ticks + render_ms, run serially (conservative: the real
//   render thread overlaps the game thread).
#pragma once
#include "frame_pacer.hpp"
#include "frame_stats.hpp"
#include "rate_selector.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ngb::gfx {

struct TraceFrame {
    double logic_ms_per_tick = 0;
    double render_ms = 0;
    bool compile_hitch = false;
};

enum class TraceKind {
    Steady,        // fits 60 comfortably: ~13.5 ms
    Spiky,         // fits 60, 3 % of frames spike to 20-30 ms
    CpuBound,      // ~21 ms at 1 tick (cannot hold 60); ~30 ms at 2 ticks (fits 30)
    ShaderHitch,   // steady, plus rare 60-245 ms compile hitches (the range ngbrecomp-nx reported, RENDERER.md §6.3)
    Borderline30,  // 2-tick frames near 31 ms with occasional 40-45 ms spikes: the swap-interval-2 trap
};
const char* to_string(TraceKind k);
std::vector<TraceFrame> make_trace(TraceKind kind, int frames, std::uint64_t seed);

// Test double for the ADR 0004 contract: a request takes effect at the next frame boundary.
class FakeTickController final : public TickModeController {
public:
    explicit FakeTickController(bool supported = true) : supported_(supported) {}
    bool supports_forced_two_tick() const override { return supported_; }
    bool request_ticks_per_frame(int ticks) override;
    int ticks_per_frame() const override { return current_; }
    void begin_frame() { current_ = pending_; }
    int requests() const { return requests_; }

private:
    bool supported_;
    int current_ = 1, pending_ = 1, requests_ = 0;
};

struct SimConfig {
    PacerConfig pacer;
    RatePolicy policy = RatePolicy::Manual;
    RateSelectorConfig selector;
    double panel_period_ms = 1000.0 / 60.0;
    double compose_latch_ms = 0.5;
    double fifo_present_block_ms = 7.0;
    bool shown_feedback = true;          // pass on_frame_shown to the pacer (phase lock)
    bool free_running_timer = false;     // anti-pattern under test: present on a separate timer
    double timer_period_ms = 1000.0 / 30.0;
    int swapchain_recreate_at = -1;      // frame index of a docked <-> handheld swapchain re-creation
    bool tick_mode_supported = true;
};

struct SimResult {
    std::vector<double> shown_intervals_ms;
    std::vector<double> nominal_ms;  // nominal interval for each shown interval (mode-dependent)
    FrameStats stats;
    double speed = 0;                // overall
    double min_window_speed = 0;     // worst 10 s window
    double off_cadence = 0;          // share of shown intervals more than 1 ms off nominal
    std::size_t frames_rendered = 0;
    std::size_t compositor_dropped = 0;
    std::size_t early_shows = 0;     // shown before last + N vblanks (must stay 0 with the pacer)
    std::size_t swap_interval_calls = 0;
    std::uint64_t mode_switches = 0;
    RateMode final_mode = RateMode::Fps60;
    std::size_t count_ge(double ms) const;
};

SimResult simulate(const std::vector<TraceFrame>& trace, const SimConfig& cfg);
std::string summarize(const SimResult& r);

}  // namespace ngb::gfx
