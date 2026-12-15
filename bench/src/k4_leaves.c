/* K4 indirect-call targets: 2048 leaf "guest functions" and a switch-based dispatcher.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>

#include "bench.h"
#include "cg_body.h"

#define CG_PFX k4l_
#define CG_ATTR
CG_ALL(CG_PROTO)
CG_ALL(CG_LEAF)
cg_fn const k4l_all[CG_N] = {CG_ALL(CG_ADDR)};

static NOINLINE uint32_t k4_switch_miss(uint32_t addr) {
  fprintf(stderr, "ngb-bench: switch dispatch miss %08x\n", addr);
  abort();
}

/* A recompiler can emit RECOMP_ICALL as one big switch over every known target address. */
#define K4_CASE(n) case CG_GADDR(CAT(0x, n)): return CAT(k4l_, n)(a);
uint32_t k4_switch_call(uint32_t addr, uint32_t a) {
  switch (addr) {
    CG_ALL(K4_CASE)
    default: return k4_switch_miss(addr);
  }
}
