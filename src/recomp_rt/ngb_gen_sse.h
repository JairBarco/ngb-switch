/* SPDX-License-Identifier: GPL-3.0-or-later
 * Packed SSE for lifted code on non-x86 hosts (ADR 0030 item 4, scope f.1). Included by ngb_gen_prelude.h after the
 * generated types header, which must already have defined RecompXmm and XBOX_PTR; the prelude renames the toolkit's
 * packed helpers out of the way first (they stay defined, unused), so nothing generated is edited (RECOMP-3).
 * Written from the instruction semantics in the Intel SDM (vol. 1 §4.8.3, §10.2.3, §11.5.2; vol. 2 ADDPS..XORPS);
 * no toolkit code is copied.
 *
 * Two interfaces over one implementation:
 *   XMM_ADD(a, b) ...   the generated code's names, RecompXmm in and out (the lifted register block's type);
 *                       defined only with NGB_SSE_DEFINE_XMM=1 (the prelude sets it on AArch64).
 *   NGB_V_ADD(a, b) ... the same operations on vector values (ngb_v4f), accepting a RecompXmm or an ngb_v4f per
 *                       argument. tools/ngbtool/regpromote.py rewrites promoted functions to these, so guest XMM
 *                       registers live in host vector registers (ADR 0030 item 5).
 *
 * Exactness (guest-visible results are bit-exact x86 SSE results, ADR 0030 rule 4, except RCPPS/RSQRTPS below):
 *   - + - * / and sqrt are IEEE 754 single precision, round to nearest even, with subnormals, on both ISAs when
 *     MXCSR is at its default (0x1F80) and the host runs with FPCR.FZ = 0 and FPCR.RMode = 0 (AArch64 reset value;
 *     checked by tests/recomp_rt/test_sse.c on the host, console unconfirmed). The NEON result is used as is unless a
 *     lane is NaN.
 *   - NaN results differ between the ISAs: x86 returns the first operand's NaN (quietened), else the second's, else
 *     the "real indefinite" 0xFFC00000; AArch64 prefers a signalling NaN in either operand and makes 0x7FC00000. Any
 *     NaN lane sends the whole operation to the per-lane reference (ngb_sse_lane), one compare and branch per op.
 *   - MINPS/MAXPS return the second operand unless the first is strictly less/greater (NaN, equal or ±0 included):
 *     a compare and a bit select, never FMIN/FMAX. Compares are the ordered/unordered predicates as encoded.
 *   - RCPPS/RSQRTPS are the one documented exception: NOT bit-exact. On x86 they are table-based estimates
 *     (relative error up to 1.5 * 2^-12, Intel SDM vol. 2 RCPPS/RSQRTPS; the table is model-specific and is not
 *     reproduced here), and RCPPS flushes tiny results to signed zero. These helpers keep the toolkit's answer on
 *     non-x86 hosts instead (correctly rounded 1/x and 1/sqrt(x) with subnormal inputs read as signed zero, the same
 *     answer as its scalar rcpss/rsqrtss, so packed and scalar agree), with the x86 NaN rule above. Divergences:
 *     the low mantissa bits of every finite non-zero result (Newton-refined code converges to within an ulp or two
 *     of the x86 value, unrefined code sees up to ~2^-12 relative difference), and RCPPS of |x| > 2^126, where x86
 *     returns signed zero and this returns a subnormal. Recorded under PERF-14 in docs/OPEN_QUESTIONS.md.
 *   - No fused multiply-add: every operation is one intrinsic, and the lifted C is compiled with -ffp-contract=off
 *     (ADR 0009 A3; the Switch Makefile and tools/host-boot pass it).
 *   - MXCSR: the lifts we have never write MXCSR (0 ldmxcsr/fxrstor sites; the pinned lifter emits those
 *     instructions as comments), so the default build assumes 0x1F80. NGB_SSE_MXCSR_DYNAMIC=1 reads the guest
 *     MXCSR from ngb_sse_mxcsr instead and emulates DAZ (bit 6: subnormal inputs read as signed zero) and FTZ (bit
 *     15: results tiny after rounding become signed zero) through the reference; the rounding-control bits must
 *     stay at round-to-nearest (other modes are not emulated, there is no instruction in the lift that sets them).
 *   - Guest memory: a 16-byte access below 0xFD000000 (guest RAM) is one host load or store; at or above it (device
 *     windows, ROM, the 4 GiB wrap) it is four 32-bit volatile accesses, exactly the toolkit's, so MMIO sees the
 *     same access sizes as before.
 *
 * Knobs: NGB_SSE_NEON=0 keeps the toolkit's helpers (the prelude reads it); NGB_SSE_MXCSR_DYNAMIC=1 as above;
 * NGB_SSE_MEM128=0 keeps every XMM memory access as four 32-bit accesses. */
