// SPDX-License-Identifier: GPL-3.0-or-later
// Gate G1 for the gameplay hot-function hooks (src/recomp_rt/ngb_hk.h): each pure stage against references written
// from the instruction semantics and the C conversion rules, on synthetic values only (edge values and random ones).
#include "ngb_hk.h"

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

int g_fail = 0;
uint64_t g_checks = 0;

#define CHECK(cond, ...)                                             \
    do {                                                             \
        ++g_checks;                                                  \
        if (!(cond)) {                                               \
            if (g_fail++ < 20) {                                     \
                std::fprintf(stderr, "%s:%d: ", __FILE__, __LINE__); \
                std::fprintf(stderr, __VA_ARGS__);                   \
                std::fputc('\n', stderr);                            \
            }                                                        \
        }                                                            \
    } while (0)

uint64_t g_rng = 0x2545F4914F6CDD1Dull;
uint64_t rnd64() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}
double rnd_double() {
    // Mostly game-sized values (|x| < 2^24 with fractions), some huge, some tiny, some raw bit patterns.
    switch (rnd64() % 4) {
    case 0: return (double(int64_t(rnd64() % 33554432)) - 16777216.0) / double(1u << (rnd64() % 12));
    case 1: return std::ldexp(double(int64_t(rnd64() >> 11)) - 4503599627370496.0, int(rnd64() % 80) - 60);
    case 2: return (double(rnd64() % 2000001) - 1000000.0) / 1000.0 + 0.5;
    default: {
        uint64_t b = rnd64();
        double d;
        std::memcpy(&d, &b, 8);
        return d;
    }
    }
}
uint32_t bits(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}

constexpr double kTwo63 = 9223372036854775808.0;

// ---- fist64: the four rounding modes and the integer-indefinite value ----
int64_t ref_fist(double x, unsigned rc) {
    if (std::isnan(x)) return INT64_MIN;
    double r;
    if (rc == 1) r = std::floor(x);
    else if (rc == 2) r = std::ceil(x);
    else if (rc == 3) r = std::trunc(x);
    else {
        // Ties to even, written out: the nearest integer, and on an exact half the even neighbour.
        const double f = std::floor(x), frac = x - f;
        r = frac < 0.5 ? f : frac > 0.5 ? f + 1.0 : (std::fmod(f, 2.0) == 0.0 ? f : f + 1.0);
    }
    if (r < -kTwo63 || r >= kTwo63) return INT64_MIN;
    return int64_t(r);
}

void test_fist() {
    const double edge[] = {0.0, -0.0, 0.5, 1.5, 2.5, -0.5, -1.5, -2.5, 0.49999999999999994, 1e300, -1e300, INFINITY,
                           -INFINITY, NAN, kTwo63, -kTwo63, std::nextafter(kTwo63, 0.0), std::nextafter(-kTwo63, -1e300),
                           4294967295.5, 4294967296.5, -4294967296.5, 1e-310};
    for (unsigned rc = 0; rc < 4; ++rc) {
        const uint16_t cw = uint16_t(0x027F | (rc << 10));
        for (double x : edge) CHECK(ngb_hk_fist64(x, cw) == ref_fist(x, rc), "fist rc=%u x=%a", rc, x);
        for (int i = 0; i < 200000; ++i) {
            const double x = rnd_double();
            CHECK(ngb_hk_fist64(x, cw) == ref_fist(x, rc), "fist rc=%u x=%a", rc, x);
        }
    }
}

// ---- round24: significand rounded to 24 bits, exponent range kept ----
void test_round24() {
    for (int i = 0; i < 200000; ++i) {
        const double x = rnd_double();
        const double r = ngb_hk_round24(x);
        if (std::isnan(x)) {
            CHECK(std::isnan(r), "round24 NaN");
            continue;
        }
        if (std::isinf(x) || x == 0.0) {
            CHECK(r == x && std::signbit(r) == std::signbit(x), "round24 %a", x);
            continue;
        }
        // Reference: scale the significand to [2^23, 2^24), round half to even as an integer, scale back.
        int e;
        const double m = std::frexp(x, &e);  // |m| in [0.5, 1)
        const double s = std::ldexp(m, 24);
        const double fl = std::floor(s), frac = s - fl;
        const double q = frac < 0.5 ? fl : frac > 0.5 ? fl + 1.0 : (std::fmod(fl, 2.0) == 0.0 ? fl : fl + 1.0);
        const double ref = std::ldexp(q, e - 24);
        CHECK(r == ref, "round24 x=%a got %a want %a", x, r, ref);
    }
}

