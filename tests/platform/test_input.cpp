// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "platform_input"
#include "check.hpp"

#include <cmath>
#include <cstdlib>

#include "../../src/platform/input_map.hpp"
#include "../../src/platform/settings_bridge.hpp"

using namespace ngb::platform;

static SwitchPadState pad(uint64_t b) { SwitchPadState s; s.buttons = b; return s; }

TEST(face_buttons_xbox_position) {
    InputConfig c;  // default: XboxPosition
    XboxPad p = map_pad(pad(SW_B), c);
    CHECK(p.analog[XA_A] == 255 && p.analog[XA_B] == 0);   // Switch B (bottom) = Xbox A (bottom)
    p = map_pad(pad(SW_A), c);
    CHECK(p.analog[XA_B] == 255 && p.analog[XA_A] == 0);
    p = map_pad(pad(SW_Y), c);
    CHECK(p.analog[XA_X] == 255 && p.analog[XA_Y] == 0);   // left
    p = map_pad(pad(SW_X), c);
    CHECK(p.analog[XA_Y] == 255 && p.analog[XA_X] == 0);   // top
}

TEST(face_buttons_nintendo_label) {
    InputConfig c;
    c.layout = FaceLayout::NintendoLabel;
    CHECK(map_pad(pad(SW_A), c).analog[XA_A] == 255);
    CHECK(map_pad(pad(SW_B), c).analog[XA_B] == 255);
    CHECK(map_pad(pad(SW_X), c).analog[XA_X] == 255);
    CHECK(map_pad(pad(SW_Y), c).analog[XA_Y] == 255);
}

TEST(shoulders_black_white_default_and_alternative) {
    InputConfig c;
    XboxPad p = map_pad(pad(SW_L | SW_R | SW_ZL | SW_ZR), c);
    CHECK(p.analog[XA_BLACK] == 255 && p.analog[XA_WHITE] == 255 && p.analog[XA_LT] == 255 && p.analog[XA_RT] == 255);
    p = map_pad(pad(SW_L), c);
    CHECK(p.analog[XA_BLACK] == 255 && p.analog[XA_LT] == 0);
    c.shoulders = ShoulderMode::BlackWhiteOnTriggers;
    p = map_pad(pad(SW_L), c);
    CHECK(p.analog[XA_LT] == 255 && p.analog[XA_BLACK] == 0);
    p = map_pad(pad(SW_ZR), c);
    CHECK(p.analog[XA_WHITE] == 255 && p.analog[XA_RT] == 0);
}

TEST(digital_buttons_and_dpad) {
    InputConfig c;
    XboxPad p = map_pad(pad(SW_PLUS | SW_MINUS | SW_STICK_L | SW_STICK_R | SW_UP | SW_RIGHT), c);
    CHECK(p.buttons == (XB_START | XB_BACK | XB_LEFT_THUMB | XB_RIGHT_THUMB | XB_DPAD_UP | XB_DPAD_RIGHT));
    p = map_pad(pad(SW_DOWN | SW_LEFT), c);
    CHECK(p.buttons == (XB_DPAD_DOWN | XB_DPAD_LEFT));
}

TEST(no_pad_gives_neutral) {
    SwitchPadState s = pad(0xFFFFFFFFull);
    s.style = PadStyle::None;
    s.lx = 30000;
    CHECK(map_pad(s, InputConfig{}) == XboxPad{});
}

TEST(stick_deadzone_rescale_and_full_travel) {
    StickCurve c;  // dz 0.15
    StickOut o = map_stick(0, 0, c);
    CHECK(o.x == 0 && o.y == 0);
    o = map_stick(3000, 3000, c);  // magnitude ~0.129 < 0.15
    CHECK(o.x == 0 && o.y == 0);
    o = map_stick(32767, 0, c);
    CHECK(o.x == 32767 && o.y == 0);
    o = map_stick(-32767, 0, c);
    CHECK(o.x == -32767);
    // just above the deadzone the output is near zero (rescaled), not a jump to 0.15
    o = map_stick(static_cast<int32_t>(0.16 * 32767), 0, c);
    CHECK(o.x > 0 && o.x < 600);
    // halfway between dz and 1 -> 0.5 output
    const double mid = 0.15 + 0.85 * 0.5;
    o = map_stick(static_cast<int32_t>(mid * 32767), 0, c);
    CHECK(std::abs(o.x - 16383) <= 4);
}