#ifndef NGB_GEN_SSE_H
#define NGB_GEN_SSE_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if !defined(__GNUC__)
#error "ngb_gen_sse.h needs GCC or Clang vector extensions"
#endif

#ifndef NGB_SSE_MXCSR_DYNAMIC
#define NGB_SSE_MXCSR_DYNAMIC 0
#endif
#ifndef NGB_SSE_MEM128
#define NGB_SSE_MEM128 1
#endif

#define NGB_SSE_MXCSR_DEFAULT 0x1F80u
#define NGB_SSE_MXCSR_DAZ 0x0040u
#define NGB_SSE_MXCSR_FTZ 0x8000u
#define NGB_SSE_INDEFINITE 0xFFC00000u /* x86 "real indefinite": the default NaN */

#if NGB_SSE_MXCSR_DYNAMIC
/* The guest MXCSR. Weak so every lifted file can carry the definition; the runtime may define its own. */
__attribute__((weak)) uint32_t ngb_sse_mxcsr = NGB_SSE_MXCSR_DEFAULT;
#define NGB_SSE_CSR() (ngb_sse_mxcsr)
#define NGB_SSE_SPECIAL() __builtin_expect((ngb_sse_mxcsr & (NGB_SSE_MXCSR_DAZ | NGB_SSE_MXCSR_FTZ)) != 0, 0)
#else
#define NGB_SSE_CSR() (NGB_SSE_MXCSR_DEFAULT)
#define NGB_SSE_SPECIAL() 0
#endif

#define NGB_SSE_COLD __attribute__((noinline, cold))

/* ---- per-lane reference: the x86 result of one lane, from bits -------------------------------------------- */

enum { NGB_SSE_ADD, NGB_SSE_SUB, NGB_SSE_MUL, NGB_SSE_DIV, NGB_SSE_SQRT, NGB_SSE_RCP, NGB_SSE_RSQRT, NGB_SSE_MIN,
       NGB_SSE_MAX };

static inline uint32_t ngb_sse_f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float ngb_sse_u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline int ngb_sse_isnan(uint32_t u) { return (u & 0x7FFFFFFFu) > 0x7F800000u; }
static inline int ngb_sse_issub(uint32_t u) { return (u & 0x7F800000u) == 0 && (u & 0x007FFFFFu) != 0; }
static inline uint32_t ngb_sse_daz(uint32_t u) { return ngb_sse_issub(u) ? (u & 0x80000000u) : u; }

/* Tiny after rounding (x86 detects tininess after rounding): the exact result, rounded to 24 bits with an unbounded
 * exponent, is non-zero and below 2^-126 in magnitude. `exact` is the result in double: exact for + - *, correctly
 * rounded for / and sqrt, and double rounding through 53 bits to 24 is innocuous for those five operations. Scaling
 * by 2^100 is exact and moves the value into float's normal range, where the conversion rounds to 24 bits. */
static inline int ngb_sse_tiny(double exact)
{
    float s = (float)(exact * 0x1p100);
    return s != 0.0f && fabsf(s) < 0x1p-26f;
}

static uint32_t ngb_sse_lane(int op, uint32_t a, uint32_t b, uint32_t csr)
{
    float fa, fb, r;
    double exact = 0.0;
    uint32_t ru;
    if (csr & NGB_SSE_MXCSR_DAZ) { a = ngb_sse_daz(a); b = ngb_sse_daz(b); }
    fa = ngb_sse_u2f(a);
    fb = ngb_sse_u2f(b);
    switch (op) {
    case NGB_SSE_MIN: return fa < fb ? a : b;
    case NGB_SSE_MAX: return fa > fb ? a : b;
    case NGB_SSE_ADD: r = fa + fb; exact = (double)fa + (double)fb; break;
    case NGB_SSE_SUB: r = fa - fb; exact = (double)fa - (double)fb; break;
    case NGB_SSE_MUL: r = fa * fb; exact = (double)fa * (double)fb; break;
    case NGB_SSE_DIV: r = fa / fb; exact = (double)fa / (double)fb; break;
    case NGB_SSE_SQRT: r = sqrtf(fb); exact = sqrt((double)fb); break;
    case NGB_SSE_RCP: r = 1.0f / ngb_sse_u2f(ngb_sse_daz(b)); break;
    default: r = 1.0f / sqrtf(ngb_sse_u2f(ngb_sse_daz(b))); break; /* NGB_SSE_RSQRT */
    }
    ru = ngb_sse_f2u(r);
    if (ngb_sse_isnan(ru)) {
        if (op >= NGB_SSE_SQRT) return ngb_sse_isnan(b) ? (b | 0x00400000u) : NGB_SSE_INDEFINITE;
        if (ngb_sse_isnan(a)) return a | 0x00400000u;
        if (ngb_sse_isnan(b)) return b | 0x00400000u;
        return NGB_SSE_INDEFINITE;
    }
    if ((csr & NGB_SSE_MXCSR_FTZ) && op <= NGB_SSE_SQRT && ngb_sse_tiny(exact)) return ru & 0x80000000u;
    return ru;
}

