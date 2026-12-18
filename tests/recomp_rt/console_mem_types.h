/* SPDX-License-Identifier: GPL-3.0-or-later
 * Minimal synthetic stand-in for the generated types header (ours, no lifted code), in the toolkit's macro shape, for
 * test_console_mem.c: the console memory layout of ngb_gen_prelude.h (NGB_CONSOLE_MEM). */
#ifndef NGB_CONSOLE_MEM_TYPES_H
#define NGB_CONSOLE_MEM_TYPES_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
extern ptrdiff_t g_xbox_mem_offset;
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)
#define MEM8(addr)   (*(volatile uint8_t  *)XBOX_PTR(addr))
#define MEM16(addr)  (*(volatile uint16_t *)XBOX_PTR(addr))
#define MEM32(addr)  (*(volatile uint32_t *)XBOX_PTR(addr))
#define PUSH32(sp, val) do { uint32_t _pv = (uint32_t)(val); (sp) -= 4; MEM32(sp) = _pv; } while (0)
#define POP32(sp, dst) do { (dst) = MEM32(sp); (sp) += 4; } while (0)
#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx { uint32_t ud[2]; uint64_t q; } RecompMmx;
#endif
static inline RecompMmx MMX_MEM(uint32_t addr) { RecompMmx r; memcpy(&r, (const void *)XBOX_PTR(addr), 8); return r; }
static inline void MMX_STORE(uint32_t addr, RecompMmx v) { memcpy((void *)XBOX_PTR(addr), &v, 8); }
/* x87 precision control in the toolkit's shape (our own reference: round to a 24-bit significand, keeping the
 * exponent range: a float cast inside float's normal range, frexp/ldexp outside it). */
#include <math.h>
extern uint32_t g_fp_control_word;
static inline double recomp_fp_round24(double x) {
    double ax = fabs(x);
    int e;
    if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) || ax == 0.0 || x != x || ax == INFINITY)
        return (double)(float)x;
    x = frexp(x, &e);
    return ldexp((double)(float)x, e);
}
#define RECOMP_FP_PC(x) ((g_fp_control_word & 0x300u) ? (double)(x) : recomp_fp_round24(x))
#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
typedef union RecompXmm { float f[4]; double d[2]; uint32_t u[4]; int32_t i[4]; uint64_t q[2]; } RecompXmm;
#endif
#endif
