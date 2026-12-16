/* SPDX-License-Identifier: GPL-3.0-or-later
 * The half of the lifted-code runtime that needs the generated headers (ngb_rt.h explains the split).
 * Compiled only in the game build (Makefile: APP=ngb-switch with NGB_GEN_DIR), with -I$(NGB_GEN_DIR).
 * NGB_GEN_TYPES_H names the header that declares RecompRegs, g_regs and recomp_func_t: the toolkit's
 * "recomp_types.h" for a real lift, tests/fixtures/synthetic_lift/fixture_types.h for the CI fixture.
 * Written from the interface the generated headers declare; no toolkit code is copied (ADR 0022). */
#ifndef NGB_GEN_TYPES_H
#define NGB_GEN_TYPES_H "recomp_types.h"
#endif
#include "ngb_perf.h"
#if defined(NGB_PERF) && NGB_PERF > 0 && defined(NGB_PERF_GLOBAL_REGS) && NGB_PERF_GLOBAL_REGS
#define __thread /* measurement only (ngb_perf_gen.h): register block as a plain global, ADR 0009 B4 A/B */
#endif
#include NGB_GEN_TYPES_H

#include "ngb_rt.h"

#include <string.h>

void recomp_icall_fail_log(uint32_t va);
recomp_func_t recomp_lookup(uint32_t va); /* generated dispatch */

/* The register block, one per host thread (the lifter's own choice; ADR 0017's single-global model replaces it when
 * the generated code is moved onto ngb_guest_cur). */
RECOMP_TLS RecompRegs g_regs;

/* ---- kernel tier of the indirect-call resolver ----
 * recomp_lookup_kernel() returns a function the lifted call site invokes at once (RECOMP_ABI_CALL right after the
 * lookup, same thread, nothing in between), so the ordinal is handed over in a thread-local. */
static RECOMP_TLS uint32_t s_kernel_ordinal;

/* Per-guest-thread registers (ADR 0023, M4 item d): the register block is one per HOST thread, but guest threads
 * are fibers sharing one host thread, and a kernel call is where a fiber switch can happen (waits, yields, delays).
 * So the whole block is saved on this fiber's host stack around the call and restored after it: whatever other
 * guest threads ran in between, this thread gets its own registers back. The ordinal is read before the call for
 * the same reason (s_kernel_ordinal is per host thread too). */
static void ngb_rt_kernel_trampoline(void)
{
    ngb_rt_kregs r;
    const uint32_t ordinal = s_kernel_ordinal;
    RecompRegs saved = g_regs;
    r.eax = g_eax;
    r.ecx = g_ecx;
    r.edx = g_edx;
    r.esp = g_esp;
    NGB_PERF_MODE_SAVE(perf_mode, NGB_PERF_RUNTIME);
    ngb_rt_kernel_call(ordinal, &r);
    NGB_PERF_MODE_RESTORE(perf_mode);
    g_regs = saved;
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

/* ---- register block access for the C++ half (preemption points other than kernel calls) ---- */
size_t ngb_rt_regs_size(void) { return sizeof(RecompRegs); }
void ngb_rt_regs_save(void *dst) { memcpy(dst, &g_regs, sizeof(RecompRegs)); }
void ngb_rt_regs_load(const void *src) { memcpy(&g_regs, src, sizeof(RecompRegs)); }

/* ---- entering guest code from the host (thread start routines, DPCs, timer callbacks; ADR 0023) ----
 * Fresh register state on a guest stack: esp and the fs: base from the caller, x87 control word at the x86 reset
 * default 0x037F (extended precision, all exceptions masked; Intel SDM vol. 1 8.1.5), direction flag clear. The
 * arguments are pushed right to left with a 0 return address (stdcall callee pops them). The caller's registers
 * are restored afterwards, so a DPC run inside another thread's kernel call leaves that thread's state intact. */
uint32_t ngb_rt_enter(uint32_t routine, uint32_t esp, uint32_t fs_base, const uint32_t *args, uint32_t nargs)
{
    RecompRegs saved = g_regs;
    recomp_func_t fn = recomp_lookup_manual(routine);
    uint32_t eax = 0;
    if (!fn) fn = recomp_lookup(routine);
    memset(&g_regs, 0, sizeof g_regs);
#ifdef g_fs_base
    g_fs_base = fs_base;
#else
    (void)fs_base;
#endif
#ifdef g_fp_control_word
    g_fp_control_word = 0x037F;
#endif
    g_esp = esp;
    for (uint32_t i = nargs; i > 0; --i) {
        g_esp -= 4;
        *(volatile uint32_t *)((uintptr_t)g_esp + g_xbox_mem_offset) = args[i - 1];
    }
    g_esp -= 4;
    *(volatile uint32_t *)((uintptr_t)g_esp + g_xbox_mem_offset) = 0u; /* return address: none */
    if (fn) {
        NGB_PERF_INC(enters);
        NGB_PERF_MODE_SAVE(perf_mode, NGB_PERF_LIFTED);
        fn();
        NGB_PERF_MODE_RESTORE(perf_mode);
        eax = g_eax;
    } else {
        recomp_icall_fail_log(routine);
    }
    g_regs = saved;
    return eax;
}

/* General registers in the order eax ecx edx esp ebx esi edi ebp (named fields, so independent of the block's
 * layout). */
void ngb_rt_gpr_get(uint32_t out[8])
{
    out[0] = g_eax; out[1] = g_ecx; out[2] = g_edx; out[3] = g_esp;
    out[4] = g_ebx; out[5] = g_esi; out[6] = g_edi; out[7] = g_ebp;
}
void ngb_rt_gpr_set(const uint32_t in[8])
{
    g_eax = in[0]; g_ecx = in[1]; g_edx = in[2]; g_esp = in[3];
    g_ebx = in[4]; g_esi = in[5]; g_edi = in[6]; g_ebp = in[7];
}
uint32_t ngb_rt_fs_base(void)
{
#ifdef g_fs_base
    return g_fs_base;
#else
    return 0;
#endif
}

/* Continues guest execution at `routine` as a jump would (a `ret` into it, for instance): fresh register state
 * with the given general registers (esp included, nothing pushed) and fs: base, as ngb_rt_enter otherwise. Returns
 * if the routine returns; the caller's registers are restored. */
void ngb_rt_jump(uint32_t routine, const uint32_t gpr[8], uint32_t fs_base)
{
    RecompRegs saved = g_regs;
    recomp_func_t fn = recomp_lookup_manual(routine);
    if (!fn) fn = recomp_lookup(routine);
    memset(&g_regs, 0, sizeof g_regs);
#ifdef g_fs_base
    g_fs_base = fs_base;
#else
    (void)fs_base;
#endif
#ifdef g_fp_control_word
    g_fp_control_word = 0x037F;
#endif
    ngb_rt_gpr_set(gpr);
    if (fn) fn();
    else recomp_icall_fail_log(routine);
    g_regs = saved;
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
