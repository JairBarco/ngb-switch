/* SPDX-License-Identifier: GPL-3.0-or-later
 * Kept for older perf build commands (GEN_OPT="... -include <repo>/src/recomp_rt/ngb_perf_gen.h"): the counter hooks
 * now live in ngb_gen_prelude.h, which every game build force-includes; with -DNGB_PERF=1 or 2 it adds them. */
#ifndef NGB_PERF_GEN_H
#define NGB_PERF_GEN_H
#include "ngb_gen_prelude.h"
#endif