/* Compare predicate by CMPPS immediate: 0 EQ, 1 LT, 2 LE, 3 UNORD, 4 NEQ, 5 NLT, 6 NLE, 7 ORD. */
static inline uint32_t ngb_sse_cmp_lane(uint32_t a, uint32_t b, int p, uint32_t csr)
{
    float fa, fb;
    int r;
    if (csr & NGB_SSE_MXCSR_DAZ) { a = ngb_sse_daz(a); b = ngb_sse_daz(b); }
    fa = ngb_sse_u2f(a);
    fb = ngb_sse_u2f(b);
    switch (p & 7) {
    case 0: r = fa == fb; break;
    case 1: r = fa < fb; break;
    case 2: r = fa <= fb; break;
    case 3: r = fa != fa || fb != fb; break;
    case 4: r = !(fa == fb); break;
    case 5: r = !(fa < fb); break;
    case 6: r = !(fa <= fb); break;
    default: r = !(fa != fa || fb != fb); break;
    }
    return r ? 0xFFFFFFFFu : 0u;
}

/* ---- vector type ------------------------------------------------------------------------------------------ */

#if defined(__aarch64__)
#include <arm_neon.h>
#define NGB_SSE_IMPL_NEON 1
typedef float32x4_t ngb_v4f;
typedef uint32x4_t ngb_v4u;
#define NGB_VU(v) vreinterpretq_u32_f32(v)
#define NGB_VF(u) vreinterpretq_f32_u32(u)
#else
#define NGB_SSE_IMPL_NEON 0
typedef float ngb_v4f __attribute__((vector_size(16)));
typedef uint32_t ngb_v4u __attribute__((vector_size(16)));
#define NGB_VU(v) ((ngb_v4u)(v))
#define NGB_VF(u) ((ngb_v4f)(u))
#endif

static inline ngb_v4f ngb_x2v(RecompXmm x) { ngb_v4f v; memcpy(&v, &x, 16); return v; }
static inline RecompXmm ngb_v2x(ngb_v4f v) { RecompXmm x; memcpy(&x, &v, 16); return x; }
static inline ngb_v4f ngb_vid(ngb_v4f v) { return v; }
/* Either representation in, a vector out. */
#define NGB_VA(x) _Generic((x), ngb_v4f: ngb_vid, default: ngb_x2v)(x)

static inline ngb_v4f ngb_v_from_u(uint32_t u0, uint32_t u1, uint32_t u2, uint32_t u3)
{
    ngb_v4u u = {u0, u1, u2, u3};
    return NGB_VF(u);
}
static inline uint32_t ngb_v_lane_u(ngb_v4f v, unsigned i) { return NGB_VU(v)[i & 3u]; }

/* Whole operation through the reference, lane by lane (cold: NaN lanes, DAZ/FTZ, non-NEON hosts). */
static NGB_SSE_COLD ngb_v4f ngb_sse_slow2(int op, ngb_v4f a, ngb_v4f b)
{
    uint32_t ua[4], ub[4], r[4];
    unsigned i;
    memcpy(ua, &a, 16);
    memcpy(ub, &b, 16);
    for (i = 0; i < 4; ++i) r[i] = ngb_sse_lane(op, ua[i], ub[i], NGB_SSE_CSR());
    return ngb_v_from_u(r[0], r[1], r[2], r[3]);
}
static NGB_SSE_COLD ngb_v4f ngb_sse_slow_cmp(ngb_v4f a, ngb_v4f b, int p)
{
    uint32_t ua[4], ub[4], r[4];
    unsigned i;
    memcpy(ua, &a, 16);
    memcpy(ub, &b, 16);
    for (i = 0; i < 4; ++i) r[i] = ngb_sse_cmp_lane(ua[i], ub[i], p, NGB_SSE_CSR());
    return ngb_v_from_u(r[0], r[1], r[2], r[3]);
}

