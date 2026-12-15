/* SPDX-License-Identifier: GPL-3.0-or-later
 * Guest structured exception handling (x86 SEH): the interface between the kernel shim's RtlUnwind /
 * RtlRaiseException / ExRaiseException / RtlCaptureContext exports (TRACE today, KERNEL_SHIM.md section 3) and the
 * recompiler, which alone knows how to resume recompiled code at a guest address. INTERFACE STUB ONLY (ADR 0017):
 * nothing here is wired to an export yet, and the default implementation fails loudly. No game code.
 *
 * Guest model (NT x86, frame-based; the exception record and context layouts are the NT ones, nxdk xboxkrnl.h, CC0,
 * unverified for this title):
 *   - each guest thread has an SEH chain whose head is NT_TIB.ExceptionList at fs:[0] (ngb_guest_ctx.fs_base + 0);
 *     a registration record is {Next (VA), Handler (VA)} on the guest stack; 0xFFFFFFFF ends the chain;
 *   - a handler is a guest function: EXCEPTION_DISPOSITION Handler(ExceptionRecord, EstablisherFrame, ContextRecord,
 *     DispatcherContext), called through IGuestCalls with the thread's own context;
 *   - MSVC's __except_handler3 (the usual handler in Xbox titles, unverified for this one) calls RtlUnwind itself and
 *     then jumps to the __except block: that jump is the one thing C cannot do, hence ngb_seh_hooks.resume.
 *
 * Contract the recompiler must implement (ngb_seh_hooks), and what the runtime promises in return:
 *
 *   resume(ctx, target_frame, target_ip, eax)
 *       Transfer control to guest address target_ip with esp/ebp restored for the frame registered at target_frame,
 *       eax = eax, discarding every host frame of recompiled code above it on the current fiber. Never returns.
 *       Recompiler side: every guest address that can be a resume target (an __except body, a __finally return
 *       point) is a landing pad known at lift time; resume is a longjmp-like unwind to the host frame of the guest
 *       function that owns target_frame, then a dispatch on target_ip. Must not cross a fiber: frames of other guest
 *       threads are never touched. Host builds may implement it with a C++ exception; the Switch build has none
 *       (-fno-exceptions), so it must be setjmp/longjmp-based there.
 *   capture(ctx, context_va)
 *       Write the guest CONTEXT (CONTEXT_CONTROL | CONTEXT_INTEGER at least) of the caller into guest memory, from
 *       *ctx plus the live locals the recompiler spills at the call site (RtlCaptureContext).
 *
 *   ngb_seh_raise(ctx, record_va, context_va)            RtlRaiseException / ExRaiseException / hardware faults
 *       Walks the chain from fs:[0] calling handlers with ExceptionContinueSearch/ContinueExecution semantics
 *       (RtlDispatchException); on ContinueExecution, resume() at CONTEXT.Eip; if no handler takes it, the title
 *       crashes the way KeBugCheck does (diag.fatal with the exception code). Returns only for a continuable
 *       exception that a handler continued.
 *   ngb_seh_unwind(ctx, target_frame, target_ip, record_va, return_value)    RtlUnwind (std 16)
 *       Calls every handler between fs:[0] and target_frame with EXCEPTION_UNWINDING set in the record flags,
 *       unlinking each registration as it goes (fs:[0] = Next), then: target_frame == 0 means unwind to the end of
 *       the chain (exit unwind); target_ip == 0 means return to the caller of RtlUnwind with eax = return_value
 *       (the __except_handler3 case); otherwise resume(ctx, target_frame, target_ip, return_value).
 *       Status of each step: STATUS_INVALID_UNWIND_TARGET (0xC0000029) if target_frame is not on the chain,
 *       STATUS_BAD_STACK (0xC0000028) if a registration lies outside [stack_limit, stack_base).
 *
 * Threading: everything runs on the faulting guest thread's fiber; the scheduler may switch threads inside a handler
 * (it is ordinary guest code) and the chain is per thread, so nothing is shared.
 */
#ifndef NGB_GUEST_SEH_H
#define NGB_GUEST_SEH_H

#include <stdint.h>

#include "guest_context.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NGB_STATUS_NOT_IMPLEMENTED ((uint32_t)0xC0000002)
#define NGB_STATUS_BAD_STACK ((uint32_t)0xC0000028)
#define NGB_STATUS_INVALID_UNWIND_TARGET ((uint32_t)0xC0000029)
#define NGB_SEH_CHAIN_END 0xFFFFFFFFu
#define NGB_EXCEPTION_UNWINDING 0x2u
#define NGB_EXCEPTION_EXIT_UNWIND 0x4u

typedef struct ngb_seh_hooks {
    void (*resume)(ngb_guest_ctx* ctx, uint32_t target_frame, uint32_t target_ip, uint32_t eax); /* noreturn */
    void (*capture)(ngb_guest_ctx* ctx, uint32_t context_va);
} ngb_seh_hooks;

/* Installs the recompiler's hooks (NULL = none: every entry point below fails loudly). Returns the previous set. */
const ngb_seh_hooks* ngb_seh_install(const ngb_seh_hooks* hooks);

/* Entry points the shim's exports will call. Stub: they record the call and return NGB_STATUS_NOT_IMPLEMENTED
 * without touching guest memory or the chain; ngb_seh_last_error() then names the entry point. */
uint32_t ngb_seh_raise(ngb_guest_ctx* ctx, uint32_t record_va, uint32_t context_va);
uint32_t ngb_seh_unwind(ngb_guest_ctx* ctx, uint32_t target_frame, uint32_t target_ip, uint32_t record_va,
                        uint32_t return_value);
uint32_t ngb_seh_capture_context(ngb_guest_ctx* ctx, uint32_t context_va);
const char* ngb_seh_last_error(void);

#ifdef __cplusplus
}
#endif
#endif
