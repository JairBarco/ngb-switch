/* K3: how known (static) call targets are emitted (PERFORMANCE.md levers 4 and 7):
 * direct extern calls, calls to weak definitions, a flat function table, or the xboxrecomp
 * binary-search dispatcher. LTO and PGO are measured as flag sets on the direct variant.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>

#include "bench.h"
#include "cg_body.h"

#define CG_ATTR
#define CG_PFX k3d_
CG_ALL(CG_PROTO)
static cg_fn const k3d_roots[16] = {CG_D16(CG_ADDR, 0, 0)};
#undef CG_PFX
#define CG_PFX k3t_
CG_ALL(CG_PROTO)
static cg_fn const k3t_all[CG_N] = {CG_ALL(CG_ADDR)};
#undef CG_PFX
#define CG_PFX k3b_
CG_ALL(CG_PROTO)
static cg_fn const k3b_all[CG_N] = {CG_ALL(CG_ADDR)};
#undef CG_PFX
#undef CG_ATTR
#define CG_ATTR __attribute__((weak))
#define CG_PFX k3w_
CG_ALL(CG_PROTO)
static cg_fn const k3w_roots[16] = {CG_D16(CG_ADDR, 0, 0)};
#undef CG_PFX
#undef CG_ATTR

cg_fn k3t_tab[CG_N];
static XrEntry *k3b_xrtab_mut;
const XrEntry *k3b_xrtab;

static uint32_t xr_trap(uint32_t a) {
  fprintf(stderr, "ngb-bench: dispatch miss\n");
  abort();
  return a;
}

cg_fn xr_lookup(const XrEntry *tab, uint32_t addr) {
  uint32_t lo = 0, n = XR_ENTRIES;
  while (n > 1) { /* lower bound, branch-light like a lifter's generated search */
    uint32_t half = n >> 1;
    lo = (tab[lo + half].addr <= addr) ? lo + half : lo;
    n -= half;
  }
  if (LIKELY(tab[lo].addr == addr)) return tab[lo].fn;
  return xr_trap;
}

/* Sorted table: each real function at CG_GADDR(i), plus 10 filler entries in the gap after it. */
XrEntry *xr_build(const cg_fn *fns) {
  XrEntry *t = (XrEntry *)malloc(sizeof(XrEntry) * XR_ENTRIES);
  if (!t) abort();
  uint32_t k = 0;
  for (uint32_t i = 0; i < CG_N; i++) {
    t[k].addr = CG_GADDR(i);
    t[k].pad = 0;
    t[k++].fn = fns[i];
    for (uint32_t f = 0; f < 10; f++) {
      t[k].addr = GA_CODE_BASE + i * GA_CODE_STRIDE + 0x80u * (f + 1);
      t[k].pad = 1;
      t[k++].fn = xr_trap;
    }
  }
  while (k < XR_ENTRIES) { /* pad above the code span */
    t[k].addr = 0x7F000000u + k;
    t[k].pad = 1;
    t[k++].fn = xr_trap;
  }
  return t;
}

void k3_init(void) {
  for (uint32_t i = 0; i < CG_N; i++) k3t_tab[i] = k3t_all[i];
  if (!k3b_xrtab_mut) k3b_xrtab_mut = xr_build(k3b_all);
  k3b_xrtab = k3b_xrtab_mut;
}

#define K3_KERNEL(name, rootcall)                                \
  NOINLINE uint64_t name(uint32_t iters, uint32_t seed) {        \
    uint32_t acc = seed;                                         \
    for (uint32_t it = 0; it < iters; ++it) {                    \
      uint32_t r = it & 15u;                                     \
      acc = acc * 31u + rootcall;                                \
    }                                                            \
    return acc;                                                  \
  }

K3_KERNEL(k3_direct, k3d_roots[r](acc ^ it))
NOINLINE uint64_t k3_direct_ctl(uint32_t iters, uint32_t seed) {
  CTL_TAG();
  uint32_t acc = seed;
  for (uint32_t it = 0; it < iters; ++it) acc = acc * 31u + k3d_roots[it & 15u](acc ^ it);
  return acc;
}
K3_KERNEL(k3_weak, k3w_roots[r](acc ^ it))
K3_KERNEL(k3_table, k3t_tab[r](acc ^ it))
K3_KERNEL(k3_bsearch, xr_lookup(k3b_xrtab, CG_GADDR(r))(acc ^ it))

/* ~80 calls per iteration x ~14 guest instructions (estimate; see BENCH_RESULTS.md). */
#define K3V(name, fn, base, ctl, lever) \
  { "K3", name, lever, fn, 15000, GA_CG_OUT, 0x1000u, 1100, base, ctl, 1, 0 }
static const Variant k3_v[] = {
    K3V("direct", k3_direct, 1, 0, "4"),
    K3V("direct_ctl", k3_direct_ctl, 0, 1, "control"),
    K3V("weak_defs", k3_weak, 0, 0, "4"),
    K3V("flat_table", k3_table, 0, 0, "4,7"),
    K3V("xr_bsearch", k3_bsearch, 0, 0, "4,7"),
};
const KernelDesc k3_desc = {"K3", "static call graph (2048 fns, 4 TUs): direct vs weak vs table vs bsearch",
                            k3_v, (int)(sizeof k3_v / sizeof k3_v[0])};
