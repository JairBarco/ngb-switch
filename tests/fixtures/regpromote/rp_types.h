/* SPDX-License-Identifier: GPL-3.0-or-later
 * Synthetic lifted-style header for the register-promotion differential test (tools/tests/test_regpromote.py,
 * ADR 0030 item 5). Written by hand from the shape of generated code (register macros over one global block,
 * guest memory macros, call macros, the x87 stack); no toolkit code and no game data. The interface is the subset
 * the pass and the prelude rely on, plus call macros that reach registers behind the pass's back (as the real ones
 * do), so a missed sync point changes the result. */
#ifndef RP_TYPES_H
#define RP_TYPES_H
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef union RecompXmm {
    float f[4];
    double d[2];
    uint32_t u[4];
    int32_t i[4];
    uint64_t q[2];
} RecompXmm;
#define RECOMP_XMM_DEFINED
typedef union RecompMmx {
    int8_t b[8];
    uint8_t ub[8];
    int16_t w[4];
    uint16_t uw[4];
    int32_t d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#define RECOMP_MMX_DEFINED
typedef struct RecompRegs {
    uint32_t r_eax, r_ecx, r_edx, r_esp, r_ebx, r_esi, r_edi, r_ebp;
    uint32_t r_seh_ebp;
    int r_df;
    int r_fp_top, r_fp_cmp;
    uint16_t r_fp_control_word, r_fp_cc;
    double r_fp_stack[8];
    RecompXmm r_xmm0, r_xmm1, r_xmm2, r_xmm3, r_xmm4, r_xmm5, r_xmm6, r_xmm7;
    RecompMmx r_mm0, r_mm1, r_mm2, r_mm3, r_mm4, r_mm5, r_mm6, r_mm7;
} RecompRegs;
extern RecompRegs g_regs;
#define RECOMP_REGS g_regs
#define g_eax (RECOMP_REGS.r_eax)
#define g_ecx (RECOMP_REGS.r_ecx)
#define g_edx (RECOMP_REGS.r_edx)
#define g_esp (RECOMP_REGS.r_esp)
#define g_ebx (RECOMP_REGS.r_ebx)
#define g_esi (RECOMP_REGS.r_esi)
#define g_edi (RECOMP_REGS.r_edi)
#define g_ebp (RECOMP_REGS.r_ebp)
#define g_seh_ebp (RECOMP_REGS.r_seh_ebp)
#define g_df (RECOMP_REGS.r_df)
#define g_fp_top (RECOMP_REGS.r_fp_top)
#define g_fp_cmp (RECOMP_REGS.r_fp_cmp)
#define g_fp_cc (RECOMP_REGS.r_fp_cc)
#define g_fp_control_word (RECOMP_REGS.r_fp_control_word)
#define g_fp_stack (RECOMP_REGS.r_fp_stack)
#define g_xmm0 (RECOMP_REGS.r_xmm0)
#define g_xmm1 (RECOMP_REGS.r_xmm1)
#define g_xmm2 (RECOMP_REGS.r_xmm2)
#define g_xmm3 (RECOMP_REGS.r_xmm3)
#define g_xmm4 (RECOMP_REGS.r_xmm4)
#define g_xmm5 (RECOMP_REGS.r_xmm5)
#define g_xmm6 (RECOMP_REGS.r_xmm6)
#define g_xmm7 (RECOMP_REGS.r_xmm7)
#define g_mm0 (RECOMP_REGS.r_mm0)
#define g_mm1 (RECOMP_REGS.r_mm1)
#define g_mm2 (RECOMP_REGS.r_mm2)
#define g_mm3 (RECOMP_REGS.r_mm3)
#define g_mm4 (RECOMP_REGS.r_mm4)
#define g_mm5 (RECOMP_REGS.r_mm5)
#define g_mm6 (RECOMP_REGS.r_mm6)
#define g_mm7 (RECOMP_REGS.r_mm7)

typedef void (*recomp_func_t)(void);
extern ptrdiff_t g_xbox_mem_offset;
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)
#define MEM8(addr) (*(volatile uint8_t *)XBOX_PTR(addr))
#define MEM16(addr) (*(volatile uint16_t *)XBOX_PTR(addr))
#define MEM32(addr) (*(volatile uint32_t *)XBOX_PTR(addr))
#define SMEM16(addr) (*(volatile int16_t *)XBOX_PTR(addr))
#define SMEM32(addr) (*(volatile int32_t *)XBOX_PTR(addr))
#define MEMF(addr) (*(volatile float *)XBOX_PTR(addr))
#define MEMD(addr) (*(volatile double *)XBOX_PTR(addr))
#define PUSH32(sp, val) do { uint32_t _pv = (uint32_t)(val); (sp) -= 4; MEM32(sp) = _pv; } while (0)
#define POP32(sp, dst) do { (dst) = MEM32(sp); (sp) += 4; } while (0)
#define LO8(r) ((uint8_t)((r) & 0xFF))
#define SET_LO8(r, v) ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
#define SET_LO16(r, v) ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))
#define CMP_EQ(a, b) ((uint32_t)(a) == (uint32_t)(b))
#define CMP_NE(a, b) ((uint32_t)(a) != (uint32_t)(b))
#define CMP_B(a, b) ((uint32_t)(a) < (uint32_t)(b))
#define CMP_L(a, b) ((int32_t)(a) < (int32_t)(b))
static inline int recomp_parity8(uint32_t x) { x &= 0xFFu; x ^= x >> 4; x ^= x >> 2; x ^= x >> 1; return (int)(~x & 1u); }
#define RECOMP_PARITY8(x) recomp_parity8((uint32_t)(x))
#define RECOMP_FP_PC(x) ((g_fp_control_word & 0x300u) ? (double)(x) : (double)(float)(x))
#define RECOMP_FCMP(a, b) (((a) != (a) || (b) != (b)) ? 2 : (a) < (b) ? -1 : (a) > (b) ? 1 : 0)
#define RECOMP_FCMP_CC(c) ((uint16_t)((c) == 2 ? 0x4500u : (c) < 0 ? 0x0100u : (c) > 0 ? 0u : 0x4000u))
static inline int32_t recomp_fist32(double v)
{
    double r = trunc(v);
    if (!(r >= -2147483648.0 && r < 2147483648.0)) return INT32_MIN;
    return (int32_t)r;
}

