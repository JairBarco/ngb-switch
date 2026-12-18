/* SPDX-License-Identifier: GPL-3.0-or-later
 * Packed SSE helpers of src/recomp_rt/ngb_gen_sse.h (ADR 0030 item 4) against an independent check, on synthetic
 * inputs only (special values, every NaN/subnormal/infinity/zero class, random bit patterns).
 *   x86-64:  the per-lane reference (ngb_sse_lane, ngb_sse_cmp_lane) against the processor's own ADDPS..CMPPS, under
 *            MXCSR 0x1F80 and with DAZ, FTZ and both. This is what makes the reference a model of the hardware.
 *            RCPPS/RSQRTPS are approximations on x86; their reference is the toolkit's exact form, checked by formula.
 *   AArch64: the NEON helpers (and the XMM_* RecompXmm wrappers) against that reference, bit for bit, plus the host
 *            FPCR the fast path relies on (round to nearest, no flush to zero).
 * Build: make -C src/recomp_rt test-sse (also run by `make test`); -DNGB_SSE_MXCSR_DYNAMIC=1 adds the DAZ/FTZ modes. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Lifted-style fixture: the register type and guest memory macros the header expects (synthetic, ours). */
typedef union RecompXmm {
    float f[4];
    double d[2];
    uint32_t u[4];
    int32_t i[4];
    uint64_t q[2];
} RecompXmm;
static uint8_t g_mem[1u << 16] __attribute__((aligned(16)));
/* Guest addresses wrap into a 64 KiB buffer, so the RAM and the device-window paths are both reachable. */
#define XBOX_PTR(a) ((uintptr_t)(g_mem + ((uint32_t)(a) & 0xFFFFu)))
/* The helpers take the guest base from their caller (NGB_MB, ADR 0041 R1); this XBOX_PTR does not use it. */
static ptrdiff_t g_xbox_mem_offset;

#define NGB_SSE_DEFINE_XMM 1
#include "ngb_gen_sse.h"

#if defined(__x86_64__)
#include <immintrin.h>
#endif

static unsigned long g_checks, g_fail;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { if (g_fail++ < 20) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

static const uint32_t k_special[] = {
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu, 0x00400000u, 0x00800000u,
    0x80800000u, 0x00800001u, 0x3F800000u, 0xBF800000u, 0x3F800001u, 0x40000000u, 0x3F000000u, 0x7F7FFFFFu,
    0xFF7FFFFFu, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00000u, 0x7FC12345u, 0xFFE00001u, 0x7F800001u,
    0xFF812345u, 0x7FBFFFFFu, 0x3F7FFFFFu, 0x1F800000u, 0x1F7FFFFFu, 0x20000000u, 0x5F800000u, 0x34000000u,
    0x33800000u, 0x0C000000u, 0x2C000000u, 0x2BFFFFFFu, 0x3FFFFFFFu, 0x40490FDBu, 0xC0490FDBu, 0x4B000000u,
};
#define NSPECIAL (sizeof k_special / sizeof k_special[0])

/* Random operands biased towards the interesting ranges: plain bits, tiny exponents (FTZ/DAZ and the tininess
 * boundary), exponents near the product/quotient underflow and overflow edges, and the specials. */
static uint32_t operand(void)
{
    uint32_t r = rnd();
    switch (r & 7u) {
    case 0: return k_special[rnd() % NSPECIAL];
    case 1: return (rnd() & 0x807FFFFFu) | ((rnd() % 3u) << 23);          /* subnormal or the first binades */
    case 2: return (rnd() & 0x807FFFFFu) | ((0x30u + rnd() % 0x20u) << 23); /* 2^-79 .. 2^-48: products underflow */
    case 3: return (rnd() & 0x807FFFFFu) | ((0x50u + rnd() % 0x20u) << 23);
    case 4: return (rnd() & 0x807FFFFFu) | ((0x7Eu + rnd() % 3u) << 23);   /* near 1 */
    default: return rnd() ^ (rnd() << 7);
    }
}

static const char *const k_name[] = {"add", "sub", "mul", "div", "sqrt", "rcp", "rsqrt", "min", "max"};

static void load4(ngb_v4f *v, const uint32_t u[4]) { memcpy(v, u, 16); }
static void store4(uint32_t u[4], ngb_v4f v) { memcpy(u, &v, 16); }

#if defined(__x86_64__)
/* The processor's result for one packed op under a given MXCSR. Inline asm pins the order of the ldmxcsr and the
 * operation, which a compiler may otherwise move. */
#define HW2(insn, A, B, R, CSR) do {                                                                  \
        uint32_t _c = (CSR), _d = NGB_SSE_MXCSR_DEFAULT; __m128 _a, _b;                               \
        memcpy(&_a, (A), 16); memcpy(&_b, (B), 16);                                                   \
        __asm__ volatile("ldmxcsr %0" :: "m"(_c));                                                    \
        __asm__ volatile(insn " %1, %0" : "+x"(_a) : "x"(_b));                                        \
        __asm__ volatile("ldmxcsr %0" :: "m"(_d));                                                    \
        memcpy((R), &_a, 16);                                                                         \
    } while (0)