#if NGB_SSE_IMPL_NEON
static inline int ngb_v_any_nan(ngb_v4f r) { return vminvq_u32(vceqq_f32(r, r)) == 0; }

#define NGB_SSE_ARITH(name, OP, neon)                                                                    \
    static inline ngb_v4f name(ngb_v4f a, ngb_v4f b)                                                   \
    {                                                                                                   \
        ngb_v4f r;                                                                                      \
        if (NGB_SSE_SPECIAL()) return ngb_sse_slow2(OP, a, b);                                          \
        r = neon(a, b);                                                                                 \
        if (__builtin_expect(ngb_v_any_nan(r), 0)) return ngb_sse_slow2(OP, a, b);                      \
        return r;                                                                                       \
    }
NGB_SSE_ARITH(ngb_v_add, NGB_SSE_ADD, vaddq_f32)
NGB_SSE_ARITH(ngb_v_sub, NGB_SSE_SUB, vsubq_f32)
NGB_SSE_ARITH(ngb_v_mul, NGB_SSE_MUL, vmulq_f32)
NGB_SSE_ARITH(ngb_v_div, NGB_SSE_DIV, vdivq_f32)
#undef NGB_SSE_ARITH

static inline ngb_v4f ngb_v_sqrt(ngb_v4f a, ngb_v4f b)
{
    ngb_v4f r;
    if (NGB_SSE_SPECIAL()) return ngb_sse_slow2(NGB_SSE_SQRT, a, b);
    r = vsqrtq_f32(b);
    if (__builtin_expect(ngb_v_any_nan(r), 0)) return ngb_sse_slow2(NGB_SSE_SQRT, a, b);
    return r;
}
/* Subnormal lanes read as signed zero (the estimate instructions' input rule, kept by the toolkit too). */
static inline ngb_v4f ngb_v_daz(ngb_v4f b)
{
    ngb_v4u u = NGB_VU(b);
    ngb_v4u sub = vceqq_u32(vandq_u32(u, vdupq_n_u32(0x7F800000u)), vdupq_n_u32(0));
    return NGB_VF(vbslq_u32(sub, vandq_u32(u, vdupq_n_u32(0x80000000u)), u));
}
static inline ngb_v4f ngb_v_rcp(ngb_v4f a, ngb_v4f b)
{
    ngb_v4f r = vdivq_f32(vdupq_n_f32(1.0f), ngb_v_daz(b));
    if (__builtin_expect(ngb_v_any_nan(r), 0)) return ngb_sse_slow2(NGB_SSE_RCP, a, b);
    return r;
}
static inline ngb_v4f ngb_v_rsqrt(ngb_v4f a, ngb_v4f b)
{
    ngb_v4f r = vdivq_f32(vdupq_n_f32(1.0f), vsqrtq_f32(ngb_v_daz(b)));
    if (__builtin_expect(ngb_v_any_nan(r), 0)) return ngb_sse_slow2(NGB_SSE_RSQRT, a, b);
    return r;
}
static inline ngb_v4f ngb_v_min(ngb_v4f a, ngb_v4f b)
{
    if (NGB_SSE_SPECIAL()) return ngb_sse_slow2(NGB_SSE_MIN, a, b);
    return vbslq_f32(vcltq_f32(a, b), a, b);
}
static inline ngb_v4f ngb_v_max(ngb_v4f a, ngb_v4f b)
{
    if (NGB_SSE_SPECIAL()) return ngb_sse_slow2(NGB_SSE_MAX, a, b);
    return vbslq_f32(vcgtq_f32(a, b), a, b);
}
static inline ngb_v4f ngb_v_cmp(ngb_v4f a, ngb_v4f b, int p)
{
    ngb_v4u m;
    if (NGB_SSE_SPECIAL()) return ngb_sse_slow_cmp(a, b, p);
    switch (p & 7) {
    case 0: m = vceqq_f32(a, b); break;
    case 1: m = vcltq_f32(a, b); break;
    case 2: m = vcleq_f32(a, b); break;
    case 3: m = vmvnq_u32(vandq_u32(vceqq_f32(a, a), vceqq_f32(b, b))); break;
    case 4: m = vmvnq_u32(vceqq_f32(a, b)); break;
    case 5: m = vmvnq_u32(vcltq_f32(a, b)); break;
    case 6: m = vmvnq_u32(vcleq_f32(a, b)); break;
    default: m = vandq_u32(vceqq_f32(a, a), vceqq_f32(b, b)); break;
    }
    return NGB_VF(m);
}
static inline ngb_v4f ngb_v_and(ngb_v4f a, ngb_v4f b) { return NGB_VF(vandq_u32(NGB_VU(a), NGB_VU(b))); }
static inline ngb_v4f ngb_v_or(ngb_v4f a, ngb_v4f b) { return NGB_VF(vorrq_u32(NGB_VU(a), NGB_VU(b))); }
static inline ngb_v4f ngb_v_xor(ngb_v4f a, ngb_v4f b) { return NGB_VF(veorq_u32(NGB_VU(a), NGB_VU(b))); }
/* ANDNPS is ~first & second. */
static inline ngb_v4f ngb_v_andn(ngb_v4f a, ngb_v4f b) { return NGB_VF(vbicq_u32(NGB_VU(b), NGB_VU(a))); }
static inline uint32_t ngb_v_movemask(ngb_v4f a)
{
    static const int32_t sh[4] = {0, 1, 2, 3};
    return vaddvq_u32(vshlq_u32(vshrq_n_u32(NGB_VU(a), 31), vld1q_s32(sh)));
}
static inline ngb_v4f ngb_v_unpack_low(ngb_v4f a, ngb_v4f b) { return vzip1q_f32(a, b); }
static inline ngb_v4f ngb_v_unpack_high(ngb_v4f a, ngb_v4f b) { return vzip2q_f32(a, b); }
static inline ngb_v4f ngb_v_zero(void) { return vdupq_n_f32(0.0f); }
static inline ngb_v4f ngb_v_move_low_to_high(ngb_v4f a, ngb_v4f b) { return vcombine_f32(vget_low_f32(a), vget_low_f32(b)); }
static inline ngb_v4f ngb_v_move_high_to_low(ngb_v4f a, ngb_v4f b) { return vcombine_f32(vget_high_f32(b), vget_high_f32(a)); }

