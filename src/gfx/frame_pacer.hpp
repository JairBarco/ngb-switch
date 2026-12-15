// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: frame pacer (RENDERER.md §12, ADR 0004 §1-2).
//
// What it does
// - Decides when the presenter submits each rendered frame so that a frame is never shown earlier than
//   "last shown vblank + N vblanks", N = max(guest flips for this frame, rate-mode minimum).
// - Phase-locks to the panel: targets are computed from the vblank on which the previous frame was actually
//   shown (or the vsync event), never from a second free-running timer. nfsmw-nx found that a 30 Hz process
//   timer beating against the 30 Hz panel cadence gave "most frames at 33.3 ms and every few seconds one at 50"
//   (https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/app/src/nfsmw_ajustes_graficos.cpp).
// - Never drops a rendered frame (nfsmw: dropping late frames raised frames over 50 ms from 8.2 % to 47.5 %,
//   RENDERER.md §12). A late frame is presented immediately and the cadence re-phases from where it landed.
// - Keeps the swap interval correct across swapchain re-creation. nfsmw-nx: the Horizon WSI resets the interval
//   when the swapchain is created (docked <-> handheld), and re-applying a non-zero interval over IMMEDIATE
//   silently brought back FIFO blocking (same file, comment on nfsmw_intervalo_swap).
//
// Two different "30 fps" modes, never mixed up (RENDERER.md §12):
// - RateMode::PresentCap30: game logic and recording stay at 60; only every other guest frame is submitted and
//   presented. Saves GPU only.
// - RateMode::FullSpeed30: ADR 0004's MVP. The game's own 2-tick-per-frame mode is forced through the
//   TickModeController below (implemented by the runtime; owners perf-engineer + recomp-engineer). The game
//   records and draws once per 2 ticks; the renderer only paces at 2 vblanks.
//
// Pure logic: time comes in as arguments, so it runs under a simulated clock (pacer_sim.hpp) and on the console.
#pragma once
#include <cstdint>

namespace ngb::gfx {

using Nanos = std::int64_t;
constexpr Nanos kNsPerMs = 1000000;
inline double ns_to_ms(Nanos n) { return static_cast<double>(n) / 1e6; }
inline Nanos ms_to_ns(double ms) { return static_cast<Nanos>(ms * 1e6 + (ms >= 0 ? 0.5 : -0.5)); }

enum class PresentMode { Immediate, Fifo };  // Horizon WSI exposes only these two (RENDERER.md §2)
enum class RateMode { Fps60, PresentCap30, FullSpeed30 };
const char* to_string(RateMode m);
// ADR 0004 Q3 is decided: no automatic 60<->30 switching for players. Auto exists for simulation and benches only.
enum class RatePolicy { Manual, Auto };

// ---- ADR 0004 forced 2-tick contract ------------------------------------------------------------------------
// Implemented by the runtime that owns the game loop (not by the renderer). The renderer only asks and reads.
class TickModeController {
public:
    virtual ~TickModeController() = default;
    // False if the build cannot force the game's 2-tick mode (e.g. the hook is not located yet: needs the dump).
    virtual bool supports_forced_two_tick() const = 0;
    // Ask for 1 or 2 logic ticks per presented frame. Takes effect at the next frame boundary (a safe point the
    // runtime chooses); returns false if refused. Requesting 1 releases the force; the game may still pick 2 in
    // scenes that use it by design.
    virtual bool request_ticks_per_frame(int ticks) = 0;
    // Ticks the frame currently being recorded will advance (1 or 2). Read once per frame by the pacer.
    virtual int ticks_per_frame() const = 0;
};

struct PacerConfig {
    PresentMode present_mode = PresentMode::Immediate;
    RateMode rate = RateMode::Fps60;
    Nanos vblank_period = 16666667;  // 60 Hz panel (nominal; the real period is measured from vsync events)
    // Present this long before the target vblank so the compositor latches it on that vblank. Design default
    // (unverified on Horizon): must exceed the compositor's latch latency.
    Nanos latch_margin = 1500000;
};

class FramePacer {
public:
    explicit FramePacer(const PacerConfig& cfg = {});

    const PacerConfig& config() const { return cfg_; }
    void set_rate_mode(RateMode m);
    void set_present_mode(PresentMode m);
    RateMode rate_mode() const { return cfg_.rate; }

    // PresentCap30 submits only every other guest frame to the GPU. The skipped frame is still recorded (game
    // logic and draw recording stay at 60, so the CPU cost stays: RENDERER.md §12), but it is never submitted,
    // so nothing is "dropped" after GPU work. Other modes submit every frame.
    bool should_submit(std::uint64_t guest_frame) const;

    // Minimum number of vblanks between two shown frames for a frame that advanced `guest_flips` vblanks.
    int min_vblanks(int guest_flips) const;

    // A rendered frame is ready at `now`. Returns when to submit the present (>= now). In FIFO mode the driver
    // blocks instead, so this returns `now` and the interval goes through swap_interval_to_apply().
    Nanos present_time(Nanos now, int guest_flips);

    // Feedback from the display side: the vblank on which the last presented frame became visible (from the
    // vsync event / present timing). Phase-locks the cadence. If never called, the pacer predicts it.
    void on_frame_shown(Nanos vblank_time);
    // Optional vsync event feed (viGetDisplayVsyncEvent on Horizon; unverified as a timing source). Refines the
    // vblank phase used for prediction.
    void on_vblank(Nanos vblank_time);
    // First vblank at or after t on the current phase estimate.
    Nanos next_vblank_at_or_after(Nanos t) const;

    // Swap-interval guard. Call before every present; returns the interval to apply with
    // nwindowSetSwapInterval / the WSI, or -1 when nothing must be applied (avoids an IPC per frame).
    int swap_interval_to_apply(int guest_flips);
    void on_swapchain_recreated();

    // Counters for the telemetry overlay.
    std::uint64_t late_frames() const { return late_; }
    std::uint64_t presented_frames() const { return presented_; }

private:
    PacerConfig cfg_;
    bool have_shown_ = false;
    Nanos last_shown_ = 0;
    Nanos last_present_ = 0;
    bool have_phase_ = false;
    Nanos phase_ = 0;
    int applied_interval_ = -1;  // -1: unknown (after creation the WSI may have reset it)
    std::uint64_t late_ = 0, presented_ = 0;
};

}  // namespace ngb::gfx
