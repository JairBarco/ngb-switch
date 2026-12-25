// SPDX-License-Identifier: GPL-3.0-or-later
// Shared texture decisions (src/pgraph/tex_policy.hpp): the BC switch and the bytes per level.
#include "../../src/pgraph/tex_policy.hpp"

#include <cstdio>
#include <cstdlib>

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
    if (failures) return 1;
    std::printf("tex_policy: OK\n");
    return 0;
}
