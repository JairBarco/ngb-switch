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
/* Register block as a plain global unless NGB_GLOBAL_REGS=0: the same knob and default as ngb_gen_prelude.h. */
#if !defined(NGB_GLOBAL_REGS) && defined(NGB_PERF_GLOBAL_REGS)
#define NGB_GLOBAL_REGS NGB_PERF_GLOBAL_REGS
#endif
#ifndef NGB_GLOBAL_REGS
#define NGB_GLOBAL_REGS 1
#endif
#include <math.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if NGB_GLOBAL_REGS
#define __thread /* plain global: one host thread runs guest code (ADR 0009 B4, ADR 0017) */
#endif
#include NGB_GEN_TYPES_H
#if NGB_GLOBAL_REGS
#undef __thread
#define NGB_RT_TLS /* the register block and the kernel-ordinal hand-over below: plain globals */
#else
#define NGB_RT_TLS RECOMP_TLS
#endif

#include "ngb_rt.h"

#include <string.h>

void recomp_icall_fail_log(uint32_t va);
recomp_func_t recomp_lookup(uint32_t va); /* generated dispatch */

/* The register block, one per host thread (the lifter's own choice; ADR 0017's single-global model replaces it when
 * the generated code is moved onto ngb_guest_cur). */
NGB_RT_TLS RecompRegs g_regs;

/* ---- kernel tier of the indirect-call resolver ----
 * recomp_lookup_kernel() returns a function the lifted call site invokes at once (RECOMP_ABI_CALL right after the
 * lookup, same thread, nothing in between), so the ordinal is handed over in a thread-local. */
static NGB_RT_TLS uint32_t s_kernel_ordinal;

/* ADR 0030 item 5: nothing below may run inside a device access (ngb_rt.h, ngb_rt_mmio_reg_use). */
#define NGB_RT_NOT_IN_MMIO(who) \
    do { if (__builtin_expect(ngb_rt_mmio_depth != 0, 0)) ngb_rt_mmio_reg_use(who); } while (0)

/* Per-guest-thread registers (ADR 0023, M4 item d): the register block is one per HOST thread, but guest threads
 * are fibers sharing one host thread, and a kernel call is where a fiber switch can happen (waits, yields, delays).
 * So the whole block is saved on this fiber's host stack around the call and restored after it: whatever other
 * guest threads ran in between, this thread gets its own registers back. The ordinal is read before the call for
 * the same reason (s_kernel_ordinal is per host thread too). */
