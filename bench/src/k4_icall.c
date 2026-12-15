/* K4: dispatch of data-dependent indirect calls (vtables, callbacks), PERFORMANCE.md lever 7.
 * Eight call sites per iteration: sites 0-3 are monomorphic (one class behind the vtable),
 * sites 4-7 draw targets from a Zipf(1.1) distribution over 2048 functions.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "bench.h"
#include "cg_body.h"

#define CG_PFX k4l_
#define CG_ATTR
CG_ALL(CG_PROTO)
extern cg_fn const k4l_all[CG_N];
uint32_t k4_switch_call(uint32_t addr, uint32_t a);
XrEntry *xr_build(const cg_fn *fns);

#define GMEM_STRATEGY 6
#include "gmem_select.inc"

static const XrEntry *k4_xrtab;
static cg_fn *k4_flat; /* 4 bytes of guest code -> one slot (xboxrecomp flat index) */
#define K4_FLAT_SLOTS ((CG_N * GA_CODE_STRIDE) / 4u + 4u)
#define K4_SEQ_LEN 8192u
#define SITE_EXPECT(s) (((s) * 37u) & (CG_N - 1u))

static uint32_t zipf_pick(const double *cdf, uint64_t *st) {
  double u = (double)(splitmix64(st) >> 11) * (1.0 / 9007199254740992.0);
  uint32_t lo = 0, hi = CG_N - 1;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (cdf[mid] < u) lo = mid + 1; else hi = mid;
  }
  return lo; /* rank 0..2047 */
}

void k4_init(uint32_t seed) {
  if (!k4_xrtab) k4_xrtab = xr_build(k4l_all);
  if (!k4_flat) {
    k4_flat = (cg_fn *)calloc(K4_FLAT_SLOTS, sizeof(cg_fn));
    if (!k4_flat) abort();
    for (uint32_t i = 0; i < CG_N; i++) k4_flat[(CG_GADDR(i) - GA_CODE_BASE) >> 2] = k4l_all[i];
  }
  static double cdf[CG_N];
  double sum = 0;
  for (uint32_t r = 0; r < CG_N; r++) sum += 1.0 / pow((double)(r + 1), 1.1);
  double c = 0;
  for (uint32_t r = 0; r < CG_N; r++) { c += 1.0 / pow((double)(r + 1), 1.1) / sum; cdf[r] = c; }
  cdf[CG_N - 1] = 1.0;
  uint64_t st = 0xABCDEF12ull ^ seed;
  for (uint32_t s = 0; s < 8; s++) {
    for (uint32_t j = 0; j < K4_SEQ_LEN; j++) {
      uint32_t idx;
      if (s < 4) idx = SITE_EXPECT(s);
      else idx = (SITE_EXPECT(s) + zipf_pick(cdf, &st) * 977u) & (CG_N - 1u);
      uint32_t ga = CG_GADDR(idx);
      memcpy(g_mem_base + GA_ISEQ + s * 0x8000u + j * 4u, &ga, 4);
    }
  }
}

/* Dispatch strategies for one call site s, target guest address t, argument x. */
#define DISP_BSEARCH(s, t, x) xr_lookup(k4_xrtab, (t))(x)
#define DISP_FLAT(s, t, x) k4_flat[((t) - GA_CODE_BASE) >> 2](x)
#define DISP_SWITCH(s, t, x) k4_switch_call((t), (x))
#define DISP_FLAT_IC(s, t, x) \
  (LIKELY((t) == ic_addr[s]) ? ic_fn[s](x) : (ic_addr[s] = (t), ic_fn[s] = k4_flat[((t) - GA_CODE_BASE) >> 2], ic_fn[s](x)))
/* PGO-style guarded devirtualisation: the profile says site s mostly calls SITE_EXPECT(s). */
#define DEVIRT_CASE(s, fn, t, x) ((t) == CG_GADDR(SITE_EXPECT(s)) ? fn(x) : DISP_FLAT(s, t, x))
#define DISP_DEVIRT(s, t, x) DEVIRT_##s(t, x)
#define DEVIRT_0(t, x) DEVIRT_CASE(0, k4l_000, t, x)
#define DEVIRT_1(t, x) DEVIRT_CASE(1, k4l_025, t, x)
#define DEVIRT_2(t, x) DEVIRT_CASE(2, k4l_04a, t, x)
#define DEVIRT_3(t, x) DEVIRT_CASE(3, k4l_06f, t, x)
#define DEVIRT_4(t, x) DEVIRT_CASE(4, k4l_094, t, x)
#define DEVIRT_5(t, x) DEVIRT_CASE(5, k4l_0b9, t, x)
#define DEVIRT_6(t, x) DEVIRT_CASE(6, k4l_0de, t, x)
#define DEVIRT_7(t, x) DEVIRT_CASE(7, k4l_103, t, x)

#define K4_SITE(D, s)                                            \
  do {                                                           \
    uint32_t t_ = LD32(GA_ISEQ + (s) * 0x8000u + j * 4u);        \
    acc = acc * 33u + D(s, t_, acc ^ (s));                       \
  } while (0)

#define K4_KERNEL(name, D, ctl)                                  \
  NOINLINE uint64_t name(uint32_t iters, uint32_t seed) {        \
    GMEM_PROLOGUE                                                \
    uint32_t ic_addr[8] = {0}; cg_fn ic_fn[8] = {0};             \
    (void)ic_addr; (void)ic_fn;                                  \
    if (ctl) CTL_TAG();                                          \
    uint32_t acc = seed;                                         \
    for (uint32_t it = 0; it < iters; ++it) {                    \
      uint32_t j = it & (K4_SEQ_LEN - 1u);                       \
      K4_SITE(D, 0); K4_SITE(D, 1); K4_SITE(D, 2); K4_SITE(D, 3); \
      K4_SITE(D, 4); K4_SITE(D, 5); K4_SITE(D, 6); K4_SITE(D, 7); \
    }                                                            \
    return acc;                                                  \
  }

K4_KERNEL(k4_bsearch, DISP_BSEARCH, 0)
K4_KERNEL(k4_bsearch_ctl, DISP_BSEARCH, 1)
K4_KERNEL(k4_flat_table, DISP_FLAT, 0)
K4_KERNEL(k4_flat_ic, DISP_FLAT_IC, 0)
K4_KERNEL(k4_switch, DISP_SWITCH, 0)
K4_KERNEL(k4_devirt_guarded, DISP_DEVIRT, 0)

#define K4V(name, fn, base, ctl) \
  { "K4", name, ctl ? "control" : "7", fn, 30000, GA_CG_OUT + 0x1000u, 0x1000u, 8u * 12u, base, ctl, 1, 0 }
static const Variant k4_v[] = {
    K4V("xr_bsearch", k4_bsearch, 1, 0),
    K4V("xr_bsearch_ctl", k4_bsearch_ctl, 0, 1),
    K4V("flat_table", k4_flat_table, 0, 0),
    K4V("flat_table_ic", k4_flat_ic, 0, 0),
    K4V("switch", k4_switch, 0, 0),
    K4V("devirt_guarded", k4_devirt_guarded, 0, 0),
};
const KernelDesc k4_desc = {"K4", "indirect calls (vtables): bsearch vs flat table vs IC vs switch vs devirt",
                            k4_v, (int)(sizeof k4_v / sizeof k4_v[0])};
