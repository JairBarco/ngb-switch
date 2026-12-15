// SPDX-License-Identifier: GPL-3.0-or-later
// libnx npad/HID backend for the portable input mapping (src/platform/input_map). Compiled by ./Makefile only.
// Written against libnx headers (switchbrew/libnx, services/hid.h, runtime/pad.h); the CI switch-nro job is the
// first compile, and nothing here has run on a console yet.
#pragma once
#include <stdint.h>

#include <switch.h>

#include "input_map.hpp"

namespace ngb::sw {

class PadBackend {
public:
    // Configures npad (player 1 + handheld) for all standard styles. Call once after consoleInit/appletInitialize.
    void init();
    // Reads the pad: fills `out` (buttons use platform::SwBtn bits) and the raw libnx style set.
    void poll(platform::SwitchPadState& out);
    uint32_t style_set() const { return style_set_; }
    bool connected() const { return connected_; }
    bool handheld() const { return handheld_; }
    // Rumble (HD rumble through HidVibrationValue). Safe to call when no vibration device is available.
    void rumble(const platform::RumbleValue& v);
    void rumble_stop() { rumble(platform::rumble_off()); }

private:
    void setup_vibration();
    PadState pad_{};
    uint32_t style_set_ = 0;
    bool connected_ = false, handheld_ = false;
    HidVibrationDeviceHandle vib_[2] = {};
    int vib_count_ = 0;
    uint32_t vib_style_ = 0;
    bool inited_ = false;
};

}  // namespace ngb::sw
