/* K5: x86 flag computation strategies (PERFORMANCE.md lever 8).
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "bench.h"

#define GMEM_STRATEGY 6
#include "gmem_select.inc"

/* Published flag state (a recompiler keeps this in the guest CPU context). */
typedef struct EagerFlags { uint8_t cf, pf, af, zf, sf, of; } EagerFlags;
static EagerFlags g_fl;
static uint32_t g_eflags;

static ALWAYS_INLINE uint32_t parity8(uint32_t r) { return !__builtin_parity(r & 0xFFu); }

/* ================= eager: every producer writes all six flags to the context ================= */
#define EAGER(res, c, o, aux) \
  (g_fl.cf = (uint8_t)(c), g_fl.zf = (uint8_t)((res) == 0), g_fl.sf = (uint8_t)((res) >> 31), \
   g_fl.of = (uint8_t)(o), g_fl.pf = (uint8_t)parity8(res), g_fl.af = (uint8_t)(aux))
#define ADD_OF(r, a, b) ((((a) ^ (r)) & ((b) ^ (r))) >> 31)
#define SUB_OF(r, a, b) ((((a) ^ (b)) & ((a) ^ (r))) >> 31)
#define P_ADD(r, a, b) do { uint32_t a_ = (a), b_ = (b), r_ = a_ + b_; EAGER(r_, r_ < a_, ADD_OF(r_, a_, b_), ((a_ ^ b_ ^ r_) >> 4) & 1); r = r_; } while (0)
#define P_ADC(r, a, b) do { uint32_t a_ = (a), b_ = (b), c_ = g_fl.cf, r_ = a_ + b_ + c_; EAGER(r_, c_ ? r_ <= a_ : r_ < a_, ADD_OF(r_, a_, b_), ((a_ ^ b_ ^ r_) >> 4) & 1); r = r_; } while (0)
#define P_SUB(r, a, b) do { uint32_t a_ = (a), b_ = (b), r_ = a_ - b_; EAGER(r_, a_ < b_, SUB_OF(r_, a_, b_), ((a_ ^ b_ ^ r_) >> 4) & 1); r = r_; } while (0)
#define P_CMP(a, b) do { uint32_t t_; P_SUB(t_, a, b); (void)t_; } while (0)
#define P_TEST(a, b) do { uint32_t r_ = (a) & (b); EAGER(r_, 0, 0, 0); } while (0)
#define P_XOR(r, a, b) do { uint32_t r_ = (a) ^ (b); EAGER(r_, 0, 0, 0); r = r_; } while (0)
#define P_SHL1(r, a) do { uint32_t a_ = (a), r_ = a_ << 1; EAGER(r_, a_ >> 31, (r_ >> 31) ^ (a_ >> 31), 0); r = r_; } while (0)
#define P_DEC(r, a) do { uint32_t a_ = (a), r_ = a_ - 1u; uint8_t c_ = g_fl.cf; EAGER(r_, c_, a_ == 0x80000000u, ((a_ ^ r_) >> 4) & 1); r = r_; } while (0)
#define R_CF_ADD() (g_fl.cf)
#define R_B_CMP() (g_fl.cf)
#define R_NZ_TEST() (!g_fl.zf)
#define R_G_CMP() (!g_fl.zf && g_fl.sf == g_fl.of)
#define R_O_SHL() (g_fl.of)
#define R_NZ_DEC() (!g_fl.zf)
#define K5_DECL
#define K5_PUBLISH
#define K5_CALLEE_READ (uint32_t)(g_fl.zf + 2u * g_fl.cf)
#define K5_FN k5_eager
#define K5_CALLEE k5_eager_callee
#include "k5_body.inc"
#undef K5_FN
#undef K5_CALLEE
#define K_IS_CTL
#define K5_FN k5_eager_ctl
#define K5_CALLEE k5_eager_ctl_callee
#include "k5_body.inc"
#undef K_IS_CTL
#undef K5_FN
#undef K5_CALLEE

/* ================= eager, packed into one EFLAGS word ================= */
#undef EAGER
#undef P_ADC
#undef P_DEC
#undef R_CF_ADD
#undef R_B_CMP
#undef R_NZ_TEST
#undef R_G_CMP
#undef R_O_SHL
#undef R_NZ_DEC
#undef K5_CALLEE_READ
#define EAGER(res, c, o, aux) \
  (g_eflags = (uint32_t)(c) | (parity8(res) << 2) | ((uint32_t)(aux) << 4) | ((uint32_t)((res) == 0) << 6) | \
              (((res) >> 31) << 7) | ((uint32_t)(o) << 11))
