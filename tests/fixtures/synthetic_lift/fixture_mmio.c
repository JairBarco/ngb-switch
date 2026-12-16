/* SPDX-License-Identifier: GPL-3.0-or-later
 * Synthetic lifted-style code after the post-lift MMIO classification (tools/ngbtool/mmioclassify.py), written by
 * hand for tests/recomp_rt/test_rt.cpp (TEST mmio_classified_accessors). tools/tests/test_mmio_classify.py checks
 * that the stage turns the plain accesses quoted in the comments into exactly these calls. Made-up addresses; no
 * lifted code. */
#define RECOMP_GENERATED_CODE
#include "fixture_types.h"

void fx_mmio_direct(void)
{
    ngb_mst32(0xFD000010u, (uint32_t)(g_eax));                              /* MEM32(0xFD000010u) = g_eax; */
    g_ecx = ngb_mld32(0xFD000014u);                                          /* g_ecx = MEM32(0xFD000014u); */
    ngb_mst8(0xFD000020u, (uint8_t)(ngb_mld8(0xFD000020u) | (0x80u)));       /* MEM8(0xFD000020u) |= 0x80u; */
    ngb_mst32(-50327552, (uint32_t)(g_eax ^ 1u));                            /* MEM32(-50327552) = g_eax ^ 1u; */
    g_edx = ngb_mld16(0xFD000040u);                                          /* g_edx = MEM16(0xFD000040u); */
}

void fx_mmio_guarded(void)
{
    ngb_gst32(g_esi + 4u, (uint32_t)(g_eax));                                /* MEM32(g_esi + 4u) = g_eax; */
    g_ebx = ngb_gld32(g_esi + 8u);                                           /* g_ebx = MEM32(g_esi + 8u); */
    ngb_gst32(0xFD000000u + g_edi, (uint32_t)(7u));                          /* MEM32(0xFD000000u + g_edi) = 7u; */
}

/* The guard the guarded accessors use (range compare by default), for the window-edge test. */
int fx_mmio_is(uint32_t a)
{
    return NGB_MMIO_IS(a) ? 1 : 0;
}
