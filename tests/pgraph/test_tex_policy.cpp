// SPDX-License-Identifier: GPL-3.0-or-later
// Shared texture decisions (src/pgraph/tex_policy.hpp): the BC switch and the bytes per level.
#include "../../src/pgraph/tex_policy.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    namespace tex = ngb::pgraph::tex;
    ngb::gfx::NvTexture t;
    t.w = 10;
    t.h = 6;
    t.rgba.assign(240, 1);
    t.mips.push_back(std::vector<std::uint8_t>(5 * 3 * 4, 2));
    check(tex::level_bytes(t, 0) == 240 && tex::level_bytes(t, 1) == 60, "RGBA8 levels");
    check(&tex::level_data(t, 1) == &t.mips[0], "RGBA8 level data");
    t.bc = 1;
    t.blocks = {std::vector<std::uint8_t>(3 * 2 * 8, 3), std::vector<std::uint8_t>(2 * 1 * 8, 4)};
    check(tex::level_bytes(t, 0) == 48 && tex::level_bytes(t, 1) == 16, "BC1: 8 bytes per 4x4 block, partial blocks round up");
    check(&tex::level_data(t, 0) == &t.blocks[0], "BC level data");
    t.bc = 3;
    check(tex::level_bytes(t, 0) == 96, "BC3: 16 bytes per block");
    t.w = t.h = 1;
    check(tex::level_bytes(t, 0) == 16, "1x1 BC3 is one block");
    unsetenv("NGB_PGRAPH_NO_BC");
    check(tex::bc_allowed_from_env(), "BC allowed by default");
    setenv("NGB_PGRAPH_NO_BC", "1", 1);
    check(!tex::bc_allowed_from_env(), "NGB_PGRAPH_NO_BC turns it off");
    unsetenv("NGB_PGRAPH_NO_BC");
    {
        ngb::gfx::NvTexStage st;
        st.min_linear = true;
        st.mip = 1;
        check(tex::anisotropy(st, 3, 8, true, true, 16.0f) == 8, "preset on mipmapped linear minification");
        check(tex::anisotropy(st, 0, 8, true, true, 16.0f) == 1, "one level: the game's sampler");
        check(tex::anisotropy(st, 3, 8, true, false, 16.0f) == 1, "device without anisotropy");
        check(tex::anisotropy(st, 3, 16, true, true, 4.0f) == 4, "capped by the device");
        st.max_aniso = 4;
        check(tex::anisotropy(st, 3, 1, true, true, 16.0f) == 4 && tex::anisotropy(st, 3, 1, false, true, 16.0f) == 1, "the title's own max");
        st.min_linear = false;
        check(tex::anisotropy(st, 3, 8, true, true, 16.0f) == 1, "point-sampled minification");
    }
    {   // Eviction order: never the last two frames; dead first, then least recently used; idle entries at a flip.
        struct E {
            std::uint64_t last_use, bytes;
            bool dead;
        };
        auto run = [](std::map<std::uint64_t, E> m, std::uint64_t bytes, tex::EvictParams p, std::vector<std::uint64_t>* out) {
            tex::evict(m, bytes, p, [](const E& e) { return tex::EvictUse{e.last_use, e.bytes, e.dead}; },
                       [&](std::map<std::uint64_t, E>::iterator it, bool) { out->push_back(it->first), m.erase(it); });
            return bytes;
        };
        const std::map<std::uint64_t, E> m = {{1, {10, 100, false}}, {2, {5, 100, false}}, {3, {50, 100, true}},
                                              {4, {99, 100, true}}, {5, {100, 100, false}}};
        std::vector<std::uint64_t> o;
        std::uint64_t left = run(m, 500, tex::EvictParams{100, 300, 50, false}, &o);   // 250 must remain: 3 go
        check(o == std::vector<std::uint64_t>({3, 2, 1}) && left == 200, "dead first, then LRU, until the need fits");
        o.clear();
        run(m, 500, tex::EvictParams{100, 300, 50, true}, &o);
        check(o == std::vector<std::uint64_t>({2, 1, 3}), "lru_only: plain LRU");
        o.clear();
        left = run(m, 500, tex::EvictParams{60, 1000, 0, false}, &o);   // under the budget: nothing idle yet
        check(o.empty() && left == 500, "under the budget nothing goes before it is idle");
        o.clear();
        run(m, 500, tex::EvictParams{80, 1000, 0, false}, &o);   // a dead entry idle 30 frames goes at a flip
        check(o == std::vector<std::uint64_t>({3}), "a dead entry idle for 30 frames goes at a flip, under the budget too");
        o.clear();
        run(m, 500, tex::EvictParams{1810, 1000, 0, false}, &o);
        check(o == std::vector<std::uint64_t>({3, 4, 2, 1}), "at a flip: idle dead ones, then live ones idle for 1800 frames");
        unsetenv("NGB_PGRAPH_TEX_EVICT");
        check(!tex::evict_lru_only_from_env(), "dead-first by default");
        setenv("NGB_PGRAPH_TEX_EVICT", "lru", 1);
        check(tex::evict_lru_only_from_env(), "NGB_PGRAPH_TEX_EVICT=lru: plain LRU");
        unsetenv("NGB_PGRAPH_TEX_EVICT");
    }
    if (failures) return 1;
    std::printf("tex_policy: OK\n");
    return 0;
}
