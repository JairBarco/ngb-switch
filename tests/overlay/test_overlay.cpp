// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "overlay_controller"
#include "helpers.hpp"

#include "../../src/overlay/overlay.hpp"
#include "../../src/platform/input_map.hpp"

using namespace ovt;
using namespace ngb::platform;

static PadFrame pad(std::uint64_t b) { PadFrame p; p.buttons = b; return p; }

// presses `b` for one frame then releases for one frame
static void tap(OverlayController& o, std::uint64_t b, int dt = 16) {
    o.update(dt, pad(b));
    o.update(dt, pad(0));
}

// The chord opens the menu only after kChordHoldMs: hold it 640 ms (40 frames), returning the last verdict.
static OverlayOutput hold_chord(OverlayController& o, std::uint64_t b) {
    OverlayOutput out;
    for (int i = 0; i < 40; ++i) out = o.update(16, pad(b));
    return out;
}

static void open_menu(OverlayController& o) {
    hold_chord(o, kOverlayChord);
    o.update(16, pad(0));
}

TEST(chord_opens_and_closes_and_never_reaches_the_game) {
    OverlayController o(Settings(), OperationMode::Docked);
    OverlayOutput out = o.update(16, pad(SW_A));
    CHECK(!out.block_game_input && out.game_buttons == SW_A);
    out = o.update(16, pad(kOverlayChord | SW_A));
    CHECK(!o.menu.is_open() && out.game_buttons == (kOverlayChord | SW_A));   // a brief chord is plain game input
    out = hold_chord(o, kOverlayChord | SW_A);
    CHECK(o.menu.is_open());
    CHECK(out.block_game_input && out.game_buttons == 0 && out.want_pause);
    out = o.update(16, pad(kOverlayChord));
    CHECK(o.menu.is_open());  // still held: no re-toggle
    o.update(16, pad(0));
    // closing with the chord again
    out = o.update(16, pad(kOverlayChord));
    CHECK(!o.menu.is_open());
    CHECK(out.game_buttons == 0);  // chord bits and the still-held buttons are swallowed
    out = o.update(16, pad(0));
    CHECK(!out.block_game_input && out.game_buttons == 0);
    out = o.update(16, pad(SW_A));
    CHECK(out.game_buttons == SW_A);
}

TEST(chord_is_stripped_even_when_menu_stays_closed_flag_off) {
    // platform helper semantics the controller relies on
    CHECK(strip_overlay_chord(kOverlayChord | SW_X) == SW_X);
    CHECK(strip_overlay_chord(SW_MINUS | SW_X) == (SW_MINUS | SW_X));  // Minus without R is the game's Back
    OverlayController o(Settings(), OperationMode::Docked);
    CHECK(o.chord_mask() == (SW_MINUS | SW_R));  // decision ADR2-Q7
    OverlayOutput out = o.update(16, pad(SW_L | SW_R | SW_RIGHT | SW_X));  // the old chord is plain game input now
    CHECK(!o.menu.is_open() && out.game_buttons == (SW_L | SW_R | SW_RIGHT | SW_X));
}

TEST(buttons_held_at_close_are_swallowed_until_released) {
    OverlayController o(Settings(), OperationMode::Docked);
    open_menu(o);
    o.update(16, pad(SW_B));         // B closes the menu
    CHECK(!o.menu.is_open());
    OverlayOutput out = o.update(16, pad(SW_B));
    CHECK(out.game_buttons == 0);     // still held: the game must not see this B press
    out = o.update(16, pad(0));
    out = o.update(16, pad(SW_B));
    CHECK(out.game_buttons == SW_B);  // a fresh press goes through
}

TEST(buttons_held_at_open_do_not_navigate) {
    OverlayController o(Settings(), OperationMode::Docked);
    hold_chord(o, kOverlayChord | SW_RIGHT);      // Right held with the chord: must not step the focused row
    o.update(16, pad(SW_R | SW_RIGHT));           // Minus released first
    o.update(16, pad(SW_RIGHT));
    CHECK(o.menu.focus() == 0 && !o.menu.dirty());
    o.update(16, pad(0));
    tap(o, SW_DOWN);
    CHECK(o.menu.focus() == 1);
}

TEST(chord_is_configurable_from_settings) {
    Settings s;
    s.general.overlay_chord = "l+r+right";
    OverlayController o(s, OperationMode::Docked);
    CHECK(o.chord_mask() == (SW_L | SW_R | SW_RIGHT));
    OverlayOutput out = o.update(16, pad(SW_MINUS | SW_R));  // the default no longer opens it
    CHECK(!o.menu.is_open() && out.game_buttons == (SW_MINUS | SW_R));
    o.update(16, pad(0));
    out = hold_chord(o, SW_L | SW_R | SW_RIGHT);
    CHECK(o.menu.is_open() && out.game_buttons == 0);
    // An invalid value falls back to the default instead of disabling the menu.
    Settings bad;
    bad.general.overlay_chord = "r";
    OverlayController ob(bad, OperationMode::Docked);
    CHECK(ob.chord_mask() == kOverlayChord);
    // Reset all in the menu keeps the chord: it has no menu row, so resetting it would lock the user out of their binding.
    o.update(16, pad(0));
    o.menu.set_page(Page::Save);
    CHECK(focus_field(o.menu, Field::ActResetAll));
    o.menu.handle(Nav::Accept);
    CHECK(o.menu.working().general.overlay_chord == "l+r+right");
}

