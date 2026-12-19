// SPDX-License-Identifier: GPL-3.0-or-later
// Index work of a Kelvin draw (src/gfx/kelvin.cpp, Kelvin::draw_end): the span of the guest indices (lowest and highest),
// rebasing them to that span, and the triangle list of a primitive. Header only. Every routine has a scalar reference
// (`*_ref`) that the fast one must match exactly (tests/gfx/test_vtx_index.cpp, random inputs, odd counts, misaligned
// starts); on arm64 the span scan and the rebase use NEON, elsewhere they are the reference.
#pragma once
#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define NGB_VTX_NEON 1
#else
#define NGB_VTX_NEON 0
#endif

namespace ngb::gfx::vtx {

// NV2A primitive codes (SET_BEGIN_END), as in kelvin.cpp.
enum : unsigned { kTriangles = 5, kTriStrip, kTriFan, kQuads, kQuadStrip, kPolygon };

// Lowest and highest of p[0..n). n == 0 leaves lo = ~0 and hi = 0.
inline void minmax_ref(const std::uint32_t* p, std::size_t n, std::uint32_t* lo, std::uint32_t* hi) {
    std::uint32_t a = ~0u, b = 0;
    for (std::size_t i = 0; i < n; ++i) {
        a = p[i] < a ? p[i] : a;
        b = p[i] > b ? p[i] : b;
    }
    *lo = a;
    *hi = b;
}

inline void minmax(const std::uint32_t* p, std::size_t n, std::uint32_t* lo, std::uint32_t* hi) {
#if NGB_VTX_NEON
    std::size_t i = 0;
    std::uint32_t a = ~0u, b = 0;
    if (n >= 16) {
        uint32x4_t mn0 = vdupq_n_u32(~0u), mn1 = mn0, mx0 = vdupq_n_u32(0), mx1 = mx0;
        for (; i + 8 <= n; i += 8) {
            const uint32x4_t x0 = vld1q_u32(p + i), x1 = vld1q_u32(p + i + 4);
            mn0 = vminq_u32(mn0, x0);
            mn1 = vminq_u32(mn1, x1);
            mx0 = vmaxq_u32(mx0, x0);
            mx1 = vmaxq_u32(mx1, x1);
        }
        a = vminvq_u32(vminq_u32(mn0, mn1));
        b = vmaxvq_u32(vmaxq_u32(mx0, mx1));
    }
    for (; i < n; ++i) {
        a = p[i] < a ? p[i] : a;
        b = p[i] > b ? p[i] : b;
    }
    *lo = a;
    *hi = b;
#else
    minmax_ref(p, n, lo, hi);
#endif
}

// out[i] = in[i] - base (unsigned, wraps like the scalar subtraction).
inline void rebase_ref(const std::uint32_t* in, std::size_t n, std::uint32_t base, std::uint32_t* out) {
    for (std::size_t i = 0; i < n; ++i) out[i] = in[i] - base;
}

inline void rebase(const std::uint32_t* in, std::size_t n, std::uint32_t base, std::uint32_t* out) {
#if NGB_VTX_NEON
    std::size_t i = 0;
    const uint32x4_t b = vdupq_n_u32(base);
    for (; i + 8 <= n; i += 8) {
        vst1q_u32(out + i, vsubq_u32(vld1q_u32(in + i), b));
        vst1q_u32(out + i + 4, vsubq_u32(vld1q_u32(in + i + 4), b));
    }
    for (; i < n; ++i) out[i] = in[i] - base;
#else
    rebase_ref(in, n, base, out);
#endif
}

// Number of indices tri_list writes for n vertices of primitive prim (0 for anything that is not a triangle primitive).
inline std::size_t tri_list_size(unsigned prim, std::size_t n) {
    switch (prim) {
    case kTriangles: return n / 3 * 3;
    case kTriStrip:
    case kTriFan:
    case kPolygon: return n >= 3 ? (n - 2) * 3 : 0;
    case kQuads: return n / 4 * 6;
    case kQuadStrip: return n >= 4 ? (n - 2) / 2 * 6 : 0;
    default: return 0;
    }
}

// The reference: the triangle list Kelvin has always built (one push per corner), positions mapped through map when
// it is not null (map[k] = the uploaded-span vertex of position k).
inline std::size_t tri_list_ref(unsigned prim, std::size_t n, const std::uint32_t* map, std::uint32_t* out) {
    std::size_t w = 0;
    auto tri = [&](std::size_t a, std::size_t b, std::size_t c) {
        out[w++] = map ? map[a] : static_cast<std::uint32_t>(a);
        out[w++] = map ? map[b] : static_cast<std::uint32_t>(b);
        out[w++] = map ? map[c] : static_cast<std::uint32_t>(c);
    };
    switch (prim) {
    case kTriangles: for (std::size_t i = 0; i + 2 < n; i += 3) tri(i, i + 1, i + 2); break;
    case kTriStrip: for (std::size_t i = 0; i + 2 < n; ++i) (i & 1) ? tri(i + 1, i, i + 2) : tri(i, i + 1, i + 2); break;
    case kTriFan: case kPolygon: for (std::size_t i = 1; i + 1 < n; ++i) tri(0, i, i + 1); break;
    case kQuads: for (std::size_t i = 0; i + 3 < n; i += 4) { tri(i, i + 1, i + 2); tri(i, i + 2, i + 3); } break;
    case kQuadStrip: for (std::size_t i = 0; i + 3 < n; i += 2) { tri(i, i + 1, i + 3); tri(i, i + 3, i + 2); } break;
    default: break;
    }
    return w;
}

// Same output as tri_list_ref with each mapped position rebased on the way (map[k] - base; base 0 = map itself),
// written straight into out (tri_list_size(prim, n) entries), one primitive shape per loop with no per-corner branch.
// The rebase is fused so guest indices go from the element array to the index ring in one pass (no rebased copy).
// out may be write-combined memory: it is only written, in order. Returns the count written.
inline std::size_t tri_list(unsigned prim, std::size_t n, const std::uint32_t* map, std::uint32_t base, std::uint32_t* out) {
    const std::size_t total = tri_list_size(prim, n);
    if (total == 0) return 0;
    std::uint32_t* o = out;
    if (prim == kTriangles) {
        if (map) {
            rebase(map, total, base, o);
        } else {
            for (std::size_t i = 0; i < total; ++i) o[i] = static_cast<std::uint32_t>(i);
        }
        return total;
    }
    auto at = [map, base](std::size_t k) { return map ? map[k] - base : static_cast<std::uint32_t>(k); };
#if NGB_VTX_NEON
    // Four triangles (strips, fans) or four quads per step, written with interleaving stores; the scalar loops below
    // finish the tail from where these stop (same output, tests/gfx/test_vtx_index.cpp).
    const uint32x4_t vb = vdupq_n_u32(base);
    alignas(16) static constexpr std::uint32_t iota_w[4] = {0, 1, 2, 3};
    const uint32x4_t iota = vld1q_u32(iota_w);
    auto at4 = [&](std::size_t k) {
        return map ? vsubq_u32(vld1q_u32(map + k), vb) : vaddq_u32(iota, vdupq_n_u32(static_cast<std::uint32_t>(k)));
    };
    std::size_t i0 = 0;   // first primitive the scalar loop handles
    if (prim == kTriStrip) {
        // Triangle i: (a_i, a_i+1, a_i+2) when i is even, (a_i+1, a_i, a_i+2) when odd; steps start at even i.
        alignas(16) static constexpr std::uint32_t even_w[4] = {~0u, 0, ~0u, 0};
        const uint32x4_t even = vld1q_u32(even_w);
        for (; i0 + 4 + 2 <= n; i0 += 4, o += 12) {   // triangles i0..i0+3 read positions up to i0+5
            const uint32x4_t x = at4(i0), y = at4(i0 + 1);
            uint32x4x3_t t;
            t.val[0] = vbslq_u32(even, x, y);
            t.val[1] = vbslq_u32(even, y, x);
            t.val[2] = at4(i0 + 2);
            vst3q_u32(o, t);
        }
    } else if (prim == kTriFan || prim == kPolygon) {
        i0 = 1;
        if (n >= 3) {
            const uint32x4_t z = vdupq_n_u32(at(0));
            for (; i0 + 4 + 1 <= n; i0 += 4, o += 12) {   // triangles (0, i, i+1) for i0..i0+3
                uint32x4x3_t t;
                t.val[0] = z;
                t.val[1] = at4(i0);
                t.val[2] = at4(i0 + 1);
                vst3q_u32(o, t);
            }
        }
    } else if (prim == kQuads) {
        for (; i0 + 16 <= n; i0 += 16, o += 24) {   // quads (a, b, c, d) -> (a, b, c), (a, c, d)
            uint32x4x4_t q;
            if (map) {
                q = vld4q_u32(map + i0);
                for (int k = 0; k < 4; ++k) q.val[k] = vsubq_u32(q.val[k], vb);
            } else {
                const uint32x4_t s = vaddq_u32(vshlq_n_u32(iota, 2), vdupq_n_u32(static_cast<std::uint32_t>(i0)));
                for (int k = 0; k < 4; ++k) q.val[k] = vaddq_u32(s, vdupq_n_u32(static_cast<std::uint32_t>(k)));
            }
            uint32x4x3_t lo, hi;
            lo.val[0] = vzip1q_u32(q.val[0], q.val[0]);
            lo.val[1] = vzip1q_u32(q.val[1], q.val[2]);
            lo.val[2] = vzip1q_u32(q.val[2], q.val[3]);
            hi.val[0] = vzip2q_u32(q.val[0], q.val[0]);
            hi.val[1] = vzip2q_u32(q.val[1], q.val[2]);
            hi.val[2] = vzip2q_u32(q.val[2], q.val[3]);
            vst3q_u32(o, lo);
            vst3q_u32(o + 12, hi);
        }
    }
#else
    const std::size_t i0 = prim == kTriFan || prim == kPolygon ? 1 : 0;
#endif
    switch (prim) {
    case kTriStrip:
        for (std::size_t i = i0; i + 2 < n; ++i, o += 3) {
            const std::uint32_t a = at(i), b = at(i + 1), c = at(i + 2);
            o[0] = (i & 1) ? b : a;
            o[1] = (i & 1) ? a : b;
            o[2] = c;
        }
        break;
    case kTriFan:
    case kPolygon: {
        const std::uint32_t z = at(0);
        for (std::size_t i = i0; i + 1 < n; ++i, o += 3) {
            o[0] = z;
            o[1] = at(i);
            o[2] = at(i + 1);
        }
        break;
    }
    case kQuads:
        for (std::size_t i = i0; i + 3 < n; i += 4, o += 6) {
            const std::uint32_t a = at(i), b = at(i + 1), c = at(i + 2), d = at(i + 3);
            o[0] = a; o[1] = b; o[2] = c;
            o[3] = a; o[4] = c; o[5] = d;
        }
        break;
    case kQuadStrip:
        for (std::size_t i = 0; i + 3 < n; i += 2, o += 6) {
            const std::uint32_t a = at(i), b = at(i + 1), c = at(i + 2), d = at(i + 3);
            o[0] = a; o[1] = b; o[2] = d;
            o[3] = a; o[4] = d; o[5] = c;
        }
        break;
    default: break;
    }
    return static_cast<std::size_t>(o - out);
}

inline std::size_t tri_list(unsigned prim, std::size_t n, const std::uint32_t* map, std::uint32_t* out) {
    return tri_list(prim, n, map, 0, out);
}

}  // namespace ngb::gfx::vtx
