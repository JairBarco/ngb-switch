/* K1: guest-memory access strategies (PERFORMANCE.md levers 2 and 13).
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "bench.h"

#define GMEM_STRATEGY 1
#include "gmem_select.inc"
#define K1_FN k1_xr_volatile
#include "k1_body.inc"
#undef K1_FN
#define K1_FN k1_xr_volatile_ctl
#define K_IS_CTL
#include "k1_body.inc"
#undef K_IS_CTL
#undef K1_FN

#undef GMEM_STRATEGY
#define GMEM_STRATEGY 2
#include "gmem_select.inc"
#define K1_FN k1_nx_checked
#include "k1_body.inc"
#undef K1_FN

#undef GMEM_STRATEGY
#define GMEM_STRATEGY 3
#include "gmem_select.inc"
#define K1_FN k1_plain_global
#include "k1_body.inc"
#undef K1_FN

#undef GMEM_STRATEGY
#define GMEM_STRATEGY 4
#include "gmem_select.inc"
#define K1_FN k1_plain_checked
#include "k1_body.inc"
#undef K1_FN

#undef GMEM_STRATEGY
#define GMEM_STRATEGY 5
#include "gmem_select.inc"
#define K1_FN k1_plain_mask
#include "k1_body.inc"
#undef K1_FN

#undef GMEM_STRATEGY
#define GMEM_STRATEGY 6
#include "gmem_select.inc"
#define K1_FN k1_plain_window
#include "k1_body.inc"
#undef K1_FN

/* ~192 * 9 + 96 * 30 guest instructions per iteration (counted from the comments above). */
#define K1_GI (192u * 9u + 96u * 30u)
#define K1V(name, fn, base, ctl, lever) \
  { "K1", name, lever, fn, 4000, GA_VOUT, 0x100000u, K1_GI, base, ctl, 1, 0 }

static const Variant k1_v[] = {
    K1V("xr_volatile", k1_xr_volatile, 1, 0, "2"),
    K1V("xr_volatile_ctl", k1_xr_volatile_ctl, 0, 1, "control"),
    K1V("nx_checked", k1_nx_checked, 0, 0, "2"),
    K1V("plain_global", k1_plain_global, 0, 0, "2"),
    K1V("plain_checked", k1_plain_checked, 0, 0, "2"),
    K1V("plain_mask", k1_plain_mask, 0, 0, "2"),
    K1V("plain_window", k1_plain_window, 0, 0, "2"),
};
const KernelDesc k1_desc = {"K1", "guest memory: list walk + vertex transform via MEM32-style access",
                            k1_v, (int)(sizeof k1_v / sizeof k1_v[0])};
