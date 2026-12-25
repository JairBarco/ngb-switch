// SPDX-License-Identifier: GPL-3.0-or-later
// Per-stage texture info the fragment shaders read (NgbTexInfo, pgraph_tex.glsl) for render-to-texture and shadow-map
// stages, and the shadow-map switches: decided the same way by every GPU backend (VkNvRenderer, sw::DkNvRenderer).
// The backend finds the image; this says how the shader addresses it. No graphics API type here.
//
// info layout (kInfoFloats = 32): [4i] mode, [4i+1, 4i+2] coordinate scale, [4i+3] 0 none, 1 texture, 100 + flags a
// render target, 200 + compare function (+ 8: 2x2 PCF) a shadow map; [20 + 2i, 21 + 2i] the share of the surface the
// texture covers; [28 + i] LOD bias, or for a shadow map 1 / the depth divisor.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "../gfx/nv_renderer.hpp"
#include "../gfx/shadow_pcf_budget.hpp"

namespace ngb::pgraph::stage {

constexpr int kInfoFloats = 32;

// NGB_PGRAPH_SHADOWS: "map" forces shadow maps on, any other value off; unset (-1) leaves it to the quality preset.
inline int shadows_env() {
    const char* e = std::getenv("NGB_PGRAPH_SHADOWS");
    return e ? (std::strcmp(e, "map") == 0 ? 1 : 0) : -1;
}
inline bool shadow_maps_on(int env, bool quality) { return env >= 0 ? env == 1 : quality; }

// The PCF shed (gfx/shadow_pcf_budget.hpp), off by default; opt-in for a console A/B:
//   NGB_PGRAPH_SHADOW_PCF_BUDGET=<draws>     draw budget (suggested kShadowPcfBudgetDraws), gated on the GPU time below
//   NGB_PGRAPH_SHADOW_PCF_OVERRUN_MS=<ms>    that gate (default kShadowPcfOverrunMs; 0 = the rc11b rule, draw count only)
//   NGB_PGRAPH_SHADOW_PCF_SPIKE_MS=<ms>      the spike step (suggested kShadowPcfSpikeMs), independent of the budget
inline void pcf_budget_from_env(gfx::ShadowPcfBudget* b) {
    b->set_overrun_ms(gfx::kShadowPcfOverrunMs);
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_BUDGET")) b->set_budget(static_cast<unsigned>(std::strtoul(e, nullptr, 10)));
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_OVERRUN_MS")) b->set_overrun_ms(std::atof(e));
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_SPIKE_MS")) b->set_spike(std::atof(e), gfx::kShadowPcfSpikeHold);
}

// A filtered shadow stage takes the 2x2 PCF unless Shadows Low (NvQuality::shadow_pcf off), the budget sheds it, or
// Kelvin marked the draw small or far (NvTexStage::pcf_small, G5a, opt-in).
inline bool shadow_pcf(const gfx::NvTexStage& ts, const gfx::NvQuality& q, const gfx::ShadowPcfBudget& b) {
    return ts.mag_linear && q.shadow_pcf && b.pcf() && !ts.pcf_small;
}

// Render to texture: the target itself is sampled at the internal resolution. Normalised coordinates span the texture
// (tex_w of the surface's surf_w pixels); unnormalised ones are texels of the surface. The texture may cover only part
// of the surface: its wrap mode applies to its own region, so the shader wraps or clamps in texture space and then
// scales into the region (the sampler clamps).
inline void rt_stage(const gfx::NvTexStage& ts, float* info, int i) {
    auto wrap_bits = [](gfx::NvWrap w, int shift) {
        return w == gfx::NvWrap::Wrap ? 1 << shift : w == gfx::NvWrap::Mirror ? 4 << shift : 0;
    };
    const int flags = (ts.rt.opaque ? 1 : 0) | wrap_bits(ts.wrap_u, 1) | wrap_bits(ts.wrap_v, 2);
    info[4 * i + 3] = 100.0f + static_cast<float>(flags);
    info[4 * i + 1] = ts.unnormalized ? 1.0f / ts.rt.tex_w : 1.0f;
    info[4 * i + 2] = ts.unnormalized ? 1.0f / ts.rt.tex_h : 1.0f;
    info[20 + 2 * i] = static_cast<float>(ts.rt.tex_w) / ts.rt.surf_w;
    info[21 + 2 * i] = static_cast<float>(ts.rt.tex_h) / ts.rt.surf_h;
}

// Shadow map (the zeta image as a compare texture): 200 + compare function + 8 when filtered, the region as for a
// render target, bias = 1 / the depth divisor of the pass that drew the map. Without the image ([4i+3] stays 0) the
// shader reads the stage lit.
inline void shadow_stage(const gfx::NvTexStage& ts, bool pcf, float* info, int i) {
    info[4 * i + 3] = 200.0f + static_cast<float>((ts.zs.func & 7) | (pcf ? 8 : 0));
    info[4 * i + 1] = ts.unnormalized ? 1.0f / ts.zs.tex_w : 1.0f;
    info[4 * i + 2] = ts.unnormalized ? 1.0f / ts.zs.tex_h : 1.0f;
    info[20 + 2 * i] = static_cast<float>(ts.zs.tex_w) / ts.zs.surf_w;
    info[21 + 2 * i] = static_cast<float>(ts.zs.tex_h) / ts.zs.surf_h;
    info[28 + i] = 1.0f / ts.zs.zdiv;
}

// Bump-env stages (pgraph_bump.glsl, the bump twin of the uber fragment shader): a BUMPENVMAP / BUMPENVMAP_LUMINANCE
// stage 1-3. The twin's block follows the combiner words in the same UBO: per stage i, words 8 (i - 1) .. + 3 the bump
// matrix m00 m01 m10 m11, then scale, offset, input stage, flags (1 bump, 2 with luminance, + 4 unsigned source).
constexpr std::size_t kBumpWords = 24;
inline bool bump_stage(const gfx::NvTexStage& ts, int i) {
    return i > 0 && (ts.mode == gfx::NvTexMode::BumpEnv || ts.mode == gfx::NvTexMode::BumpEnvLum);
}
inline bool bump_draw(const gfx::NvDrawState& st) {
    for (int i = 1; i < 4; ++i)
        if (bump_stage(st.stages[static_cast<std::size_t>(i)], i)) return true;
    return false;
}
// Writes the kBumpWords block of `st` into out (stages that are not bump stages stay as they were: zero them first).
inline void pack_bump(const gfx::NvDrawState& st, std::uint32_t* out) {
    for (int i = 1; i < 4; ++i) {
        const gfx::NvTexStage& ts = st.stages[static_cast<std::size_t>(i)];
        if (!bump_stage(ts, i)) continue;
        std::uint32_t* o = out + 8 * (i - 1);
        std::memcpy(o, ts.bump.mat, 16);
        const float lum[4] = {ts.bump.scale, ts.bump.offset, static_cast<float>(ts.bump.input),
                              (ts.mode == gfx::NvTexMode::BumpEnvLum ? 2.0f : 1.0f) + (ts.bump.src_signed ? 0.0f : 4.0f)};
        std::memcpy(o + 4, lum, 16);
    }
}

}  // namespace ngb::pgraph::stage
