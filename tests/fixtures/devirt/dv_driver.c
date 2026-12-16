/* SPDX-License-Identifier: GPL-3.0-or-later
 * Driver of the devirtualisation differential test (tools/tests/test_devirt.py, ADR 0030 item d). Linked with the
 * synthetic lifted-style callers as generated, after tools/ngbtool/devirt.py, and after devirt.py plus
 * regpromote.py; every build prints one line per (function, seed) and the lines must be identical.
 *
 *   dv_driver <seeds> record <file>  the indirect-call tables hold a fixed set of targets (translated functions and
 *                                    one kernel thunk); NGB_ICALL_SITE records every (site, tag, target) and the
 *                                    table is written in the runtime's format (rt_runtime.cpp).
 *   dv_driver <seeds> test           every table slot is drawn at random per seed from a wider pool: recorded
 *                                    targets, translated functions never recorded, kernel thunks, an address inside
 *                                    the code range with no translated function, and non-code addresses, so armed
 *                                    sites see unseen targets and every fallback path runs.
 * Every callee hashes the register block it is handed and the guest stack, then changes registers and memory, so
 * a call to the wrong function, a skipped or doubled call, or a different esp shows in the output. The number of
 * generic dispatches goes to stderr ("generic <n>"); it is what the arms are meant to reduce. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dv_types.h"

RecompRegs g_regs;
ptrdiff_t g_xbox_mem_offset;
static uint8_t dv_mem[0x10000] __attribute__((aligned(16)));
int32_t ngb_rt_entry_left = 0x7FFFFFFF;
uint32_t g_recomp_capture_va;
uint8_t ngb_mmio_page[1u << 20];
uint32_t g_xbox_code_lo = 0x00010000u, g_xbox_code_hi = 0x00030000u;
int ngb_mmio_rd(uint32_t addr, unsigned size, uint64_t *value) { (void)addr; (void)size; (void)value; return 0; }
int ngb_mmio_wr(uint32_t addr, unsigned size, uint64_t value) { (void)addr; (void)size; (void)value; return 0; }

extern recomp_func_t dv_funcs[];
extern const unsigned dv_nfuncs;

static uint64_t s_rng, s_log, s_generic;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17;
    return (uint32_t)(s_rng >> 11);
}
static uint64_t mix(uint64_t h, uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h * 0xFF51AFD7ED558CCDull; }
static uint64_t hash_regs(void)
{
    uint64_t h = 1469598103934665603ull;
    h = mix(h, g_regs.r_eax); h = mix(h, g_regs.r_ecx); h = mix(h, g_regs.r_edx); h = mix(h, g_regs.r_esp);
    h = mix(h, g_regs.r_ebx); h = mix(h, g_regs.r_esi); h = mix(h, g_regs.r_edi);
    return h;
}
static uint64_t hash_mem(void)
{
    uint64_t h = 7;
    uint32_t w;
    size_t i;
    for (i = 0; i < sizeof dv_mem; i += 4) {
        memcpy(&w, dv_mem + i, 4);
        h = mix(h, w);
    }
    return h;
}

/* What every callee does: record who was called with which registers and stack top, then change state. */
static void callee(uint32_t tag)
{
    s_log = mix(s_log, tag);
    s_log = mix(s_log, hash_regs());
    s_log = mix(s_log, MEM32(g_regs.r_esp));  /* the return address the call site pushed */
    g_regs.r_eax = g_regs.r_eax * 3u + tag;
    g_regs.r_ecx ^= g_regs.r_edx >> 3;
    g_regs.r_edx += 0x101u + tag;
    g_regs.r_esi = (g_regs.r_esi << 1) | tag;
    g_regs.r_xmm0.f[tag & 3u] += 1.5f;
    MEM32(0x1000u + ((tag * 52u) & 0x3FFCu)) ^= tag * 0x01010101u;
    g_regs.r_esp += 4; /* ret: pop the return address */
}
#define CALLEE(x) void sub_000100##x##0(void) { callee(0x10u + 0x##x##u); }
CALLEE(0) CALLEE(1) CALLEE(2) CALLEE(3) CALLEE(4) CALLEE(5) CALLEE(6) CALLEE(7) CALLEE(8) CALLEE(9) CALLEE(A) CALLEE(B)

static void kernel_thunk(void) { callee(0x900u + (s_log & 0xFFu)); }
recomp_func_t dv_lookup_kernel(uint32_t va) { return va >= 0xFE000000u ? kernel_thunk : 0; }
void dv_miss(uint32_t kind, uint32_t va) { s_log = mix(s_log, 0x5000u + kind); s_log = mix(s_log, va); }
void dv_generic(uint32_t kind) { (void)kind; ++s_generic; }

