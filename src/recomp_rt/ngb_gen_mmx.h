/* SPDX-License-Identifier: GPL-3.0-or-later
 * MMX integer operations for lifted code on AArch64 (NEON), the MMX counterpart of ngb_gen_sse.h. Included by
 * ngb_gen_prelude.h after the generated types header, which must already have defined RecompMmx; the prelude renames
 * the toolkit's helpers out of the way first (they stay defined, unused), so nothing generated is edited (RECOMP-3).
 * Written from the instruction semantics in the Intel SDM (vol. 2, PADDB..PXOR, PACKSSWB, PUNPCKLBW, PSADBW, PMADDWD,
 * PMULHW, PAVGB, the PSLLW/PSRLW/PSRAW count rules); no toolkit code is copied.
 *
 * Why: on non-x86 hosts the toolkit's MMX helpers are lane-at-a-time loops over a union. The game's video decoder
 * (colour conversion, IDCT output packing, motion compensation averages) is MMX: one NEON instruction per MMX
 * instruction here, on the same 64-bit values.
 *
 * Exactness: every helper is the x86 result bit for bit (integer operations only, no rounding mode, no flags):
 *   - wrapping add/sub/mullo; signed and unsigned saturating add/sub (VQADD/VQSUB); PMULHW is the high half of the
 *     32-bit product (VMULL then a truncating narrow by 16); PAVGB/PAVGW are (a + b + 1) >> 1 without overflow
 *     (VRHADD); PMADDWD adds adjacent 32-bit products with wrap-around (VMULL + VPADD: -32768 * -32768 * 2 wraps to
 *     0x80000000 on both ISAs).
 *   - shifts take the whole 64-bit count: a logical shift by the lane width or more gives zero, an arithmetic one
 *     a full sign fill (count clamped to width - 1).
 *   - packs saturate each source word/dword (VQMOVN, VQMOVUN), first operand in the low half.
 * Checked against an independent scalar model on synthetic inputs, and that model against the processor's own MMX
 * semantics (SSE2 forms of the same instructions) on x86-64: tests/recomp_rt/test_mmx.c.
 *
 * Knob: NGB_MMX_NEON=0 keeps the toolkit's helpers (the prelude reads it). */
#ifndef NGB_GEN_MMX_H
#define NGB_GEN_MMX_H

#include <stdint.h>

#if defined(__aarch64__)
#include <arm_neon.h>

static inline uint8x8_t ngb_m_u8(RecompMmx x) { return vcreate_u8(x.q); }
static inline RecompMmx ngb_m_from_u8(uint8x8_t v) { RecompMmx r; r.q = vget_lane_u64(vreinterpret_u64_u8(v), 0); return r; }
#define NGB_M_U8(x) ngb_m_u8(x)
#define NGB_M_S8(x) vreinterpret_s8_u8(ngb_m_u8(x))
#define NGB_M_U16(x) vreinterpret_u16_u8(ngb_m_u8(x))
#define NGB_M_S16(x) vreinterpret_s16_u8(ngb_m_u8(x))
#define NGB_M_U32(x) vreinterpret_u32_u8(ngb_m_u8(x))
#define NGB_M_S32(x) vreinterpret_s32_u8(ngb_m_u8(x))
#define NGB_M_RU8(v) ngb_m_from_u8(v)
#define NGB_M_RS8(v) ngb_m_from_u8(vreinterpret_u8_s8(v))
#define NGB_M_RU16(v) ngb_m_from_u8(vreinterpret_u8_u16(v))
#define NGB_M_RS16(v) ngb_m_from_u8(vreinterpret_u8_s16(v))
#define NGB_M_RU32(v) ngb_m_from_u8(vreinterpret_u8_u32(v))
#define NGB_M_RS32(v) ngb_m_from_u8(vreinterpret_u8_s32(v))

#define NGB_M_BIN(name, R, A, op) \
    static inline RecompMmx name(RecompMmx a, RecompMmx b) { return R(op(A(a), A(b))); }
