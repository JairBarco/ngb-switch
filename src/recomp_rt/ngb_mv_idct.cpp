// SPDX-License-Identifier: GPL-3.0-or-later
// Movie kernel: the player's single-precision 8x8 IDCT (ADR 0037), as described in ngb_mv_kernels.h, and its hook
// (hooks.json symbol "MovieIdct", hook ngb_mv_idct_hook).
//
// The hooked function's contract (cdecl, three pointer arguments; local behaviour notes, our own words):
//   a0  64 input floats (dequantised, prescaled coefficients)
//   a1  64 int16 outputs
//   a2  64 floats of scratch, written (the transposed first pass)
// The butterfly's constants are four-lane vectors in a table the game points to from a variable (data.json name
// "mv_idct_consts_ptr"). It returns with eax = that table's address, ecx = 0, the other general registers as they
// were, and the published frame pointer left at its own frame (entry esp - 4). One function entry, no calls.
//
// Bit-exactness: every operation is one IEEE single-precision add, subtract or multiply in the order of the
// description, with no fused multiply-add (the pragmas below; the lifted code is built with -ffp-contract=off too).
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#include "ngb_mv.hpp"
#include "ngb_mv_kernels.h"

#include <cmath>
#include <cstring>

#if (defined(__aarch64__) || defined(_M_ARM64)) && !defined(NGB_MV_NO_NEON)
#include <arm_neon.h>
#define NGB_MV_NEON 1
#endif

namespace {

#if NGB_MV_NEON
using V = float32x4_t;
inline V ld(const float* p) { return vld1q_f32(p); }
inline V add(V a, V b) { return vaddq_f32(a, b); }
inline V sub(V a, V b) { return vsubq_f32(a, b); }
inline V mul(V a, V b) { return vmulq_f32(a, b); }
#else
struct V {
    float f[4];
};
inline V ld(const float* p) {
    V v;
    std::memcpy(v.f, p, 16);
    return v;
}
inline V add(V a, V b) {
    for (int j = 0; j < 4; ++j) a.f[j] = a.f[j] + b.f[j];
    return a;
}
inline V sub(V a, V b) {
    for (int j = 0; j < 4; ++j) a.f[j] = a.f[j] - b.f[j];
    return a;
}
inline V mul(V a, V b) {
    for (int j = 0; j < 4; ++j) a.f[j] = a.f[j] * b.f[j];
    return a;
}
inline float lane(V v, int j) { return v.f[j]; }
#endif

// The 8-point butterfly on vectors x[0..7] (lane by lane), outputs y[0..7]; k0, k1, k3, k4 the constant vectors.
inline void butterfly(const V* x, V* y, V k0, V k1, V k3, V k4) {
    const V s26 = add(x[6], x[2]);
    const V e = sub(mul(sub(x[2], x[6]), k0), s26);
    const V s04 = add(x[4], x[0]), d04 = sub(x[0], x[4]);
    const V a = sub(s04, s26), b = add(s26, s04), c = sub(d04, e), d = add(e, d04);
    const V s35 = add(x[3], x[5]), d53 = sub(x[5], x[3]);
    const V s17 = add(x[7], x[1]), d17 = sub(x[1], x[7]);
    const V q = add(s35, s17);
    const V m = mul(sub(d53, d17), k4);
    const V u = sub(sub(mul(d17, k3), m), q);
    const V w = sub(mul(sub(s17, s35), k0), u);
    const V z = sub(sub(mul(d53, k1), m), w);
    y[0] = add(q, b);
    y[7] = sub(b, q);
    y[1] = add(u, d);
    y[6] = sub(d, u);
    y[2] = add(w, c);
    y[5] = sub(c, w);
    y[3] = add(z, a);
    y[4] = sub(a, z);
}

#if !NGB_MV_NEON
// float to int32 as the x86 conversion does (round to nearest even; NaN or out of range gives 0x80000000), then
// saturated to int16.
inline int16_t to_s16(float f) {
    int32_t i;
    if (f >= -2147483648.0f && f < 2147483648.0f) i = int32_t(std::nearbyint(f));
    else i = int32_t(0x80000000u);
    return int16_t(i < -32768 ? -32768 : i > 32767 ? 32767 : i);
}
#endif

#if NGB_MV_NEON
// 4x4 transpose of rows a, b, c, d (lane j of the result r_i is lane i of the j-th row).
inline void transpose4(V a, V b, V c, V d, V& r0, V& r1, V& r2, V& r3) {
    const V t0 = vtrn1q_f32(a, b), t1 = vtrn2q_f32(a, b), t2 = vtrn1q_f32(c, d), t3 = vtrn2q_f32(c, d);
    r0 = vreinterpretq_f32_f64(vtrn1q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));
    r1 = vreinterpretq_f32_f64(vtrn1q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));
    r2 = vreinterpretq_f32_f64(vtrn2q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));
    r3 = vreinterpretq_f32_f64(vtrn2q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));
}
// The x86 conversion of four lanes (round to nearest even; NaN or outside the int32 range: 0x80000000), saturated
// to int16.
inline int16x4_t to_s16x4(V y) {
    const uint32x4_t ok = vandq_u32(vcgeq_f32(y, vdupq_n_f32(-2147483648.0f)), vcltq_f32(y, vdupq_n_f32(2147483648.0f)));
    return vqmovn_s32(vbslq_s32(ok, vcvtnq_s32_f32(y), vdupq_n_s32(int32_t(0x80000000u))));
}

