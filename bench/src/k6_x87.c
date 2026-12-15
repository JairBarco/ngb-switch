/* K6: x87-style floating point (PERFORMANCE.md lever 9) and SSE1 packed ops.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Xbox D3D code runs the x87 unit with precision control set to 24 bits (single), so an exact
 * emulation rounds every arithmetic result to float. The lifted sequence, per element:
 *   fld [esi] ; fld [esi+4] ; fld st1 ; fmul st0,st0 ; fld st1 ; fmul st0,st0 ; faddp ; fsqrt
 *   fstp [edi] ; fld [esi+8] ; fsin|fcos ; fmul st0,st1 ; fstp [edi+4] ; fld [esi+8] ; fmul st2
 *   fistp [edi+8] ; fstp st0 ; fstp st0
 * Variants:
 *   memstack_pc   x87 stack as double st[8] + TOP in the CPU context, runtime precision check
 *   ssa_pc        stack slots renamed to locals (TOP known statically), same rounding: exact
 *   ssa_float     locals in float: one IEEE op in double then rounded to float equals the op in
 *                 float for + - * / sqrt, so this is still bit-exact
 *   ssa_float_fasttrig  as ssa_float but fsin/fcos via a short float polynomial: NOT exact
 */
#include <math.h>

#include "bench.h"

#define GMEM_STRATEGY 6
#include "gmem_select.inc"

typedef struct X87 { double st[8]; uint32_t top; uint32_t pc; } X87;
static X87 g_x87 = {{0}, 0, 0}; /* pc 0 = 24-bit (single) */

/* fsin/fcos with a 3-part Cody-Waite reduction by pi/2 (stand-in for xboxrecomp's 66-bit pi
 * reduction that matches the Pentium III). */
static const double PIO2_1 = 1.57079632673412561417e+00;
static const double PIO2_2 = 6.07710050650619224932e-11;
static const double PIO2_3 = 2.02226624871116645580e-21;
static NOINLINE double x87_fsin(double x) {
  double k = rint(x * 0.63661977236758134308);
  double r = ((x - k * PIO2_1) - k * PIO2_2) - k * PIO2_3;
  switch ((int64_t)k & 3) {
    case 0: return sin(r);
    case 1: return cos(r);
    case 2: return -sin(r);
    default: return -cos(r);
  }
}
static NOINLINE double x87_fcos(double x) {
  double k = rint(x * 0.63661977236758134308);
  double r = ((x - k * PIO2_1) - k * PIO2_2) - k * PIO2_3;
  switch ((int64_t)k & 3) {
    case 0: return cos(r);
    case 1: return -sin(r);
    case 2: return -cos(r);
    default: return sin(r);
  }
}
/* fast: float polynomial after a single-step reduction (|error| ~1e-6, not P3-exact). */
static ALWAYS_INLINE float fast_sinf(float x) {
  float k = rintf(x * 0.636619772f);
  float r = x - k * 1.57079637f;
  float r2 = r * r;
  float s = r * (1.f + r2 * (-0.166666567f + r2 * (0.00833220803f + r2 * -0.000195169621f)));
  float c = 1.f + r2 * (-0.5f + r2 * (0.0416664183f + r2 * -0.00138536352f));
  switch ((int32_t)k & 3) {
    case 0: return s;
    case 1: return c;
    case 2: return -s;
    default: return -c;
  }
}
static ALWAYS_INLINE float fast_cosf(float x) { return fast_sinf(x + 1.57079637f); }

#define RND(v) (g_x87.pc == 0 ? (double)(float)(v) : (v))
#define ST(i) g_x87.st[(g_x87.top + (i)) & 7u]
#define FPUSH(v) do { double v_ = (v); g_x87.top = (g_x87.top - 1u) & 7u; g_x87.st[g_x87.top] = v_; } while (0)
#define FPOP() (g_x87.top = (g_x87.top + 1u) & 7u)

