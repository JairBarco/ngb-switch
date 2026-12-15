/* K7: scheduler checkpoint placement (PERFORMANCE.md lever 10). The call graph is the K3
 * direct-call graph; instances differ only in where the checkpoint sits.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "bench.h"
#include "cg_body.h"
#include "k2_regs.h"
#include "k7_sched.h"

uint32_t g_poll_ctr;
__thread uint32_t t_poll_ctr;
volatile uint32_t g_irq_pending;
static uint32_t g_irqs, g_yields, g_cur;
static GuestRegs g_ctx[16];
static GuestRegs g_live;

/* Every 4th poll: interrupt check. Every 256th: yield = save this guest context, pick the next
 * runnable one round-robin, restore it. Guest results never depend on it. */
NOINLINE void k7_poll_slow(uint32_t p) {
  if (g_irq_pending) { g_irq_pending = 0; g_irqs++; }
  if ((p & 255u) == 0) {
    g_ctx[g_cur] = g_live;
    g_cur = (g_cur + 1u) & 15u;
    g_live = g_ctx[g_cur];
    g_yields++;
  }
}

void k7_init(void) { g_poll_ctr = 0; t_poll_ctr = 0; }

#define CG_ATTR
#define CG_PFX k3d_
CG_ALL(CG_PROTO)
static cg_fn const r_none[16] = {CG_D16(CG_ADDR, 0, 0)};
#undef CG_PFX
#define CG_PFX k7e_
CG_ALL(CG_PROTO)
static cg_fn const r_entry[16] = {CG_D16(CG_ADDR, 0, 0)};
#undef CG_PFX
#define CG_PFX k7t_
CG_ALL(CG_PROTO)
static cg_fn const r_tls[16] = {CG_D16(CG_ADDR, 0, 0)};
#undef CG_PFX
#define CG_PFX k7b_
CG_ALL(CG_PROTO)
static cg_fn const r_backedge[16] = {CG_D16(CG_ADDR, 0, 0)};
#undef CG_PFX

#define K7_KERNEL(name, roots, ctl)                             \
  NOINLINE uint64_t name(uint32_t iters, uint32_t seed) {       \
    if (ctl) CTL_TAG();                                         \
    uint32_t acc = seed;                                        \
    for (uint32_t it = 0; it < iters; ++it)                     \
      acc = acc * 31u + roots[it & 15u](acc ^ it);              \
    return acc;                                                 \
  }
K7_KERNEL(k7_poll_entry, r_entry, 0)
K7_KERNEL(k7_poll_entry_ctl, r_entry, 1)
K7_KERNEL(k7_poll_entry_tls, r_tls, 0)
K7_KERNEL(k7_poll_backedge, r_backedge, 0)
K7_KERNEL(k7_poll_none, r_none, 0)

#define K7V(name, fn, base, ctl) \
  { "K7", name, ctl ? "control" : "10", fn, 12000, GA_CG_OUT, 0x1000u, 1100, base, ctl, 1, 0 }
static const Variant k7_v[] = {
    K7V("poll_entry_global", k7_poll_entry, 1, 0),
    K7V("poll_entry_global_ctl", k7_poll_entry_ctl, 0, 1),
    K7V("poll_entry_tls", k7_poll_entry_tls, 0, 0),
    K7V("poll_backedge_only", k7_poll_backedge, 0, 0),
    K7V("no_poll_bound", k7_poll_none, 0, 0),
};
const KernelDesc k7_desc = {"K7", "scheduler checkpoints: every function entry vs back-edges only",
                            k7_v, (int)(sizeof k7_v / sizeof k7_v[0])};