static void hw_op(int op, const uint32_t a[4], const uint32_t b[4], uint32_t r[4], uint32_t csr)
{
    switch (op) {
    case NGB_SSE_ADD: HW2("addps", a, b, r, csr); break;
    case NGB_SSE_SUB: HW2("subps", a, b, r, csr); break;
    case NGB_SSE_MUL: HW2("mulps", a, b, r, csr); break;
    case NGB_SSE_DIV: HW2("divps", a, b, r, csr); break;
    case NGB_SSE_SQRT: HW2("sqrtps", a, b, r, csr); break;
    case NGB_SSE_MIN: HW2("minps", a, b, r, csr); break;
    default: HW2("maxps", a, b, r, csr); break;
    }
}
static void hw_cmp(int p, const uint32_t a[4], const uint32_t b[4], uint32_t r[4], uint32_t csr)
{
    switch (p) {
    case 0: HW2("cmpeqps", a, b, r, csr); break;
    case 1: HW2("cmpltps", a, b, r, csr); break;
    case 2: HW2("cmpleps", a, b, r, csr); break;
    case 3: HW2("cmpunordps", a, b, r, csr); break;
    case 4: HW2("cmpneqps", a, b, r, csr); break;
    case 5: HW2("cmpnltps", a, b, r, csr); break;
    case 6: HW2("cmpnleps", a, b, r, csr); break;
    default: HW2("cmpordps", a, b, r, csr); break;
    }
}
#endif

/* The toolkit's documented form of RCPPS/RSQRTPS on non-x86 hosts (exact, subnormal input read as zero), with the
 * x86 NaN rule. */
static uint32_t est_ref(int op, uint32_t b)
{
    float x = ngb_sse_u2f(ngb_sse_daz(b)), r = op == NGB_SSE_RCP ? 1.0f / x : 1.0f / sqrtf(x);
    uint32_t u = ngb_sse_f2u(r);
    if (ngb_sse_isnan(u)) return ngb_sse_isnan(b) ? (b | 0x00400000u) : NGB_SSE_INDEFINITE;
    return u;
}

static ngb_v4f vop(int op, ngb_v4f a, ngb_v4f b)
{
    switch (op) {
    case NGB_SSE_ADD: return NGB_V_ADD(a, b);
    case NGB_SSE_SUB: return NGB_V_SUB(a, b);
    case NGB_SSE_MUL: return NGB_V_MUL(a, b);
    case NGB_SSE_DIV: return NGB_V_DIV(a, b);
    case NGB_SSE_SQRT: return NGB_V_SQRT(a, b);
    case NGB_SSE_RCP: return NGB_V_RCP(a, b);
    case NGB_SSE_RSQRT: return NGB_V_RSQRT(a, b);
    case NGB_SSE_MIN: return NGB_V_MIN(a, b);
    default: return NGB_V_MAX(a, b);
    }
}
static RecompXmm xop(int op, RecompXmm a, RecompXmm b)
{
    switch (op) {
    case NGB_SSE_ADD: return XMM_ADD(a, b);
    case NGB_SSE_SUB: return XMM_SUB(a, b);
    case NGB_SSE_MUL: return XMM_MUL(a, b);
    case NGB_SSE_DIV: return XMM_DIV(a, b);
    case NGB_SSE_SQRT: return XMM_SQRT(a, b);
    case NGB_SSE_RCP: return XMM_RCP(a, b);
    case NGB_SSE_RSQRT: return XMM_RSQRT(a, b);
    case NGB_SSE_MIN: return XMM_MIN(a, b);
    default: return XMM_MAX(a, b);
    }
}

static void set_csr(uint32_t csr)
{
#if NGB_SSE_MXCSR_DYNAMIC
    ngb_sse_mxcsr = csr;
#else
    (void)csr;
#endif
}

