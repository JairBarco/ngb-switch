/* K2 variant: guest registers pinned in callee-saved host registers x19-x25 (NX "private ABI"
 * idea, PERFORMANCE.md lever 3). GCC only: clang has no global register variables.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * The register declarations must precede every function definition in this file, so they come
 * before bench.h (which has static inline helpers). Callers must not expect x19-x25 to survive a
 * call into this file: k2_pinned_call (k2_regs.c) calls in through inline asm that marks them
 * clobbered. */
#include <stdint.h>
#if defined(__aarch64__) && defined(__GNUC__) && !defined(__clang__)
register uint64_t pin_eax __asm__("x19");
register uint64_t pin_ecx __asm__("x20");
register uint64_t pin_edx __asm__("x21");
register uint64_t pin_ebx __asm__("x22");
register uint64_t pin_ebp __asm__("x23");
register uint64_t pin_esi __asm__("x24");
register uint64_t pin_edi __asm__("x25");

#include "bench.h"

#define GMEM_STRATEGY 6
#include "gmem_select.inc"

#define K2_DECL
#define K2_LEAVE
#define K2_SYNC_OUT
#define K2_SYNC_IN
#define GET(r) ((uint32_t)pin_##r)
#define SET(r, v) (pin_##r = (uint32_t)(v))
#define K2_FN k2_pinned_entry
#define K2_INNER k2_pinned_inner
#include "k2_body.inc"
#else
typedef int k2_pinned_unused;
#endif
