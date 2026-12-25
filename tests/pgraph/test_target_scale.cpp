// SPDX-License-Identifier: GPL-3.0-or-later
// Internal resolution / MSAA rules shared by the GPU backends (src/pgraph/target_scale.hpp).
#include "../../src/pgraph/target_scale.hpp"

#include <cstdio>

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
    namespace sc = ngb::pgraph::scale;
    using ngb::gfx::IRect;
    ngb::gfx::NvQuality q;
    q.scale = 9.0;
    q.anisotropy = 40;
    q.msaa = 3;
    q.lod_bias = -1.0f;
    ngb::gfx::NvQuality n = sc::normalize(q);
    check(n.scale == ngb::gfx::kMaxCustomScale && n.anisotropy == 16 && n.msaa == 2 && n.lod_bias == 0.0f, "clamps high");
    q.scale = 0.1;
    q.anisotropy = 0;
    q.msaa = 8;
    q.lod_bias = 5.0f;
    n = sc::normalize(q);
    check(n.scale == ngb::gfx::kMinCustomScale && n.anisotropy == 1 && n.msaa == 4 && n.lod_bias == 2.0f, "clamps low / MSAA 4");
    check(sc::scaled(640, 1.5) == 960 && sc::scaled(1, 0.5) == 1 && sc::scaled(4000, 3.0) == 4096, "scaled edge");
    const IRect r{10, 20, 30, 40};
    const IRect same = sc::to_target(r, 640, 480, 640, 480);
    check(same.x0 == 10 && same.y1 == 40, "1x unchanged");
    const IRect t = sc::to_target(r, 640, 480, 960, 720);
    check(t.x0 == 15 && t.y0 == 30 && t.x1 == 45 && t.y1 == 60, "1.5x edges");
    const IRect a = sc::to_target(IRect{0, 0, 7, 7}, 640, 480, 1280 * 5 / 4, 600), b = sc::to_target(IRect{7, 7, 14, 14}, 640, 480, 1280 * 5 / 4, 600);
    check(a.x1 == b.x0 && a.y1 == b.y0, "adjacent rectangles stay adjacent");
    ngb::gfx::NvRaster ra;
    ra.poly_offset = true;
    ra.offset_units = 2.0f;
    ra.offset_factor = 1.5f;
    sc::DepthBias db = sc::depth_bias(ra, true, 1280, 640);
    check(db.on && db.constant == 2.0f && db.slope == 3.0f, "slope scales, constant stays");
    check(!sc::depth_bias(ra, false, 1280, 640).on, "no zeta: off");
    if (failures) return 1;
    std::printf("target_scale: OK\n");
    return 0;
}
