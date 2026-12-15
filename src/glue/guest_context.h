/* SPDX-License-Identifier: GPL-3.0-or-later
 * Guest register-state placement (SCHEDULER.md section 9, open question S1; decided in ADR 0017, option "locals +
 * per-thread struct pointer swapped on switch").
 *
 * The recompiler keeps hot x86 registers (eax..edi inside one function) in C locals: they live in host registers or on
 * the fiber's host stack, so a fiber switch saves them for free. Everything that must survive across recompiled
 * functions or be visible to the kernel shim lives in one ngb_guest_ctx per guest thread, reached through the plain
 * global ngb_guest_cur (never TLS: ADR 0009 B4, BENCH_RESULTS.md K7). The scheduler's switch hook
 * (Config::on_switch_in) stores the incoming thread's context into ngb_guest_cur, so the cost is one indirect call and
 * one store per switch and nothing on the hot path. DPCs and timer callbacks run with their own context (a separate
 * guest stack), set and restored by the glue around each call.
 *
 * Rules for generated code (the contract recomp-engineer emits against):
 *   - spill the registers a callee or the shim may read (at least esp, and ecx/edx/eax for fastcall/stdcall thunks)
 *     into *ngb_guest_cur before a kernel call, and reload eax/edx (results) and esp after it;
 *   - never cache ngb_guest_cur across a preemption point (checkpoint or kernel call) in a register: reload it;
 *     a pointer obtained by a function for its own thread stays valid (contexts never move while the thread lives);
 *   - fs-relative accesses use fs_base (a per-thread NT_TIB/KPCR-like block in guest memory, see sched_adapter.hpp);
 *   - x87/SSE state that the recompiler keeps in memory goes in fpu[] (FXSAVE layout, 512 bytes, 16-aligned).
 */
#ifndef NGB_GUEST_CONTEXT_H
#define NGB_GUEST_CONTEXT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ngb_guest_ctx {
    /* General registers as last spilled by generated code (C locals hold the live values inside a function). */
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t eflags;
    /* Segment base for fs: guest VA of this thread's TIB block (ExceptionList at +0, StackBase +4, StackLimit +8,
     * Self +0x18, CurrentThread +0x28; KPCR-compatible offsets per nxdk xboxkrnl.h, unverified for this title). */
    uint32_t fs_base;
    /* Guest stack [stack_limit, stack_base) and the TLS block at its top (XAPI TlsDataSize, may be 0 bytes). */
    uint32_t stack_base, stack_limit, tls_base;
    uint32_t thread_object; /* guest VA of the KTHREAD-like object (KeGetCurrentThread), 0 for the DPC context */
    uint32_t thread_id;     /* scheduler handle (sched_iface thread id), 0 for the DPC context */
    uint32_t kind;          /* 0 = guest thread, 1 = DPC/timer/ISR context (dispatch context, shared stack) */
    uint32_t reserved[3];
    uint8_t fpu[512] __attribute__((aligned(16))); /* x87/MMX/SSE state kept in memory by the recompiler (FXSAVE) */
} ngb_guest_ctx;

/* The running guest thread's context; NULL outside guest code. Plain global on purpose (one guest CPU). */
extern ngb_guest_ctx* ngb_guest_cur;

#ifdef __cplusplus
}
#endif
#endif