static void ngb_rt_kernel_trampoline(void)
{
    ngb_rt_kregs r;
    const uint32_t ordinal = s_kernel_ordinal;
    NGB_RT_NOT_IN_MMIO("a kernel call");
    r.eax = g_eax;
    r.ecx = g_ecx;
    r.edx = g_edx;
    r.esp = g_esp;
    /* Uncontended critical sections: no fiber switch possible, so no register block copy (ngb_rt.h). */
    if ((ordinal == 277u || ordinal == 294u) && ngb_rt_kernel_fast(ordinal, &r)) {
        g_esp = r.esp;
        return;
    }
    RecompRegs saved = g_regs;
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
void ngb_rt_regs_save(void *dst)
{
    NGB_RT_NOT_IN_MMIO("ngb_rt_regs_save");
    memcpy(dst, &g_regs, sizeof(RecompRegs));
}
void ngb_rt_regs_load(const void *src)
{
    NGB_RT_NOT_IN_MMIO("ngb_rt_regs_load");
    memcpy(&g_regs, src, sizeof(RecompRegs));
}

/* ---- entering guest code from the host (thread start routines, DPCs, timer callbacks; ADR 0023) ----
 * Fresh register state on a guest stack: esp and the fs: base from the caller, x87 control word at the x86 reset
 * default 0x037F (extended precision, all exceptions masked; Intel SDM vol. 1 8.1.5), direction flag clear. The
 * arguments are pushed right to left with a 0 return address (stdcall callee pops them). The caller's registers
 * are restored afterwards, so a DPC run inside another thread's kernel call leaves that thread's state intact. */
uint32_t ngb_rt_enter(uint32_t routine, uint32_t esp, uint32_t fs_base, const uint32_t *args, uint32_t nargs)
{
    NGB_RT_NOT_IN_MMIO("guest code entered from the host (ngb_rt_enter)");
    RecompRegs saved = g_regs;
    recomp_func_t fn = recomp_lookup_manual(routine);
    if (fn == ngb_rt_kernel_trampoline) fn = 0; /* the manual tier's cache also answers kernel VAs; not here */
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
    NGB_RT_NOT_IN_MMIO("ngb_rt_gpr_get");
    out[0] = g_eax; out[1] = g_ecx; out[2] = g_edx; out[3] = g_esp;
    out[4] = g_ebx; out[5] = g_esi; out[6] = g_edi; out[7] = g_ebp;
}
void ngb_rt_gpr_set(const uint32_t in[8])
{
    NGB_RT_NOT_IN_MMIO("ngb_rt_gpr_set");
    g_eax = in[0]; g_ecx = in[1]; g_edx = in[2]; g_esp = in[3];
    g_ebx = in[4]; g_esi = in[5]; g_edi = in[6]; g_ebp = in[7];
}
/* The eight general registers in place, for callers that would otherwise copy them in and out around every call
 * (the movie kernels' hooks, ngb_mv.hpp): a pointer to eax when the block holds them contiguously in the order above
 * (else 0). *stable is 1 when the block is a plain global (NGB_GLOBAL_REGS), so the pointer may be kept. */
uint32_t *ngb_rt_gpr_block(int *stable)
{
    uint32_t *b = &g_eax;
    const int ok = &g_ecx == b + 1 && &g_edx == b + 2 && &g_esp == b + 3 && &g_ebx == b + 4 && &g_esi == b + 5 &&
                   &g_edi == b + 6 && &g_ebp == b + 7;
    if (stable) *stable = NGB_GLOBAL_REGS ? 1 : 0;
    return ok ? b : 0;
}
uint32_t ngb_rt_fp_control_word(void)
{
#ifdef g_fp_control_word
    return g_fp_control_word;
#else
    return 0x037Fu; /* a register block without an x87 control word: the reset default */
#endif
}
/* The register block's x87 state and SEH frame slot, for native hooks that take or leave x87 values (ngb_hk.cpp). */
int ngb_rt_x87_view(ngb_rt_x87 *v)
{
#if defined(g_fp_stack) && defined(g_fp_top) && defined(g_fp_control_word) && defined(g_seh_ebp)
    v->stack = g_fp_stack;
    v->top = &g_fp_top;
    v->control = &g_fp_control_word;
    v->seh_ebp = &g_seh_ebp;
    return sizeof g_fp_stack == 8 * sizeof(double) && sizeof g_fp_top == sizeof(int) &&
           sizeof g_fp_control_word == sizeof(uint16_t) && sizeof g_seh_ebp == sizeof(uint32_t);
#else
    (void)v;
    return 0; /* a register block without them (the CI fixture): hooks that need them decline */
#endif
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
    NGB_RT_NOT_IN_MMIO("guest code entered from the host (ngb_rt_jump)");
    RecompRegs saved = g_regs;
    recomp_func_t fn = recomp_lookup_manual(routine);
    if (fn == ngb_rt_kernel_trampoline) fn = 0; /* the manual tier's cache also answers kernel VAs; not here */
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
 * Small (hooks.json lists tens of entries), so a linear scan.
 *
 * Every RECOMP_ICALL* site and ngb_rt_enter ask this tier first, then the generated dispatch (a binary search over
 * every translated function, about 14 dependent compares for this title), then the kernel tier. So this is also where
 * an indirect-call cache goes without touching generated code (ADR 0022) or the 8-bytes-per-guest-code-byte flat table
 * of recomp_dispatch_init (≈ 115 MB for the title, too much on the Switch): a direct-mapped cache of resolved
 * targets, 4096 entries (64 KiB), filled from the generated dispatch and from the kernel tier. The result is the one
 * the later tiers would return, so call behaviour is unchanged; misses (no function) are not cached and keep the old
 * path. Gameplay makes ≈ 1,100-1,300 indirect calls per frame, a third of them kernel thunks that paid a full failed
 * search each (docs/perf/FRAME_BUDGET.md, "Gameplay"). One host thread runs guest code (plain globals, ADR 0009 B4).
 * NGB_RT_ICALL_CACHE=0 at build time (local A/B) turns it off. */
#ifndef NGB_RT_ICALL_CACHE
#define NGB_RT_ICALL_CACHE 1
#endif
#if NGB_RT_ICALL_CACHE
#define NGB_ICACHE_BITS 12u
static struct {
    uint32_t va;
    uint32_t kernel_ordinal; /* nonzero: the kernel trampoline, with this ordinal */
    recomp_func_t fn;
} s_icache[1u << NGB_ICACHE_BITS];
#endif

recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
#if NGB_RT_ICALL_CACHE
    /* The cache first: it only ever holds what the tiers below returned for that VA (a hooked VA's entry is the hook
     * table's wrapper), so the answer is the same and a hooked target no longer pays the table scan per call. */
    const uint32_t slot = (xbox_va * 0x9E3779B1u) >> (32u - NGB_ICACHE_BITS);
    if (s_icache[slot].va == xbox_va && s_icache[slot].fn) {
        if (s_icache[slot].kernel_ordinal) s_kernel_ordinal = s_icache[slot].kernel_ordinal;
        return s_icache[slot].fn;
    }
#endif
    for (unsigned i = 0; i < ngb_hook_count; ++i)
        if (ngb_hook_table[i].va == xbox_va) {
#if NGB_RT_ICALL_CACHE
            s_icache[slot].va = xbox_va;
            s_icache[slot].kernel_ordinal = 0;
            s_icache[slot].fn = ngb_hook_table[i].fn;
#endif
            return ngb_hook_table[i].fn;
        }
#if NGB_RT_ICALL_CACHE
    recomp_func_t fn = recomp_lookup(xbox_va);
    uint32_t ordinal = 0;
    if (!fn && ngb_rt_kernel_ordinal(xbox_va, &ordinal) && ordinal) fn = recomp_lookup_kernel(xbox_va);
    if (fn) {
        s_icache[slot].va = xbox_va;
        s_icache[slot].kernel_ordinal = ordinal;
        s_icache[slot].fn = fn;
    }
    return fn;
#else
    return 0;
#endif
}

/* ---- data.json names (gen/hooks_table.c since hooksplit VERSION 3; none otherwise) ----
 * ELF (Switch, Linux): weak references with the generated table's own type, so an LTO build (the Switch NRO, the PGO
 * arms) sees one declaration (a weak one-entry default here was a -Wlto-type-mismatch against hooks_table.c's
 * ngb_data_table[N], and its [1] bound let the optimiser stop the lookup after the first entry). Without
 * hooks_table.c both resolve to 0. Mach-O has no undefined weak data without -U, and the macOS harness is not LTO
 * built, so it keeps the empty weak default. */
#if defined(__APPLE__)
__attribute__((weak)) const ngb_data_entry ngb_data_table[1] = {{0u, 0}};
__attribute__((weak)) const unsigned ngb_data_count = 0u;
#else
extern const ngb_data_entry ngb_data_table[] __attribute__((weak));
extern const unsigned ngb_data_count __attribute__((weak));
#endif

int ngb_rt_data_va(const char *name, uint32_t *va)
{
    /* weak: read through volatile pointers, never folded to a default; either may be 0 without hooks_table.c */
    const unsigned *const volatile count = &ngb_data_count;
    const ngb_data_entry *const volatile table = ngb_data_table;
    const unsigned *c = count;
    const ngb_data_entry *t = table;
    if (!c || !t) return 0;
    const unsigned n = *c;
    for (unsigned i = 0; name && i < n; ++i)
        if (t[i].name && strcmp(t[i].name, name) == 0) {
            if (va) *va = t[i].va;
            return 1;
        }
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
