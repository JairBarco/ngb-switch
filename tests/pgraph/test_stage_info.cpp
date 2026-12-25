// SPDX-License-Identifier: GPL-3.0-or-later
// Render-target and shadow-map stage info and the shadow switches shared by the GPU backends (src/pgraph/stage_info.hpp).
#include "../../src/pgraph/stage_info.hpp"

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
    namespace st = ngb::pgraph::stage;
    using ngb::gfx::NvTexStage;
    unsetenv("NGB_PGRAPH_SHADOWS");
    check(st::shadows_env() == -1, "unset");
    check(st::shadow_maps_on(-1, true) && !st::shadow_maps_on(-1, false), "the preset decides");
    setenv("NGB_PGRAPH_SHADOWS", "map", 1);
    check(st::shadows_env() == 1 && st::shadow_maps_on(st::shadows_env(), false), "map forces on");
    setenv("NGB_PGRAPH_SHADOWS", "lit", 1);
    check(st::shadows_env() == 0 && !st::shadow_maps_on(st::shadows_env(), true), "other forces off");
    unsetenv("NGB_PGRAPH_SHADOWS");

    float info[st::kInfoFloats] = {};
    NvTexStage ts;
    ts.rt.tex_w = 64;
    ts.rt.tex_h = 32;
    ts.rt.surf_w = 128;
    ts.rt.surf_h = 64;
    ts.rt.opaque = true;
    ts.wrap_u = ngb::gfx::NvWrap::Wrap;
    ts.wrap_v = ngb::gfx::NvWrap::Mirror;
    ts.unnormalized = true;
    st::rt_stage(ts, info, 1);
    check(info[7] == 100.0f + (1 | 2 | 16), "rt flags: opaque, wrap u, mirror v");
    check(info[5] == 1.0f / 64 && info[6] == 1.0f / 32 && info[22] == 0.5f && info[23] == 0.5f, "rt scale and region");

    NvTexStage sh;
    sh.zs.func = 3;
    sh.zs.tex_w = sh.zs.surf_w = 256;
    sh.zs.tex_h = 128;
    sh.zs.surf_h = 256;
    sh.zs.zdiv = 4.0f;
    sh.mag_linear = true;
    ngb::gfx::ShadowPcfBudget b;
    ngb::gfx::NvQuality q;
    q.shadow_pcf = true;
    check(st::shadow_pcf(sh, q, b), "filtered, Shadows High: PCF");
    q.shadow_pcf = false;
    check(!st::shadow_pcf(sh, q, b), "Shadows Low: one compare");
    st::shadow_stage(sh, true, info, 2);
    check(info[11] == 211.0f && info[9] == 1.0f && info[24] == 1.0f && info[25] == 0.5f && info[30] == 0.25f, "shadow stage");
    st::shadow_stage(sh, false, info, 2);
    check(info[11] == 203.0f, "shadow without PCF");
    if (failures) return 1;
    std::printf("stage_info: OK\n");
    return 0;
}
