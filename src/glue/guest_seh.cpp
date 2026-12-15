// SPDX-License-Identifier: GPL-3.0-or-later
// Interface stub for guest SEH (guest_seh.h): records the call and fails loudly with STATUS_NOT_IMPLEMENTED.
// The real implementation lands with the recompiler's resume/capture hooks (ADR 0017, follow-up for recomp-engineer).
#include "guest_seh.h"

namespace {
const ngb_seh_hooks* g_hooks = nullptr;
const char* g_last = "";

uint32_t not_implemented(const char* what) {
    g_last = what;
    return NGB_STATUS_NOT_IMPLEMENTED;
}
}  // namespace

extern "C" {

const ngb_seh_hooks* ngb_seh_install(const ngb_seh_hooks* hooks) {
    const ngb_seh_hooks* prev = g_hooks;
    g_hooks = hooks;
    return prev;
}

uint32_t ngb_seh_raise(ngb_guest_ctx*, uint32_t, uint32_t) {
    return not_implemented("ngb_seh_raise (RtlRaiseException): guest SEH dispatch is not implemented yet");
}

uint32_t ngb_seh_unwind(ngb_guest_ctx*, uint32_t, uint32_t, uint32_t, uint32_t) {
    return not_implemented("ngb_seh_unwind (RtlUnwind): guest SEH unwinding is not implemented yet");
}

uint32_t ngb_seh_capture_context(ngb_guest_ctx* ctx, uint32_t context_va) {
    if (g_hooks && g_hooks->capture && ctx) {
        g_hooks->capture(ctx, context_va);
        g_last = "";
        return 0;
    }
    return not_implemented("ngb_seh_capture_context (RtlCaptureContext): no recompiler capture hook installed");
}

const char* ngb_seh_last_error(void) { return g_last; }

}  // extern "C"
