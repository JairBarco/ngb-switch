// SPDX-License-Identifier: GPL-3.0-or-later
// Gate G1 of ADR 0037: the movie kernels (src/recomp_rt/ngb_mv_kernels.h) against independent references written
// from the description of each stage, on synthetic inputs only (random tables and planes, edge values). The NEON
// bodies are checked on AArch64 hosts, the portable bodies elsewhere.
#include "ngb_mv_kernels.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

int g_fail = 0;
uint64_t g_checks = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            if (g_fail++ < 20) {                                               \
                std::fprintf(stderr, "%s:%d: ", __FILE__, __LINE__);           \
                std::fprintf(stderr, __VA_ARGS__);                             \
                std::fputc('\n', stderr);                                      \
            }                                                                  \
        }                                                                      \
    } while (0)

uint64_t g_rng = 0x9E3779B97F4A7C15ull;
uint32_t rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return uint32_t(g_rng >> 16);
}

// ---------------------------------------------------------------- colour conversion
// Reference: one pixel at a time, lane by lane, in plain integer arithmetic.
int16_t entry_lane(const uint8_t* tab, unsigned table, unsigned index, unsigned lane) {
    const uint8_t* e = tab + table * 0x800 + index * 8 + lane * 2;
    return int16_t(uint16_t(e[0] | (e[1] << 8)));
}

void colour_reference(const uint8_t* tab, const uint8_t* luma, long ls, const uint8_t* ca, long cas,
                      const uint8_t* cb, long cbs, uint8_t* dst, long row1, long adv, unsigned groups,
                      unsigned pairs) {
    for (unsigned p = 0; p < pairs; ++p)
        for (unsigned r = 0; r < 2; ++r)
            for (unsigned x = 0; x < groups * 16; ++x) {
                const unsigned c = x / 2;
                const uint8_t l = luma[long(2 * p + r) * ls + x];
                const uint8_t a = ca[long(p) * cas + c], b = cb[long(p) * cbs + c];
                for (unsigned i = 0; i < 4; ++i) {
                    int sum = entry_lane(tab, 1, a, i) + entry_lane(tab, 2, b, i) + entry_lane(tab, 0, l, i);
                    sum = int16_t(uint16_t(sum & 0xFFFF));  // 16-bit lanes wrap
                    int v = sum >> 6;                       // arithmetic shift
                    v = v < 0 ? 0 : v > 255 ? 255 : v;
                    dst[long(p) * adv + long(r) * row1 + 4 * x + i] = uint8_t(v);
                }
            }
}

void test_colour_case(unsigned groups, unsigned pairs, int table_kind) {
    std::vector<uint8_t> tab(0x1800);
    for (size_t i = 0; i < tab.size(); i += 2) {
        int16_t v;
        switch (table_kind) {
            case 0: v = int16_t(rnd()); break;                          // full range: wrap and saturation
            case 1: v = int16_t(int(rnd() % 24000) - 12000); break;     // no wrap, both saturation ends
            default: v = int16_t(int(rnd() % 4096) - 1024); break;      // mostly in range
        }
        tab[i] = uint8_t(v);
        tab[i + 1] = uint8_t(uint16_t(v) >> 8);
    }
    const long ls = long(groups * 16 + (rnd() % 3) * 16);
    const long cas = long(groups * 8 + (rnd() % 3) * 8), cbs = long(groups * 8 + (rnd() % 2) * 8);
    const long row1 = long(groups * 64 + (rnd() % 2) * 32), adv = row1 + long(groups * 64 + (rnd() % 2) * 64);
    std::vector<uint8_t> luma(size_t(ls) * 2 * pairs), ca(size_t(cas) * pairs), cb(size_t(cbs) * pairs);
    for (auto& v : luma) v = uint8_t(rnd());
    for (auto& v : ca) v = uint8_t(rnd());
    for (auto& v : cb) v = uint8_t(rnd());
    if (pairs > 1) {  // the edge indices
        luma[0] = 0;
        luma[1] = 255;
        ca[0] = 0;
        cb[0] = 255;
    }
    const size_t out_len = size_t(adv) * pairs + 64;
    std::vector<uint8_t> got(out_len, 0xA5), want(out_len, 0xA5);
    colour_reference(tab.data(), luma.data(), ls, ca.data(), cas, cb.data(), cbs, want.data(), row1, adv, groups,
                     pairs);
    ngb_mv_colour_job j;
    j.tab = tab.data();
    j.luma = luma.data();
    j.luma_stride = ls;
    j.ca = ca.data();
    j.ca_adv = cas;
    j.cb = cb.data();
    j.cb_adv = cbs;
    j.dst = got.data();
    j.dst_row1 = row1;
    j.dst_adv = adv;
    j.groups = groups;
    j.pairs = pairs;
    ngb_mv_colour(&j);
    size_t first = out_len;
    for (size_t i = 0; i < out_len; ++i)
        if (got[i] != want[i]) {
            first = i;
            break;
        }
    CHECK(first == out_len, "colour groups=%u pairs=%u tables=%d: byte %zu is %u, want %u (padding untouched)",
          groups, pairs, table_kind, first, first < out_len ? got[first] : 0, first < out_len ? want[first] : 0);
}

void test_colour() {
    for (int kind = 0; kind < 3; ++kind)
        for (unsigned groups : {1u, 2u, 5u, 40u})
            for (unsigned pairs : {1u, 2u, 7u}) test_colour_case(groups, pairs, kind);
    for (int i = 0; i < 40; ++i) test_colour_case(1 + rnd() % 48, 1 + rnd() % 12, int(rnd() % 3));
}

}  // namespace

int main() {
    test_colour();
    std::printf("test_mv: %llu checks, %d failure(s)\n", (unsigned long long)g_checks, g_fail);
    return g_fail ? 1 : 0;
}
