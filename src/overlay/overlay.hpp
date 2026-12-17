// SPDX-License-Identifier: GPL-3.0-or-later
// Glue between the platform input and the menu: opens/closes on the platform chord (default Minus+R, platform::kOverlayChord;
// [general] overlay_chord rebinds it),
// turns pad state into menu navigation events with hold-to-repeat, blocks game input while the menu is open, and
// draws performance overlay + menu. One instance per process, driven from the presenter thread once per frame.
#pragma once
#include <cstdint>

#include "menu.hpp"
#include "frame_hud.hpp"
#include "menu_view.hpp"
#include "perf_overlay.hpp"

namespace ngb::overlay {

constexpr int kChordHoldMs = 500;   // hold Minus+R (or the configured chord) this long to open the menu

struct PadFrame {
    std::uint64_t buttons = 0;       // platform::SwBtn bits, as read from the pad this frame
    std::int32_t lx = 0, ly = 0;     // left stick, libnx range, y up positive
    bool touch_down = false;         // a finger is on the screen
    int touch_x = 0, touch_y = 0;    // surface pixels
};

struct OverlayOutput {
    bool block_game_input = false;   // menu open: feed the game neutral input (sticks too)
    std::uint64_t game_buttons = 0;  // buttons the game may see: chord stripped, held-at-close buttons swallowed
    bool want_pause = false;         // the runtime may pause the game if it has a pause hook
    // The verdict as a filter, for input sampled later than this update (late sampling at the guest vblank, ADR 0031):
    // game buttons = block ? 0 : strip_overlay_chord(raw, chord) & ~swallow.
    std::uint64_t chord = 0, swallow = 0;
};

class OverlayController {
public:
    OverlayController(const Settings& loaded, OperationMode mode, Lang system_lang = Lang::En)
        : menu(loaded, mode, system_lang) {}

    Menu menu;
    PerfOverlay perf;
    FrameHud hud;   // frame-time readout (ADR 0029); the presenter pushes one sample per presented frame

    void push_frame(double frame_ms, double work_ms = 0) { hud.push(FrameSample{frame_ms, work_ms}); }
    // CPU and GPU work kept apart (ADR 0031); negative = not measured. The work time is the busier of the two, and only
    // when both were measured (the Enhanced gate needs both).
    void push_frame_split(double frame_ms, double cpu_ms, double gpu_ms) {
        FrameSample s;
        s.frame_ms = frame_ms;
        s.cpu_ms = cpu_ms;
        s.gpu_ms = gpu_ms;
        s.work_ms = (cpu_ms >= 0 && gpu_ms >= 0) ? (cpu_ms > gpu_ms ? cpu_ms : gpu_ms) : 0;
        if (s.work_ms <= 0 && cpu_ms >= 0 && gpu_ms >= 0) s.work_ms = 1e-3;   // measured as idle, not "unmeasured"
        hud.push(s);
    }
    // Frame budget of the profile in use: 16.7 ms for 60 fps, 33.3 ms for the 30 fps modes.
    double budget_ms() const;
    bool hud_visible() const { return menu.applied().general.frame_time_hud; }

    // Opening needs the chord held this long (default kChordHoldMs), so a brief Back+White (Minus+R in the default layouts)
    // pressed in play never pops the menu or pauses the game. Closing with the chord is immediate. 0 = open on the first frame.
    int chord_hold_ms = kChordHoldMs;

    void set_surface(int w, int h) { w_ = w; h_ = h; }
    OverlayOutput update(int dt_ms, const PadFrame& in);
    void draw(DrawList& dl) const { draw(dl, w_, h_); }
    void draw(DrawList& dl, int w, int h) const;
    bool perf_visible() const { return menu.applied().general.performance_overlay; }
    // The chord in use: platform::SwBtn bits, rebuilt when the applied [general] overlay_chord changes.
    std::uint64_t chord_mask();

private:
    struct Repeat {
        bool was = false;
        int held_ms = 0, next_ms = 0;
        bool fire(bool now, int dt);
    };
    int w_ = 1280, h_ = 720;
    bool chord_prev_ = false;
    int chord_held_ms_ = 0;
    bool chord_fired_ = false;        // the hold completed (or the chord closed the menu): ignore the chord until it is released
    std::string chord_src_;            // applied().general.overlay_chord the mask was built from
    std::uint64_t chord_ = 0;          // 0 until the first update
    std::uint64_t prev_buttons_ = 0, swallow_ = 0;
    bool touch_prev_ = false;
    Repeat rep_[4];  // up, down, left, right
};

constexpr int kRepeatDelayMs = 400;
constexpr int kRepeatIntervalMs = 90;
constexpr std::int32_t kStickThreshold = 16000;

}  // namespace ngb::overlay
