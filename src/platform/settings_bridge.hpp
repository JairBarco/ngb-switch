// SPDX-License-Identifier: GPL-3.0-or-later
// Converts the [input] section of the settings library into the platform InputConfig. Header-only so the platform
// library itself does not depend on settings.
#pragma once
#include "input_map.hpp"
#include "settings.hpp"

namespace ngb::platform {

// The Switch button bit of a settings::SwitchButton (same order as the enum).
inline uint64_t switch_bit(ngb::settings::SwitchButton b) {
    static const uint64_t k[ngb::settings::kControlCount] = {SW_A, SW_B, SW_X, SW_Y, SW_L, SW_R, SW_ZL, SW_ZR,
                                                             SW_PLUS, SW_MINUS, SW_STICK_L, SW_STICK_R};
    return k[static_cast<int>(b)];
}

inline InputConfig input_config_from(const ngb::settings::Input& in,
                                     ShoulderMode shoulders = ShoulderMode::BlackWhiteOnShoulders) {
    InputConfig c;
    // Table mapping from the preset (or the custom table, validated again here: a map that is not a permutation falls back to
    // the Xbox preset). The overlay chord is evaluated on raw Switch buttons before this runs, so no map can affect it.
    ngb::settings::ControlMap m = ngb::settings::effective_control_map(in);
    if (!ngb::settings::control_map_valid(m)) m = ngb::settings::preset_map(ngb::settings::ControllerPreset::Xbox);
    c.use_map = true;
    for (int i = 0; i < kMapInputs; ++i) c.map_src[i] = switch_bit(m.src[static_cast<std::size_t>(i)]);
    // A lone Joy-Con keeps its reduced mapping; its face buttons follow the label preset.
    c.layout = in.layout_preset == ngb::settings::ControllerPreset::Switch ? FaceLayout::NintendoLabel : FaceLayout::XboxPosition;
    c.shoulders = shoulders;  // legacy field, used only when use_map is false
    c.left.deadzone = in.deadzone_left;
    c.right.deadzone = in.deadzone_right;
    c.rumble_strength = in.rumble_strength;
    c.camera_sensitivity = in.camera_sensitivity;
    c.invert_camera_y = in.invert_camera_y;
    return c;
}

// The overlay chord from [general] overlay_chord (empty or invalid: the default Minus+R).
inline uint64_t overlay_chord_from(const ngb::settings::General& g) { return overlay_chord_mask(g.overlay_chord); }

}  // namespace ngb::platform
