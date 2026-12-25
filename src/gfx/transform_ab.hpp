// SPDX-License-Identifier: GPL-3.0-or-later
// Vertex-transform A/B switches for the Ryu broken-look console tests (RC13 plan-gfx section 7, R4). Opt-in
// diagnostics, both off by default; with neither set every draw transforms exactly as before.
//  - NGB_PGRAPH_CPU_SKIN=1: fixed-function draws with skinning on (SET_SKIN_MODE != 0) run the CPU transform; every
//    other draw keeps its GPU path. Narrower than NGB_PGRAPH_CPU_FF=1 (all FF draws on the CPU): it moves only the
//    characters, so a change seen with it points at the skinned GPU transform (fma contraction, denormal flush, w).
//  - NGB_PGRAPH_W_MIN=<eps>: the CPU transform keeps |w| >= eps instead of 1e-20 (eps in (1e-20, 1]; unset or invalid:
//    1e-20, the xemu epilogue). Applies to CPU-transformed vertices only, so pair it with NGB_PGRAPH_CPU_SKIN=1,
//    NGB_PGRAPH_CPU_FF=1 or NGB_PGRAPH_GPU_VP=0. Changes the image of tiny-w vertices when set.
// Backend-independent: Kelvin reads them, for every renderer.
#pragma once
#include <cmath>
#include <cstdlib>

namespace ngb::gfx {

// The xemu epilogue's floor on |w| (Kelvin::transform, pgraph_ff.vert, pgraph_vp.vert).
inline constexpr float kWMinDefault = 1e-20f;

// NGB_PGRAPH_CPU_SKIN: set and not starting with '0'.
inline bool cpu_skin_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_CPU_SKIN");
    return e && *e && *e != '0';
}

// NGB_PGRAPH_W_MIN, or kWMinDefault when unset or not a finite number in (kWMinDefault, 1].
inline float w_min_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_W_MIN");
    if (!e || !*e) return kWMinDefault;
    char* end = nullptr;
    const double v = std::strtod(e, &end);
    if (end == e || *end != '\0' || !std::isfinite(v) || v <= kWMinDefault || v > 1.0) return kWMinDefault;
    return static_cast<float>(v);
}

// The epilogue's w: |w| kept at or above `w_min` (sign kept; NaN and +-0 become +w_min), infinities pulled to +-3.4e38.
inline float clamp_w(float w, float w_min) {
    if (!(std::fabs(w) >= w_min)) w = w < 0 ? -w_min : w_min;
    if (std::isinf(w)) w = w < 0 ? -3.4e38f : 3.4e38f;
    return w;
}

}  // namespace ngb::gfx