// rc5: camera sensitivity and invert Y are an input-layer transform on the right stick only, applied live (a new InputConfig).
TEST(camera_sensitivity_and_invert_y_change_the_right_stick_only) {
    ngb::settings::Settings st;
    SwitchPadState s;
    s.lx = 20000; s.ly = 20000; s.rx = 10000; s.ry = 12000;   // an off-axis half deflection on both sticks
    InputConfig base = input_config_from(st.input);
    const XboxPad p0 = map_pad(s, base);
    st.input.camera_sensitivity = 200;
    const XboxPad hi = map_pad(s, input_config_from(st.input));
    CHECK(std::hypot(hi.rx, hi.ry) > 1.5 * std::hypot(p0.rx, p0.ry));         // faster camera
    CHECK(hi.rx * p0.ry == p0.rx * hi.ry || std::abs(hi.rx * double(p0.ry) - p0.rx * double(hi.ry)) < 2e5);   // same direction
    CHECK(hi.lx == p0.lx && hi.ly == p0.ly);                                    // the left stick is not the camera
    st.input.camera_sensitivity = 25;
    const XboxPad lo = map_pad(s, input_config_from(st.input));
    CHECK(std::hypot(lo.rx, lo.ry) < 0.3 * std::hypot(p0.rx, p0.ry));          // slower
    st.input.camera_sensitivity = 100;
    st.input.invert_camera_y = true;
    const XboxPad inv = map_pad(s, input_config_from(st.input));
    CHECK(inv.rx == p0.rx && inv.ry == -p0.ry && inv.lx == p0.lx && inv.ly == p0.ly);
    // full deflection stays at full travel at any sensitivity, in every direction
    s.rx = 32767; s.ry = 32767;
    st.input.camera_sensitivity = 200;
    st.input.invert_camera_y = false;
    const XboxPad full = map_pad(s, input_config_from(st.input));
    CHECK(std::hypot(full.rx, full.ry) <= 32768.0 && full.rx > 0 && full.ry > 0);
    // 100 percent and not inverted is the old behaviour bit for bit
    CHECK(map_pad(s, base).rx == map_pad(s, input_config_from(ngb::settings::Settings().input)).rx);
}

TEST(stick_is_radial_and_clamped) {
    StickCurve c;
    c.deadzone = 0.0;
    StickOut o = map_stick(32767, 32767, c);  // corner of the square: magnitude 1.414 clamps to 1
    const double m = std::hypot(o.x, o.y) / 32767.0;
    CHECK(std::abs(m - 1.0) < 0.001);
    CHECK(std::abs(o.x - o.y) <= 1);
    // direction preserved inside the deadzone-free range
    o = map_stick(8000, 16000, c);
    CHECK(std::abs(o.y - 2 * o.x) <= 2);
    // far out-of-range input from a misbehaving driver is clamped
    o = map_stick(1000000, -1000000, c);
    CHECK(std::hypot(o.x, o.y) <= 32768.0);
}

TEST(stick_outer_gate_and_curve_clamping_of_parameters) {
    StickCurve c;
    c.deadzone = 0.1;
    c.outer = 0.9;  // octagonal gate: 0.9 already counts as full
    StickOut o = map_stick(static_cast<int32_t>(0.9 * 32767), 0, c);
    CHECK(o.x >= 32760);
    c.exponent = 2.0;  // softer near centre
    o = map_stick(static_cast<int32_t>(0.5 * 32767), 0, c);
    const double t = (0.5 - 0.1) / 0.8;
    CHECK(std::abs(o.x / 32767.0 - t * t) < 0.002);
    // absurd parameters are clamped, never NaN/UB
    StickCurve bad;
    bad.deadzone = 5.0; bad.outer = -3.0; bad.exponent = 0.0;
    o = map_stick(32767, 32767, bad);
    CHECK(o.x >= -32767 && o.x <= 32767);
}