// The whole IDCT of one block with the transposes in registers. Pass 1 half i gives y_m (lane j = row 4i + j of the
// scratch, column m); pass 2 half h takes x_k = scratch row k, columns 4h..4h+3, which is lane (k % 4) of the
// first-pass y_{4h..4h+3} of half k / 4: a 4x4 transpose.
// Measured on the M1 (H): this form is 1.26x the store-and-reload one on both core types. Two blocks interleaved in
// one call gained on the P-core (1.38x) and lost on the E-core (1.20x: register spills), so it is not used.
struct Block {
    V y[2][8];  // pass 1
};
inline void pass1(const float* in, Block& b, V k0, V k1, V k3, V k4) {
    V x[8];
    for (int i = 0; i < 2; ++i) {
        for (int k = 0; k < 8; ++k) x[k] = ld(in + 32 * i + 4 * k);
        butterfly(x, b.y[i], k0, k1, k3, k4);
    }
}
// The second pass's inputs, X[h][k] (and the scratch rows: row k = X[0][k], X[1][k]).
inline void middle(const Block& b, V X[2][8]) {
    for (int h = 0; h < 2; ++h)
        for (int i = 0; i < 2; ++i)
            transpose4(b.y[i][4 * h], b.y[i][4 * h + 1], b.y[i][4 * h + 2], b.y[i][4 * h + 3], X[h][4 * i],
                       X[h][4 * i + 1], X[h][4 * i + 2], X[h][4 * i + 3]);
}
inline void store_tmp(float* tmp, V X[2][8]) {
    for (int k = 0; k < 8; ++k) {
        vst1q_f32(tmp + 8 * k, X[0][k]);
        vst1q_f32(tmp + 8 * k + 4, X[1][k]);
    }
}
inline void pass2(V X[2][8], int16_t* out, V k0, V k1, V k3, V k4) {
    V y0[8], y1[8];
    butterfly(X[0], y0, k0, k1, k3, k4);
    butterfly(X[1], y1, k0, k1, k3, k4);
    for (int m = 0; m < 8; ++m) vst1q_s16(out + 8 * m, vcombine_s16(to_s16x4(y0[m]), to_s16x4(y1[m])));
}
#endif

}  // namespace

