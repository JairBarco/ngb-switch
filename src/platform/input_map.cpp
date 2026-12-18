// SPDX-License-Identifier: GPL-3.0-or-later
#include "input_map.hpp"

#include <algorithm>
#include <cmath>

namespace ngb::platform {

bool XboxPad::operator==(const XboxPad& o) const {
    for (int i = 0; i < XA_COUNT; ++i)
        if (analog[i] != o.analog[i]) return false;
    return buttons == o.buttons && lx == o.lx && ly == o.ly && rx == o.rx && ry == o.ry;
}

namespace {
constexpr double kStickMax = 32767.0;

double clampd(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }

int16_t to_s16(double v) {
    v = clampd(v, -1.0, 1.0);
    return static_cast<int16_t>(std::lround(v * kStickMax));
}

bool has(uint64_t b, uint64_t m) { return (b & m) != 0; }
}  // namespace

StickOut map_stick(int32_t x, int32_t y, const StickCurve& c) {
    const double dz = clampd(c.deadzone, 0.0, 0.9);
    const double outer = clampd(c.outer, dz + 0.05, 1.0);
    const double expo = clampd(c.exponent, 0.5, 3.0);
    const double fx = clampd(x / kStickMax, -1.0, 1.0);
    const double fy = clampd(y / kStickMax, -1.0, 1.0);
    const double m = std::sqrt(fx * fx + fy * fy);
    if (m <= dz || m == 0.0) return {0, 0};
    double t = clampd((m - dz) / (outer - dz), 0.0, 1.0);
    t = std::pow(t, expo);
    const double s = t / m;  // new magnitude t, same direction
    return {to_s16(fx * s), to_s16(fy * s)};
}

StickOut apply_camera(StickOut s, int sensitivity_percent, bool invert_y) {
    const double k = clampd(sensitivity_percent, 25, 200) / 100.0;
    double fx = s.x / kStickMax * k, fy = s.y / kStickMax * k;
    const double m = std::sqrt(fx * fx + fy * fy);
    if (m > 1.0) { fx /= m; fy /= m; }   // full travel at most, same direction
    if (invert_y) fy = -fy;
    return {to_s16(fx), to_s16(fy)};
}

namespace {
void set_analog(XboxPad& p, XboxAnalog a, bool on) {
    if (on) p.analog[a] = 255;
}
}  // namespace

XboxPad map_pad(const SwitchPadState& in, const InputConfig& cfg) {
    XboxPad p;
    if (in.style == PadStyle::None) return p;
    const uint64_t b = in.buttons;
    const bool pos = cfg.layout == FaceLayout::XboxPosition;

    // Face buttons. Xbox position: Xbox A is the bottom button = Switch B; B right = Switch A; X left = Y; Y top = X.
    auto face = [&](bool sw_a, bool sw_b, bool sw_x, bool sw_y) {
        set_analog(p, XA_A, pos ? sw_b : sw_a);
        set_analog(p, XA_B, pos ? sw_a : sw_b);
        set_analog(p, XA_X, pos ? sw_y : sw_x);
        set_analog(p, XA_Y, pos ? sw_x : sw_y);
    };
    auto shoulders = [&](bool sw_l, bool sw_r, bool sw_zl, bool sw_zr) {
        if (cfg.shoulders == ShoulderMode::BlackWhiteOnShoulders) {
            set_analog(p, XA_BLACK, sw_l);
            set_analog(p, XA_WHITE, sw_r);
            set_analog(p, XA_LT, sw_zl);
            set_analog(p, XA_RT, sw_zr);
        } else {
            set_analog(p, XA_LT, sw_l);
            set_analog(p, XA_RT, sw_r);
            set_analog(p, XA_BLACK, sw_zl);
            set_analog(p, XA_WHITE, sw_zr);
        }
    };

    switch (in.style) {
        case PadStyle::Full:
        case PadStyle::None: {
            if (cfg.use_map) {
                static const XboxAnalog kAn[8] = {XA_A, XA_B, XA_X, XA_Y, XA_BLACK, XA_WHITE, XA_LT, XA_RT};
                // order of map_src: A B X Y Black White Start Back LT RT LThumb RThumb
                set_analog(p, kAn[0], has(b, cfg.map_src[0])); set_analog(p, kAn[1], has(b, cfg.map_src[1]));
                set_analog(p, kAn[2], has(b, cfg.map_src[2])); set_analog(p, kAn[3], has(b, cfg.map_src[3]));
                set_analog(p, kAn[4], has(b, cfg.map_src[4])); set_analog(p, kAn[5], has(b, cfg.map_src[5]));
                set_analog(p, kAn[6], has(b, cfg.map_src[8])); set_analog(p, kAn[7], has(b, cfg.map_src[9]));
                if (has(b, cfg.map_src[6])) p.buttons |= XB_START;
                if (has(b, cfg.map_src[7])) p.buttons |= XB_BACK;
                if (has(b, cfg.map_src[10])) p.buttons |= XB_LEFT_THUMB;
                if (has(b, cfg.map_src[11])) p.buttons |= XB_RIGHT_THUMB;
            } else {
            face(has(b, SW_A), has(b, SW_B), has(b, SW_X), has(b, SW_Y));
            shoulders(has(b, SW_L), has(b, SW_R), has(b, SW_ZL), has(b, SW_ZR));
            if (has(b, SW_UP)) p.buttons |= XB_DPAD_UP;
            if (has(b, SW_DOWN)) p.buttons |= XB_DPAD_DOWN;
            if (has(b, SW_LEFT)) p.buttons |= XB_DPAD_LEFT;
            if (has(b, SW_RIGHT)) p.buttons |= XB_DPAD_RIGHT;
            if (has(b, SW_PLUS)) p.buttons |= XB_START;
            if (has(b, SW_MINUS)) p.buttons |= XB_BACK;
            if (has(b, SW_STICK_L)) p.buttons |= XB_LEFT_THUMB;
            if (has(b, SW_STICK_R)) p.buttons |= XB_RIGHT_THUMB;
            }
            if (has(b, SW_UP)) p.buttons |= XB_DPAD_UP;
            if (has(b, SW_DOWN)) p.buttons |= XB_DPAD_DOWN;
            if (has(b, SW_LEFT)) p.buttons |= XB_DPAD_LEFT;
            if (has(b, SW_RIGHT)) p.buttons |= XB_DPAD_RIGHT;
            const StickOut l = map_stick(in.lx, in.ly, cfg.left);
            const StickOut r = apply_camera(map_stick(in.rx, in.ry, cfg.right), cfg.camera_sensitivity, cfg.invert_camera_y);
            p.lx = l.x; p.ly = l.y; p.rx = r.x; p.ry = r.y;
            break;
        }
        case PadStyle::JoyLeft: {
            // Held sideways: the four d-pad buttons act as the face buttons by position (down=A, right=B,
            // left=X, up=Y; rotation as reported by HID is unverified), SL/SR are the triggers, L/ZL the
            // shoulders, Minus is Start (a lone left Joy-Con has no Plus), stick click is left thumb.
            const bool a = has(b, SW_DOWN), bb = has(b, SW_RIGHT), x = has(b, SW_LEFT), y = has(b, SW_UP);
            set_analog(p, XA_A, a); set_analog(p, XA_B, bb); set_analog(p, XA_X, x); set_analog(p, XA_Y, y);
            set_analog(p, XA_LT, has(b, SW_LEFT_SL));
            set_analog(p, XA_RT, has(b, SW_LEFT_SR));
            set_analog(p, XA_BLACK, has(b, SW_L));
            set_analog(p, XA_WHITE, has(b, SW_ZL));
            if (has(b, SW_MINUS)) p.buttons |= XB_START;
            if (has(b, SW_STICK_L)) p.buttons |= XB_LEFT_THUMB;
            const StickOut l = map_stick(in.lx, in.ly, cfg.left);
            p.lx = l.x; p.ly = l.y;
            break;
        }
        case PadStyle::JoyRight: {
            face(has(b, SW_A), has(b, SW_B), has(b, SW_X), has(b, SW_Y));
            set_analog(p, XA_LT, has(b, SW_RIGHT_SL));
            set_analog(p, XA_RT, has(b, SW_RIGHT_SR));
            set_analog(p, XA_BLACK, has(b, SW_R));
            set_analog(p, XA_WHITE, has(b, SW_ZR));
            if (has(b, SW_PLUS)) p.buttons |= XB_START;
            if (has(b, SW_STICK_R)) p.buttons |= XB_LEFT_THUMB;
            // The only stick of a lone right Joy-Con reports on the right stick in libnx; it drives the Xbox left stick.
            const StickOut l = map_stick(in.rx, in.ry, cfg.left);
            p.lx = l.x; p.ly = l.y;
            break;
        }
    }
    return p;
}

uint8_t TriggerRamp::step(bool pressed, int dt_ms) {
    if (ramp_ms_ <= 0) {
        value_ = pressed ? 1.0 : 0.0;
    } else {
        const double d = static_cast<double>(dt_ms < 0 ? 0 : dt_ms) / ramp_ms_;
        value_ = clampd(value_ + (pressed ? d : -d), 0.0, 1.0);
    }
    return static_cast<uint8_t>(std::lround(value_ * 255.0));
}

uint64_t chord_bits(const std::string& names) {
    static const struct { const char* name; uint64_t bit; } kNames[] = {
        {"plus", SW_PLUS}, {"minus", SW_MINUS}, {"l", SW_L}, {"r", SW_R}, {"zl", SW_ZL}, {"zr", SW_ZR},
        {"a", SW_A}, {"b", SW_B}, {"x", SW_X}, {"y", SW_Y}, {"lstick", SW_STICK_L}, {"rstick", SW_STICK_R},
        {"up", SW_UP}, {"down", SW_DOWN}, {"left", SW_LEFT}, {"right", SW_RIGHT},
    };
    uint64_t mask = 0;
    std::string tok;
    auto take = [&]() -> bool {
        for (const auto& n : kNames)
            if (tok == n.name) {
                if (mask & n.bit) return false;  // repeated
                mask |= n.bit;
                tok.clear();
                return true;
            }
        return false;
    };
    for (char c : names) {
        if (c == ' ' || c == '\t') continue;
        if (c == '+') { if (!take()) return 0; continue; }
        tok.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
        if (tok.size() > 8) return 0;
    }
    return take() ? mask : 0;
}

uint64_t overlay_chord_mask(const std::string& names) {
    const uint64_t m = names.empty() ? 0 : chord_bits(names);
    int n = 0;
    for (uint64_t b = m; b; b &= b - 1) ++n;
    // Plus+Minus together is the hold-to-quit combo (quit_policy.hpp): never also the menu chord.
    if ((m & (SW_PLUS | SW_MINUS)) == (SW_PLUS | SW_MINUS)) return kOverlayChord;
    return (n >= 2 && n <= 4) ? m : kOverlayChord;
}

bool overlay_chord_held(uint64_t buttons, uint64_t chord) { return chord != 0 && (buttons & chord) == chord; }
uint64_t strip_overlay_chord(uint64_t buttons, uint64_t chord) {
    return overlay_chord_held(buttons, chord) ? (buttons & ~chord) : buttons;
}

RumbleValue rumble_off() { return {0.0f, kRumbleFreqLow, 0.0f, kRumbleFreqHigh}; }

RumbleValue map_rumble(uint16_t left_motor, uint16_t right_motor, int strength_percent) {
    const int s = std::clamp(strength_percent, 0, 100);
    if (s == 0) return rumble_off();
    const float k = static_cast<float>(s) / 100.0f / 65535.0f;
    RumbleValue v = rumble_off();
    v.amp_low = std::min(1.0f, static_cast<float>(left_motor) * k);
    v.amp_high = std::min(1.0f, static_cast<float>(right_motor) * k);
    return v;
}

}  // namespace ngb::platform
