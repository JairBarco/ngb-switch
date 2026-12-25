// SPDX-License-Identifier: GPL-3.0-or-later
// Internal resolution and MSAA as every GPU backend applies them (VkNvRenderer, sw::DkNvRenderer): the quality a
// backend accepts, the size of a render target at the internal scale, guest rectangles (scissors, clears) in target
// pixels, and the polygon offset per target pixel. Positions need nothing: Kelvin hands clip space and the viewport is
// the whole target. No graphics API type here.
#pragma once
#include <algorithm>
#include <cmath>

#include "../gfx/nv_renderer.hpp"
#include "../gfx/render_scale.hpp"

namespace ngb::pgraph::scale {

// The quality as applied: scale within the custom range (the clamp effective_state.hpp reports), anisotropy 1-16,
// MSAA 1, 2 or 4, texture-detail bias 0-2 levels (positive only: a negative one shimmers; applied in the shader).
inline gfx::NvQuality normalize(const gfx::NvQuality& q) {
    gfx::NvQuality n = q;
    n.scale = std::max(gfx::kMinCustomScale, std::min(gfx::kMaxCustomScale, q.scale));
    n.anisotropy = std::max(1, std::min(16, q.anisotropy));
    n.msaa = q.msaa >= 4 ? 4 : q.msaa >= 2 ? 2 : 1;
    n.lod_bias = std::max(0.0f, std::min(q.lod_bias, 2.0f));
    return n;
}

// A guest edge length at `s`, at least 1 and at most 4096 target pixels.
inline int scaled(int guest, double s) {
    const long v = std::lround(guest * s);
    return static_cast<int>(std::max(1L, std::min(4096L, v)));
}

// Guest pixels to target pixels, edge by edge (adjacent rectangles stay adjacent; RENDERER.md §9). Not clamped.
inline gfx::IRect to_target(const gfx::IRect& r, int guest_w, int guest_h, int target_w, int target_h) {
    if (guest_w == target_w && guest_h == target_h) return r;
    const double sx = static_cast<double>(target_w) / guest_w, sy = static_cast<double>(target_h) / guest_h;
    return gfx::IRect{static_cast<int>(std::lround(r.x0 * sx)), static_cast<int>(std::lround(r.y0 * sy)),
                      static_cast<int>(std::lround(r.x1 * sx)), static_cast<int>(std::lround(r.y1 * sy))};
}

// Polygon offset (map shadows): on only with a depth target; guest depth units are steps of the zeta format (the
// constant stays), the slope is per pixel and so scales with the target.
struct DepthBias {
    bool on = false;
    float constant = 0, slope = 0;
};
inline DepthBias depth_bias(const gfx::NvRaster& r, bool has_zeta, int target_w, int guest_w) {
    DepthBias b;
    b.on = r.poly_offset && has_zeta;
    b.constant = r.offset_units;
    b.slope = r.offset_factor * static_cast<float>(target_w) / guest_w;
    return b;
}

}  // namespace ngb::pgraph::scale
