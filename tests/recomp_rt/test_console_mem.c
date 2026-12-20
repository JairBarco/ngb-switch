/* SPDX-License-Identifier: GPL-3.0-or-later
 * Console memory layout of ngb_gen_prelude.h (NGB_CONSOLE_MEM): with no reserved 4 GiB guest space (Horizon), every
 * guest access is bounds-checked against kshim's window. In-window and RAM-alias addresses reach the window; the kernel
 * PE header page, device addresses and anything else never touch host memory outside it. Synthetic addresses and
 * values only. Built with a 1 MiB window and 512 KiB of RAM (NGB_CONSOLE_WINDOW / NGB_CONSOLE_RAM) so the test
 * allocates little. Build and run: make -C src/recomp_rt test (also part of `make test`). */
#include <stdio.h>
#include <stdlib.h>

ptrdiff_t g_xbox_mem_offset;
uint32_t g_fp_control_word;
uint8_t ngb_mmio_page[1u << 20];
static uint8_t *window;
static uint8_t kimage[0x50000 + 16], scratch[64];
static unsigned slow_calls, bus_reads, bus_writes;
static uint32_t last_bus_addr;
static uint64_t last_bus_value;

uint8_t *ngb_xslow(uint32_t va) {
    ++slow_calls;
    if (va - 0x80010000u < 0x50000u) return kimage + (va - 0x80010000u);
    if (va - 0x80000000u < 0x10000u) return window + (va - 0x80000000u);  /* as rt_runtime.cpp: the alias's first 64 KiB */
    memset(scratch, 0, sizeof scratch);
    return scratch;
}
int ngb_mmio_rd(uint32_t addr, unsigned size, uint64_t *value) {
    ++bus_reads;
    last_bus_addr = addr;
    *value = 0xA5A5A5A5u & ((size == 4) ? 0xFFFFFFFFu : 0xFFu);
    return 1;
}
int ngb_mmio_wr(uint32_t addr, unsigned size, uint64_t value) {
    (void)size;
    ++bus_writes;
    last_bus_addr = addr;
    last_bus_value = value;
    return 1;
}

static unsigned elide_fails;
void ngb_elide_fail(uint32_t reg, uint32_t disp) { (void)reg; (void)disp; ++elide_fails; }

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

/* Which base the accessors read inside a lifted-style function (ADR 0041 R1). NGB_BASE_DECL() is what RECOMP_ENTRY
 * runs first; the global is then moved to `other`, which a game never does, only to show which copy each access path
 * uses: the local (NGB_BASE_LOCAL=1, default) or the global (NGB_BASE_LOCAL=0). Returns the sum of what was read. */
static uint32_t read_after_base_moves(ptrdiff_t other) {
    NGB_BASE_DECL()
    ptrdiff_t saved = g_xbox_mem_offset;
    uint32_t sp = 0x4000u, popped = 0;
    g_xbox_mem_offset = other;
    uint32_t sum = MEM32(0x3000u) + ngb_gld32(0x3004u) + NGB_STK_MEM32(0x3008u) + MMX_MEM(0x300Cu).ud[0];
    ngb_gst32(0x3010u, 0x5u);
    PUSH32(sp, 0x6u);
    POP32(sp, popped);
    ngb_memset8(0x3020u, 0x7, 1u);
    sum += MEM32(0x3010u) + popped + MEM8(0x3020u);
    g_xbox_mem_offset = saved;
    return sum;
}

