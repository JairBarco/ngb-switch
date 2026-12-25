// SPDX-License-Identifier: GPL-3.0-or-later
// Guard-band clip on the CPU (RC13 plan-gfx section 7, R4 lead from R2: ~/ngb-local/notes/rc13/ryu-r2-findings.md).
// Opt-in diagnostic for the Ryu broken-look console A/B: NGB_PGRAPH_GUARD_CLIP=<G> (G >= 1, in NDC units; unset or
// invalid: off). Triangles entirely in front of the eye (every w > 0) with a vertex beyond |x/w| > G or |y/w| > G are
// clipped against |x|, |y| <= G w before any renderer sees them, so no GPU has to clip coordinates far outside its
// guard band (the scene draws of fight-12720 reach |xy/w| ~ 1600, about 570,000 pixels off-screen). Every triangle
// that crosses the eye plane is clipped too, first against the CPU reference's own near plane (w >= kNvNearW, its
// visible part lies there anyway), then against the band: a renderer's own near clip would otherwise make a vertex at
// w ~ near out of a behind-the-eye vertex with a huge |x| or |y|, i.e. the same flung vertex (Lex/UI review, #503).
// Every attribute is interpolated linearly in clip space (perspective-correct, as a GPU's own clipper does), the
// winding is kept, and a triangle wholly outside |xy| <= G w (wholly off-screen, since G >= 1) is dropped. Triangles
// wholly in front of the eye and inside the band, and triangles wholly behind it, are left as they are. So no vertex
// the clip emits, and no vertex a renderer's near clip can make, lies beyond the band. Backend-independent: Kelvin
// applies it, for every renderer.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "nv_renderer.hpp"

namespace ngb::gfx {

// The G of NGB_PGRAPH_GUARD_CLIP, or 0 (off) when unset or not a finite number >= 1.
inline float guard_clip_from_env() {
    const char* e = std::getenv("NGB_PGRAPH_GUARD_CLIP");
    if (!e || !*e) return 0.0f;
    char* end = nullptr;
    const double g = std::strtod(e, &end);
    if (end == e || *end != '\0' || !std::isfinite(g) || g < 1.0 || g > 1e30) return 0.0f;
    return static_cast<float>(g);
}

// Clips the triangle list `idx` over `v` (new vertices are appended to v). Returns the triangles clipped or dropped;
// 0: nothing changed (idx and v as they were).
inline std::size_t guard_clip(std::vector<NvVertex>& v, std::vector<std::uint32_t>& idx, float g) {
    if (g < 1.0f) return 0;
    auto beyond = [&](const NvVertex& p) {
        const float w = p.pos[3];
        return std::fabs(p.pos[0]) > g * w || std::fabs(p.pos[1]) > g * w;
    };
    auto finite = [](const NvVertex& p) {
        return std::isfinite(p.pos[0]) && std::isfinite(p.pos[1]) && std::isfinite(p.pos[2]) && std::isfinite(p.pos[3]);
    };
    // Needs the clip: every position finite, and a vertex in front of the eye beyond the band, or the triangle crossing
    // the near plane (some vertices in front of it, some not).
    auto needs = [&](const NvVertex& a, const NvVertex& b, const NvVertex& c) {
        if (!finite(a) || !finite(b) || !finite(c)) return false;
        auto far = [&](const NvVertex& p) { return p.pos[3] > 0.0f && beyond(p); };
        const int front = (a.pos[3] >= kNvNearW) + (b.pos[3] >= kNvNearW) + (c.pos[3] >= kNvNearW);
        return far(a) || far(b) || far(c) || (front > 0 && front < 3);
    };
    std::size_t first = idx.size();   // the first triangle that needs a clip: nothing is copied before it
    for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
        if (needs(v[idx[t]], v[idx[t + 1]], v[idx[t + 2]])) {
            first = t;
            break;
        }
    }
    if (first >= idx.size()) return 0;
    std::vector<std::uint32_t> out(idx.begin(), idx.begin() + static_cast<std::ptrdiff_t>(first));
    out.reserve(idx.size() + 16);
    std::size_t clipped = 0;
    NvVertex poly[2][16];
    for (std::size_t t = first; t + 2 < idx.size(); t += 3) {
        const NvVertex a = v[idx[t]], b = v[idx[t + 1]], c = v[idx[t + 2]];
        if (!needs(a, b, c)) {
            out.insert(out.end(), {idx[t], idx[t + 1], idx[t + 2]});
            continue;
        }
        ++clipped;
        int n = 3, cur = 0;
        poly[0][0] = a;
        poly[0][1] = b;
        poly[0][2] = c;
        // Planes (Sutherland-Hodgman; at most 8 vertices out of a triangle): w - kNvNearW >= 0 when the triangle reaches
        // the eye plane, then g w - x, g w + x, g w - y, g w + y >= 0.
        const bool near = a.pos[3] < kNvNearW || b.pos[3] < kNvNearW || c.pos[3] < kNvNearW;
        for (int plane = near ? -1 : 0; plane < 4 && n > 0; ++plane) {
            const int axis = plane >> 1;
            const double sign = (plane & 1) ? 1.0 : -1.0;
            auto dist = [&](const NvVertex& p) {
                return plane < 0 ? double(p.pos[3]) - kNvNearW : double(g) * p.pos[3] + sign * p.pos[axis];
            };
            int m = 0;
            for (int i = 0; i < n; ++i) {
                const NvVertex& p = poly[cur][i];
                const NvVertex& q = poly[cur][(i + 1) % n];
                const double dp = dist(p), dq = dist(q);
                if (dp >= 0) poly[1 - cur][m++] = p;
                if ((dp >= 0) != (dq >= 0)) {
                    const float s = static_cast<float>(dp / (dp - dq));
                    const float* pa = reinterpret_cast<const float*>(&p);
                    const float* pb = reinterpret_cast<const float*>(&q);
                    float* pr = reinterpret_cast<float*>(&poly[1 - cur][m++]);
                    for (int k = 0; k < kNvVertexFloats; ++k) pr[k] = pa[k] + (pb[k] - pa[k]) * s;
                }
            }
            n = m;
            cur = 1 - cur;
        }
        if (n < 3) continue;   // wholly outside the guard band: off-screen, dropped
        const auto base = static_cast<std::uint32_t>(v.size());
        for (int i = 0; i < n; ++i) v.push_back(poly[cur][i]);
        for (int i = 1; i + 1 < n; ++i) out.insert(out.end(), {base, base + static_cast<std::uint32_t>(i), base + static_cast<std::uint32_t>(i + 1)});
    }
    idx.swap(out);
    return clipped;
}

}  // namespace ngb::gfx