NGB_M_BIN(ngb_m_paddb, NGB_M_RU8, NGB_M_U8, vadd_u8)
NGB_M_BIN(ngb_m_paddw, NGB_M_RU16, NGB_M_U16, vadd_u16)
NGB_M_BIN(ngb_m_paddd, NGB_M_RU32, NGB_M_U32, vadd_u32)
NGB_M_BIN(ngb_m_psubb, NGB_M_RU8, NGB_M_U8, vsub_u8)
NGB_M_BIN(ngb_m_psubw, NGB_M_RU16, NGB_M_U16, vsub_u16)
NGB_M_BIN(ngb_m_psubd, NGB_M_RU32, NGB_M_U32, vsub_u32)
NGB_M_BIN(ngb_m_paddsb, NGB_M_RS8, NGB_M_S8, vqadd_s8)
NGB_M_BIN(ngb_m_paddsw, NGB_M_RS16, NGB_M_S16, vqadd_s16)
NGB_M_BIN(ngb_m_psubsb, NGB_M_RS8, NGB_M_S8, vqsub_s8)
NGB_M_BIN(ngb_m_psubsw, NGB_M_RS16, NGB_M_S16, vqsub_s16)
NGB_M_BIN(ngb_m_paddusb, NGB_M_RU8, NGB_M_U8, vqadd_u8)
NGB_M_BIN(ngb_m_paddusw, NGB_M_RU16, NGB_M_U16, vqadd_u16)
NGB_M_BIN(ngb_m_psubusb, NGB_M_RU8, NGB_M_U8, vqsub_u8)
NGB_M_BIN(ngb_m_psubusw, NGB_M_RU16, NGB_M_U16, vqsub_u16)
NGB_M_BIN(ngb_m_pmullw, NGB_M_RU16, NGB_M_U16, vmul_u16)
NGB_M_BIN(ngb_m_pavgb, NGB_M_RU8, NGB_M_U8, vrhadd_u8)
NGB_M_BIN(ngb_m_pavgw, NGB_M_RU16, NGB_M_U16, vrhadd_u16)
NGB_M_BIN(ngb_m_pminsw, NGB_M_RS16, NGB_M_S16, vmin_s16)
NGB_M_BIN(ngb_m_pmaxsw, NGB_M_RS16, NGB_M_S16, vmax_s16)
NGB_M_BIN(ngb_m_pcmpeqb, NGB_M_RU8, NGB_M_U8, vceq_u8)
NGB_M_BIN(ngb_m_pcmpeqw, NGB_M_RU16, NGB_M_U16, vceq_u16)
NGB_M_BIN(ngb_m_pcmpeqd, NGB_M_RU32, NGB_M_U32, vceq_u32)
NGB_M_BIN(ngb_m_pcmpgtb, NGB_M_RU8, NGB_M_S8, vcgt_s8)
NGB_M_BIN(ngb_m_pcmpgtw, NGB_M_RU16, NGB_M_S16, vcgt_s16)
NGB_M_BIN(ngb_m_pcmpgtd, NGB_M_RU32, NGB_M_S32, vcgt_s32)
NGB_M_BIN(ngb_m_punpcklbw, NGB_M_RU8, NGB_M_U8, vzip1_u8)
NGB_M_BIN(ngb_m_punpckhbw, NGB_M_RU8, NGB_M_U8, vzip2_u8)
NGB_M_BIN(ngb_m_punpcklwd, NGB_M_RU16, NGB_M_U16, vzip1_u16)
NGB_M_BIN(ngb_m_punpckhwd, NGB_M_RU16, NGB_M_U16, vzip2_u16)
NGB_M_BIN(ngb_m_punpckldq, NGB_M_RU32, NGB_M_U32, vzip1_u32)
NGB_M_BIN(ngb_m_punpckhdq, NGB_M_RU32, NGB_M_U32, vzip2_u32)
#undef NGB_M_BIN