TEST(stick_symmetry) {
    StickCurve c;
    for (int v = -32767; v <= 32767; v += 997) {
        const StickOut a = map_stick(v, 0, c), b = map_stick(-v, 0, c);
        CHECK(a.x == -b.x);
    }
}

TEST(sticks_map_in_full_pad_and_y_up) {
    SwitchPadState s;
    s.lx = 0; s.ly = 32767; s.rx = -32767; s.ry = 0;
    XboxPad p = map_pad(s, InputConfig{});
    CHECK(p.ly == 32767 && p.lx == 0 && p.rx == -32767 && p.ry == 0);
}

TEST(per_stick_deadzones) {
    InputConfig c;
    c.left.deadzone = 0.5;
    c.right.deadzone = 0.0;
    SwitchPadState s;
    s.lx = 10000; s.rx = 10000;  // 0.305
    XboxPad p = map_pad(s, c);
    CHECK(p.lx == 0 && p.rx > 9000);
}

TEST(single_joycon_left) {
    SwitchPadState s;
    s.style = PadStyle::JoyLeft;
    s.buttons = SW_DOWN | SW_LEFT_SL | SW_L | SW_MINUS;
    s.lx = 32767;
    XboxPad p = map_pad(s, InputConfig{});
    CHECK(p.analog[XA_A] == 255 && p.analog[XA_LT] == 255 && p.analog[XA_BLACK] == 255);
    CHECK((p.buttons & XB_START) != 0);
    CHECK(p.lx == 32767 && p.rx == 0);
    CHECK(p.buttons & XB_START);
}

TEST(single_joycon_right) {
    SwitchPadState s;
    s.style = PadStyle::JoyRight;
    s.buttons = SW_B | SW_RIGHT_SR | SW_PLUS;
    s.rx = -32767;
    XboxPad p = map_pad(s, InputConfig{});
    CHECK(p.analog[XA_A] == 255);  // layout applies
    CHECK(p.analog[XA_RT] == 255 && (p.buttons & XB_START));
    CHECK(p.lx == -32767);  // lone right stick drives the Xbox left stick
}

TEST(trigger_ramp) {
    TriggerRamp t(30);
    CHECK(t.step(true, 0) == 0);
    const uint8_t mid = t.step(true, 15);
    CHECK(mid > 120 && mid < 135);
    CHECK(t.step(true, 100) == 255);
    CHECK(t.step(false, 15) < 135);
    CHECK(t.step(false, 100) == 0);
    TriggerRamp d(0);  // instant
    CHECK(d.step(true, 1) == 255 && d.step(false, 1) == 0);
}

TEST(overlay_chord_is_consumed) {
    // Default chord is Minus+R (decision ADR2-Q7); L+R alone is the game's Black+White and must pass through.
    CHECK(kOverlayChord == (SW_MINUS | SW_R));
    CHECK(overlay_chord_held(SW_MINUS | SW_R | SW_A));
    CHECK(!overlay_chord_held(SW_L | SW_R));
    CHECK(!overlay_chord_held(SW_MINUS));
    CHECK(strip_overlay_chord(SW_MINUS | SW_R | SW_A) == SW_A);
    CHECK(strip_overlay_chord(SW_L | SW_R | SW_RIGHT) == (SW_L | SW_R | SW_RIGHT));  // the old chord is game input now
    CHECK(strip_overlay_chord(SW_MINUS | SW_A) == (SW_MINUS | SW_A));  // partial chord passes through
    // A configured chord.
    const uint64_t custom = SW_L | SW_R | SW_RIGHT;
    CHECK(overlay_chord_held(custom | SW_A, custom) && !overlay_chord_held(SW_MINUS | SW_R, custom));
    CHECK(strip_overlay_chord(custom | SW_A, custom) == SW_A);
    CHECK(!overlay_chord_held(SW_A, 0));  // an empty mask never fires
}