static void check_quad(const uint32_t a[4], const uint32_t b[4], uint32_t csr)
{
    int op, p, i;
    ngb_v4f va, vb;
    RecompXmm xa, xb;
    load4(&va, a); load4(&vb, b);
    memcpy(&xa, a, 16); memcpy(&xb, b, 16);
    set_csr(csr);
    for (op = 0; op <= NGB_SSE_MAX; ++op) {
        uint32_t ref[4], got[4];
        RecompXmm x;
        for (i = 0; i < 4; ++i)
            ref[i] = (op == NGB_SSE_RCP || op == NGB_SSE_RSQRT) ? est_ref(op, b[i]) : ngb_sse_lane(op, a[i], b[i], csr);
#if defined(__x86_64__)
        if (op != NGB_SSE_RCP && op != NGB_SSE_RSQRT) {
            uint32_t hw[4];
            hw_op(op, a, b, hw, csr);
            for (i = 0; i < 4; ++i)
                CHECK(hw[i] == ref[i], "%s csr %04x lane %d: %08x %08x -> hw %08x ref %08x", k_name[op], csr, i, a[i],
                      b[i], hw[i], ref[i]);
        }
#endif
        if (csr == NGB_SSE_MXCSR_DEFAULT || NGB_SSE_MXCSR_DYNAMIC) {
            store4(got, vop(op, va, vb));
            for (i = 0; i < 4; ++i)
                CHECK(got[i] == ref[i], "NGB_V %s csr %04x lane %d: %08x %08x -> %08x ref %08x", k_name[op], csr, i,
                      a[i], b[i], got[i], ref[i]);
            x = xop(op, xa, xb);
            CHECK(memcmp(&x, got, 16) == 0, "XMM %s differs from NGB_V", k_name[op]);
        }
    }
    for (p = 0; p < 8; ++p) {
        uint32_t ref[4], got[4];
        for (i = 0; i < 4; ++i) ref[i] = ngb_sse_cmp_lane(a[i], b[i], p, csr);
#if defined(__x86_64__)
        {
            uint32_t hw[4];
            hw_cmp(p, a, b, hw, csr);
            for (i = 0; i < 4; ++i)
                CHECK(hw[i] == ref[i], "cmp%d csr %04x: %08x %08x -> hw %08x ref %08x", p, csr, a[i], b[i], hw[i], ref[i]);
        }
#endif
        if (csr == NGB_SSE_MXCSR_DEFAULT || NGB_SSE_MXCSR_DYNAMIC) {
            store4(got, NGB_V_CMP_PRED(va, vb, p));
            for (i = 0; i < 4; ++i)
                CHECK(got[i] == ref[i], "NGB_V cmp%d csr %04x: %08x %08x -> %08x ref %08x", p, csr, a[i], b[i], got[i],
                      ref[i]);
        }
    }
    set_csr(NGB_SSE_MXCSR_DEFAULT);
}

/* Bit moves: no arithmetic, checked against their definitions. */
static void check_moves(const uint32_t a[4], const uint32_t b[4])
{
    ngb_v4f va, vb;
    RecompXmm xa, xb, x;
    uint32_t r[4], imm;
    load4(&va, a); load4(&vb, b);
    memcpy(&xa, a, 16); memcpy(&xb, b, 16);
    store4(r, NGB_V_AND(va, vb)); CHECK(r[1] == (a[1] & b[1]) && r[3] == (a[3] & b[3]), "and");
    store4(r, NGB_V_OR(va, vb)); CHECK(r[0] == (a[0] | b[0]) && r[2] == (a[2] | b[2]), "or");
    store4(r, NGB_V_XOR(va, vb)); CHECK(r[0] == (a[0] ^ b[0]) && r[3] == (a[3] ^ b[3]), "xor");
    store4(r, NGB_V_ANDN(va, vb)); CHECK(r[0] == (~a[0] & b[0]) && r[2] == (~a[2] & b[2]), "andn");
    CHECK(NGB_V_MOVEMASK(va) == ((a[0] >> 31) | (a[1] >> 31) << 1 | (a[2] >> 31) << 2 | (a[3] >> 31) << 3), "movemask");
    CHECK(XMM_MOVEMASK(xa) == NGB_V_MOVEMASK(va), "XMM_MOVEMASK");
    store4(r, NGB_V_UNPACK_LOW(va, vb)); CHECK(r[0] == a[0] && r[1] == b[0] && r[2] == a[1] && r[3] == b[1], "unpcklps");
    store4(r, NGB_V_UNPACK_HIGH(va, vb)); CHECK(r[0] == a[2] && r[1] == b[2] && r[2] == a[3] && r[3] == b[3], "unpckhps");
    store4(r, NGB_V_MOVE_LOW_TO_HIGH(va, vb)); CHECK(r[0] == a[0] && r[1] == a[1] && r[2] == b[0] && r[3] == b[1], "movlhps");
    store4(r, NGB_V_MOVE_HIGH_TO_LOW(va, vb)); CHECK(r[0] == b[2] && r[1] == b[3] && r[2] == a[2] && r[3] == a[3], "movhlps");
    for (imm = 0; imm < 256; imm += 37) {
        store4(r, NGB_V_SHUFFLE(va, vb, imm));
        CHECK(r[0] == a[imm & 3] && r[1] == a[(imm >> 2) & 3] && r[2] == b[(imm >> 4) & 3] && r[3] == b[(imm >> 6) & 3],
              "shufps %u", imm);
        x = XMM_SHUFFLE(xa, xb, imm);
        CHECK(memcmp(&x, r, 16) == 0, "XMM_SHUFFLE %u", imm);
    }
    store4(r, NGB_V_SCALAR(ngb_sse_u2f(a[0]))); CHECK(r[0] == a[0] && r[1] == 0 && r[2] == 0 && r[3] == 0, "movss");
    store4(r, NGB_V_ZERO()); CHECK((r[0] | r[1] | r[2] | r[3]) == 0, "zero");
}

