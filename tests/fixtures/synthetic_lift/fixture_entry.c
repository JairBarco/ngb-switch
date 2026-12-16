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

/* Named VAs: a literal address argument to the entry hook is a lifted-code marker for scripts/check-no-game-data.sh. */
#define FX_VA_ENTRY_FN 0x00011300u
#define FX_VA_SPIN_LOOP 0x00011304u

void fx_entry_fn(void)
{
    RECOMP_ENTRY(FX_VA_ENTRY_FN);
    g_eax += 1u;
}

void fx_spin_loop(void)
{
    /* ecx iterations of a busy-wait back edge */
    while (g_ecx != 0u) {
        RECOMP_SPIN(FX_VA_SPIN_LOOP);
        g_ecx -= 1u;
    }
}
