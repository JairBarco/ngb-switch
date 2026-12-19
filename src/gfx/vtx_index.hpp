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
    switch (prim) {
    case kTriStrip:
        for (std::size_t i = 0; i + 2 < n; ++i, o += 3) {
            const std::uint32_t a = at(i), b = at(i + 1), c = at(i + 2);
            o[0] = (i & 1) ? b : a;
            o[1] = (i & 1) ? a : b;
            o[2] = c;
        }
        break;
    case kTriFan:
    case kPolygon: {
        const std::uint32_t z = at(0);
        for (std::size_t i = 1; i + 1 < n; ++i, o += 3) {
            o[0] = z;
            o[1] = at(i);
            o[2] = at(i + 1);
        }
        break;
    }
    case kQuads:
        for (std::size_t i = 0; i + 3 < n; i += 4, o += 6) {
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
