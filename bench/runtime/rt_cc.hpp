// SPDX-License-Identifier: GPL-3.0-or-later
// Lifted-code calling conventions (ADR 0021, R4): how a recompiled x86 function receives eax/ecx/edx/esp from its
// caller. The callees live in rt_cc_callee.cpp (a separate translation unit, noinline) so no variant is inlined,
// as in a 2.2M-line generated codebase without LTO. Synthetic shapes only; no game code.
#pragma once
#include <cstdint>

namespace rtcc {

struct Ctx {  // the part of ngb_guest_ctx (src/glue/guest_context.h) a call touches
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
};

extern Ctx* g_cur;                 // plain global current-context pointer (ADR 0017 / ADR 0009 B4)
extern thread_local Ctx t_ctx;     // TLS context (what ADR 0009 B4 forbids), reference only
extern uint8_t* g_base;            // guest memory base (guest stack lives there)

// Callee bodies: same arithmetic in every variant, one guest-stack read (the return marker) per call.
void callee_spill_global();                          // ADR 0017 contract: everything through *g_cur
void callee_spill_tls();                             // same, through TLS
void callee_ctx_param(Ctx* c);                       // context pointer passed as an argument (xboxrecomp-style)
uint64_t callee_args(uint32_t ecx, uint32_t edx, uint32_t esp);  // registers as C arguments, eax:edx returned

// Drivers: n lifted calls each; return a checksum that must be equal across variants.
uint32_t run_spill_global(long n, uint32_t sp);
uint32_t run_spill_tls(long n, uint32_t sp);
uint32_t run_ctx_param(long n, uint32_t sp);
uint32_t run_args(long n, uint32_t sp);

}  // namespace rtcc
