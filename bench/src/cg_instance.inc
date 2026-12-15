/* Emit one instance of the 2048-function call graph: prototypes for all, a constant table (if
 * CG_CTAB is defined) and the definitions of part CG_PART (0..3) of the functions.
 * SPDX-License-Identifier: GPL-3.0-or-later */
CG_ALL(CG_PROTO)
#ifdef CG_CTAB
static cg_fn const CG_CTAB[CG_N] = {CG_ALL(CG_ADDR)};
#endif
#if CG_PART == 0
CG_PART0(CG_DEF)
#elif CG_PART == 1
CG_PART1(CG_DEF)
#elif CG_PART == 2
CG_PART2(CG_DEF)
#else
CG_PART3(CG_DEF)
#endif