// ---- ftol: truncation toward zero, and the intermediate values the helper leaves ----
void test_ftol() {
    struct Vec {
        double x;
        uint16_t cw;
        int64_t result;
        uint32_t ecx;  // 0: not checked (no correction)
    };
    // Worked by hand from the helper's description (control word 0x027F: nearest, 53-bit; 0x007F: nearest, 24-bit).
    const Vec v[] = {
        {2.75, 0x027F, 2, 0x3E7FFFFFu},    // rounds to 3, diff -0.25 (0xBE800000), carry: 3 - 1
        {-2.75, 0x027F, -2, 0x3E7FFFFFu},  // rounds to -3, diff 0.25, sign flipped to 0xBE800000, carry: -3 + 1
        {2.25, 0x027F, 2, 0xBE7FFFFFu},    // rounds to 2, diff 0.25 (0x3E800000): no carry
        {-2.25, 0x027F, -2, 0xBE7FFFFFu},  // rounds to -2, diff -0.25, sign flipped to 0x3E800000: no carry
        {3.0, 0x027F, 3, 0x7FFFFFFFu},     // exact: diff 0
        {-3.0, 0x0E7F, -3, 0xFFFFFFFFu},   // truncating control word, exact: diff 0, sign flipped to 0x80000000
        {0.75, 0x027F, 0, 0},              // rounds to 1, diff -0.25: 1 - 1
        {0.25, 0x027F, 0, 0},              // rounds to 0: the special case
        {4294967295.75, 0x027F, 4294967295ll, 0},  // rounds to 2^32 (low word 0): the high word decides the sign
        {-4294967295.75, 0x027F, -4294967295ll, 0},
        {1e30, 0x027F, INT64_MIN, 0},      // out of range: integer-indefinite, no correction
        {NAN, 0x027F, INT64_MIN, 0},
        {-kTwo63, 0x027F, INT64_MIN, 0},   // exactly the indefinite value: no correction
    };
    for (const Vec& t : v) {
        ngb_hk_ftol_out o;
        ngb_hk_ftol(t.x, t.cw, &o);
        CHECK(o.result == t.result, "ftol %a cw %04x: %lld, want %lld", t.x, t.cw, (long long)o.result, (long long)t.result);
        if (t.ecx && o.corrected) CHECK(o.ecx == t.ecx, "ftol %a ecx %08x want %08x", t.x, o.ecx, t.ecx);
        CHECK(o.in_single == bits(float(t.x)), "ftol single");
    }
    // Every control word: the result is the C truncation for values in range, the indefinite value otherwise.
    for (unsigned rc = 0; rc < 4; ++rc)
        for (unsigned pc = 0; pc < 4; ++pc) {
            const uint16_t cw = uint16_t(0x007F | (pc << 8) | (rc << 10));
            for (int i = 0; i < 100000; ++i) {
                const double x = rnd_double();
                ngb_hk_ftol_out o;
                ngb_hk_ftol(x, cw, &o);
                const double t = std::trunc(x);
                const int64_t want = (std::isnan(x) || ngb_hk_fist64(x, cw) == INT64_MIN) ? INT64_MIN : int64_t(t);
                CHECK(o.result == want, "ftol rc=%u pc=%u x=%a: %lld want %lld", rc, pc, x, (long long)o.result,
                      (long long)want);
                CHECK(o.rounded == ngb_hk_fist64(x, cw) && o.rounded_d == double(o.rounded), "ftol rounded");
                if (o.corrected) {
                    const double d = x - o.rounded_d;
                    CHECK(o.diff == (pc == 0 ? ngb_hk_round24(d) : d), "ftol diff");
                    CHECK(o.diff_single == bits(float(o.diff)), "ftol diff single");
                }
            }
        }
}

}  // namespace

int main() {
    test_fist();
    test_round24();
    test_ftol();
    std::printf("hk: %llu checks, %d failed\n", (unsigned long long)g_checks, g_fail);
    return g_fail ? 1 : 0;
}
