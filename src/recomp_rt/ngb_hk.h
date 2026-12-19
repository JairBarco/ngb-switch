/* SPDX-License-Identifier: GPL-3.0-or-later
 * Gameplay hot-function hooks (ngb_hk.cpp): the pure stages, with no guest or game knowledge, for the unit tests
 * (tests/recomp_rt/test_hk.cpp, gate G1). */
#ifndef NGB_HK_H
#define NGB_HK_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* x87 precision control "single" applied to a double: significand rounded to 24 bits, exponent range kept. */
double ngb_hk_round24(double x);
/* A 64-bit x87 integer store of x under control word `control` (rounding field), integer-indefinite when out of range. */
int64_t ngb_hk_fist64(double x, uint16_t control);

/* The C runtime's float-to-integer helper: x truncated toward zero as a signed 64-bit integer, computed the helper's
 * way (rounded with the control word, then corrected by one toward zero), with every intermediate the guest sees. */
typedef struct ngb_hk_ftol_out {
    int64_t result;       /* edx:eax */
    int64_t rounded;      /* the integer store */
    double rounded_d;     /* that integer reloaded on the x87 stack */
    double diff;          /* x - rounded after precision control (correction path) */
    uint32_t in_single;   /* single-precision bits of x */
    uint32_t diff_single; /* single-precision bits of diff (correction path) */
    uint32_t ecx;         /* ecx on return (correction path; unchanged otherwise) */
    bool corrected;       /* false when rounded is 0 or the integer-indefinite value */
} ngb_hk_ftol_out;
void ngb_hk_ftol(double x, uint16_t control, ngb_hk_ftol_out *o);

#ifdef __cplusplus
}
#endif
#endif