TEST(overlay_chord_from_settings_text) {
    CHECK(overlay_chord_mask("") == kOverlayChord);
    CHECK(overlay_chord_mask("minus+r") == (SW_MINUS | SW_R));
    CHECK(overlay_chord_mask(" L + R + Right ") == (SW_L | SW_R | SW_RIGHT));
    CHECK(overlay_chord_mask("zl+zr+lstick+rstick") == (SW_ZL | SW_ZR | SW_STICK_L | SW_STICK_R));
    // invalid -> default, never a chord that fires on one button or on nothing
    for (const char* bad : {"r", "minus+minus", "minus+home", "minus++r", "a+b+x+y+l", "+", "verylongname+a"})
        CHECK(overlay_chord_mask(bad) == kOverlayChord);
    CHECK(chord_bits("minus+home") == 0 && chord_bits("r") == SW_R);
    // settings_bridge reads [general] overlay_chord
    ngb::settings::General g;
    CHECK(overlay_chord_from(g) == kOverlayChord);
    g.overlay_chord = "l+r+right";
    CHECK(overlay_chord_from(g) == (SW_L | SW_R | SW_RIGHT));
}

TEST(chord_names_agree_with_settings) {
    // Every name the settings validator accepts maps to exactly one distinct pad bit here, and the default agrees.
    uint64_t all = 0;
    for (const std::string& n : ngb::settings::chord_button_names()) {
        const uint64_t b = chord_bits(n);
        CHECK(b != 0 && (b & (b - 1)) == 0);
        CHECK((all & b) == 0);
        all |= b;
    }
    CHECK(ngb::settings::chord_button_names().size() == 16);
    CHECK(overlay_chord_mask(ngb::settings::kDefaultOverlayChord) == kOverlayChord);
    // Whatever the settings validator canonicalises, the platform parses to the same buttons.
    std::string c;
    CHECK(ngb::settings::normalize_chord("Right + R + L", &c) && overlay_chord_mask(c) == (SW_L | SW_R | SW_RIGHT));
}

TEST(style_tracker_hotplug) {
    StyleTracker t;
    CHECK(!t.update(PadStyle::None));
    CHECK(t.update(PadStyle::Full));
    CHECK(!t.update(PadStyle::Full));
    CHECK(t.update(PadStyle::JoyLeft));
    CHECK(t.update(PadStyle::None));
}

TEST(rumble_mapping) {
    RumbleValue v = map_rumble(65535, 0, 100);
    CHECK(v.amp_low == 1.0f && v.amp_high == 0.0f);
    v = map_rumble(65535, 32768, 50);
    CHECK(std::fabs(v.amp_low - 0.5f) < 1e-4f && std::fabs(v.amp_high - 0.25f) < 1e-3f);
    v = map_rumble(65535, 65535, 0);
    CHECK(v.amp_low == 0.0f && v.amp_high == 0.0f);
    v = map_rumble(65535, 65535, 1000);  // strength clamps to 100
    CHECK(v.amp_low <= 1.0f && v.amp_high <= 1.0f);
    v = map_rumble(1, 1, -5);
    CHECK(v.amp_low == 0.0f);
    CHECK(rumble_off().amp_low == 0.0f && rumble_off().freq_low > 0.0f);
}

TEST(settings_bridge) {
    ngb::settings::Input in;
    in.layout_preset = ngb::settings::ControllerPreset::Switch;
    in.deadzone_left = 0.3;
    in.deadzone_right = 0.05;
    in.rumble_strength = 40;
    InputConfig c = input_config_from(in);
    CHECK(c.layout == FaceLayout::NintendoLabel);
    CHECK(c.left.deadzone == 0.3 && c.right.deadzone == 0.05 && c.rumble_strength == 40);
    InputConfig d = input_config_from(ngb::settings::Input{});
    CHECK(d.layout == FaceLayout::XboxPosition && d.shoulders == ShoulderMode::BlackWhiteOnShoulders);
}

// ---- controls presets through the table mapping (ADR 0029) ---------------------------------------------------------

static XboxPad press(const InputConfig& c, uint64_t b) {
    SwitchPadState s;
    s.buttons = b;
    return map_pad(s, c);
}