#define FL(bit) ((g_eflags >> (bit)) & 1u)
#define P_ADC(r, a, b) do { uint32_t a_ = (a), b_ = (b), c_ = FL(0), r_ = a_ + b_ + c_; EAGER(r_, c_ ? r_ <= a_ : r_ < a_, ADD_OF(r_, a_, b_), ((a_ ^ b_ ^ r_) >> 4) & 1); r = r_; } while (0)
#define P_DEC(r, a) do { uint32_t a_ = (a), r_ = a_ - 1u; uint32_t c_ = FL(0); EAGER(r_, c_, a_ == 0x80000000u, ((a_ ^ r_) >> 4) & 1); r = r_; } while (0)
#define R_CF_ADD() FL(0)
#define R_B_CMP() FL(0)
#define R_NZ_TEST() (!FL(6))
#define R_G_CMP() (!FL(6) && FL(7) == FL(11))
#define R_O_SHL() FL(11)
#define R_NZ_DEC() (!FL(6))
#define K5_CALLEE_READ (FL(6) + 2u * FL(0))
#define K5_FN k5_eager_packed
#define K5_CALLEE k5_eager_packed_callee
#include "k5_body.inc"
#undef K5_FN
#undef K5_CALLEE

/* ================= lazy, in the context: store operands, compute a flag when read ========== */
enum { LZ_ADD, LZ_ADC, LZ_SUB, LZ_LOGIC, LZ_SHL1, LZ_DEC };
typedef struct LazyFlags { uint32_t op, a, b, r, cf_in; } LazyFlags;
static LazyFlags g_lz;
static ALWAYS_INLINE uint32_t lz_cf(void) {
  switch (g_lz.op) {
    case LZ_ADD: return g_lz.r < g_lz.a;
    case LZ_ADC: return g_lz.cf_in ? g_lz.r <= g_lz.a : g_lz.r < g_lz.a;
    case LZ_SUB: return g_lz.a < g_lz.b;
    case LZ_SHL1: return g_lz.a >> 31;
    case LZ_DEC: return g_lz.cf_in;
    default: return 0;
  }
}
static ALWAYS_INLINE uint32_t lz_of(void) {
  switch (g_lz.op) {
    case LZ_ADD: case LZ_ADC: return ADD_OF(g_lz.r, g_lz.a, g_lz.b);
    case LZ_SUB: return SUB_OF(g_lz.r, g_lz.a, g_lz.b);
    case LZ_SHL1: return (g_lz.r >> 31) ^ (g_lz.a >> 31);
    case LZ_DEC: return g_lz.a == 0x80000000u;
    default: return 0;
  }
}
#define LZ(o_, a_v, b_v, r_v, ci_) (g_lz.op = (o_), g_lz.a = (a_v), g_lz.b = (b_v), g_lz.r = (r_v), g_lz.cf_in = (ci_))
#undef P_ADD
#undef P_ADC
#undef P_SUB
#undef P_TEST
#undef P_XOR
#undef P_SHL1
#undef P_DEC
#undef R_CF_ADD
#undef R_B_CMP
#undef R_NZ_TEST
#undef R_G_CMP
#undef R_O_SHL
#undef R_NZ_DEC
#undef K5_CALLEE_READ
#define P_ADD(r, a, b) do { uint32_t a_ = (a), b_ = (b), r_ = a_ + b_; LZ(LZ_ADD, a_, b_, r_, 0); r = r_; } while (0)
#define P_ADC(r, a, b) do { uint32_t a_ = (a), b_ = (b), c_ = lz_cf(), r_ = a_ + b_ + c_; LZ(LZ_ADC, a_, b_, r_, c_); r = r_; } while (0)
#define P_SUB(r, a, b) do { uint32_t a_ = (a), b_ = (b), r_ = a_ - b_; LZ(LZ_SUB, a_, b_, r_, 0); r = r_; } while (0)
#define P_TEST(a, b) do { uint32_t r_ = (a) & (b); LZ(LZ_LOGIC, 0, 0, r_, 0); } while (0)
#define P_XOR(r, a, b) do { uint32_t r_ = (a) ^ (b); LZ(LZ_LOGIC, 0, 0, r_, 0); r = r_; } while (0)
#define P_SHL1(r, a) do { uint32_t a_ = (a), r_ = a_ << 1; LZ(LZ_SHL1, a_, 0, r_, 0); r = r_; } while (0)
#define P_DEC(r, a) do { uint32_t a_ = (a), r_ = a_ - 1u, c_ = lz_cf(); LZ(LZ_DEC, a_, 1, r_, c_); r = r_; } while (0)
#define R_CF_ADD() lz_cf()
#define R_B_CMP() lz_cf()
#define R_NZ_TEST() (g_lz.r != 0)
#define R_G_CMP() (g_lz.r != 0 && (g_lz.r >> 31) == lz_of())
#define R_O_SHL() lz_of()
#define R_NZ_DEC() (g_lz.r != 0)
#define K5_CALLEE_READ ((g_lz.r == 0) + 2u * lz_cf())
#define K5_FN k5_lazy_ctx
#define K5_CALLEE k5_lazy_ctx_callee
#include "k5_body.inc"
#undef K5_FN
#undef K5_CALLEE