TEST(button_mapping_to_menu_events) {
    OverlayController o(Settings(), OperationMode::Docked);
    o.menu.caps.show_unwired_options = o.menu.caps.shadows_live = true;   // the mapping is tested on rows that are greyed in the console build

    open_menu(o);
    tap(o, SW_DOWN);
    CHECK(o.menu.focus() == 1);
    tap(o, SW_UP);
    CHECK(o.menu.focus() == 0);
    tap(o, SW_ZR);
    CHECK(o.menu.page() == Page::Performance);
    tap(o, SW_ZL);
    CHECK(o.menu.page() == Page::Graphics);
    tap(o, SW_Y);
    CHECK(o.menu.editing_profile() == 1);
    tap(o, SW_Y);
    for (int i = 0; i < 5; ++i) tap(o, SW_DOWN);   // focus Bloom (skips the greyed scale row and the preset row)
    CHECK(o.menu.items()[o.menu.focus()].field == Field::Bloom);
    tap(o, SW_A);
    CHECK(!o.menu.working().docked.bloom);
    tap(o, SW_X);
    CHECK(o.menu.working().docked.bloom);
    tap(o, SW_LEFT);
    CHECK(!o.menu.working().docked.bloom);
    tap(o, SW_B);
    CHECK(!o.menu.is_open());
}

TEST(hold_repeats_after_a_delay) {
    OverlayController o(Settings(), OperationMode::Docked);
    open_menu(o);
    o.menu.set_page(Page::Input);
    o.menu.set_focus(6);                    // rumble 100, step 10: held Left counts steps
    o.update(16, pad(SW_LEFT));
    CHECK(o.menu.working().input.rumble_strength == 90);
    int t = 16;
    while (t < kRepeatDelayMs - 20) { o.update(16, pad(SW_LEFT)); t += 16; }
    CHECK(o.menu.working().input.rumble_strength == 90);   // still inside the initial delay
    while (t < kRepeatDelayMs + 16) { o.update(16, pad(SW_LEFT)); t += 16; }
    CHECK(o.menu.working().input.rumble_strength == 80);   // first repeat
    for (int i = 0; i < 100; ++i) o.update(16, pad(SW_LEFT));
    CHECK(o.menu.working().input.rumble_strength == 0);    // clamped at the schema minimum
    o.update(16, pad(0));
    o.update(16, pad(SW_RIGHT));
    CHECK(o.menu.working().input.rumble_strength == 10);   // release resets the repeat
}

TEST(left_stick_navigates_like_the_dpad) {
    OverlayController o(Settings(), OperationMode::Docked);
    open_menu(o);
    PadFrame p;
    p.ly = -30000;                    // down
    o.update(16, p);
    CHECK(o.menu.focus() == 1);
    p.ly = 3000;                      // inside the dead zone: nothing
    o.update(16, p);
    p.ly = 30000;
    o.update(16, p);
    CHECK(o.menu.focus() == 0);
}

TEST(chord_is_ignored_while_the_keep_dialog_is_up) {
    OverlayController o(Settings(), OperationMode::Docked);

    open_menu(o);
    o.menu.set_value(Field::ResPreset, 2);
    CHECK(o.menu.confirming());
    o.update(16, pad(kOverlayChord));
    CHECK(o.menu.is_open() && o.menu.confirming());
    o.update(16, pad(0));
    tap(o, SW_A);                      // keep
    CHECK(!o.menu.confirming());
    o.update(16, pad(kOverlayChord));
    CHECK(!o.menu.is_open());
}

TEST(timer_runs_through_update) {
    OverlayController o(Settings(), OperationMode::Docked);
    o.menu.caps.show_unwired_options = o.menu.caps.shadows_live = true;   // the mapping is tested on rows that are greyed in the console build
    open_menu(o);
    o.menu.set_value(Field::VSync, 0);
    for (int i = 0; i < 700; ++i) o.update(16, pad(0));   // 11.2 s
    CHECK(!o.menu.confirming() && o.menu.working().docked.vsync);
}

TEST(touch_is_edge_triggered) {
    OverlayController o(Settings(), OperationMode::Docked);
    o.set_surface(1280, 720);
    open_menu(o);
    Layout l = compute_layout(o.menu, 1280, 720);
    PadFrame p;
    p.touch_down = true;
    p.touch_x = l.tabs[static_cast<int>(Page::Input)].x + 2;
    p.touch_y = l.tabs[static_cast<int>(Page::Input)].y + 2;
    o.update(16, p);
    CHECK(o.menu.page() == Page::Input);
    o.menu.set_page(Page::Graphics);
    o.update(16, p);                   // finger still down: no second tap
    CHECK(o.menu.page() == Page::Graphics);
    o.update(16, pad(0));
    o.update(16, p);
    CHECK(o.menu.page() == Page::Input);
    // touches while closed do nothing
    OverlayController c(Settings(), OperationMode::Docked);
    c.update(16, p);
    CHECK(!c.menu.is_open());
}

TEST(draw_includes_perf_overlay_only_when_enabled) {
    Settings s;
    OverlayController o(s, OperationMode::Docked);
    DrawList a;
    o.draw(a, 1280, 720);
    CHECK(a.cmds.empty());
    open_menu(o);
    DrawList b;
    o.draw(b, 1280, 720);
    CHECK(b.cmds.size() > 30);
    o.menu.set_value(Field::PerfOverlay, 1);
    o.menu.close();
    o.perf.push(PerfSample{16.7, 8, 10});
    DrawList c;
    o.draw(c, 1280, 720);
    CHECK(!c.cmds.empty() && c.cmds.size() < b.cmds.size());
    CHECK(o.perf_visible());
}
