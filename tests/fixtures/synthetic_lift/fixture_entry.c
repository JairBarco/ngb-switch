/* SPDX-License-Identifier: GPL-3.0-or-later
 * Synthetic (hand-written, no game code): two functions shaped like lifted ones, using the hooks that
 * src/recomp_rt/ngb_gen_prelude.h redefines (the game builds force-include it; so does src/recomp_rt/Makefile for
 * this fixture). test_rt checks the inline entry countdown and the spin pause interval through them. */
#include "fixture_types.h"

#ifndef RECOMP_ENTRY /* compiled without the prelude: plain functions */
#define RECOMP_ENTRY(va) ((void)(va))
#endif
#ifndef RECOMP_SPIN
#define RECOMP_SPIN(va) ((void)(va))
#endif

void fx_entry_fn(void)
{
    RECOMP_ENTRY(0x00011300u);
    g_eax += 1u;
}

void fx_spin_loop(void)
{
    /* ecx iterations of a busy-wait back edge */
    while (g_ecx != 0u) {
        RECOMP_SPIN(0x00011304u);
        g_ecx -= 1u;
    }
}
