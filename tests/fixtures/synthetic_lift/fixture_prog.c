/* SPDX-License-Identifier: GPL-3.0-or-later
 * Hand-written synthetic "lifted-style" functions (see fixture_types.h). They use the guest register block, the
 * guest stack in guest memory and the indirect-call tiers the way generated code does. No game data. */
#include "fixture_types.h"

void fx_add(void)
{
    g_eax = FX_MEM32(g_esp + 4) + FX_MEM32(g_esp + 8);
    g_esp += 4 + 8; /* return address + two stdcall arguments */
}

void fx_call_add(void)
{
    FX_PUSH32(3);
    FX_PUSH32(2);
    FX_PUSH32(0x00011050u); /* return address inside this function's range */
    FX_ICALL(FX_VA_ADD);
    g_esp += 4; /* our own return */
}

void fx_kernel_call(void)
{
    uint32_t slot = g_ecx;
    FX_PUSH32(0x00011070u);
    FX_ICALL(FX_MEM32(slot));
    g_esp += 4;
}

void fx_hooked(void)
{
    g_eax = 0x600Du;
    g_esp += 4;
}

void fx_touch_services(void)
{
    uint32_t t = xbox_PortIn(0x8008u, 4);
    (void)t;
    xbox_PortOut(0x00C0u, 1u, 1);
    (void)xbox_PortIn(0x00C0u, 1);
    (void)xbox_ReadTimeStampCounter();
    recomp_unimpl("fixture: unknown op", 0x00011100u);
    recomp_unimpl("fixture: unknown op", 0x00011100u); /* second hit: counted, not logged again */
    recomp_spin_pause(0x00011104u);
    recomp_debug_service(2u, 0u);
    if (g_recomp_capture_va != 0u) (void)recomp_capture_entry(0x00011108u);
    /* a call to a VA with no function behind it, and one outside the code range */
    FX_PUSH32(0x0001110Cu);
    FX_ICALL(0x00011200u);
    FX_PUSH32(0x00011110u);
    FX_ICALL(0x00000010u);
    g_esp += 4;
}

/* Entry point of the boot test's synthetic XBE: one call through thunk slot 0 (no arguments), then one through
 * slot 1 with three stdcall arguments, then return. */
void fx_boot_entry(void)
{
    FX_PUSH32(0x00011150u);
    FX_ICALL(FX_MEM32(FX_VA_THUNKS));
    FX_PUSH32(3u);
    FX_PUSH32(2u);
    FX_PUSH32(1u);
    FX_PUSH32(0x00011160u);
    FX_ICALL(FX_MEM32(FX_VA_THUNKS + 4u));
    g_esp += 4 + 8; /* our own return (stdcall, two arguments) */
}

/* Fiber test (tests/recomp_rt/test_fibers.cpp). The wrapper has the shape apply-annotations writes for a hook with
 * fallback; the fallback here only pops `ret 4` and flags eax. */
int ngb_xapi_SwitchToFiber(void);
void fx_switch_to_fiber(void)
{
    if (!ngb_xapi_SwitchToFiber()) {
        g_eax = 0xBADu;
        g_esp += 8;
    }
}

/* Started by a `ret` into it: [esp] is the parameter block {counter, record to switch back to}. Counts, clobbers the
 * callee-saved registers, switches back, forever. */
void fx_fiber_start(void)
{
    uint32_t param = FX_MEM32(g_esp);
    for (;;) {
        FX_MEM32(param) += 1u;
        g_ebx = 0x5000u + FX_MEM32(param);
        g_esi = g_edi = g_ebp = 0x77u;
        FX_PUSH32(FX_MEM32(param + 4u));
        FX_PUSH32(0x000111C4u);
        fx_switch_to_fiber();
    }
}
