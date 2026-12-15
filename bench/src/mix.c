/* MIX: a tight "game thread" mix of the kernels in fixed proportions, applied cumulatively, to
 * estimate the combined gain of a code-generation recipe (ADR 0004 gate G0 asks for >= 30 %).
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Proportions follow the NX game-thread profile (PERFORMANCE.md section 3): memory-heavy
 * render-list/geometry work largest, then register-heavy logic, calls, float math, indirect
 * calls and flags. Iteration counts were calibrated once on the xr_style baseline (Apple M1,
 * see BENCH_RESULTS.md) and are fixed, so every platform and flag set runs the same work. */
#include "bench.h"
#include "k2_regs.h"

uint64_t k1_xr_volatile(uint32_t, uint32_t), k1_plain_window(uint32_t, uint32_t);
uint64_t k2_tls_struct(uint32_t, uint32_t), k2_locals(uint32_t, uint32_t), k2_global_struct(uint32_t, uint32_t);
uint64_t k3_direct(uint32_t, uint32_t);
uint64_t k4_bsearch(uint32_t, uint32_t), k4_flat_ic(uint32_t, uint32_t), k4_devirt_guarded(uint32_t, uint32_t);
uint64_t k5_eager(uint32_t, uint32_t), k5_live_locals(uint32_t, uint32_t);
uint64_t k6_memstack_pc(uint32_t, uint32_t), k6_ssa_float(uint32_t, uint32_t);
uint64_t k6s_lanes(uint32_t, uint32_t), k6s_vector(uint32_t, uint32_t);

typedef struct MixCfg { kern_fn k1, k2, k3, k4, k5, k6, k6s; } MixCfg;

/* Work per MIX iteration (calibrated: see header comment). */
#define MIX_N1 100u
#define MIX_N2 2000u
#define MIX_N3 140u
#define MIX_N4 190u
#define MIX_N5 1700u
#define MIX_N6 300u
#define MIX_N6S 1650u

static ALWAYS_INLINE uint64_t mix_run(const MixCfg *c, uint32_t iters, uint32_t seed) {
  uint64_t acc = seed;
  for (uint32_t it = 0; it < iters; ++it) {
    uint32_t s = seed + it;
    acc = acc * 3u + c->k1(MIX_N1, s);
    acc = acc * 3u + c->k2(MIX_N2, s);
    acc = acc * 3u + c->k3(MIX_N3, s);
    acc = acc * 3u + c->k4(MIX_N4, s);
    acc = acc * 3u + c->k5(MIX_N5, s);
    acc = acc * 3u + c->k6(MIX_N6, s);
    acc = acc * 3u + c->k6s(MIX_N6S, s);
  }
  return acc;
}

static const MixCfg c_xr = {k1_xr_volatile, k2_tls_struct, k3_direct, k4_bsearch, k5_eager, k6_memstack_pc, k6s_lanes};
static const MixCfg c_s1 = {k1_plain_window, k2_tls_struct, k3_direct, k4_bsearch, k5_eager, k6_memstack_pc, k6s_lanes};
static const MixCfg c_s2 = {k1_plain_window, k2_locals, k3_direct, k4_bsearch, k5_eager, k6_memstack_pc, k6s_lanes};
static const MixCfg c_s3 = {k1_plain_window, k2_locals, k3_direct, k4_flat_ic, k5_eager, k6_memstack_pc, k6s_lanes};
static const MixCfg c_s4 = {k1_plain_window, k2_locals, k3_direct, k4_flat_ic, k5_live_locals, k6_memstack_pc, k6s_lanes};
static const MixCfg c_s5 = {k1_plain_window, k2_locals, k3_direct, k4_flat_ic, k5_live_locals, k6_ssa_float, k6s_vector};

NOINLINE uint64_t mix_xr_style(uint32_t n, uint32_t s) { return mix_run(&c_xr, n, s); }
NOINLINE uint64_t mix_xr_style_ctl(uint32_t n, uint32_t s) { CTL_TAG(); return mix_run(&c_xr, n, s); }
NOINLINE uint64_t mix_s1_mem(uint32_t n, uint32_t s) { return mix_run(&c_s1, n, s); }
NOINLINE uint64_t mix_s2_regs(uint32_t n, uint32_t s) { return mix_run(&c_s2, n, s); }
NOINLINE uint64_t mix_s3_icall(uint32_t n, uint32_t s) { return mix_run(&c_s3, n, s); }
NOINLINE uint64_t mix_s4_flags(uint32_t n, uint32_t s) { return mix_run(&c_s4, n, s); }
NOINLINE uint64_t mix_s5_x87(uint32_t n, uint32_t s) { return mix_run(&c_s5, n, s); }

#define MIXV(name, fn, base, ctl) \
  { "MIX", name, ctl ? "control" : "2,3,7,8,9", fn, 16, GA_VOUT, 0x100000u, 0, base, ctl, 1, 0 }
static const Variant mix_v[] = {
    MIXV("xr_style", mix_xr_style, 1, 0),
    MIXV("xr_style_ctl", mix_xr_style_ctl, 0, 1),
    MIXV("+mem_window", mix_s1_mem, 0, 0),
    MIXV("+regs_locals", mix_s2_regs, 0, 0),
    MIXV("+icall_flat_ic", mix_s3_icall, 0, 0),
    MIXV("+flags_live", mix_s4_flags, 0, 0),
    MIXV("+x87_ssa_float=recipe_v1", mix_s5_x87, 0, 0),
};
const KernelDesc mix_desc = {"MIX", "game-thread-like mix, levers applied cumulatively",
                             mix_v, (int)(sizeof mix_v / sizeof mix_v[0])};