/* Packed helpers: the x86 reference of ngb_gen_sse.h, by value (as a generated header's helpers are). */
#include "ngb_gen_sse.h"
static inline RecompXmm XMM_ZERO(void) { return ngb_v2x(ngb_v_zero()); }
static inline RecompXmm XMM_SCALAR(float f) { return ngb_v2x(ngb_v_scalar(f)); }
static inline RecompXmm XMM_MEM(uint32_t a) { return ngb_v2x(ngb_v_mem(a)); }
static inline void XMM_STORE(uint32_t a, RecompXmm v) { ngb_v_store(a, ngb_x2v(v)); }
static inline RecompXmm XMM_ADD(RecompXmm a, RecompXmm b) { return ngb_v2x(ngb_sse_slow2(NGB_SSE_ADD, ngb_x2v(a), ngb_x2v(b))); }
static inline RecompXmm XMM_SUB(RecompXmm a, RecompXmm b) { return ngb_v2x(ngb_sse_slow2(NGB_SSE_SUB, ngb_x2v(a), ngb_x2v(b))); }
static inline RecompXmm XMM_MUL(RecompXmm a, RecompXmm b) { return ngb_v2x(ngb_sse_slow2(NGB_SSE_MUL, ngb_x2v(a), ngb_x2v(b))); }
static inline RecompXmm XMM_MIN(RecompXmm a, RecompXmm b) { return ngb_v2x(ngb_sse_slow2(NGB_SSE_MIN, ngb_x2v(a), ngb_x2v(b))); }
static inline RecompXmm XMM_SHUFFLE(RecompXmm a, RecompXmm b, uint32_t imm) { return ngb_v2x(ngb_v_shuffle(ngb_x2v(a), ngb_x2v(b), imm)); }
static inline RecompXmm XMM_UNPACK_LOW(RecompXmm a, RecompXmm b) { return ngb_v2x(ngb_v_unpack_low(ngb_x2v(a), ngb_x2v(b))); }
static inline RecompXmm XMM_CMP_PRED(RecompXmm a, RecompXmm b, int p) { return ngb_v2x(ngb_sse_slow_cmp(ngb_x2v(a), ngb_x2v(b), p)); }
static inline uint32_t XMM_MOVEMASK(RecompXmm a) { return ngb_v_movemask(ngb_x2v(a)); }
static inline void recomp_xmm_load_half(RecompXmm *dst, uint32_t addr, int high)
{
    dst->u[high * 2] = MEM32(addr);
    dst->u[high * 2 + 1] = MEM32(addr + 4);
}
#define XMM_LOAD_LOW(dst, addr) recomp_xmm_load_half(&(dst), (addr), 0)
#define XMM_LOAD_HIGH(dst, addr) recomp_xmm_load_half(&(dst), (addr), 1)

