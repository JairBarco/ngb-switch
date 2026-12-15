/* Preprocessor generator for synthetic call graphs: expands a macro M(n) for n = 000..7ff
 * (2048 hex-named "guest functions"). No Python is needed at build time, so the Switch build in
 * the devkitA64 image works the same way.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * (This file was written by a small script, by hand-unrolling digits; it is not game-derived.) */
#ifndef NGB_CG_GEN_H
#define NGB_CG_GEN_H

#define CG_N 2048u
/* Synthetic guest code address of function index i (spread over ~3 MB, slightly irregular). */
#define CG_GADDR(i) (GA_CODE_BASE + (uint32_t)(i) * GA_CODE_STRIDE + (((uint32_t)(i) * 7u) & 3u) * 4u)

#define CG_D16(M, P_, Q_) M(P_##Q_##0) M(P_##Q_##1) M(P_##Q_##2) M(P_##Q_##3) M(P_##Q_##4) M(P_##Q_##5) M(P_##Q_##6) M(P_##Q_##7) M(P_##Q_##8) M(P_##Q_##9) M(P_##Q_##a) M(P_##Q_##b) M(P_##Q_##c) M(P_##Q_##d) M(P_##Q_##e) M(P_##Q_##f)
#define CG_D256(M, P_) CG_D16(M, P_, 0) CG_D16(M, P_, 1) CG_D16(M, P_, 2) CG_D16(M, P_, 3) CG_D16(M, P_, 4) CG_D16(M, P_, 5) CG_D16(M, P_, 6) CG_D16(M, P_, 7) CG_D16(M, P_, 8) CG_D16(M, P_, 9) CG_D16(M, P_, a) CG_D16(M, P_, b) CG_D16(M, P_, c) CG_D16(M, P_, d) CG_D16(M, P_, e) CG_D16(M, P_, f)
#define CG_ALL(M) CG_D256(M, 0) CG_D256(M, 1) CG_D256(M, 2) CG_D256(M, 3) CG_D256(M, 4) CG_D256(M, 5) CG_D256(M, 6) CG_D256(M, 7)
#define CG_PART0(M) CG_D256(M, 0) CG_D256(M, 1)
#define CG_PART1(M) CG_D256(M, 2) CG_D256(M, 3)
#define CG_PART2(M) CG_D256(M, 4) CG_D256(M, 5)
#define CG_PART3(M) CG_D256(M, 6) CG_D256(M, 7)

#endif
