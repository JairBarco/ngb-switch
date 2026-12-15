/* One quarter (CG_PART) of every K3 and K7 call-graph instance. Real recompiler output is split
 * over many translation units, so calls cross TUs and only LTO can inline across them.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "bench.h"
#include "cg_body.h"
#include "k7_sched.h"

extern cg_fn k3t_tab[CG_N];
extern const XrEntry *k3b_xrtab;

#define CG_ENTRY_HOOK
#define CG_LOOP_HOOK

/* direct calls between extern functions (lifter resolved the target) */
#define CG_PFX k3d_
#define CG_ATTR
#define CG_CTAB k3d_ctab
#define CG_CALL(i, x) k3d_ctab[i](x)
#include "cg_instance.inc"
#undef CG_PFX
#undef CG_ATTR
#undef CG_CTAB
#undef CG_CALL

/* direct calls to weak definitions (MW's weak-alias problem: no inlining, even under LTO) */
#define CG_PFX k3w_
#define CG_ATTR __attribute__((weak))
#define CG_CTAB k3w_ctab
#define CG_CALL(i, x) k3w_ctab[i](x)
#include "cg_instance.inc"
#undef CG_PFX
#undef CG_ATTR
#undef CG_CTAB
#undef CG_CALL

/* known targets still routed through a flat function-pointer table */
#define CG_PFX k3t_
#define CG_ATTR
#define CG_CALL(i, x) k3t_tab[i](x)
#include "cg_instance.inc"
#undef CG_PFX
#undef CG_CALL

/* known targets routed through the xboxrecomp-style binary-search dispatcher */
#define CG_PFX k3b_
#define CG_CALL(i, x) xr_lookup(k3b_xrtab, CG_GADDR(i))(x)
#include "cg_instance.inc"
#undef CG_PFX
#undef CG_CALL

/* ---- K7: scheduler checkpoints on the direct-call graph ---- */
#define CG_CALL(i, x) CAT(CG_PFX, ctab)[i](x)
#undef CG_ENTRY_HOOK
#define CG_ENTRY_HOOK K7_POLL_GLOBAL();
#define CG_PFX k7e_
#define CG_CTAB k7e_ctab
#include "cg_instance.inc"
#undef CG_PFX
#undef CG_CTAB

#undef CG_ENTRY_HOOK
#define CG_ENTRY_HOOK K7_POLL_TLS();
#define CG_PFX k7t_
#define CG_CTAB k7t_ctab
#include "cg_instance.inc"
#undef CG_PFX
#undef CG_CTAB

#undef CG_ENTRY_HOOK
#define CG_ENTRY_HOOK
#undef CG_LOOP_HOOK
#define CG_LOOP_HOOK K7_POLL_GLOBAL();
#define CG_PFX k7b_
#define CG_CTAB k7b_ctab
#include "cg_instance.inc"
#undef CG_PFX
#undef CG_CTAB
