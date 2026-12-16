/* SPDX-License-Identifier: GPL-3.0-or-later
 * Synthetic lifted-style header for the devirtualisation differential test (tools/tests/test_devirt.py, ADR 0030
 * item d). It reuses the register-promotion fixture (register block, guest memory, helpers) and replaces the two
 * indirect-call macros with the generic dispatch's shape, written by hand from the generated code's behaviour (no
 * toolkit code, no game data): a code-range check that skips non-code targets with esp restored and eax = 0, a
 * lookup in the generated dispatch table (recomp_dispatch.c, binary search), then the kernel tier, and a miss that
 * also skips the call. dv_generic() counts every generic dispatch, which the test reads to see the arms fire. */
#ifndef DV_TYPES_H
#define DV_TYPES_H
#include "rp_types.h"

extern uint32_t g_xbox_code_lo, g_xbox_code_hi;
recomp_func_t recomp_lookup(uint32_t va);      /* the synthetic recomp_dispatch.c */
recomp_func_t dv_lookup_kernel(uint32_t va);   /* the driver: kernel thunks at 0xFE000000 and up */
void dv_miss(uint32_t kind, uint32_t va);
void dv_generic(uint32_t kind);
#define DV_IS_CODE(va) ((va) >= 0xFE000000u || g_xbox_code_hi == 0u || ((va) >= g_xbox_code_lo && (va) < g_xbox_code_hi))

#undef RECOMP_ICALL_SAFE_AT
#undef RECOMP_ITAIL
#define RECOMP_ICALL_SAFE_AT(xbox_va, saved_esp, site) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    dv_generic(1u); \
    if (!DV_IS_CODE(_va)) { dv_miss(1u, _va); g_esp = (saved_esp); eax = 0; break; } \
    recomp_func_t _fn = recomp_lookup(_va); \
    if (!_fn) _fn = dv_lookup_kernel(_va); \
    if (_fn) { RECOMP_ABI_CALL(_va, _fn); } \
    else { dv_miss(2u, _va); g_esp = (saved_esp); eax = 0; } \
} while (0)
#define RECOMP_ITAIL(xbox_va) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    dv_generic(2u); \
    recomp_func_t _fn = recomp_lookup(_va); \
    if (!_fn) _fn = dv_lookup_kernel(_va); \
    if (_fn) { RECOMP_ABI_CALL(_va, _fn); } \
    else { dv_miss(3u, _va); g_esp += 4; g_eax = 0; } \
} while (0)

#endif
