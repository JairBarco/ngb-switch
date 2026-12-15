/* SPDX-License-Identifier: GPL-3.0-or-later
 * The half of the lifted-code runtime that needs the generated headers (ngb_rt.h explains the split).
 * Compiled only in the game build (Makefile: APP=ngb-switch with NGB_GEN_DIR), with -I$(NGB_GEN_DIR).
 * NGB_GEN_TYPES_H names the header that declares RecompRegs, g_regs and recomp_func_t: the toolkit's
 * "recomp_types.h" for a real lift, tests/fixtures/synthetic_lift/fixture_types.h for the CI fixture.
 * Written from the interface the generated headers declare; no toolkit code is copied (ADR 0022). */
#ifndef NGB_GEN_TYPES_H
#define NGB_GEN_TYPES_H "recomp_types.h"
#endif
#include NGB_GEN_TYPES_H

#include "ngb_rt.h"

/* The register block, one per host thread (the lifter's own choice; ADR 0017's single-global model replaces it when
 * the generated code is moved onto ngb_guest_cur). */
RECOMP_TLS RecompRegs g_regs;

/* ---- kernel tier of the indirect-call resolver ----
 * recomp_lookup_kernel() returns a function the lifted call site invokes at once (RECOMP_ABI_CALL right after the
 * lookup, same thread, nothing in between), so the ordinal is handed over in a thread-local. */
static RECOMP_TLS uint32_t s_kernel_ordinal;

static void ngb_rt_kernel_trampoline(void)
{
    ngb_rt_kregs r;
    r.eax = g_eax;
    r.ecx = g_ecx;
    r.edx = g_edx;
    r.esp = g_esp;
    ngb_rt_kernel_call(s_kernel_ordinal, &r);
    g_eax = r.eax;
    g_ecx = r.ecx;
    g_edx = r.edx;
    g_esp = r.esp;
}

recomp_func_t recomp_lookup_kernel(uint32_t xbox_va)
{
    uint32_t ordinal;
    if (!ngb_rt_kernel_ordinal(xbox_va, &ordinal)) return 0;
    s_kernel_ordinal = ordinal;
    return ngb_rt_kernel_trampoline;
}

/* ---- manual tier: the hook table apply-annotations writes (gen/hooks_table.c) ----
 * Small (hooks.json lists tens of entries), so a linear scan; the generated dispatch handles everything else. */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    for (unsigned i = 0; i < ngb_hook_count; ++i)
        if (ngb_hook_table[i].va == xbox_va) return ngb_hook_table[i].fn;
    return 0;
}

/* Guest register snapshot for logs (eax, ecx, edx, esp of the calling thread). */
void ngb_rt_regs_snapshot(uint32_t out[4])
{
    out[0] = g_eax;
    out[1] = g_ecx;
    out[2] = g_edx;
    out[3] = g_esp;
}
