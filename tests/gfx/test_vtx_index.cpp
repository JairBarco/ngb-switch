// SPDX-License-Identifier: GPL-3.0-or-later
// src/gfx/vtx_index.hpp: every fast routine against its scalar reference on random inputs from a fixed seed, all
// primitive shapes, counts 0..300 (odd counts, SIMD tails) and misaligned starts.
#include "../../src/gfx/vtx_index.hpp"
#include "test_util.hpp"

#include <cstdint>
#include <random>
#include <vector>

using namespace ngb::gfx;

namespace {
std::vector<std::uint32_t> random_words(std::mt19937& rng, std::size_t n, int mode) {
    std::vector<std::uint32_t> v(n);
    for (auto& x : v) {
        switch (mode) {
        case 0: x = rng(); break;                             // full range
        case 1: x = 1000 + rng() % 64; break;                 // a tight span (vertex indices)
        case 2: x = rng() % 2 ? 0u : ~0u; break;              // the extremes
        default: x = static_cast<std::uint32_t>(rng() % 0x10000); break;   // ARRAY_ELEMENT16
        }
    }
    return v;
}
}  // namespace

TEST(minmax_matches_reference) {
    std::mt19937 rng(1234);
    for (int mode = 0; mode < 4; ++mode)
        for (std::size_t n = 0; n <= 300; ++n)
            for (std::size_t skew = 0; skew < 4; ++skew) {   // start 0..3 words into the buffer: misaligned loads
                std::vector<std::uint32_t> buf = random_words(rng, n + skew, mode);
                std::uint32_t lo = 1, hi = 2, rlo = 3, rhi = 4;
                vtx::minmax(buf.data() + skew, n, &lo, &hi);
                vtx::minmax_ref(buf.data() + skew, n, &rlo, &rhi);
                CHECK_EQ(lo, rlo);
                CHECK_EQ(hi, rhi);
            }
    std::uint32_t lo = 0, hi = 1;
    vtx::minmax(nullptr, 0, &lo, &hi);
    CHECK_EQ(lo, ~0u);
    CHECK_EQ(hi, 0u);
}

TEST(minmax_finds_extremes_in_every_lane_and_tail) {
    for (std::size_t n : {1u, 7u, 15u, 16u, 17u, 31u, 33u, 64u, 65u})
        for (std::size_t at = 0; at < n; ++at) {
            std::vector<std::uint32_t> v(n, 500);
            v[at] = 3;
            v[(at + 1) % n] = n > 1 ? 900 : 3;
            std::uint32_t lo, hi, rlo, rhi;
            vtx::minmax(v.data(), n, &lo, &hi);
            vtx::minmax_ref(v.data(), n, &rlo, &rhi);
            CHECK_EQ(lo, rlo);
            CHECK_EQ(hi, rhi);
        }
}

TEST(rebase_matches_reference) {
    std::mt19937 rng(99);
    for (int mode = 0; mode < 4; ++mode)
        for (std::size_t n = 0; n <= 300; ++n)
            for (std::size_t skew = 0; skew < 4; ++skew) {
                std::vector<std::uint32_t> in = random_words(rng, n + skew, mode);
                const std::uint32_t base = mode == 1 ? 1000u : static_cast<std::uint32_t>(rng());   // wraps when above
                std::vector<std::uint32_t> a(n + skew + 1, 0xDEADBEEF), b(n + skew + 1, 0xDEADBEEF);
                vtx::rebase(in.data() + skew, n, base, a.data() + skew);
                vtx::rebase_ref(in.data() + skew, n, base, b.data() + skew);
                CHECK(a == b);   // including the untouched guard words
            }
}

TEST(tri_list_matches_reference_for_every_primitive) {
    std::mt19937 rng(7);
    for (unsigned prim = 1; prim <= 12; ++prim)   // points/lines and out-of-range codes too (no triangles)
        for (std::size_t n = 0; n <= 300; ++n)
            for (int mapped = 0; mapped < 2; ++mapped) {
                std::vector<std::uint32_t> map = random_words(rng, n, 1);
                const std::uint32_t* m = mapped ? map.data() : nullptr;
                const std::size_t sz = vtx::tri_list_size(prim, n);
                std::vector<std::uint32_t> ref(3 * n + 16, 0xA5A5A5A5u), out(3 * n + 16, 0xA5A5A5A5u);
                const std::size_t wr = vtx::tri_list_ref(prim, n, m, ref.data());
                const std::size_t wo = vtx::tri_list(prim, n, m, out.data());
                CHECK_EQ(wr, sz);
                CHECK_EQ(wo, sz);
                CHECK(ref == out);
            }
}

TEST(tri_list_fused_rebase_matches_rebase_then_list) {
    std::mt19937 rng(11);
    for (unsigned prim = 1; prim <= 12; ++prim)
        for (std::size_t n = 0; n <= 300; ++n)
            for (std::size_t skew = 0; skew < 4; ++skew) {   // misaligned element arrays (the NEON rebase)
                std::vector<std::uint32_t> g = random_words(rng, n + skew, prim & 1 ? 1 : 0);
                const std::uint32_t base = prim & 1 ? 1000u : static_cast<std::uint32_t>(rng());
                std::vector<std::uint32_t> map(n);
                vtx::rebase_ref(g.data() + skew, n, base, map.data());
                std::vector<std::uint32_t> ref(3 * n + 16, 0xA5A5A5A5u), out(3 * n + 16, 0xA5A5A5A5u);
                const std::size_t wr = vtx::tri_list_ref(prim, n, map.data(), ref.data());
                const std::size_t wo = vtx::tri_list(prim, n, g.data() + skew, base, out.data());
                CHECK_EQ(wr, wo);
                CHECK(ref == out);
            }
}

TEST(tri_list_strip_winding) {
    std::uint32_t out[12];
    CHECK_EQ(vtx::tri_list(vtx::kTriStrip, 5, nullptr, out), std::size_t(9));
    const std::uint32_t want[9] = {0, 1, 2, 2, 1, 3, 2, 3, 4};
    for (int i = 0; i < 9; ++i) CHECK_EQ(out[i], want[i]);
    CHECK_EQ(vtx::tri_list(vtx::kQuadStrip, 6, nullptr, out), std::size_t(12));
    const std::uint32_t qs[12] = {0, 1, 3, 0, 3, 2, 2, 3, 5, 2, 5, 4};
    for (int i = 0; i < 12; ++i) CHECK_EQ(out[i], qs[i]);
}

TEST_MAIN("vtx_index")