#else /* portable vector-extension forms: every lane through the reference */

static inline ngb_v4f ngb_v_add(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_ADD, a, b); }
static inline ngb_v4f ngb_v_sub(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_SUB, a, b); }
static inline ngb_v4f ngb_v_mul(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_MUL, a, b); }
static inline ngb_v4f ngb_v_div(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_DIV, a, b); }
static inline ngb_v4f ngb_v_sqrt(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_SQRT, a, b); }
static inline ngb_v4f ngb_v_rcp(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_RCP, a, b); }
static inline ngb_v4f ngb_v_rsqrt(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_RSQRT, a, b); }
static inline ngb_v4f ngb_v_min(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_MIN, a, b); }
static inline ngb_v4f ngb_v_max(ngb_v4f a, ngb_v4f b) { return ngb_sse_slow2(NGB_SSE_MAX, a, b); }
static inline ngb_v4f ngb_v_cmp(ngb_v4f a, ngb_v4f b, int p) { return ngb_sse_slow_cmp(a, b, p); }
static inline ngb_v4f ngb_v_and(ngb_v4f a, ngb_v4f b) { return NGB_VF(NGB_VU(a) & NGB_VU(b)); }
static inline ngb_v4f ngb_v_or(ngb_v4f a, ngb_v4f b) { return NGB_VF(NGB_VU(a) | NGB_VU(b)); }
static inline ngb_v4f ngb_v_xor(ngb_v4f a, ngb_v4f b) { return NGB_VF(NGB_VU(a) ^ NGB_VU(b)); }
static inline ngb_v4f ngb_v_andn(ngb_v4f a, ngb_v4f b) { return NGB_VF(~NGB_VU(a) & NGB_VU(b)); }
static inline uint32_t ngb_v_movemask(ngb_v4f a)
{
    ngb_v4u u = NGB_VU(a);
    return (u[0] >> 31) | ((u[1] >> 31) << 1) | ((u[2] >> 31) << 2) | ((u[3] >> 31) << 3);
}
static inline ngb_v4f ngb_v_unpack_low(ngb_v4f a, ngb_v4f b)
{
    ngb_v4u x = NGB_VU(a), y = NGB_VU(b);
    return ngb_v_from_u(x[0], y[0], x[1], y[1]);
}
static inline ngb_v4f ngb_v_unpack_high(ngb_v4f a, ngb_v4f b)
{
    ngb_v4u x = NGB_VU(a), y = NGB_VU(b);
    return ngb_v_from_u(x[2], y[2], x[3], y[3]);
}
static inline ngb_v4f ngb_v_zero(void) { return ngb_v_from_u(0, 0, 0, 0); }
static inline ngb_v4f ngb_v_move_low_to_high(ngb_v4f a, ngb_v4f b)
{
    ngb_v4u x = NGB_VU(a), y = NGB_VU(b);
    return ngb_v_from_u(x[0], x[1], y[0], y[1]);
}
static inline ngb_v4f ngb_v_move_high_to_low(ngb_v4f a, ngb_v4f b)
{
    ngb_v4u x = NGB_VU(a), y = NGB_VU(b);
    return ngb_v_from_u(y[2], y[3], x[2], x[3]);
}
#endif

