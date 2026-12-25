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
    if (failures) return 1;
    std::printf("tex_policy: OK\n");
    return 0;
}