extern "C" void ngb_mv_idct(const float* in, int16_t* out, float* tmp, const float* consts) {
    const V k0 = ld(consts), k1 = ld(consts + 4), k3 = ld(consts + 12), k4 = ld(consts + 16);
#if NGB_MV_NEON
    Block b;
    pass1(in, b, k0, k1, k3, k4);
    V X[2][8];
    middle(b, X);
    if (tmp) store_tmp(tmp, X);
    pass2(X, out, k0, k1, k3, k4);
#else
    float local[64];
    if (!tmp) tmp = local;
    V x[8], y[8];
    for (int i = 0; i < 2; ++i) {
        for (int k = 0; k < 8; ++k) x[k] = ld(in + 32 * i + 4 * k);
        butterfly(x, y, k0, k1, k3, k4);
        for (int m = 0; m < 8; ++m)
            for (int j = 0; j < 4; ++j) tmp[32 * i + 8 * j + m] = lane(y[m], j);  // transposed
    }
    for (int i = 0; i < 2; ++i) {
        for (int k = 0; k < 8; ++k) x[k] = ld(tmp + 4 * i + 8 * k);
        butterfly(x, y, k0, k1, k3, k4);
        for (int m = 0; m < 8; ++m)
            for (int j = 0; j < 4; ++j) out[8 * m + 4 * i + j] = to_s16(lane(y[m], j));
    }
#endif
}

#ifndef NGB_MV_KERNEL_ONLY  // unit tests (tests/recomp_rt/test_mv.cpp) build the stage alone
namespace {

using ngb::mv::Call;

int s_reentry = 0;

// NaN, infinities, or a size that could overflow in the butterfly: the lifted path handles those (x86 NaN rules).
bool finite_small(const float* p, unsigned n) {
#if NGB_MV_NEON
    uint32x4_t ok = vdupq_n_u32(~0u);
    const float32x4_t lim = vdupq_n_f32(1e30f);
    for (unsigned i = 0; i < n; i += 4) ok = vandq_u32(ok, vcaltq_f32(vld1q_f32(p + i), lim));
    return vminvq_u32(ok) != 0;
#else
    for (unsigned i = 0; i < n; ++i)
        if (!(std::fabs(p[i]) < 1e30f)) return false;
    return true;
#endif
}

bool idct_try(Call& c) {
    uint32_t a[3];
    for (unsigned i = 0; i < 3; ++i)
        if (!c.arg(i, a[i])) return c.no("args");
    uint32_t var, tab;
    if (!Call::data("mv_idct_consts_ptr", var) || !c.get32(var, tab) || !c.ptr(tab, 0x50)) return c.no("binding");
    if (!c.ptr(a[0], 256) || !c.ptr(a[1], 128) || !c.ptr(a[2], 256)) return c.no("range");
    // Outputs (a1, a2) against everything else; checked once per set of pointers (the player passes the same
    // few block buffers every macroblock).
    static uint32_t memo[8][5];
    uint32_t* m = memo[(a[0] >> 8) & 7u];
    if (!(m[0] == a[0] && m[1] == a[1] && m[2] == a[2] && m[3] == tab && m[4] == 1)) {
        uint32_t o[4];
        const uint32_t len[4] = {256, 128, 256, 0x50};
        const uint32_t va[4] = {a[0], a[1], a[2], tab};
        for (unsigned i = 0; i < 4; ++i) c.canon(va[i], len[i], o[i]);
        for (unsigned i = 1; i < 3; ++i)
            for (unsigned j = 0; j < 4; ++j)
                if (i != j && o[i] < o[j] + len[j] && o[j] < o[i] + len[i]) return c.no("overlap");
        m[0] = a[0], m[1] = a[1], m[2] = a[2], m[3] = tab, m[4] = 1;
    }
    // The buffers were checked not to overlap: the stage reads and writes guest memory in place.
    const float* in = reinterpret_cast<const float*>(c.ptr(a[0], 256));
    const float* consts = reinterpret_cast<const float*>(c.ptr(tab, 0x50));
    if (!finite_small(in, 64) || !finite_small(consts, 20)) return c.no("values");

    c.charge(1);
    c.will_write(a[2], 256);
    c.will_write(a[1], 128);
    ngb_mv_idct(in, reinterpret_cast<int16_t*>(c.ptr(a[1], 128)), reinterpret_cast<float*>(c.ptr(a[2], 256)), consts);
    c.gpr[Call::EAX] = tab;
    c.gpr[Call::ECX] = 0;
    c.gpr[Call::EBP] = c.gpr[Call::ESP] - 4;
    c.gpr[Call::ESP] += 4;
    return true;
}

}  // namespace

extern "C" int ngb_mv_idct_hook(void) {
    return ngb::mv::run<idct_try>(ngb::mv::kIdct, "MovieIdct", &s_reentry);
}
#endif
