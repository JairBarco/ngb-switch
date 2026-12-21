// SPDX-License-Identifier: GPL-3.0-or-later
// Settings -> renderer quality (Q-05). One place maps the resolved graphics profile (what the presets and the settings file
// set) to the NvQuality the renderer takes, so the console build, the host harness and the tests agree.
//
// Knobs the renderer honours (docs/perf/QUALITY_KNOBS.md): internal resolution, anisotropic filtering, MSAA, texture LOD bias.
// shadow_quality: off draws shadow-map stages lit (no shadows), any other level compares with the shadow map (one level
// today). Knobs it does not honour (bloom, post_processing, lower_detail) are stored and shown but have no effect on the
// renderer: they need the renderer to know which guest passes are shadow maps or glow, a deeper feature that needs the
// real title to validate (see the doc).
#pragma once
#include "../settings/settings.hpp"
#include "nv_renderer.hpp"

namespace ngb::gfx {

inline NvQuality nv_quality_for(const settings::ResolvedGraphics& g) {
    NvQuality q;
    q.scale = g.render_height > 0 ? g.render_height / 480.0 : 1.0;
    q.anisotropy = g.profile.anisotropic;
    q.msaa = g.profile.msaa == settings::MsaaMode::X4 ? 4 : g.profile.msaa == settings::MsaaMode::X2 ? 2 : 1;
    q.lod_bias = settings::texture_lod_bias(g.profile.texture_detail);
    q.shadow_maps = g.profile.shadow_quality != settings::ShadowQuality::Off;   // Shadows on: real shadow maps
    return q;
}

}  // namespace ngb::gfx
