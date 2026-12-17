// SPDX-License-Identifier: GPL-3.0-or-later
#include "overlay.hpp"

#include <algorithm>

#include "../platform/input_map.hpp"

namespace ngb::overlay {

using namespace ngb::platform;

bool OverlayController::Repeat::fire(bool now, int dt) {
    if (!now) { was = false; held_ms = 0; return false; }
    if (!was) { was = true; held_ms = 0; next_ms = kRepeatDelayMs; return true; }
    held_ms += dt;
    if (held_ms >= next_ms) { next_ms += kRepeatIntervalMs; return true; }
    return false;
}

std::uint64_t OverlayController::chord_mask() {
    const std::string& want = menu.applied().general.overlay_chord;
    if (chord_ == 0 || want != chord_src_) {
        chord_src_ = want;
        chord_ = overlay_chord_mask(want);
    }
    return chord_;
}

double OverlayController::budget_ms() const {
    const ngb::settings::GraphicsProfile& g = menu.active_profile() == 0 ? menu.applied().docked : menu.applied().handheld;
    return frame_budget_ms(g.fps_cap() == 60);
}

OverlayOutput OverlayController::update(int dt, const PadFrame& in) {
    menu.update(dt);
    // Enhanced is offered only while the readout proves headroom. Computed while the menu is open (when it matters) and false
    // otherwise; it only gates a choice and never changes a setting. The budget is always the 60 fps one: Enhanced runs at 60,
    // so headroom shown at a 30 fps cadence (Performance) must not unlock it.
    menu.set_headroom(menu.is_open() && hud.headroom_proven(frame_budget_ms(true)));
    const std::uint64_t cm = chord_mask();
    const bool chord = overlay_chord_held(in.buttons, cm);
    // Closing is immediate (the menu already owns the pad); opening needs the chord held chord_hold_ms.
    bool rising = false;
    if (!chord) {
        chord_held_ms_ = 0;
        chord_fired_ = false;
    } else {
        chord_held_ms_ += dt;
        if (menu.is_open()) rising = !chord_prev_;
        else if (!chord_fired_ && chord_held_ms_ >= chord_hold_ms) rising = true;
        if (rising) chord_fired_ = true;
    }
    chord_prev_ = chord;

    if (rising) {
        if (menu.is_open()) {
            if (menu.close()) swallow_ = in.buttons;  // refused while the keep-or-revert dialog is up
        } else {
            menu.open();
            swallow_ = in.buttons;
        }
    }
    swallow_ &= in.buttons;  // a swallowed button is released once it goes up
    const std::uint64_t eff = strip_overlay_chord(in.buttons, cm) & ~swallow_;

    if (menu.is_open()) {
        auto edge = [&](std::uint64_t bit) { return (eff & bit) && !(prev_buttons_ & bit); };
        const bool up = (eff & SW_UP) || in.ly > kStickThreshold;
        const bool down = (eff & SW_DOWN) || in.ly < -kStickThreshold;
        const bool left = (eff & SW_LEFT) || in.lx < -kStickThreshold;
        const bool right = (eff & SW_RIGHT) || in.lx > kStickThreshold;
        if (rep_[0].fire(up, dt)) menu.handle(Nav::Up);
        if (rep_[1].fire(down, dt)) menu.handle(Nav::Down);
        if (rep_[2].fire(left, dt)) menu.handle(Nav::Left);
        if (rep_[3].fire(right, dt)) menu.handle(Nav::Right);
        if (edge(SW_A)) menu.handle(Nav::Accept);
        if (edge(SW_B)) menu.handle(Nav::Back);
        if (edge(SW_X)) menu.handle(Nav::Reset);
        if (edge(SW_Y)) menu.handle(Nav::SwitchProfile);
        if (edge(SW_ZL)) menu.handle(Nav::PagePrev);
        if (edge(SW_ZR)) menu.handle(Nav::PageNext);
        if (in.touch_down && !touch_prev_) touch_menu(menu, compute_layout(menu, w_, h_), in.touch_x, in.touch_y);
        if (!menu.is_open()) swallow_ |= in.buttons;  // closed with B: the game must not see that B press
    } else {
        for (Repeat& r : rep_) r.fire(false, dt);
    }
    touch_prev_ = in.touch_down;
    prev_buttons_ = eff;

    OverlayOutput out;
    out.block_game_input = menu.is_open();
    out.want_pause = menu.is_open();
    // The chord is stripped from the game only once it is acting (menu open, or the hold completed and not yet released);
    // before that a brief Minus+R is ordinary game input.
    out.chord = (chord && (menu.is_open() || chord_fired_)) ? cm : 0;
    out.game_buttons = menu.is_open() ? 0 : (strip_overlay_chord(in.buttons, out.chord) & ~swallow_);
    out.swallow = swallow_;
    return out;
}

void OverlayController::draw(DrawList& dl, int w, int h) const {
    if (hud_visible()) hud.draw(dl, w, h, menu.lang(), menu.high_contrast(), budget_ms());
    if (perf_visible()) perf.draw(dl, w, h, menu.lang(), menu.high_contrast());
    if (menu.is_open()) draw_menu(menu, dl, w, h);
    else if (!menu.notice_text().empty()) {
        // Footer notice with the menu closed (remembered overclock at launch): a strip along the bottom edge.
        const int S = h >= 1000 ? 2 : 1;
        const int cw = kGlyphW * S, ch = kGlyphH * S, pad = 3 * S;
        const bool hc = menu.high_contrast();
        const int chars = std::max(1, (w - 2 * pad - 16 * S) / cw);
        const std::string t = fit_text(menu.notice_text(), chars);
        const int bw = text_width(t, S) + 2 * pad, bh = ch + 2 * pad;
        const int x = 8 * S, y = h - bh - 8 * S;
        dl.rect(x, y, bw, bh, hc ? rgba(0, 0, 0, 255) : rgba(10, 12, 18, 215));
        dl.text(x + pad, y + pad, S, hc ? rgba(255, 255, 255) : rgba(235, 238, 245), t);
    }
}

}  // namespace ngb::overlay