/* SHUFPS: lanes 0-1 from a, 2-3 from b. The immediate is a literal at every call site, so the selects fold. */
static inline ngb_v4f ngb_v_shuffle(ngb_v4f a, ngb_v4f b, uint32_t imm)
{
    ngb_v4u x = NGB_VU(a), y = NGB_VU(b);
    return ngb_v_from_u(x[imm & 3u], x[(imm >> 2) & 3u], y[(imm >> 4) & 3u], y[(imm >> 6) & 3u]);
}
/* movss/movd from memory or a GPR: lane 0 set, the others zero. */
static inline ngb_v4f ngb_v_scalar(float f) { return ngb_v_from_u(ngb_sse_f2u(f), 0, 0, 0); }
static inline ngb_v4f ngb_v_scalar_bits(uint32_t u) { return ngb_v_from_u(u, 0, 0, 0); }

/* ---- guest memory ----------------------------------------------------------------------------------------- */
/* The base comes from the caller (the prelude's NGB_MB, ADR 0041 R1): each helper takes it as `mb` and points its
 * own ngb_mbp at it, so XBOX_PTR and the window path below read the caller's copy. Without the prelude NGB_MB is the
 * global. */
#ifndef NGB_MB
#define NGB_MB g_xbox_mem_offset
#endif
#define NGB_SSE_BASE(mb) const ptrdiff_t *const ngb_mbp = &(mb); (void)ngb_mbp; (void)(mb)
#define NGB_SSE_LD32(a) (*(volatile uint32_t *)XBOX_PTR(a))
/* Console memory layout (ngb_gen_prelude.h, ADR 0036): a 16-byte access wholly inside kshim's window is one compare
 * and one host access at base + va; XBOX_PTR's own window test would follow the RAM test below, so without this every
 * packed load or store paid two compares. Anything else (the alias, devices, the window's last 15 bytes) takes the
 * path below unchanged. */
#if defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM && defined(NGB_CONSOLE_WINDOW)
#define NGB_SSE_IN_WINDOW(a, n) __builtin_expect((uint32_t)(a) <= NGB_CONSOLE_WINDOW - (n), 1)
#define NGB_SSE_WINDOW_PTR(a) ((uintptr_t)(uint32_t)(a) + NGB_MB)
#else
#define NGB_SSE_IN_WINDOW(a, n) 0
#define NGB_SSE_WINDOW_PTR(a) XBOX_PTR(a)
#endif
static inline ngb_v4f ngb_v_mem_b(ptrdiff_t mb, uint32_t addr)
{
    NGB_SSE_BASE(mb);
#if NGB_SSE_MEM128
    if (NGB_SSE_IN_WINDOW(addr, 16u)) {
        ngb_v4f v;
        memcpy(&v, (const void *)NGB_SSE_WINDOW_PTR(addr), 16);
        return v;
    }
    if (__builtin_expect(addr < 0xFD000000u, 1)) {
        ngb_v4f v;
        memcpy(&v, (const void *)XBOX_PTR(addr), 16);
        return v;
    }
#endif
    {
        uint32_t u0 = NGB_SSE_LD32(addr), u1 = NGB_SSE_LD32(addr + 4), u2 = NGB_SSE_LD32(addr + 8);
        return ngb_v_from_u(u0, u1, u2, NGB_SSE_LD32(addr + 12));
    }
}
static inline void ngb_v_store_b(ptrdiff_t mb, uint32_t addr, ngb_v4f v)
{
    NGB_SSE_BASE(mb);
#if NGB_SSE_MEM128
    if (NGB_SSE_IN_WINDOW(addr, 16u)) {
        memcpy((void *)NGB_SSE_WINDOW_PTR(addr), &v, 16);
        return;
    }
    if (__builtin_expect(addr < 0xFD000000u, 1)) {
        memcpy((void *)XBOX_PTR(addr), &v, 16);
        return;
    }
#endif
    {
        ngb_v4u u = NGB_VU(v);
        NGB_SSE_LD32(addr) = u[0];
        NGB_SSE_LD32(addr + 4) = u[1];
        NGB_SSE_LD32(addr + 8) = u[2];
        NGB_SSE_LD32(addr + 12) = u[3];
    }
}
/* movlps/movhps: 8 bytes into or out of one half, the other half kept. */
static inline ngb_v4f ngb_v_load_half_b(ptrdiff_t mb, ngb_v4f dst, uint32_t addr, int high)
{
    NGB_SSE_BASE(mb);
    ngb_v4u u = NGB_VU(dst);
    uint32_t lo = NGB_SSE_LD32(addr), hi = NGB_SSE_LD32(addr + 4);
    return high ? ngb_v_from_u(u[0], u[1], lo, hi) : ngb_v_from_u(lo, hi, u[2], u[3]);
}
static inline void ngb_v_store_half_b(ptrdiff_t mb, uint32_t addr, ngb_v4f src, int high)
{
    NGB_SSE_BASE(mb);
    ngb_v4u u = NGB_VU(src);
    NGB_SSE_LD32(addr) = high ? u[2] : u[0];
    NGB_SSE_LD32(addr + 4) = high ? u[3] : u[1];
}

