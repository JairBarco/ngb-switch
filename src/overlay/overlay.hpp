// SPDX-License-Identifier: GPL-3.0-or-later
// Glue between the platform input and the menu: opens/closes on the platform chord (L+R+Right, platform::kOverlayChord),
// turns pad state into menu navigation events with hold-to-repeat, blocks game input while the menu is open, and
// draws performance overlay + menu. One instance per process, driven from the presenter thread once per frame.
#pragma once
#include <cstdint>

#include "menu.hpp"
#include "menu_view.hpp"
#include "perf_overlay.hpp"

namespace ngb::overlay {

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
};

class OverlayController {
public:
    OverlayController(const Settings& loaded, OperationMode mode, Lang system_lang = Lang::En)
        : menu(loaded, mode, system_lang) {}

    Menu menu;
    PerfOverlay perf;

    void set_surface(int w, int h) { w_ = w; h_ = h; }
    OverlayOutput update(int dt_ms, const PadFrame& in);
    void draw(DrawList& dl) const { draw(dl, w_, h_); }
    void draw(DrawList& dl, int w, int h) const;
    bool perf_visible() const { return menu.applied().general.performance_overlay; }

private:
    struct Repeat {
        bool was = false;
        int held_ms = 0, next_ms = 0;
        bool fire(bool now, int dt);
    };
    int w_ = 1280, h_ = 720;
    bool chord_prev_ = false;
    std::uint64_t prev_buttons_ = 0, swallow_ = 0;
    bool touch_prev_ = false;
    Repeat rep_[4];  // up, down, left, right
};

constexpr int kRepeatDelayMs = 400;
constexpr int kRepeatIntervalMs = 90;
constexpr std::int32_t kStickThreshold = 16000;

}  // namespace ngb::overlay