/* MMX: value-in, value-out lane loops (the shape of the generated header's portable helpers, written here). On
 * AArch64 the prelude renames the ones ngb_gen_mmx.h provides and uses its NEON forms instead. */
static inline RecompMmx MMX_MEM(uint32_t a) { RecompMmx r; memcpy(&r, (const void *)XBOX_PTR(a), 8); return r; }
static inline void MMX_STORE(uint32_t a, RecompMmx v) { memcpy((void *)XBOX_PTR(a), &v, 8); }
static inline RecompMmx MMX_FROM32(uint32_t v) { RecompMmx r; r.q = v; return r; }
static inline uint32_t MMX_PEXTRW(RecompMmx a, uint32_t i) { return a.uw[i & 3u]; }
#define RP_MMX2(NAME, N, F, EXPR) \
    static inline RecompMmx NAME(RecompMmx a, RecompMmx b) { RecompMmx r; int i; \
        for (i = 0; i < (N); i++) r.F[i] = (EXPR); return r; }
RP_MMX2(MMX_PADDW, 4, uw, (uint16_t)(a.uw[i] + b.uw[i]))
RP_MMX2(MMX_PAVGB, 8, ub, (uint8_t)((a.ub[i] + b.ub[i] + 1) >> 1))
RP_MMX2(MMX_PADDUSW, 4, uw, (uint16_t)(a.uw[i] + b.uw[i] > 0xFFFF ? 0xFFFF : a.uw[i] + b.uw[i]))
RP_MMX2(MMX_PMULLW, 4, w, (int16_t)(a.w[i] * b.w[i]))
RP_MMX2(MMX_PUNPCKLBW, 8, ub, (i & 1) ? b.ub[i >> 1] : a.ub[i >> 1])
static inline RecompMmx MMX_PACKUSWB(RecompMmx a, RecompMmx b)
{
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.ub[i] = (uint8_t)(a.w[i] < 0 ? 0 : a.w[i] > 255 ? 255 : a.w[i]);
    for (i = 0; i < 4; i++) r.ub[i + 4] = (uint8_t)(b.w[i] < 0 ? 0 : b.w[i] > 255 ? 255 : b.w[i]);
    return r;
}
static inline RecompMmx MMX_PSRAW(RecompMmx a, uint64_t c)
{
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.w[i] = (int16_t)(a.w[i] >> (c > 15 ? 15 : c));
    return r;
}

/* Calls: the callee runs with the register block, so the caller must have published, and must reload after. */
recomp_func_t rp_lookup(uint32_t va);
void recomp_unimpl(const char *text, uint32_t va);
void recomp_spin_pause(uint32_t va);
#define RECOMP_ABI_CALL(va, fn) (fn)()
#define RECOMP_ICALL_SAFE_AT(target, saved_esp, site) do { recomp_func_t _fn = rp_lookup(target); \
    if (_fn) _fn(); else { g_esp = (saved_esp); eax = 0; } } while (0)
#define RECOMP_ITAIL(target) do { recomp_func_t _fn = rp_lookup(target); if (_fn) _fn(); else { g_esp += 4; } } while (0)
#define RECOMP_UNIMPL(text, va) recomp_unimpl((text), (va))
#define RECOMP_SPIN(va) do { recomp_spin_pause(va); } while (0)
#define RECOMP_ENTRY(va) do { } while (0)

#ifdef RECOMP_GENERATED_CODE
#define eax g_eax
#define ecx g_ecx
#define edx g_edx
#define esp g_esp
#define ebx g_ebx
#define esi g_esi
#define edi g_edi
#define xmm0 g_xmm0
#define xmm1 g_xmm1
#define xmm2 g_xmm2
#define xmm3 g_xmm3
#define xmm4 g_xmm4
#define xmm5 g_xmm5
#define xmm6 g_xmm6
#define xmm7 g_xmm7
#define mm0 g_mm0
#define mm1 g_mm1
#define mm2 g_mm2
#define mm3 g_mm3
#define mm4 g_mm4
#define mm5 g_mm5
#define mm6 g_mm6
#define mm7 g_mm7
#endif
#endif