static inline RecompMmx ngb_m_pmulhw(RecompMmx a, RecompMmx b)
{
    return NGB_M_RS16(vshrn_n_s32(vmull_s16(NGB_M_S16(a), NGB_M_S16(b)), 16));
}
static inline RecompMmx ngb_m_pmaddwd(RecompMmx a, RecompMmx b)
{
    int32x4_t p = vmull_s16(NGB_M_S16(a), NGB_M_S16(b));
    /* Wrap-around add of the pairs, as PMADDWD's single overflow case does (done in unsigned to keep C defined). */
    uint32x4_t u = vreinterpretq_u32_s32(p);
    return NGB_M_RU32(vpadd_u32(vget_low_u32(u), vget_high_u32(u)));
}
static inline RecompMmx ngb_m_packsswb(RecompMmx a, RecompMmx b)
{
    return NGB_M_RS8(vqmovn_s16(vcombine_s16(NGB_M_S16(a), NGB_M_S16(b))));
}
static inline RecompMmx ngb_m_packuswb(RecompMmx a, RecompMmx b)
{
    return NGB_M_RU8(vqmovun_s16(vcombine_s16(NGB_M_S16(a), NGB_M_S16(b))));
}
static inline RecompMmx ngb_m_packssdw(RecompMmx a, RecompMmx b)
{
    return NGB_M_RS16(vqmovn_s32(vcombine_s32(NGB_M_S32(a), NGB_M_S32(b))));
}
static inline RecompMmx ngb_m_psadbw(RecompMmx a, RecompMmx b)
{
    RecompMmx r;
    r.q = (uint64_t)vaddlv_u8(vabd_u8(NGB_M_U8(a), NGB_M_U8(b)));
    return r;
}

/* Shifts: the count is the whole 64-bit operand (an immediate in most lifted sites, folded by the compiler). */
static inline RecompMmx ngb_m_psllw(RecompMmx a, uint64_t c)
{
    if (c > 15) { RecompMmx z; z.q = 0; return z; }
    return NGB_M_RU16(vshl_u16(NGB_M_U16(a), vdup_n_s16((int16_t)c)));
}
static inline RecompMmx ngb_m_psrlw(RecompMmx a, uint64_t c)
{
    if (c > 15) { RecompMmx z; z.q = 0; return z; }
    return NGB_M_RU16(vshl_u16(NGB_M_U16(a), vdup_n_s16((int16_t)-(int)c)));
}
static inline RecompMmx ngb_m_psraw(RecompMmx a, uint64_t c)
{
    if (c > 15) c = 15;
    return NGB_M_RS16(vshl_s16(NGB_M_S16(a), vdup_n_s16((int16_t)-(int)c)));
}
static inline RecompMmx ngb_m_pslld(RecompMmx a, uint64_t c)
{
    if (c > 31) { RecompMmx z; z.q = 0; return z; }
    return NGB_M_RU32(vshl_u32(NGB_M_U32(a), vdup_n_s32((int32_t)c)));
}
static inline RecompMmx ngb_m_psrld(RecompMmx a, uint64_t c)
{
    if (c > 31) { RecompMmx z; z.q = 0; return z; }
    return NGB_M_RU32(vshl_u32(NGB_M_U32(a), vdup_n_s32(-(int32_t)c)));
}
static inline RecompMmx ngb_m_psrad(RecompMmx a, uint64_t c)
{
    if (c > 31) c = 31;
    return NGB_M_RS32(vshl_s32(NGB_M_S32(a), vdup_n_s32(-(int32_t)c)));
}

#define NGB_MMX_HAVE_NEON 1
#endif /* __aarch64__ */
#endif /* NGB_GEN_MMX_H */

/* The generated code's names, defined when the includer asks (the prelude does on AArch64, after renaming the
 * generated header's own); outside the include guard like ngb_gen_sse.h's. PAND/PANDN/POR/PXOR, PSLLQ/PSRLQ, PSHUFW,
 * PINSRW, PEXTRW, PMOVMSKB and the memory forms keep the toolkit's helpers (already single 64-bit operations or
 * scalar lane selects the compiler folds). */