#define ngb_v_mem(addr) ngb_v_mem_b(NGB_MB, (uint32_t)(addr))
#define ngb_v_store(addr, v) ngb_v_store_b(NGB_MB, (uint32_t)(addr), (v))
#define ngb_v_load_half(dst, addr, high) ngb_v_load_half_b(NGB_MB, (dst), (uint32_t)(addr), (high))
#define ngb_v_store_half(addr, src, high) ngb_v_store_half_b(NGB_MB, (uint32_t)(addr), (src), (high))

/* ---- vector interface (promoted functions, ADR 0030 item 5) ----------------------------------------------- */
#define NGB_V_ADD(a, b) ngb_v_add(NGB_VA(a), NGB_VA(b))
#define NGB_V_SUB(a, b) ngb_v_sub(NGB_VA(a), NGB_VA(b))
#define NGB_V_MUL(a, b) ngb_v_mul(NGB_VA(a), NGB_VA(b))
#define NGB_V_DIV(a, b) ngb_v_div(NGB_VA(a), NGB_VA(b))
#define NGB_V_MIN(a, b) ngb_v_min(NGB_VA(a), NGB_VA(b))
#define NGB_V_MAX(a, b) ngb_v_max(NGB_VA(a), NGB_VA(b))
#define NGB_V_SQRT(a, b) ngb_v_sqrt(NGB_VA(a), NGB_VA(b))
#define NGB_V_RCP(a, b) ngb_v_rcp(NGB_VA(a), NGB_VA(b))
#define NGB_V_RSQRT(a, b) ngb_v_rsqrt(NGB_VA(a), NGB_VA(b))
#define NGB_V_AND(a, b) ngb_v_and(NGB_VA(a), NGB_VA(b))
#define NGB_V_OR(a, b) ngb_v_or(NGB_VA(a), NGB_VA(b))
#define NGB_V_XOR(a, b) ngb_v_xor(NGB_VA(a), NGB_VA(b))
#define NGB_V_ANDN(a, b) ngb_v_andn(NGB_VA(a), NGB_VA(b))
#define NGB_V_CMP_EQ(a, b) ngb_v_cmp(NGB_VA(a), NGB_VA(b), 0)
#define NGB_V_CMP_LT(a, b) ngb_v_cmp(NGB_VA(a), NGB_VA(b), 1)
#define NGB_V_CMP_LE(a, b) ngb_v_cmp(NGB_VA(a), NGB_VA(b), 2)
#define NGB_V_CMP_NEQ(a, b) ngb_v_cmp(NGB_VA(a), NGB_VA(b), 4)
#define NGB_V_CMP_PRED(a, b, p) ngb_v_cmp(NGB_VA(a), NGB_VA(b), (int)(p))
#define NGB_V_MOVEMASK(a) ngb_v_movemask(NGB_VA(a))
#define NGB_V_UNPACK_LOW(a, b) ngb_v_unpack_low(NGB_VA(a), NGB_VA(b))
#define NGB_V_UNPACK_HIGH(a, b) ngb_v_unpack_high(NGB_VA(a), NGB_VA(b))
#define NGB_V_SHUFFLE(a, b, imm) ngb_v_shuffle(NGB_VA(a), NGB_VA(b), (uint32_t)(imm))
#define NGB_V_MOVE_LOW_TO_HIGH(a, b) ngb_v_move_low_to_high(NGB_VA(a), NGB_VA(b))
#define NGB_V_MOVE_HIGH_TO_LOW(a, b) ngb_v_move_high_to_low(NGB_VA(a), NGB_VA(b))
#define NGB_V_ZERO() ngb_v_zero()
#define NGB_V_SCALAR(f) ngb_v_scalar((float)(f))
#define NGB_V_SCALAR_BITS(u) ngb_v_scalar_bits((uint32_t)(u))
#define NGB_V_MEM(addr) ngb_v_mem((uint32_t)(addr))
#define NGB_V_STORE(addr, v) ngb_v_store((uint32_t)(addr), NGB_VA(v))
#define NGB_V_LOAD_LOW(dst, addr) ((dst) = ngb_v_load_half(NGB_VA(dst), (uint32_t)(addr), 0))
#define NGB_V_LOAD_HIGH(dst, addr) ((dst) = ngb_v_load_half(NGB_VA(dst), (uint32_t)(addr), 1))
#define NGB_V_STORE_LOW(addr, src) ngb_v_store_half((uint32_t)(addr), NGB_VA(src), 0)
#define NGB_V_STORE_HIGH(addr, src) ngb_v_store_half((uint32_t)(addr), NGB_VA(src), 1)
/* A register-block slot to and from a vector local (publish and reload in promoted functions). */
#define NGB_V_FROM_REG(x) ngb_x2v(x)
#define NGB_V_TO_REG(v) ngb_v2x(v)