/* ================= liveness-elided: flags as locals, only what a reader uses ================ */
#undef P_ADD
#undef P_ADC
#undef P_SUB
#undef P_TEST
#undef P_XOR
#undef P_SHL1
#undef P_DEC
#undef R_CF_ADD
#undef R_B_CMP
#undef R_NZ_TEST
#undef R_G_CMP
#undef R_O_SHL
#undef R_NZ_DEC
#undef K5_DECL
#undef K5_PUBLISH
#undef K5_CALLEE_READ
/* Locals hold the last producer's operands; dead computations vanish at compile time. */
#define K5_DECL uint32_t la = 0, lb = 0, lr = 0, lc = 0;
#define P_ADD(r, a, b) do { la = (a); lb = (b); lr = la + lb; lc = lr < la; r = lr; } while (0)
#define P_ADC(r, a, b) do { uint32_t c_ = lc; la = (a); lb = (b); lr = la + lb + c_; lc = c_ ? lr <= la : lr < la; r = lr; } while (0)
#define P_SUB(r, a, b) do { la = (a); lb = (b); lr = la - lb; lc = la < lb; r = lr; } while (0)
#define P_CMP_L(a, b) P_SUB(lr, a, b)
#define P_TEST(a, b) do { lr = (a) & (b); lc = 0; } while (0)
#define P_XOR(r, a, b) do { lr = (a) ^ (b); lc = 0; r = lr; } while (0)
#define P_SHL1(r, a) do { la = (a); lr = la << 1; lc = la >> 31; r = lr; } while (0)
#define P_DEC(r, a) do { la = (a); lr = la - 1u; r = lr; } while (0)
#define R_CF_ADD() lc
#define R_B_CMP() lc
#define R_NZ_TEST() (lr != 0)
#define R_G_CMP() ((int32_t)la > (int32_t)lb)
#define R_O_SHL() ((lr >> 31) ^ (la >> 31))
#define R_NZ_DEC() (lr != 0)
/* the callee reads ZF and CF: publish just those two */
#define K5_PUBLISH g_fl.zf = (uint8_t)(lr == 0); g_fl.cf = (uint8_t)lc;
#define K5_CALLEE_READ (uint32_t)(g_fl.zf + 2u * g_fl.cf)
#define K5_FN k5_live_locals
#define K5_CALLEE k5_live_locals_callee
#include "k5_body.inc"
#undef K5_FN
#undef K5_CALLEE

#define K5_GI (16u * 19u + 4u)
#define K5V(name, fn, base, ctl) \
  { "K5", name, ctl ? "control" : "8", fn, 250000, GA_WORK_OUT, 0x100000u, K5_GI, base, ctl, 1, 0 }
static const Variant k5_v[] = {
    K5V("eager_ctx", k5_eager, 1, 0),
    K5V("eager_ctx_ctl", k5_eager_ctl, 0, 1),
    K5V("eager_packed", k5_eager_packed, 0, 0),
    K5V("lazy_ctx", k5_lazy_ctx, 0, 0),
    K5V("live_locals", k5_live_locals, 0, 0),
};
const KernelDesc k5_desc = {"K5", "x86 flags: eager vs packed vs lazy vs liveness-elided locals",
                            k5_v, (int)(sizeof k5_v / sizeof k5_v[0])};