void recomp_unimpl(const char *text, uint32_t va) { (void)text; callee(0x500u + (va & 0xFFu)); }
void recomp_spin_pause(uint32_t va) { (void)va; }
void ngb_rt_entry_slow(uint32_t va) { (void)va; ngb_rt_entry_left = 0x7FFFFFFF; }
int recomp_capture_entry(uint32_t va) { (void)va; return 0; }

/* NGB_ICALL_SITE's runtime side (rt_runtime.cpp has the real one): a small open table, written in the same format. */
int ngb_rt_icall_recording;
static struct { uint32_t site, tag, target, flags; uint64_t count; } s_rec[4096];
static unsigned s_nrec;
void ngb_rt_icall_record(uint32_t site, uint32_t tag, uint32_t target)
{
    unsigned i;
    const uint32_t code = DV_IS_CODE(target) ? 1u : 0u;
    for (i = 0; i < s_nrec; ++i)
        if (s_rec[i].site == site && s_rec[i].tag == tag && s_rec[i].target == target) break;
    if (i == s_nrec) {
        if (s_nrec == 4096) abort();
        s_rec[i].site = site; s_rec[i].tag = tag; s_rec[i].target = target; s_rec[i].flags = code; s_rec[i].count = 0;
        ++s_nrec;
    }
    s_rec[i].flags &= code;
    ++s_rec[i].count;
}

#define TABLE 0x6000u   /* four tables of 8 slots: 0x6000, 0x6020, 0x6040, 0x6060 */
static const uint32_t k_recorded[8] = {0x00010000u, 0x00010010u, 0xFE000010u, 0x00010020u,
                                       0x00010030u, 0x00010040u, 0x00010050u, 0x00010060u};
static const uint32_t k_pool[] = {0x00010000u, 0x00010010u, 0x00010020u, 0x00010030u, 0x00010040u, 0x00010050u,
                                  0x00010060u, 0x00010070u, 0x00010080u, 0x00010090u, 0x000100A0u, 0x000100B0u,
                                  0xFE000010u, 0xFE000020u, 0x00010004u, 0x00000040u, 0x00050000u, 0x00000000u};

int main(int argc, char **argv)
{
    unsigned seeds = argc > 1 ? (unsigned)strtoul(argv[1], 0, 10) : 16u, f, s, t, k;
    const int record = argc > 3 && strcmp(argv[2], "record") == 0;
    size_t i;
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)dv_mem;
    ngb_rt_icall_recording = record;
    for (f = 0; f < dv_nfuncs; ++f)
        for (s = 0; s < seeds; ++s) {
            s_rng = 0x2545F4914F6CDD1Dull ^ ((uint64_t)f << 32) ^ (uint64_t)(s * 2654435761u + 1u);
            s_log = 0;
            for (i = 0; i < sizeof dv_mem; i += 4) { uint32_t w = rnd(); memcpy(dv_mem + i, &w, 4); }
            for (t = 0; t < 4; ++t)
                for (k = 0; k < 8; ++k)
                    MEM32(TABLE + t * 0x20u + k * 4u) =
                        record ? k_recorded[k] : k_pool[rnd() % (sizeof k_pool / sizeof k_pool[0])];
            memset(&g_regs, 0, sizeof g_regs);
            g_regs.r_eax = rnd(); g_regs.r_ecx = rnd(); g_regs.r_edx = rnd(); g_regs.r_ebx = rnd();
            g_regs.r_esi = rnd(); g_regs.r_edi = rnd();
            g_regs.r_esp = 0xA000u;
            dv_funcs[f]();
            printf("%u %u %016llx %016llx %016llx\n", f, s, (unsigned long long)hash_regs(),
                   (unsigned long long)hash_mem(), (unsigned long long)s_log);
        }
    fprintf(stderr, "generic %llu\n", (unsigned long long)s_generic);
    if (record) {
        FILE *out = fopen(argv[3], "w");
        if (!out) return 2;
        fprintf(out, "# ngb-icall-sites 1\n# synthetic\n");
        for (i = 0; i < s_nrec; ++i)
            fprintf(out, "%08x %u %08x %llu %u\n", s_rec[i].site, s_rec[i].tag, s_rec[i].target,
                    (unsigned long long)s_rec[i].count, s_rec[i].flags);
        fclose(out);
    }
    return 0;
}