TEST(presets_drive_the_same_xbox_inputs_as_the_diagram) {
    using namespace ngb::settings;
    Input in;
    InputConfig sw, xb, cl;
    in.layout_preset = ControllerPreset::Switch; sw = input_config_from(in);
    in.layout_preset = ControllerPreset::Xbox; xb = input_config_from(in);
    in.layout_preset = ControllerPreset::Classic; cl = input_config_from(in);
    CHECK(press(sw, SW_A).analog[XA_A] == 255 && press(sw, SW_B).analog[XA_B] == 255);
    CHECK(press(xb, SW_B).analog[XA_A] == 255 && press(xb, SW_A).analog[XA_B] == 255);
    CHECK(press(xb, SW_Y).analog[XA_X] == 255 && press(xb, SW_X).analog[XA_Y] == 255);
    CHECK(press(xb, SW_L).analog[XA_BLACK] == 255 && press(xb, SW_R).analog[XA_WHITE] == 255);   // PLATFORM-Q1
    CHECK(press(sw, SW_L).analog[XA_BLACK] == 255 && press(sw, SW_ZR).analog[XA_RT] == 255);
    CHECK(press(cl, SW_L).analog[XA_LT] == 255 && press(cl, SW_ZR).analog[XA_WHITE] == 255);
    CHECK(press(xb, SW_PLUS).buttons == XB_START && press(xb, SW_MINUS).buttons == XB_BACK);
    CHECK(press(xb, SW_STICK_L).buttons == XB_LEFT_THUMB && press(xb, SW_STICK_R).buttons == XB_RIGHT_THUMB);
    CHECK(press(xb, SW_UP).buttons == XB_DPAD_UP);
    // the table mapping equals the legacy path for the two old layouts
    InputConfig legacy;
    for (uint64_t b : {SW_A, SW_B, SW_X, SW_Y, SW_L, SW_R, SW_ZL, SW_ZR, SW_PLUS, SW_MINUS, SW_STICK_L, SW_STICK_R, SW_UP, SW_LEFT}) {
        CHECK(press(xb, b) == press(legacy, b));
        legacy.layout = FaceLayout::NintendoLabel;
        CHECK(press(sw, b) == press(legacy, b));
        legacy.layout = FaceLayout::XboxPosition;
    }
}

TEST(custom_map_applies_live_and_bad_tables_fall_back) {
    using namespace ngb::settings;
    Input in;
    in.layout_preset = ControllerPreset::Custom;
    assign_control(in.custom, XboxInput::Y, SwitchButton::ZR);   // Xbox Y on ZR; RT takes Y's old button (Switch X)
    InputConfig c = input_config_from(in);
    CHECK(press(c, SW_ZR).analog[XA_Y] == 255 && press(c, SW_X).analog[XA_RT] == 255 && press(c, SW_X).analog[XA_Y] == 0);
    in.layout_preset = ControllerPreset::Xbox;                    // switching preset is just another config
    CHECK(press(input_config_from(in), SW_ZR).analog[XA_RT] == 255);
    // a corrupted in-memory table (duplicate) is replaced by the Xbox map: the pad stays usable
    in.layout_preset = ControllerPreset::Custom;
    in.custom[XboxInput::A] = SwitchButton::B;
    in.custom[XboxInput::B] = SwitchButton::B;
    InputConfig f = input_config_from(in);
    CHECK(press(f, SW_B).analog[XA_A] == 255 && press(f, SW_A).analog[XA_B] == 255);
}

TEST(chord_is_independent_of_every_mapping) {
    using namespace ngb::settings;
    // Whatever the custom table, the chord bits are stripped before the map sees them and the chord mask is unchanged.
    uint32_t r = 99;
    for (int i = 0; i < 500; ++i) {
        Input in;
        in.layout_preset = ControllerPreset::Custom;
        for (int k = 0; k < 6; ++k) {
            r = r * 1664525u + 1013904223u;
            assign_control(in.custom, static_cast<XboxInput>((r >> 8) % 12), static_cast<SwitchButton>((r >> 16) % 12));
        }
        CHECK(control_map_valid(in.custom));
        CHECK(overlay_chord_mask(std::string()) == kOverlayChord);
        const uint64_t held = kOverlayChord | SW_A | SW_ZL;
        CHECK(overlay_chord_held(held));
        const uint64_t game = strip_overlay_chord(held);
        XboxPad pad = press(input_config_from(in), game);
        // nothing driven by Minus or R can show: the game saw neither
        CHECK((game & (SW_MINUS | SW_R)) == 0);
        (void)pad;
    }
}