/* Guest memory: guest RAM (one 16-byte access) and the device windows (four 32-bit accesses) give the same bytes;
 * the half loads and stores touch only their 8 bytes. */
static void check_memory(void)
{
    static const uint32_t addrs[] = {0x00001000u, 0x00012344u, 0x00FFFE08u, 0xFD000010u, 0xFE800104u, 0xFFFF0100u};
    unsigned k, i;
    for (k = 0; k < sizeof addrs / sizeof addrs[0]; ++k) {
        uint32_t a = addrs[k], src[4], got[4];
        uint8_t before[32], after[32];
        ngb_v4f v, w;
        RecompXmm x;
        for (i = 0; i < 4; ++i) src[i] = rnd();
        for (i = 0; i < sizeof g_mem; ++i) g_mem[i] = (uint8_t)rnd();
        load4(&v, src);
        NGB_V_STORE(a, v);
        store4(got, NGB_V_MEM(a));
        CHECK(memcmp(got, src, 16) == 0, "store/load %08x", a);
        x = XMM_MEM(a);
        CHECK(memcmp(&x, src, 16) == 0, "XMM_MEM %08x", a);
        memcpy(before, (void *)XBOX_PTR(a - 8), 32);
        w = NGB_V_ZERO();
        NGB_V_LOAD_HIGH(w, a);
        store4(got, w);
        CHECK(got[0] == 0 && got[1] == 0 && got[2] == src[0] && got[3] == src[1], "movhps load %08x", a);
        NGB_V_STORE_LOW(a + 8, w);
        memcpy(after, (void *)XBOX_PTR(a - 8), 32);
        CHECK(memcmp(before, after, 16) == 0 && memcmp(before + 24, after + 24, 8) == 0, "movlps store spill %08x", a);
        CHECK(memcmp(after + 16, got, 8) == 0, "movlps store %08x", a);
    }
}

static void check_host_fp(void)
{
#if defined(__aarch64__)
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    /* RMode (bits 22-23) round to nearest, FZ (24) off: the fast path's IEEE results equal SSE's under MXCSR 0x1F80. */
    CHECK(((fpcr >> 22) & 3u) == 0, "host FPCR.RMode %u", (unsigned)((fpcr >> 22) & 3u));
    CHECK(((fpcr >> 24) & 1u) == 0, "host FPCR.FZ set");
#endif
}

int main(int argc, char **argv)
{
    static const uint32_t csrs[] = {NGB_SSE_MXCSR_DEFAULT, NGB_SSE_MXCSR_DEFAULT | NGB_SSE_MXCSR_DAZ,
                                    NGB_SSE_MXCSR_DEFAULT | NGB_SSE_MXCSR_FTZ,
                                    NGB_SSE_MXCSR_DEFAULT | NGB_SSE_MXCSR_DAZ | NGB_SSE_MXCSR_FTZ};
    unsigned long n = argc > 1 ? strtoul(argv[1], 0, 10) : 200000ul, k;
    unsigned i, j, c;
    uint32_t a[4], b[4];
    check_host_fp();
    for (c = 0; c < 4; ++c) {
        /* every pair of specials, in every lane position */
        for (i = 0; i < NSPECIAL; ++i)
            for (j = 0; j < NSPECIAL; ++j) {
                a[0] = k_special[i]; b[0] = k_special[j];
                a[1] = k_special[j]; b[1] = k_special[i];
                a[2] = k_special[(i + j) % NSPECIAL]; b[2] = k_special[j];
                a[3] = k_special[i]; b[3] = k_special[(i * 7 + j) % NSPECIAL];
                check_quad(a, b, csrs[c]);
            }
        for (k = 0; k < n; ++k) {
            for (i = 0; i < 4; ++i) { a[i] = operand(); b[i] = operand(); }
            check_quad(a, b, csrs[c]);
            if (c == 0 && (k & 15u) == 0) check_moves(a, b);
        }
    }
    check_memory();
    printf("test_sse (%s, MXCSR %s): %lu checks, %lu failures\n", NGB_SSE_IMPL_NEON ? "NEON" : "reference",
           NGB_SSE_MXCSR_DYNAMIC ? "dynamic" : "static", g_checks, g_fail);
    return g_fail != 0;
}
