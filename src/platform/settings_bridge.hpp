// SPDX-License-Identifier: GPL-3.0-or-later
// Converts the [input] section of the settings library into the platform InputConfig. Header-only so the platform
// library itself does not depend on settings.
#pragma once
#include "input_map.hpp"
#include "settings.hpp"

namespace ngb::platform {

inline InputConfig input_config_from(const ngb::settings::Input& in,
                                     ShoulderMode shoulders = ShoulderMode::BlackWhiteOnShoulders) {
    InputConfig c;
    c.layout = in.layout == ngb::settings::ControllerLayout::NintendoLabel ? FaceLayout::NintendoLabel : FaceLayout::XboxPosition;
    c.shoulders = shoulders;
    c.left.deadzone = in.deadzone_left;
    c.right.deadzone = in.deadzone_right;
    c.rumble_strength = in.rumble_strength;
    return c;
}

// The overlay chord from [general] overlay_chord (empty or invalid: the default Minus+R).
inline uint64_t overlay_chord_from(const ngb::settings::General& g) { return overlay_chord_mask(g.overlay_chord); }

}  // namespace ngb::platform
