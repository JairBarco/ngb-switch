// SPDX-License-Identifier: GPL-3.0-or-later
// Switch pad state -> original-Xbox pad state. Pure logic, no libnx includes (host tests cover it).
// Design: docs/architecture/PLATFORM_LAYER.md section 1, docs/architecture/PLATFORM_CODE.md.
#pragma once
#include <cstdint>
#include <string>

namespace ngb::platform {

// Switch button bits. Bits 0-15 and 24-27 deliberately equal libnx's HidNpadButton values; the libnx backend
// (src/switch/backend/pad_backend.cpp) static_asserts that, so a header change in libnx fails the CI build.
enum SwBtn : uint64_t {
    SW_A = 1ull << 0, SW_B = 1ull << 1, SW_X = 1ull << 2, SW_Y = 1ull << 3,
    SW_STICK_L = 1ull << 4, SW_STICK_R = 1ull << 5, SW_L = 1ull << 6, SW_R = 1ull << 7,
    SW_ZL = 1ull << 8, SW_ZR = 1ull << 9, SW_PLUS = 1ull << 10, SW_MINUS = 1ull << 11,
    SW_LEFT = 1ull << 12, SW_UP = 1ull << 13, SW_RIGHT = 1ull << 14, SW_DOWN = 1ull << 15,
    SW_LEFT_SL = 1ull << 24, SW_LEFT_SR = 1ull << 25, SW_RIGHT_SL = 1ull << 26, SW_RIGHT_SR = 1ull << 27,
};

enum class PadStyle : uint8_t {
    None,   // nothing connected: neutral output
    Full,   // Pro Controller, handheld Joy-Cons, dual Joy-Con: every control exists
    JoyLeft,   // a single left Joy-Con held sideways (reduced mapping, best effort)
    JoyRight,  // a single right Joy-Con held sideways (reduced mapping, best effort)
};

struct SwitchPadState {
    uint64_t buttons = 0;           // SwBtn bits
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;  // libnx stick range, about +/-32767, y up positive
    PadStyle style = PadStyle::Full;
};

// Original Xbox XINPUT_GAMEPAD shape (wButtons bit values and bAnalogButtons[8] order as in the public nxdk
// headers: https://github.com/XboxDev/nxdk, lib/xid/ ; unverified from memory, to be checked against the XDK
// headers the game was built with once the XBE is available).
enum XboxDigital : uint16_t {
    XB_DPAD_UP = 0x0001, XB_DPAD_DOWN = 0x0002, XB_DPAD_LEFT = 0x0004, XB_DPAD_RIGHT = 0x0008,
    XB_START = 0x0010, XB_BACK = 0x0020, XB_LEFT_THUMB = 0x0040, XB_RIGHT_THUMB = 0x0080,
};
enum XboxAnalog : int { XA_A = 0, XA_B, XA_X, XA_Y, XA_BLACK, XA_WHITE, XA_LT, XA_RT, XA_COUNT };

struct XboxPad {
    uint16_t buttons = 0;
    uint8_t analog[XA_COUNT] = {};
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool operator==(const XboxPad& o) const;
};

enum class FaceLayout : uint8_t { XboxPosition, NintendoLabel };
// Where black/white go. Default per docs/architecture/SETTINGS.md and PLATFORM_LAYER.md section 10: L/R.
enum class ShoulderMode : uint8_t { BlackWhiteOnShoulders, BlackWhiteOnTriggers };

struct StickCurve {
    double deadzone = 0.15;  // radial, fraction of full travel, clamped to 0..0.9
    double outer = 1.0;      // magnitude that already counts as full deflection (octagonal gates), clamped to dz+0.05..1
    double exponent = 1.0;   // response: out = t^exponent after rescale; 1 linear, >1 softer near centre, clamped 0.5..3
};

// Table mapping (ADR 0029): the Switch button bits that drive each Xbox input, in the order A B X Y Black White Start Back
// LT RT LThumb RThumb (settings::XboxInput). Applies to the full pad styles; a single Joy-Con keeps its reduced mapping.
constexpr int kMapInputs = 12;

struct InputConfig {
    bool use_map = false;               // false: the legacy layout/shoulders fields decide (tests, ngb-diag)
    uint64_t map_src[kMapInputs] = {};  // SwBtn bit per Xbox input when use_map
    FaceLayout layout = FaceLayout::XboxPosition;
    ShoulderMode shoulders = ShoulderMode::BlackWhiteOnShoulders;
    StickCurve left, right;
    int rumble_strength = 100;  // 0..100
    // Camera = the right stick (the game's camera axis). An input-layer transform, before the game sees the pad:
    // sensitivity is a percent of the stick's response (25..200; above 100 reaches full deflection sooner, direction kept),
    // invert_camera_y negates the vertical axis.
    int camera_sensitivity = 100;
    bool invert_camera_y = false;
};

struct StickOut { int16_t x, y; };

// libnx-range stick -> Xbox s16 with radial deadzone, rescale (m-dz)/(outer-dz), curve, magnitude clamp 1.
StickOut map_stick(int32_t x, int32_t y, const StickCurve& c);
// The camera transform on an already mapped right stick (see InputConfig): scale by percent with the magnitude clamped to full
// travel (direction kept), then optionally negate Y.
StickOut apply_camera(StickOut s, int sensitivity_percent, bool invert_y);

XboxPad map_pad(const SwitchPadState& in, const InputConfig& cfg);

// Optional analogue-feel ramp for the digital ZL/ZR triggers (PLATFORM_LAYER.md section 1).
class TriggerRamp {
public:
    explicit TriggerRamp(int ramp_ms = 0) : ramp_ms_(ramp_ms < 0 ? 0 : ramp_ms) {}
    // Advance by dt_ms with the current digital state; returns 0..255.
    uint8_t step(bool pressed, int dt_ms);
    void reset() { value_ = 0.0; }
private:
    int ramp_ms_;
    double value_ = 0.0;  // 0..1
};

// Overlay chord: held together, it opens/closes the in-game menu and is consumed by the platform (never reaches the game).
// Default Minus+R (decision ADR2-Q7, DECISIONS_LOG.md); configurable with settings [general] overlay_chord.
constexpr uint64_t kOverlayChord = SW_MINUS | SW_R;
// RC13 Cheats kill chord: ZL+ZR+Minus held for kCheatKillHoldMs reverts every cheat. Armed only while the cheats master switch is
// on; while it is held (armed) the game and the overlay do not see these three buttons, so Back cannot skip a scene and an overlay
// chord that is a subset of it cannot open the menu.
constexpr uint64_t kCheatKillChord = SW_ZL | SW_ZR | SW_MINUS;
constexpr int kCheatKillHoldMs = 1000;
// Button bits for '+'-joined names ("minus+r"; case and spaces ignored; names as settings::chord_button_names()).
// Returns 0 if any name is unknown or a name repeats.
uint64_t chord_bits(const std::string& names);
// The chord to use for a settings value: kOverlayChord when empty or invalid (fewer than 2 or more than 4 buttons).
uint64_t overlay_chord_mask(const std::string& names);
bool overlay_chord_held(uint64_t buttons, uint64_t chord = kOverlayChord);
// Returns buttons without the chord bits while the whole chord is held; a partial chord passes through.
uint64_t strip_overlay_chord(uint64_t buttons, uint64_t chord = kOverlayChord);

// Hot-plug: report when the controller style of player 1 changed so the caller rebuilds state.
class StyleTracker {
public:
    bool update(PadStyle s) { bool c = s != last_; last_ = s; return c; }
    PadStyle last() const { return last_; }
private:
    PadStyle last_ = PadStyle::None;
};

// Rumble: Xbox motors are 16-bit (left = low frequency, right = high frequency, per the XDK's
// XINPUT_FEEDBACK / rumble struct; unverified). Output mirrors libnx HidVibrationValue (amp 0..1, freq in Hz).
struct RumbleValue { float amp_low, freq_low, amp_high, freq_high; };
constexpr float kRumbleFreqLow = 160.0f;   // libnx's usual neutral low band; tuning on hardware pending (unverified feel)
constexpr float kRumbleFreqHigh = 320.0f;  // same for the high band
RumbleValue map_rumble(uint16_t left_motor, uint16_t right_motor, int strength_percent);
RumbleValue rumble_off();

}  // namespace ngb::platform
