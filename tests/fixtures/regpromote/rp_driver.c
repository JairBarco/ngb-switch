/* SPDX-License-Identifier: GPL-3.0-or-later
 * Driver of the register-promotion differential test (tools/tests/test_regpromote.py, ADR 0030 item 5). Linked once
 * with the synthetic lifted-style functions as generated and once with the same functions after
 * tools/ngbtool/regpromote.py; both binaries print one line per (function, seed) and the lines must be identical.
 *
 * Each run starts from random registers (GPRs, XMM lanes with NaN/infinity/subnormal patterns, the x87 stack and its
 * top, compare state) and random guest memory, then calls the function. Every callee the functions can reach (the
 * cb_* callbacks, the indirect-call and tail-call targets, spin pauses, unimplemented-instruction reports and entry
 * checkpoints) hashes the whole register block it sees, which catches a missed publish, and then changes registers
 * and memory, which catches a missed reload. Callbacks also simulate a fiber switch (the block is saved, scrambled
 * and restored, as rt_gen_bridge.c does). The final line hashes the registers, the guest memory and the callback
 * log. NaN payloads are folded to one value: the compiler may commute a scalar float add or multiply differently
 * in the two builds, which picks a different NaN when both operands are NaN; that is not the pass's doing. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rp_types.h"

RecompRegs g_regs;
ptrdiff_t g_xbox_mem_offset;
static uint8_t rp_mem[0x10000] __attribute__((aligned(16)));
int32_t ngb_rt_entry_left = 0x7FFFFFFF;
uint32_t g_recomp_capture_va;
uint8_t ngb_mmio_page[1u << 20];
int ngb_mmio_rd(uint32_t addr, unsigned size, uint64_t *value) { (void)addr; (void)size; (void)value; return 0; }
int ngb_mmio_wr(uint32_t addr, unsigned size, uint64_t value) { (void)addr; (void)size; (void)value; return 0; }

extern recomp_func_t rp_funcs[];
extern const unsigned rp_nfuncs;

static uint64_t s_rng, s_log;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17;
    return (uint32_t)(s_rng >> 11);
}
static uint64_t mix(uint64_t h, uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h * 0xFF51AFD7ED558CCDull; }
static uint32_t fold32(uint32_t u) { return ((u & 0x7FFFFFFFu) > 0x7F800000u) ? 0x7FC00000u : u; }
static uint64_t fold64(double d)
{
    uint64_t u;
    memcpy(&u, &d, 8);
    return d != d ? 0x7FF8000000000000ull : u;
}
static uint64_t hash_regs(void)
{
    uint64_t h = 1469598103934665603ull;
    const RecompXmm *x = &g_regs.r_xmm0;
    int i, k;
    h = mix(h, g_regs.r_eax); h = mix(h, g_regs.r_ecx); h = mix(h, g_regs.r_edx); h = mix(h, g_regs.r_esp);
    h = mix(h, g_regs.r_ebx); h = mix(h, g_regs.r_esi); h = mix(h, g_regs.r_edi);
    h = mix(h, (uint32_t)g_regs.r_fp_top); h = mix(h, (uint32_t)g_regs.r_fp_cmp); h = mix(h, g_regs.r_fp_cc);
    for (i = 0; i < 8; ++i) h = mix(h, fold64(g_regs.r_fp_stack[i]));
    for (i = 0; i < 8; ++i)
        for (k = 0; k < 4; ++k) h = mix(h, fold32(x[i].u[k]));
    for (i = 0; i < 8; ++i) {
        h = mix(h, (&g_regs.r_mm0)[i].ud[0]);
        h = mix(h, (&g_regs.r_mm0)[i].ud[1]);
    }
    return h;
}
static uint64_t hash_mem(void)
{
    uint64_t h = 7;
    uint32_t w;
    size_t i;
    for (i = 0; i < sizeof rp_mem; i += 4) {
        memcpy(&w, rp_mem + i, 4);
        h = mix(h, fold32(w));
    }
    return h;
}
static float rnd_float(void)
{
    static const uint32_t special[] = {0x7FC00000u, 0xFFC00000u, 0x7F800000u, 0xFF800000u, 0x00000001u,
                                       0x80000000u, 0x00000000u, 0x3F800000u};
    uint32_t r = rnd(), u;
    float f;
    if ((r & 15u) == 0) u = special[(r >> 4) & 7u];
    else u = (rnd() & 0x807FFFFFu) | ((0x70u + rnd() % 0x18u) << 23);
    memcpy(&f, &u, 4);
    return f;
}
static void scramble(void)
{
    RecompXmm *x = &g_regs.r_xmm0;
    int i, k;
    g_regs.r_eax = rnd(); g_regs.r_ecx = rnd(); g_regs.r_edx = rnd(); g_regs.r_ebx = rnd();
    g_regs.r_esi = rnd(); g_regs.r_edi = rnd();
    for (i = 0; i < 8; ++i) g_regs.r_fp_stack[i] = (double)(int32_t)rnd() / 4096.0;
    g_regs.r_fp_top = (int)(rnd() & 7u);
    g_regs.r_fp_cmp = (int)(rnd() % 4u) - 1;
    g_regs.r_fp_cc = (uint16_t)(rnd() & 0x4700u);
    for (i = 0; i < 8; ++i)
        for (k = 0; k < 4; ++k) x[i].f[k] = rnd_float();
    for (i = 0; i < 8; ++i) (&g_regs.r_mm0)[i].q = (uint64_t)rnd() << 32 | rnd();
}

/* What every callee does: record the block it was handed, switch fibers, then change state the caller must see. */
static void callee(uint32_t tag, int pops)
{
    RecompRegs saved;
    s_log = mix(s_log, tag);
    s_log = mix(s_log, hash_regs());
    saved = g_regs;
    scramble();
    g_regs = saved;
    g_regs.r_eax = g_regs.r_eax * 3u + tag;
    g_regs.r_ecx ^= g_regs.r_edx >> 3;
    g_regs.r_edx += 0x101u;
    g_regs.r_esi = (g_regs.r_esi << 1) | tag;
    g_regs.r_xmm0.f[(tag >> 1) & 3u] += 1.5f;
    g_regs.r_xmm1.u[tag & 3u] ^= 0x00400000u;
    g_regs.r_xmm5.f[2] = (float)tag;
    g_regs.r_mm2.uw[tag & 3u] ^= (uint16_t)(0x1111u * tag);
    g_regs.r_mm6.q += tag;
    g_regs.r_fp_stack[(g_regs.r_fp_top + (int)(tag & 3u)) & 7] *= 0.5;
    if (tag & 1u) g_regs.r_fp_top = (g_regs.r_fp_top + 1) & 7;
    g_regs.r_fp_cmp = (int)(tag % 3u) - 1;
    g_regs.r_fp_cc ^= 0x4000u;
    MEM32(0x1000u + ((tag * 52u) & 0x3FFCu)) ^= tag * 0x01010101u;
    if (pops) g_regs.r_esp += 4; /* ret: pop the pushed return address */
}
#define CB(n) void cb_##n(void) { callee(0xC0u + (n), 1); }
CB(0) CB(1) CB(2) CB(3) CB(4) CB(5) CB(6) CB(7)
static void (*const s_cbs[8])(void) = {cb_0, cb_1, cb_2, cb_3, cb_4, cb_5, cb_6, cb_7};