#endif /* NGB_GEN_SSE_H */

/* ---- the generated code's names (item 4), RecompXmm in and out ---------------------------------------------- */
/* Defined when the includer asks (the prelude does on AArch64, after renaming the generated header's own); outside
 * the include guard, so a generated header that included this file first still gets them from the prelude. */
#if defined(NGB_SSE_DEFINE_XMM) && NGB_SSE_DEFINE_XMM && !defined(NGB_GEN_SSE_XMM_DONE)
#define NGB_GEN_SSE_XMM_DONE 1
#define NGB_SSE_X(e) ngb_v2x(e)
#define XMM_ADD(a, b) NGB_SSE_X(NGB_V_ADD(a, b))
#define XMM_SUB(a, b) NGB_SSE_X(NGB_V_SUB(a, b))
#define XMM_MUL(a, b) NGB_SSE_X(NGB_V_MUL(a, b))
#define XMM_DIV(a, b) NGB_SSE_X(NGB_V_DIV(a, b))
#define XMM_MIN(a, b) NGB_SSE_X(NGB_V_MIN(a, b))
#define XMM_MAX(a, b) NGB_SSE_X(NGB_V_MAX(a, b))
#define XMM_SQRT(a, b) NGB_SSE_X(NGB_V_SQRT(a, b))
#define XMM_RCP(a, b) NGB_SSE_X(NGB_V_RCP(a, b))
#define XMM_RSQRT(a, b) NGB_SSE_X(NGB_V_RSQRT(a, b))
#define XMM_AND(a, b) NGB_SSE_X(NGB_V_AND(a, b))
#define XMM_OR(a, b) NGB_SSE_X(NGB_V_OR(a, b))
#define XMM_XOR(a, b) NGB_SSE_X(NGB_V_XOR(a, b))
#define XMM_ANDN(a, b) NGB_SSE_X(NGB_V_ANDN(a, b))
#define XMM_CMP_EQ(a, b) NGB_SSE_X(NGB_V_CMP_EQ(a, b))
#define XMM_CMP_LT(a, b) NGB_SSE_X(NGB_V_CMP_LT(a, b))
#define XMM_CMP_LE(a, b) NGB_SSE_X(NGB_V_CMP_LE(a, b))
#define XMM_CMP_NEQ(a, b) NGB_SSE_X(NGB_V_CMP_NEQ(a, b))
#define XMM_CMP_PRED(a, b, p) NGB_SSE_X(NGB_V_CMP_PRED(a, b, p))
#define XMM_MOVEMASK(a) NGB_V_MOVEMASK(a)
#define XMM_UNPACK_LOW(a, b) NGB_SSE_X(NGB_V_UNPACK_LOW(a, b))
#define XMM_UNPACK_HIGH(a, b) NGB_SSE_X(NGB_V_UNPACK_HIGH(a, b))
#define XMM_SHUFFLE(a, b, imm) NGB_SSE_X(NGB_V_SHUFFLE(a, b, imm))
#define XMM_MOVE_LOW_TO_HIGH(a, b) NGB_SSE_X(NGB_V_MOVE_LOW_TO_HIGH(a, b))
#define XMM_MOVE_HIGH_TO_LOW(a, b) NGB_SSE_X(NGB_V_MOVE_HIGH_TO_LOW(a, b))
#define XMM_MEM(addr) NGB_SSE_X(NGB_V_MEM(addr))
#define XMM_STORE(addr, v) NGB_V_STORE(addr, v)
#endif
