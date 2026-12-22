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
#include "dyn_res.hpp"
#include "nv_renderer.hpp"

namespace ngb::gfx {

inline NvQuality nv_quality_for(const settings::ResolvedGraphics& g) {
    NvQuality q;
    q.scale = g.render_height > 0 ? g.render_height / 480.0 : 1.0;
    q.anisotropy = g.profile.anisotropic;
    q.msaa = g.profile.msaa == settings::MsaaMode::X4 ? 4 : g.profile.msaa == settings::MsaaMode::X2 ? 2 : 1;
    q.lod_bias = settings::texture_lod_bias(g.profile.texture_detail);
    q.shadow_maps = g.profile.shadow_quality != settings::ShadowQuality::Off;   // Shadows on: real shadow maps
    q.shadow_pcf = g.profile.shadow_quality >= settings::ShadowQuality::Medium;   // Low: one compare per lookup (rc10.1)
    return q;
}

// rc10.1 dynamic-resolution plan for a resolved profile (docs/perf/QUALITY_KNOBS.md section 4). The profile's scale is the
// ceiling; the floor and the starting scale follow from it so every preset really adapts:
// - below native (Performance handheld 0.75): start at the ceiling, may drop to 0.6;
// - up to 720p (native 1.0 .. 1.5: Balanced handheld, Performance docked): start at native 1.0, supersample only with
//   headroom, may drop to 0.75 when the GPU is over budget;
// - above 720p (Quality, Balanced docked): start at native 1.0, supersample only with headroom, never below 1.0.
// The budget is the presented-frame budget capped by the GPU knee (dyn_res_budget_ms). legacy = the rc10 behaviour (start at
// the ceiling, floor 1.0, budget 1000 / fps cap) for A/B (NGB_DYN_RES_LEGACY=1).
struct DynResPlan {
    double ceiling = 1.0, floor = 1.0, start = 1.0, budget_ms = 16.7;
};
inline DynResPlan dyn_res_plan_for(const settings::ResolvedGraphics& g, double knee_ms = kDynResGpuKneeMs, bool legacy = false) {
    DynResPlan p;
    p.ceiling = nv_quality_for(g).scale;
    if (legacy) {
        p.floor = 1.0;
        p.start = p.ceiling;
        p.budget_ms = 1000.0 / g.profile.fps_cap();
        return p;
    }
    constexpr double kNative = 1.0, k720 = 1.5, kMidFloor = 0.75, kPerformanceFloor = 0.6;
    if (p.ceiling < kNative - 1e-9) {
        p.floor = p.ceiling < kPerformanceFloor ? p.ceiling : kPerformanceFloor;
        p.start = p.ceiling;
    } else {
        p.floor = p.ceiling <= k720 + 1e-9 ? kMidFloor : kNative;
        p.start = kNative;
    }
    p.budget_ms = dyn_res_budget_ms(g.profile.fps_cap(), knee_ms);
    return p;
}

}  // namespace ngb::gfx