#if defined(NGB_MMX_DEFINE) && NGB_MMX_DEFINE && defined(NGB_MMX_HAVE_NEON) && !defined(NGB_GEN_MMX_DONE)
#define NGB_GEN_MMX_DONE 1
#define MMX_PADDB(a, b) ngb_m_paddb((a), (b))
#define MMX_PADDW(a, b) ngb_m_paddw((a), (b))
#define MMX_PADDD(a, b) ngb_m_paddd((a), (b))
#define MMX_PSUBB(a, b) ngb_m_psubb((a), (b))
#define MMX_PSUBW(a, b) ngb_m_psubw((a), (b))
#define MMX_PSUBD(a, b) ngb_m_psubd((a), (b))
#define MMX_PADDSB(a, b) ngb_m_paddsb((a), (b))
#define MMX_PADDSW(a, b) ngb_m_paddsw((a), (b))
#define MMX_PSUBSB(a, b) ngb_m_psubsb((a), (b))
#define MMX_PSUBSW(a, b) ngb_m_psubsw((a), (b))
#define MMX_PADDUSB(a, b) ngb_m_paddusb((a), (b))
#define MMX_PADDUSW(a, b) ngb_m_paddusw((a), (b))
#define MMX_PSUBUSB(a, b) ngb_m_psubusb((a), (b))
#define MMX_PSUBUSW(a, b) ngb_m_psubusw((a), (b))
#define MMX_PMULLW(a, b) ngb_m_pmullw((a), (b))
#define MMX_PMULHW(a, b) ngb_m_pmulhw((a), (b))
#define MMX_PAVGB(a, b) ngb_m_pavgb((a), (b))
#define MMX_PAVGW(a, b) ngb_m_pavgw((a), (b))
#define MMX_PMINSW(a, b) ngb_m_pminsw((a), (b))
#define MMX_PMAXSW(a, b) ngb_m_pmaxsw((a), (b))
#define MMX_PCMPEQB(a, b) ngb_m_pcmpeqb((a), (b))
#define MMX_PCMPEQW(a, b) ngb_m_pcmpeqw((a), (b))
#define MMX_PCMPEQD(a, b) ngb_m_pcmpeqd((a), (b))
#define MMX_PCMPGTB(a, b) ngb_m_pcmpgtb((a), (b))
#define MMX_PCMPGTW(a, b) ngb_m_pcmpgtw((a), (b))
#define MMX_PCMPGTD(a, b) ngb_m_pcmpgtd((a), (b))
#define MMX_PMADDWD(a, b) ngb_m_pmaddwd((a), (b))
#define MMX_PUNPCKLBW(a, b) ngb_m_punpcklbw((a), (b))
#define MMX_PUNPCKHBW(a, b) ngb_m_punpckhbw((a), (b))
#define MMX_PUNPCKLWD(a, b) ngb_m_punpcklwd((a), (b))
#define MMX_PUNPCKHWD(a, b) ngb_m_punpckhwd((a), (b))
#define MMX_PUNPCKLDQ(a, b) ngb_m_punpckldq((a), (b))
#define MMX_PUNPCKHDQ(a, b) ngb_m_punpckhdq((a), (b))
#define MMX_PACKSSWB(a, b) ngb_m_packsswb((a), (b))
#define MMX_PACKUSWB(a, b) ngb_m_packuswb((a), (b))
#define MMX_PACKSSDW(a, b) ngb_m_packssdw((a), (b))
#define MMX_PSADBW(a, b) ngb_m_psadbw((a), (b))
#define MMX_PSLLW(a, c) ngb_m_psllw((a), (uint64_t)(c))
#define MMX_PSRLW(a, c) ngb_m_psrlw((a), (uint64_t)(c))
#define MMX_PSRAW(a, c) ngb_m_psraw((a), (uint64_t)(c))
#define MMX_PSLLD(a, c) ngb_m_pslld((a), (uint64_t)(c))
#define MMX_PSRLD(a, c) ngb_m_psrld((a), (uint64_t)(c))
#define MMX_PSRAD(a, c) ngb_m_psrad((a), (uint64_t)(c))
#endif