int main(void) {
    window = calloc(1, NGB_CONSOLE_WINDOW);
    if (!window) return 2;
    g_xbox_mem_offset = (ptrdiff_t)window;

    /* In-window plain and guarded accesses: the window itself, no slow path. */
    MEM32(0x1000u) = 0x11223344u;
    CHECK(*(uint32_t *)(window + 0x1000) == 0x11223344u);
    CHECK(ngb_gld32(0x1000u) == 0x11223344u);
    ngb_gst16(0x2000u, 0xBEEF);
    CHECK(*(uint16_t *)(window + 0x2000) == 0xBEEF);
    CHECK(slow_calls == 0);

    /* The RAM alias above the kernel header page folds onto the window inline (contiguous memory); guarded too. */
    MEM32(0x80061000u) = 0x55667788u;
    CHECK(*(uint32_t *)(window + 0x61000) == 0x55667788u);
    *(uint16_t *)(window + 0x62000) = 0xBEEF;
    CHECK(ngb_gld32(0x80062000u) == 0xBEEFu);
    ngb_gst8(0x80070000u, 0x42);
    CHECK(window[0x70000] == 0x42);
    CHECK(slow_calls == 0);
    /* The alias's first 64 KiB is served out of line (rare: physical pages below the XBE base). */
    CHECK(MEM16(0x80002000u) == 0xBEEF && slow_calls == 1);

    /* The kernel PE header page is its own memory, not the window. */
    kimage[0x3C] = 0x80;
    CHECK(MEM8(0x8001003Cu) == 0x80);
    CHECK(window[0x1003C] == 0);
    CHECK(slow_calls == 2);

    /* Devices: guarded accesses reach the bus, never memory. */
    CHECK(ngb_gld32(0xFD000100u) == 0xA5A5A5A5u && bus_reads == 1 && last_bus_addr == 0xFD000100u);
    ngb_gst32(0xFE820010u, 7u);
    CHECK(bus_writes == 1 && last_bus_addr == 0xFE820010u && last_bus_value == 7u);

    /* Past the window and the alias: the slow path (scratch), never base + va. */
    unsigned before = slow_calls;
    CHECK(MEM32(NGB_CONSOLE_WINDOW + 0x10u) == 0);
    CHECK(MEM32(0x80000000u + NGB_CONSOLE_RAM) == 0);
    CHECK(ngb_gld32(0x40000000u) == 0);
    CHECK(slow_calls == before + 3);

    /* Block string operations: plain window/alias ranges are plain; device or out-of-window ranges are not. */
    uint8_t *d = (uint8_t *)XBOX_PTR(0x3000u), *s = (uint8_t *)XBOX_PTR(0x80064000u);
    CHECK(NGB_BLOCK_PLAIN(d, s, 256u));
    CHECK(!NGB_BLOCK_PLAIN(d, s, NGB_CONSOLE_WINDOW));
    uint8_t *dev = (uint8_t *)XBOX_PTR(0xFE830000u);
    CHECK(!NGB_BLOCK_PLAIN(d, dev, 4u));
    CHECK(!NGB_BLOCK_PLAIN(window + NGB_CONSOLE_WINDOW - 8, s, 16u));
    ngb_memset8(0x5000u, 0x7F, 32u);
    CHECK(window[0x5000] == 0x7F && window[0x501F] == 0x7F && window[0x5020] == 0);
    unsigned w0 = bus_writes;
    ngb_memset8(0xFD000200u, 0x01, 4u);
    CHECK(bus_writes == w0 + 4);

    /* Stack accesses (PUSH32/POP32, NGB_STK_*) are window accesses without the check. */
    unsigned s0 = slow_calls;
    uint32_t sp = 0x9000u, got = 0;
    PUSH32(sp, 0xCAFEF00Du);
    CHECK(sp == 0x8FFCu && *(uint32_t *)(window + 0x8FFC) == 0xCAFEF00Du);
    NGB_STK_MEM16(sp + 2) = 0x1234;
    POP32(sp, got);
    CHECK(sp == 0x9000u && got == 0x1234F00Du && slow_calls == s0);
    CHECK(NGB_BLOCK_PTR(0xFE830000u) == 0 && NGB_BLOCK_PTR(0x80001000u) == (uintptr_t)(window + 0x1000));
    CHECK(NGB_BLOCK_PTR(0x80020000u) == 0);  /* kernel header page: element loop */
    CHECK(slow_calls == s0);

    /* The MMX helpers are bound to the checked XBOX_PTR too. */
    RecompMmx m = MMX_MEM(0x80061000u);
    CHECK(m.ud[0] == 0x55667788u);

    /* Packed SSE accesses (ngb_gen_sse.h): in-window and alias addresses reach the window without the slow path. */
    unsigned x0 = slow_calls;
    for (unsigned i = 0; i < 4; ++i) *(uint32_t *)(window + 0x3000 + 4 * i) = 0x10203040u + i;
    for (unsigned i = 0; i < 4; ++i) *(uint32_t *)(window + 0x63000 + 4 * i) = 0x10203040u + i;
    RecompXmm v = ngb_v2x(NGB_V_MEM(0x3000u));  /* the vector forms exist on every GCC/Clang host */
    CHECK(v.u[0] == 0x10203040u && v.u[3] == 0x10203043u);
    v = ngb_v2x(NGB_V_MEM(0x80063000u));  /* the RAM alias: window + 0x63000 */
    CHECK(v.u[1] == 0x10203041u);
    NGB_V_STORE(0x3100u, v);
    CHECK(*(uint32_t *)(window + 0x3104) == 0x10203041u);
    NGB_V_STORE(0x80063200u, v);
    CHECK(*(uint32_t *)(window + 0x63208) == 0x10203042u);
    CHECK(slow_calls == x0);
    NGB_V_STORE(NGB_CONSOLE_WINDOW - 16u, v);  /* the window's last 16 bytes: still the fast path */
    CHECK(*(uint32_t *)(window + NGB_CONSOLE_WINDOW - 4u) == 0x10203043u && slow_calls == x0);

    /* R3b: register + displacement forms. The fast path (register below the window minus its last 64 KiB) and every
     * other case (a register in the slack, the alias, a device, a stray) make the same access as the plain form. */
    {
        unsigned s0 = slow_calls, b0 = bus_reads, w0 = bus_writes;
        ngb_gst32o(0x4000u, 0x10u, 0xCAFEF00Du);
        CHECK(*(uint32_t *)(window + 0x4010) == 0xCAFEF00Du && ngb_gld32o(0x4000u, 0x10u) == 0xCAFEF00Du);
        CHECK(ngb_gld16o(0x4010u, 0) == 0xF00Du && ngb_gld8o(0x4000u, 0x13u) == 0xCAu);
        const uint32_t edge = NGB_CONSOLE_WINDOW - 0x10000u;  /* first register value in the slack */
        ngb_gst32o(edge, 0xFFFCu, 0x01020304u);                  /* last word of the window, full check */
        CHECK(*(uint32_t *)(window + NGB_CONSOLE_WINDOW - 4u) == 0x01020304u);
        CHECK(ngb_gld32o(edge - 4u, 0xFFFCu) == *(uint32_t *)(window + edge + 0xFFF8u));
        CHECK(slow_calls == s0);
        *(uint32_t *)(window + 0x61000) = 0x0BADC0DEu;
        CHECK(ngb_gld32o(0x80060000u, 0x1000u) == 0x0BADC0DEu && slow_calls == s0);  /* alias: folded, not fast */
        CHECK(ngb_gld32o(0xFD000000u, 0x100u) == 0xA5A5A5A5u && bus_reads == b0 + 1);
        ngb_gst8o(0xFD000000u, 0x200u, 0x01);
        CHECK(bus_writes == w0 + 1 && last_bus_addr == 0xFD000200u);
        CHECK(ngb_gld32o(0x40000000u, 0x8u) == 0 && slow_calls == s0 + 1);           /* stray: scratch page */
        CHECK(elide_fails == 0);
    }

    /* rc9: register - displacement forms (rangebase VERSION 2). Every register and displacement at the edges of the
     * fast and alias tests makes the same access as the plain accessor on reg - disp: same value, same slow-path and
     * bus calls (a hoisted check fails exactly where the original would). */
    {
        static const uint32_t regs[] = {0u, 8u, 0xFFF8u, 0x10000u, 0x10008u, 0x14010u, NGB_CONSOLE_WINDOW - 0x10008u,
                                        NGB_CONSOLE_WINDOW - 0x10000u, NGB_CONSOLE_WINDOW - 8u, NGB_CONSOLE_WINDOW,
                                        NGB_CONSOLE_WINDOW + 0x10000u, 0x80000000u, 0x80060000u, 0x8006FFF8u,
                                        0x80070000u, 0x80071000u, 0x80000000u + NGB_CONSOLE_RAM - 8u,
                                        0x80000000u + NGB_CONSOLE_RAM, 0x80000000u + NGB_CONSOLE_RAM + 0x10000u,
                                        0x40000000u, 0xFD000100u, 0xFD010000u, 0xFFFFFFF0u};
        static const uint32_t disps[] = {8u, 0x10u, 0x18u, 0xFFF8u, 0x10000u};  /* 8-aligned: plain 64-bit loads */
        for (uint32_t i = 0; i < 0x40u; i += 4) *(uint32_t *)(window + 0x4000u + i) = 0xC0DE0000u + i;
        unsigned bad = 0;
        for (size_t ri = 0; ri < sizeof regs / sizeof regs[0]; ri++)
            for (size_t di = 0; di < sizeof disps / sizeof disps[0]; di++) {
                const uint32_t r = regs[ri], d = disps[di];
                unsigned s0 = slow_calls, b0 = bus_reads;
                const uint32_t want = ngb_gld32(r - d);
                const unsigned ws = slow_calls - s0, wb = bus_reads - b0;
                s0 = slow_calls; b0 = bus_reads;
                const uint32_t got = ngb_gld32m(r, d);
                if (got != want || slow_calls - s0 != ws || bus_reads - b0 != wb) bad++;
                s0 = slow_calls; b0 = bus_reads;
                if (ngb_gld8m(r, d) != ngb_gld8(r - d) || ngb_gld16m(r, d) != ngb_gld16(r - d) ||
                    ngb_gld64m(r, d) != ngb_gld64(r - d))
                    bad++;
            }
        CHECK(bad == 0);
        unsigned s0 = slow_calls, w0 = bus_writes;
        ngb_gst32m(0x14010u, 0x10u, 0xFEEDBEEFu);                      /* fast: reg - 0x10 in the window */
        CHECK(*(uint32_t *)(window + 0x14000u) == 0xFEEDBEEFu && ngb_gld32m(0x14010u, 0x10u) == 0xFEEDBEEFu);
        ngb_gst16m(0x80071000u, 0x1000u, 0x5151);                       /* alias, folded */
        CHECK(*(uint16_t *)(window + 0x70000u) == 0x5151u && slow_calls == s0);
        ngb_gst8m(0x10000u, 0x10000u, 0x5A);                            /* reg - disp = 0: window, full check */
        CHECK(*(uint8_t *)window == 0x5Au && slow_calls == s0);
        ngb_gst32m(0xFD000300u, 0x100u, 1u);                            /* device: the bus, as the plain store */
        CHECK(bus_writes == w0 + 1 && last_bus_addr == 0xFD000200u);
        ngb_gst64m(0x40000010u, 0x8u, 0ull);                            /* stray: scratch page */
        CHECK(slow_calls == s0 + 1);
        ngb_gst32m(0x4u, 0x8u, 0u);                                     /* wraps to 0xFFFFFFFC: not the window */
        CHECK(slow_calls == s0 + 2);
        CHECK(elide_fails == 0);
    }

    /* R4: window and alias folded into one test; the cold parts keep their own paths. */
    {
        unsigned s0 = slow_calls;
        *(uint32_t *)(window + 0x70000) = 0x7777u;
        *(uint32_t *)(window + NGB_CONSOLE_RAM + 0x100) = 0x8888u;          /* window above RAM: still the window */
        *(uint32_t *)(window + 0x20000) = 0x9999u;                          /* window below 0x60000 */
        CHECK(ngb_gld32(0x70000u) == 0x7777u && ngb_gld32(0x80070000u) == 0x7777u && MEM32(0x80070000u) == 0x7777u);
        CHECK(ngb_gld32(NGB_CONSOLE_RAM + 0x100u) == 0x8888u && ngb_gld32(0x20000u) == 0x9999u);
        CHECK(slow_calls == s0);
        CHECK(ngb_gld32o(0x80061000u, 0xF000u) == 0x7777u);                 /* register in the alias: R4 fast path */
        ngb_gst16o(0x80068000u, 0x8000u, 0x1234);
        CHECK(*(uint16_t *)(window + 0x70000) == 0x1234u && slow_calls == s0);
        const uint32_t tail = 0x80000000u + NGB_CONSOLE_RAM - 0x8000u;    /* register within the slack of the end */
        *(uint32_t *)(window + NGB_CONSOLE_RAM - 0x8000u + 0x10) = 0x4242u;
        CHECK(ngb_gld32o(tail, 0x10u) == 0x4242u && slow_calls == s0);     /* whole-address alias test */
        CHECK(ngb_gld32(0x80020000u) == *(uint32_t *)(kimage + 0x10000) && slow_calls == s0 + 1);  /* header page */
        (void)ngb_gld32(0x80000000u + NGB_CONSOLE_RAM + 0x100u);           /* alias tail: ngb_xslow */
        CHECK(slow_calls == s0 + 2);
    }

    /* R6: the hoisted precision-control rounding equals the header's, bit for bit (random patterns and edges). */
    {
        static const uint64_t edges[] = {0, 0x8000000000000000ull, 0x3810000000000000ull, 0x380FFFFFFFFFFFFFull,
                                         0x47EFFFFFE0000000ull, 0x47EFFFFFE0000001ull, 0x47F0000000000000ull,
                                         0x7FF0000000000000ull, 0x7FF8000000000000ull, 0x0000000000000001ull,
                                         0x36A0000000000000ull, 0xC7EFFFFFF0000000ull, 0x3FF0000010000000ull};
        uint64_t s = 0x9E3779B97F4A7C15ull;
        unsigned bad = 0;
        for (unsigned i = 0; i < 2000000u; i++) {
            uint64_t b;
            if (i < sizeof edges / sizeof edges[0]) b = edges[i];
            else { s ^= s << 13; s ^= s >> 7; s ^= s << 17; b = s; }
            double x, r0, r1, r2;
            memcpy(&x, &b, 8);
            uint32_t ngb_fpcw = 0;  /* PC = 24 bits */
            g_fp_control_word = 0;
            r0 = recomp_fp_round24(x);
            r1 = RECOMP_FP_PC(x);
            r2 = NGB_FP_PC(x);
            if (memcmp(&r0, &r1, 8) != 0 || memcmp(&r0, &r2, 8) != 0) ++bad;
#if NGB_X87_PC_HOIST
            ngb_fpcw = 0x300u;  /* PC = 64 bits: no rounding; the local copy decides, not the global */
            r2 = NGB_FP_PC(x);
            if (memcmp(&x, &r2, 8) != 0 && x == x) ++bad;
#else
            (void)ngb_fpcw;
#endif
        }
        CHECK(bad == 0);
    }

    /* R1: the local base copy (default) or the global (NGB_BASE_LOCAL=0). */
    {
        uint8_t *other = calloc(1, NGB_CONSOLE_WINDOW);
        if (!other) return 2;
        for (uint32_t i = 0; i < 4; i++) *(uint32_t *)(window + 0x3000 + 4 * i) = 1u;
        uint32_t got = read_after_base_moves((ptrdiff_t)other);
#if NGB_BASE_LOCAL
        CHECK(got == 4u + 5u + 6u + 7u);
        CHECK(*(uint32_t *)(window + 0x3010) == 5u && *(uint32_t *)(other + 0x3010) == 0u);
#else
        CHECK(got == 0u + 5u + 6u + 7u);
        CHECK(*(uint32_t *)(other + 0x3010) == 5u && *(uint32_t *)(window + 0x3010) == 0u);
#endif
        CHECK(g_xbox_mem_offset == (ptrdiff_t)window);
        free(other);
    }

    free(window);
    if (failures) return 1;
    printf("test_console_mem: all checks passed\n");
    return 0;
}
