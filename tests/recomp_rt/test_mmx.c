/* SPDX-License-Identifier: GPL-3.0-or-later
 * MMX helpers of src/recomp_rt/ngb_gen_mmx.h against an independent scalar model of each instruction (written here from
 * the Intel SDM vol. 2 descriptions), on synthetic inputs only (edge lanes and random bit patterns).
 *   x86-64:  the scalar model against the processor's own instructions (the SSE2 forms on the low 64 bits, which
 *            compute the same lanes): this is what makes the model a model of the hardware.
 *   AArch64: the NEON helpers against the model, bit for bit, through the generated code's MMX_* names.
 * Build: make -C src/recomp_rt test-mmx (also run by `make test`). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Lifted-style fixture: the register type the header expects (synthetic, ours). */
typedef union RecompMmx {
    int8_t b[8];
    uint8_t ub[8];
    int16_t w[4];
    uint16_t uw[4];
    int32_t d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;

#define NGB_MMX_DEFINE 1
#include "ngb_gen_mmx.h"

#if defined(__x86_64__)
#include <emmintrin.h>
#endif

static unsigned long g_checks, g_fail;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { if (g_fail++ < 20) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)

static uint64_t g_rng = 0x2545F4914F6CDD1Dull;
static uint64_t rnd64(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return g_rng;
}

/* ---- scalar model ------------------------------------------------------------------------------------------- */
static int32_t clampi(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

enum {
    PADDB, PADDW, PADDD, PSUBB, PSUBW, PSUBD, PADDSB, PADDSW, PSUBSB, PSUBSW, PADDUSB, PADDUSW, PSUBUSB, PSUBUSW,
    PMULLW, PMULHW, PAVGB, PAVGW, PMINSW, PMAXSW, PCMPEQB, PCMPEQW, PCMPEQD, PCMPGTB, PCMPGTW, PCMPGTD, PMADDWD,
    PUNPCKLBW, PUNPCKHBW, PUNPCKLWD, PUNPCKHWD, PUNPCKLDQ, PUNPCKHDQ, PACKSSWB, PACKUSWB, PACKSSDW, PSADBW, NBIN
};
static const char *const k_bin_name[NBIN] = {
    "paddb", "paddw", "paddd", "psubb", "psubw", "psubd", "paddsb", "paddsw", "psubsb", "psubsw", "paddusb", "paddusw",
    "psubusb", "psubusw", "pmullw", "pmulhw", "pavgb", "pavgw", "pminsw", "pmaxsw", "pcmpeqb", "pcmpeqw", "pcmpeqd",
    "pcmpgtb", "pcmpgtw", "pcmpgtd", "pmaddwd", "punpcklbw", "punpckhbw", "punpcklwd", "punpckhwd", "punpckldq",
    "punpckhdq", "packsswb", "packuswb", "packssdw", "psadbw"};

static RecompMmx model_bin(int op, RecompMmx a, RecompMmx b)
{
    RecompMmx r;
    int i;
    uint32_t s = 0;
    r.q = 0;
    for (i = 0; i < 8; ++i) {
        const int32_t sa = a.b[i], sb = b.b[i], ua = a.ub[i], ub = b.ub[i];
        switch (op) {
        case PADDB: r.ub[i] = (uint8_t)(ua + ub); break;
        case PSUBB: r.ub[i] = (uint8_t)(ua - ub); break;
        case PADDSB: r.b[i] = (int8_t)clampi(sa + sb, -128, 127); break;
        case PSUBSB: r.b[i] = (int8_t)clampi(sa - sb, -128, 127); break;
        case PADDUSB: r.ub[i] = (uint8_t)clampi(ua + ub, 0, 255); break;
        case PSUBUSB: r.ub[i] = (uint8_t)clampi(ua - ub, 0, 255); break;
        case PAVGB: r.ub[i] = (uint8_t)((ua + ub + 1) >> 1); break;
        case PCMPEQB: r.ub[i] = ua == ub ? 0xFF : 0; break;
        case PCMPGTB: r.ub[i] = sa > sb ? 0xFF : 0; break;
        case PSADBW: s += (uint32_t)(ua > ub ? ua - ub : ub - ua); break;
        default: break;
        }
    }
    for (i = 0; i < 4; ++i) {
        const int32_t sa = a.w[i], sb = b.w[i], ua = a.uw[i], ub = b.uw[i];
        switch (op) {
        case PADDW: r.uw[i] = (uint16_t)(ua + ub); break;
        case PSUBW: r.uw[i] = (uint16_t)(ua - ub); break;
        case PADDSW: r.w[i] = (int16_t)clampi(sa + sb, -32768, 32767); break;
        case PSUBSW: r.w[i] = (int16_t)clampi(sa - sb, -32768, 32767); break;
        case PADDUSW: r.uw[i] = (uint16_t)clampi(ua + ub, 0, 65535); break;
        case PSUBUSW: r.uw[i] = (uint16_t)clampi(ua - ub, 0, 65535); break;
        case PMULLW: r.uw[i] = (uint16_t)((uint32_t)(sa * sb)); break;
        case PMULHW: r.uw[i] = (uint16_t)((uint32_t)(sa * sb) >> 16); break;
        case PAVGW: r.uw[i] = (uint16_t)((ua + ub + 1) >> 1); break;
        case PMINSW: r.w[i] = (int16_t)(sa < sb ? sa : sb); break;
        case PMAXSW: r.w[i] = (int16_t)(sa > sb ? sa : sb); break;
        case PCMPEQW: r.uw[i] = ua == ub ? 0xFFFF : 0; break;
        case PCMPGTW: r.uw[i] = sa > sb ? 0xFFFF : 0; break;
        default: break;
        }
    }
    for (i = 0; i < 2; ++i) {
        switch (op) {
        case PADDD: r.ud[i] = a.ud[i] + b.ud[i]; break;
        case PSUBD: r.ud[i] = a.ud[i] - b.ud[i]; break;
        case PCMPEQD: r.ud[i] = a.ud[i] == b.ud[i] ? 0xFFFFFFFFu : 0; break;
        case PCMPGTD: r.ud[i] = a.d[i] > b.d[i] ? 0xFFFFFFFFu : 0; break;
        case PMADDWD:
            r.ud[i] = (uint32_t)((int32_t)a.w[2 * i] * b.w[2 * i]) + (uint32_t)((int32_t)a.w[2 * i + 1] * b.w[2 * i + 1]);
            break;
        case PACKSSDW:  /* destination's dwords saturate into words 0-1, the source's into 2-3 */
            r.w[i] = (int16_t)clampi(a.d[i], -32768, 32767);
            r.w[i + 2] = (int16_t)clampi(b.d[i], -32768, 32767);
            break;
        default: break;
        }
    }
    switch (op) {
    case PSADBW: r.q = s; break;
    case PUNPCKLBW: for (i = 0; i < 4; ++i) { r.ub[2 * i] = a.ub[i]; r.ub[2 * i + 1] = b.ub[i]; } break;
    case PUNPCKHBW: for (i = 0; i < 4; ++i) { r.ub[2 * i] = a.ub[i + 4]; r.ub[2 * i + 1] = b.ub[i + 4]; } break;
    case PUNPCKLWD: for (i = 0; i < 2; ++i) { r.uw[2 * i] = a.uw[i]; r.uw[2 * i + 1] = b.uw[i]; } break;
    case PUNPCKHWD: for (i = 0; i < 2; ++i) { r.uw[2 * i] = a.uw[i + 2]; r.uw[2 * i + 1] = b.uw[i + 2]; } break;
    case PUNPCKLDQ: r.ud[0] = a.ud[0]; r.ud[1] = b.ud[0]; break;
    case PUNPCKHDQ: r.ud[0] = a.ud[1]; r.ud[1] = b.ud[1]; break;
    case PACKSSWB: for (i = 0; i < 4; ++i) { r.b[i] = (int8_t)clampi(a.w[i], -128, 127); r.b[i + 4] = (int8_t)clampi(b.w[i], -128, 127); } break;
    case PACKUSWB: for (i = 0; i < 4; ++i) { r.ub[i] = (uint8_t)clampi(a.w[i], 0, 255); r.ub[i + 4] = (uint8_t)clampi(b.w[i], 0, 255); } break;
    default: break;
    }
    return r;
}

enum { PSLLW, PSRLW, PSRAW, PSLLD, PSRLD, PSRAD, NSH };
static const char *const k_sh_name[NSH] = {"psllw", "psrlw", "psraw", "pslld", "psrld", "psrad"};

static RecompMmx model_shift(int op, RecompMmx a, uint64_t c)
{
    RecompMmx r = a;
    int i;
    for (i = 0; i < 4; ++i) {
        if (op == PSLLW) r.uw[i] = c > 15 ? 0 : (uint16_t)(a.uw[i] << c);
        if (op == PSRLW) r.uw[i] = c > 15 ? 0 : (uint16_t)(a.uw[i] >> c);
        if (op == PSRAW) r.w[i] = (int16_t)(a.w[i] >> (c > 15 ? 15 : c));
    }
    for (i = 0; i < 2; ++i) {
        if (op == PSLLD) r.ud[i] = c > 31 ? 0 : a.ud[i] << c;
        if (op == PSRLD) r.ud[i] = c > 31 ? 0 : a.ud[i] >> c;
        if (op == PSRAD) r.d[i] = a.d[i] >> (c > 31 ? 31 : c);
    }
    return r;
}

/* ---- implementation under test ------------------------------------------------------------------------------ */
#if defined(NGB_MMX_HAVE_NEON)
#define HAVE_IMPL 1
static RecompMmx impl_bin(int op, RecompMmx a, RecompMmx b)
{
    switch (op) {
    case PADDB: return MMX_PADDB(a, b);
    case PADDW: return MMX_PADDW(a, b);
    case PADDD: return MMX_PADDD(a, b);
    case PSUBB: return MMX_PSUBB(a, b);
    case PSUBW: return MMX_PSUBW(a, b);
    case PSUBD: return MMX_PSUBD(a, b);
    case PADDSB: return MMX_PADDSB(a, b);
    case PADDSW: return MMX_PADDSW(a, b);
    case PSUBSB: return MMX_PSUBSB(a, b);
    case PSUBSW: return MMX_PSUBSW(a, b);
    case PADDUSB: return MMX_PADDUSB(a, b);
    case PADDUSW: return MMX_PADDUSW(a, b);
    case PSUBUSB: return MMX_PSUBUSB(a, b);
    case PSUBUSW: return MMX_PSUBUSW(a, b);
    case PMULLW: return MMX_PMULLW(a, b);
    case PMULHW: return MMX_PMULHW(a, b);
    case PAVGB: return MMX_PAVGB(a, b);
    case PAVGW: return MMX_PAVGW(a, b);
    case PMINSW: return MMX_PMINSW(a, b);
    case PMAXSW: return MMX_PMAXSW(a, b);
    case PCMPEQB: return MMX_PCMPEQB(a, b);
    case PCMPEQW: return MMX_PCMPEQW(a, b);
    case PCMPEQD: return MMX_PCMPEQD(a, b);
    case PCMPGTB: return MMX_PCMPGTB(a, b);
    case PCMPGTW: return MMX_PCMPGTW(a, b);
    case PCMPGTD: return MMX_PCMPGTD(a, b);
    case PMADDWD: return MMX_PMADDWD(a, b);
    case PUNPCKLBW: return MMX_PUNPCKLBW(a, b);
    case PUNPCKHBW: return MMX_PUNPCKHBW(a, b);
    case PUNPCKLWD: return MMX_PUNPCKLWD(a, b);
    case PUNPCKHWD: return MMX_PUNPCKHWD(a, b);
    case PUNPCKLDQ: return MMX_PUNPCKLDQ(a, b);
    case PUNPCKHDQ: return MMX_PUNPCKHDQ(a, b);
    case PACKSSWB: return MMX_PACKSSWB(a, b);
    case PACKUSWB: return MMX_PACKUSWB(a, b);
    case PACKSSDW: return MMX_PACKSSDW(a, b);
    default: return MMX_PSADBW(a, b);
    }
}
static RecompMmx impl_shift(int op, RecompMmx a, uint64_t c)
{
    switch (op) {
    case PSLLW: return MMX_PSLLW(a, c);
    case PSRLW: return MMX_PSRLW(a, c);
    case PSRAW: return MMX_PSRAW(a, c);
    case PSLLD: return MMX_PSLLD(a, c);
    case PSRLD: return MMX_PSRLD(a, c);
    default: return MMX_PSRAD(a, c);
    }
}
#elif defined(__x86_64__)
#define HAVE_IMPL 1
/* The processor's own instructions (SSE2 on the low 64 bits; the high half is zero and never read back). */
static __m128i xin(RecompMmx a) { return _mm_cvtsi64_si128((long long)a.q); }
static RecompMmx xout(__m128i v) { RecompMmx r; r.q = (uint64_t)_mm_cvtsi128_si64(v); return r; }
static RecompMmx impl_bin(int op, RecompMmx a, RecompMmx b)
{
    const __m128i x = xin(a), y = xin(b);
    switch (op) {
    case PADDB: return xout(_mm_add_epi8(x, y));
    case PADDW: return xout(_mm_add_epi16(x, y));
    case PADDD: return xout(_mm_add_epi32(x, y));
    case PSUBB: return xout(_mm_sub_epi8(x, y));
    case PSUBW: return xout(_mm_sub_epi16(x, y));
    case PSUBD: return xout(_mm_sub_epi32(x, y));
    case PADDSB: return xout(_mm_adds_epi8(x, y));
    case PADDSW: return xout(_mm_adds_epi16(x, y));
    case PSUBSB: return xout(_mm_subs_epi8(x, y));
    case PSUBSW: return xout(_mm_subs_epi16(x, y));
    case PADDUSB: return xout(_mm_adds_epu8(x, y));
    case PADDUSW: return xout(_mm_adds_epu16(x, y));
    case PSUBUSB: return xout(_mm_subs_epu8(x, y));
    case PSUBUSW: return xout(_mm_subs_epu16(x, y));
    case PMULLW: return xout(_mm_mullo_epi16(x, y));
    case PMULHW: return xout(_mm_mulhi_epi16(x, y));
    case PAVGB: return xout(_mm_avg_epu8(x, y));
    case PAVGW: return xout(_mm_avg_epu16(x, y));
    case PMINSW: return xout(_mm_min_epi16(x, y));
    case PMAXSW: return xout(_mm_max_epi16(x, y));
    case PCMPEQB: return xout(_mm_cmpeq_epi8(x, y));
    case PCMPEQW: return xout(_mm_cmpeq_epi16(x, y));
    case PCMPEQD: return xout(_mm_cmpeq_epi32(x, y));
    case PCMPGTB: return xout(_mm_cmpgt_epi8(x, y));
    case PCMPGTW: return xout(_mm_cmpgt_epi16(x, y));
    case PCMPGTD: return xout(_mm_cmpgt_epi32(x, y));
    case PMADDWD: return xout(_mm_madd_epi16(x, y));
    case PUNPCKLBW: return xout(_mm_unpacklo_epi8(x, y));
    case PUNPCKHBW: return xout(_mm_unpacklo_epi8(_mm_srli_si128(x, 4), _mm_srli_si128(y, 4)));
    case PUNPCKLWD: return xout(_mm_unpacklo_epi16(x, y));
    case PUNPCKHWD: return xout(_mm_unpacklo_epi16(_mm_srli_si128(x, 4), _mm_srli_si128(y, 4)));
    case PUNPCKLDQ: return xout(_mm_unpacklo_epi32(x, y));
    case PUNPCKHDQ: return xout(_mm_unpacklo_epi32(_mm_srli_si128(x, 4), _mm_srli_si128(y, 4)));
    case PACKSSWB: return xout(_mm_unpacklo_epi32(_mm_packs_epi16(x, x), _mm_packs_epi16(y, y)));
    case PACKUSWB: return xout(_mm_unpacklo_epi32(_mm_packus_epi16(x, x), _mm_packus_epi16(y, y)));
    case PACKSSDW: return xout(_mm_unpacklo_epi32(_mm_packs_epi32(x, x), _mm_packs_epi32(y, y)));
    default: return xout(_mm_sad_epu8(x, y));
    }
}
static RecompMmx impl_shift(int op, RecompMmx a, uint64_t c)
{
    const __m128i x = xin(a), n = _mm_cvtsi64_si128((long long)c);
    switch (op) {
    case PSLLW: return xout(_mm_sll_epi16(x, n));
    case PSRLW: return xout(_mm_srl_epi16(x, n));
    case PSRAW: return xout(_mm_sra_epi16(x, n));
    case PSLLD: return xout(_mm_sll_epi32(x, n));
    case PSRLD: return xout(_mm_srl_epi32(x, n));
    default: return xout(_mm_sra_epi32(x, n));
    }
}
#endif

static uint64_t lanes_from(const uint16_t *w) { return (uint64_t)w[0] | (uint64_t)w[1] << 16 | (uint64_t)w[2] << 32 | (uint64_t)w[3] << 48; }

int main(int argc, char **argv)
{
#if defined(HAVE_IMPL)
    static const uint16_t k_edge[] = {0x0000, 0x0001, 0x007F, 0x0080, 0x00FF, 0x0100, 0x7F7F, 0x7FFF,
                                      0x8000, 0x8001, 0x80FF, 0xFF00, 0xFF7F, 0xFF80, 0xFFFE, 0xFFFF};
    const unsigned long n = argc > 1 ? strtoul(argv[1], NULL, 10) : 200000;
    const unsigned ne = sizeof k_edge / sizeof k_edge[0];
    static const uint64_t k_counts[] = {0, 1, 2, 6, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 0x100000000ull, ~0ull};
    unsigned long it;
    int op;
    for (it = 0; it < n; ++it) {
        RecompMmx a, b;
        if (it < (unsigned long)ne * ne * 4) {
            /* Every pair of edge words in every lane position. */
            uint16_t wa[4], wb[4];
            unsigned k;
            for (k = 0; k < 4; ++k) {
                wa[k] = k_edge[(it + k * 3) % ne];
                wb[k] = k_edge[(it / ne + k) % ne];
            }
            a.q = lanes_from(wa);
            b.q = lanes_from(wb);
        } else {
            a.q = rnd64();
            b.q = (it & 3) == 0 ? a.q ^ (rnd64() & 0x0101010101010101ull) : rnd64();
        }
        for (op = 0; op < NBIN; ++op) {
            const RecompMmx m = model_bin(op, a, b), r = impl_bin(op, a, b);
            CHECK(m.q == r.q, "%s(%016llx, %016llx): got %016llx, model %016llx", k_bin_name[op],
                  (unsigned long long)a.q, (unsigned long long)b.q, (unsigned long long)r.q, (unsigned long long)m.q);
        }
        for (op = 0; op < NSH; ++op) {
            const uint64_t c = k_counts[it % (sizeof k_counts / sizeof k_counts[0])];
            const RecompMmx m = model_shift(op, a, c), r = impl_shift(op, a, c);
            CHECK(m.q == r.q, "%s(%016llx, %llu): got %016llx, model %016llx", k_sh_name[op], (unsigned long long)a.q,
                  (unsigned long long)c, (unsigned long long)r.q, (unsigned long long)m.q);
        }
    }
    printf("test_mmx: %s, %lu checks, %lu failures (%s)\n", g_fail ? "FAIL" : "ok", g_checks, g_fail,
#if defined(NGB_MMX_HAVE_NEON)
           "NEON helpers against the model"
#else
           "model against the processor"
#endif
    );
    return g_fail ? 1 : 0;
#else
    (void)argc; (void)argv;
    printf("test_mmx: skipped (no NEON helpers and no x86-64 reference on this host)\n");
    return 0;
#endif
}