#define K6_LOOP_HEAD                                                     \
  uint32_t acc = seed;                                                   \
  for (uint32_t it = 0; it < iters; ++it) {                              \
    uint32_t esi = GA_FIN + ((it * 192u) & 0xFFFFFu) % (0x100000u - 192u); \
    uint32_t edi = GA_FOUT + ((it * 192u) & 0xFFFFFu) % (0x100000u - 192u); \
    for (int e = 0; e < 16; ++e, esi += 12u, edi += 12u) {               \
      int trig_cos = (e & 3) == 0;

#define K6_LOOP_TAIL } }  return acc;

static NOINLINE uint64_t k6_memstack_body(uint32_t iters, uint32_t seed, int ctl) {
  GMEM_PROLOGUE
  if (ctl) CTL_TAG();
  K6_LOOP_HEAD
    FPUSH(LDF(esi));                      /* fld [esi]       */
    FPUSH(LDF(esi + 4));                  /* fld [esi+4]     */
    FPUSH(ST(1));                         /* fld st1         */
    ST(0) = RND(ST(0) * ST(0));           /* fmul st0,st0    */
    FPUSH(ST(1));                         /* fld st1         */
    ST(0) = RND(ST(0) * ST(0));           /* fmul st0,st0    */
    ST(1) = RND(ST(1) + ST(0)); FPOP();   /* faddp           */
    ST(0) = RND(sqrt(ST(0)));             /* fsqrt           */
    STF(edi, (float)ST(0)); FPOP();       /* fstp [edi]      */
    FPUSH(LDF(esi + 8));                  /* fld [esi+8]     */
    ST(0) = RND(trig_cos ? x87_fcos(ST(0)) : x87_fsin(ST(0))); /* fcos / fsin */
    ST(0) = RND(ST(0) * ST(1));           /* fmul st0,st1    */
    STF(edi + 4, (float)ST(0)); FPOP();   /* fstp [edi+4]    */
    FPUSH(LDF(esi + 8));                  /* fld [esi+8]     */
    ST(0) = RND(ST(0) * ST(2));           /* fmul st0,st2    */
    ST32(edi + 8, (uint32_t)(int32_t)rint(ST(0))); FPOP(); /* fistp [edi+8] */
    acc += LD32(edi + 8);
    FPOP(); FPOP();                       /* fstp st0 x2     */
  K6_LOOP_TAIL
}
NOINLINE uint64_t k6_memstack_pc(uint32_t iters, uint32_t seed) { return k6_memstack_body(iters, seed, 0); }
NOINLINE uint64_t k6_memstack_pc_ctl(uint32_t iters, uint32_t seed) { return k6_memstack_body(iters, seed, 1); }

NOINLINE uint64_t k6_ssa_pc(uint32_t iters, uint32_t seed) {
  GMEM_PROLOGUE
  const uint32_t pc = g_x87.pc;
#define RNDL(v) (pc == 0 ? (double)(float)(v) : (v))
  K6_LOOP_HEAD
    double x = LDF(esi), y = LDF(esi + 4);
    double xx = RNDL(x * x), yy = RNDL(y * y);
    double len = RNDL(sqrt(RNDL(xx + yy)));
    STF(edi, (float)len);
    double a = LDF(esi + 8);
    double t = RNDL(trig_cos ? x87_fcos(a) : x87_fsin(a));
    STF(edi + 4, (float)RNDL(t * y));
    ST32(edi + 8, (uint32_t)(int32_t)rint(RNDL(a * x)));
    acc += LD32(edi + 8);
  K6_LOOP_TAIL
#undef RNDL
}

#define K6_FLOAT_BODY(SINF, COSF)                                        \
  GMEM_PROLOGUE                                                          \
  K6_LOOP_HEAD                                                           \
    float x = LDF(esi), y = LDF(esi + 4);                                \
    float len = sqrtf(x * x + y * y);                                    \
    STF(edi, len);                                                       \
    float a = LDF(esi + 8);                                              \
    float t = trig_cos ? COSF(a) : SINF(a);                              \
    STF(edi + 4, t * y);                                                 \
    ST32(edi + 8, (uint32_t)(int32_t)rintf(a * x));                      \
    acc += LD32(edi + 8);                                                \
  K6_LOOP_TAIL

#define EXACT_SINF(a) ((float)x87_fsin((double)(a)))
#define EXACT_COSF(a) ((float)x87_fcos((double)(a)))
NOINLINE uint64_t k6_ssa_float(uint32_t iters, uint32_t seed) { K6_FLOAT_BODY(EXACT_SINF, EXACT_COSF) }
NOINLINE uint64_t k6_ssa_float_fasttrig(uint32_t iters, uint32_t seed) { K6_FLOAT_BODY(fast_sinf, fast_cosf) }

#define K6_GI (16u * 18u)
#define K6V(name, fn, base, ctl, exact) \
  { "K6", name, ctl ? "control" : "9", fn, 30000, GA_FOUT, 0x100000u, K6_GI, base, ctl, exact, 0 }
static const Variant k6_v[] = {
    K6V("memstack_pc", k6_memstack_pc, 1, 0, 1),
    K6V("memstack_pc_ctl", k6_memstack_pc_ctl, 0, 1, 1),
    K6V("ssa_pc", k6_ssa_pc, 0, 0, 1),
    K6V("ssa_float", k6_ssa_float, 0, 0, 1),
    K6V("ssa_float_fasttrig", k6_ssa_float_fasttrig, 0, 0, 0),
};
const KernelDesc k6_desc = {"K6", "x87 stack code (PC=24-bit): memory stack vs SSA locals vs float; exact vs fast trig",
                            k6_v, (int)(sizeof k6_v / sizeof k6_v[0])};

/* ---------------- SSE1 packed (movaps / mulps / addps / maxps / movaps) ---------------- */
typedef union RecompXmm { float f[4]; uint32_t u[4]; } RecompXmm;
static RecompXmm g_xmm[8];

static NOINLINE uint64_t k6s_lanes_body(uint32_t iters, uint32_t seed, int ctl) {
  GMEM_PROLOGUE
  if (ctl) CTL_TAG();
  uint32_t acc = seed;
  for (int l = 0; l < 4; l++) { g_xmm[1].f[l] = 0.5f + 0.25f * (float)l; g_xmm[2].f[l] = 1.f; g_xmm[3].f[l] = 0.f; }
  for (uint32_t it = 0; it < iters; ++it) {
    uint32_t esi = GA_FIN + ((it * 256u) & 0xFFF00u);
    uint32_t edi = GA_FOUT + 0x80000u + ((it * 256u) & 0x7FF00u);
    for (int e = 0; e < 16; ++e, esi += 16u, edi += 16u) {
      for (int l = 0; l < 4; l++) g_xmm[0].u[l] = LD32(esi + 4u * (uint32_t)l);              /* movaps */
      for (int l = 0; l < 4; l++) g_xmm[0].f[l] = g_xmm[0].f[l] * g_xmm[1].f[l];            /* mulps  */
      for (int l = 0; l < 4; l++) g_xmm[0].f[l] = g_xmm[0].f[l] + g_xmm[2].f[l];            /* addps  */
      for (int l = 0; l < 4; l++)                                                           /* maxps  */
        g_xmm[0].f[l] = g_xmm[0].f[l] > g_xmm[3].f[l] ? g_xmm[0].f[l] : g_xmm[3].f[l];
      for (int l = 0; l < 4; l++) ST32(edi + 4u * (uint32_t)l, g_xmm[0].u[l]);              /* movaps */
    }
    acc += LD32(edi - 16u);
  }
  return acc;
}
NOINLINE uint64_t k6s_lanes(uint32_t iters, uint32_t seed) { return k6s_lanes_body(iters, seed, 0); }
NOINLINE uint64_t k6s_lanes_ctl(uint32_t iters, uint32_t seed) { return k6s_lanes_body(iters, seed, 1); }

typedef float v4f __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));
NOINLINE uint64_t k6s_vector(uint32_t iters, uint32_t seed) {
  GMEM_PROLOGUE
  uint32_t acc = seed;
  const v4f m = {0.5f, 0.75f, 1.0f, 1.25f}, add = {1.f, 1.f, 1.f, 1.f}, zero = {0.f, 0.f, 0.f, 0.f};
  for (uint32_t it = 0; it < iters; ++it) {
    uint32_t esi = GA_FIN + ((it * 256u) & 0xFFF00u);
    uint32_t edi = GA_FOUT + 0x80000u + ((it * 256u) & 0x7FF00u);
    for (int e = 0; e < 16; ++e, esi += 16u, edi += 16u) {
      v4f x;
      memcpy(&x, gm_base + esi, 16);
      x = x * m;
      x = x + add;
      v4i gt = x > zero;
      x = (v4f)(((v4i)x & gt) | ((v4i)zero & ~gt));
      memcpy(gm_base + edi, &x, 16);
    }
    acc += LD32(edi - 16u);
  }
  return acc;
}

#define K6SV(name, fn, base, ctl) \
  { "K6S", name, ctl ? "control" : "9", fn, 500000, GA_FOUT + 0x80000u, 0x80000u, 16u * 5u, base, ctl, 1, 0 }
static const Variant k6s_v[] = {
    K6SV("lanes_ctx", k6s_lanes, 1, 0),
    K6SV("lanes_ctx_ctl", k6s_lanes_ctl, 0, 1),
    K6SV("vector_ext", k6s_vector, 0, 0),
};
const KernelDesc k6s_desc = {"K6S", "SSE1 packed ops: per-lane context struct vs NEON-able vector extension",
                             k6s_v, (int)(sizeof k6s_v / sizeof k6s_v[0])};