recomp_func_t rp_lookup(uint32_t va)
{
    if ((va & 15u) == 15u) return 0; /* a miss: the macro's fallback path */
    return s_cbs[va & 7u];
}
void recomp_unimpl(const char *text, uint32_t va) { (void)text; callee(0x500u + (va & 0xFFu), 0); }
void recomp_spin_pause(uint32_t va) { callee(0x600u + (va & 0xFFu), 0); }
void ngb_rt_entry_slow(uint32_t va)
{
    callee(0x700u + (va & 0xFFu), 0);
    ngb_rt_entry_left = 2 + (int32_t)(rnd() & 3u);
}
int recomp_capture_entry(uint32_t va) { (void)va; return 0; }

int main(int argc, char **argv)
{
    unsigned seeds = argc > 1 ? (unsigned)strtoul(argv[1], 0, 10) : 64u, f, s;
    size_t i;
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)rp_mem;
    for (f = 0; f < rp_nfuncs; ++f)
        for (s = 0; s < seeds; ++s) {
            s_rng = 0x2545F4914F6CDD1Dull ^ ((uint64_t)f << 32) ^ (uint64_t)(s * 2654435761u + 1u);
            s_log = 0;
            for (i = 0; i < sizeof rp_mem; i += 4) { uint32_t w = rnd(); memcpy(rp_mem + i, &w, 4); }
            memset(&g_regs, 0, sizeof g_regs);
            scramble();
            g_regs.r_esp = 0xA000u;
            g_regs.r_fp_control_word = (uint16_t)((s & 1u) ? 0x027Fu : 0x007Fu);
            ngb_rt_entry_left = (s & 2u) ? 1 + (int32_t)(rnd() & 7u) : 0x7FFFFFFF;
            rp_funcs[f]();
            printf("%u %u %016llx %016llx %016llx\n", f, s, (unsigned long long)hash_regs(),
                   (unsigned long long)hash_mem(), (unsigned long long)s_log);
        }
    return 0;
}
