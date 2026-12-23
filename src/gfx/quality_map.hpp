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
    q.movie_fsr = g.profile.movie_upscaling;   // v14: FSR1 on movie frames, any preset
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
    // rc11c: headroom at a 60 fps target and the panic step (dyn_res.hpp kDynResDownAt60 / kDynResPanicAt); headroom
    // false = the rc11b values.
    double down_at = kDynResDownAt, panic_at = 0;
};
inline DynResPlan dyn_res_plan_for(const settings::ResolvedGraphics& g, double knee_ms = kDynResGpuKneeMs, bool legacy = false,
                                   bool headroom = true) {
    DynResPlan p;
    if (headroom && !legacy) {
        p.down_at = g.profile.fps_cap() >= 60 ? kDynResDownAt60 : kDynResDownAt;   // at 30 the 20 ms knee is the headroom
        p.panic_at = kDynResPanicAt;
    }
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

// rc11 FSR1 upscaler (opt-in, supervisor 2026-12-21: Performance preset only). The compositor replaces its linear blit of
// the game frame with AMD FidelityFX FSR1 EASU + RCAS when the profile in use matches the Performance preset (which
// renders below the screen size: dyn-res ceiling 0.75 handheld, floor 0.6) and its `upscaling` key is on. Balanced,
// Quality, Enhanced and Custom never use it. NGB_PGRAPH_FSR=0 forces it off, =1 forces it on (still Performance only).
enum class FsrOverride { None, Off, On };
inline FsrOverride fsr_override_from(const char* env) {
    if (!env || !env[0]) return FsrOverride::None;
    return env[0] == '0' ? FsrOverride::Off : env[0] == '1' ? FsrOverride::On : FsrOverride::None;
}
inline bool fsr_preset_allows(const settings::GraphicsProfile& p, bool docked) {
    return settings::detect_quality_preset(p, docked, false) == settings::QualityPreset::Performance;
}
inline bool fsr_active(const settings::ResolvedGraphics& g, FsrOverride o = FsrOverride::None) {
    if (o == FsrOverride::Off || !fsr_preset_allows(g.profile, g.mode == settings::OperationMode::Docked)) return false;
    return o == FsrOverride::On || g.profile.upscaling;
}

// FSR1 on movies (settings v14 `movie_upscaling`, default on, every preset; NvQuality::movie_fsr): the renderer upscales
// each movie frame (720x480 BGRA, the SFD decoder's output) to the size of the render target it is drawn into, when
// that is larger, with FSR1 EASU + RCAS. Movies leave GPU headroom, so no preset gate. NGB_PGRAPH_FSR_MOVIE=0 forces it
// off, =1 on.
inline bool movie_fsr_active(const settings::ResolvedGraphics& g, FsrOverride o = FsrOverride::None) {
    if (o != FsrOverride::None) return o == FsrOverride::On;
    return g.profile.movie_upscaling;
}

}  // namespace ngb::gfx
