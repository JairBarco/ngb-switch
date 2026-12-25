// SPDX-License-Identifier: GPL-3.0-or-later
// The replay tools' per-draw probe (tests/gfx/draw_probe.hpp) on synthetic draws: clip-space statistics and flags, index
// ranges, the record-only raw pass and its merge, the range parser and the vertex CSV. Synthetic data only.
#include "draw_probe.hpp"

#include <cmath>
#include <cstdio>
#include <limits>

using namespace ngb::gfx;
using namespace ngbt_probe;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
NvVertex v(float x, float y, float w) {
    NvVertex o;
    o.pos[0] = x;
    o.pos[1] = y;
    o.pos[2] = 0.5f;
    o.pos[3] = w;
    return o;
}
}  // namespace

int main() {
    NvCpuRenderer cpu;
    NvSurface s;
    s.color_offset = 0x1000;
    s.w = s.h = 16;
    s.color_format = 8;
    DrawProbe p(&cpu, DrawProbe::Options{false, 8.0f});
    NvDrawState st;
    st.blend.enable = true;
    st.zs.depth_test = true;
    st.stages[1].mode = NvTexMode::Shadow;
    p.draw(s, st, {v(-0.5f, -0.5f, 1), v(0.5f, -0.5f, 1), v(0, 0.5f, 1)});                              // clean
    p.draw_indexed(s, NvDrawState(), {v(0, 0, 1), v(1, 1, 1), v(0.002f, 0, 0.0005f), v(99, 0, 1)}, {0, 1, 2});   // small w; 3 not named
    p.draw(s, NvDrawState(), {v(20, 0, 1), v(0, 1, 1), v(1, 0, 1)});                                         // beyond the guard band
    const float nan = std::numeric_limits<float>::quiet_NaN(), den = std::numeric_limits<float>::denorm_min();
    p.draw(s, NvDrawState(), {v(nan, 0, 1), v(den, 0, 1), v(0, 1, 1)});
    const auto& r = p.records();
    check(r.size() == 4 && r[0].index == 0 && r[3].index == 3, "one record per draw, in order");
    check(!r[0].flagged() && r[0].blend && r[0].depth_test && r[0].shadow_stages == 1 && r[0].triangles == 1 && r[0].idx_max == 2,
          "clean draw: state recorded, nothing flagged");
    check(r[1].kind == 'i' && r[1].small_w && !r[1].outside && r[1].idx_min == 0 && r[1].idx_max == 2 && r[1].min_abs_w < 1e-3f,
          "small w flagged; only named vertices count (the far one is unnamed)");
    check(r[2].outside && std::fabs(r[2].max_ndc_x - 20.0f) < 1e-4f, "guard band flagged");
    check(r[3].nan_inf == 1 && r[3].denorm == 1 && r[3].flagged(), "NaN and denormal components counted");
    check(report_line(r[1]).find("small_w,") != std::string::npos && report_line(r[0]).back() == '-', "report line flags");

    {   // Eye-plane-crossing triangles, and those with a behind-the-eye vertex beyond the band.
        DrawProbe q(nullptr, DrawProbe::Options{false, 8.0f});
        q.draw(s, NvDrawState(), {v(0, 0, 1), v(1, 0, 1), v(0, 1, -1),          // crossing, behind vertex in band
                                  v(0, 0, 1), v(1, 0, 1), v(900, 0, -0.01f),    // crossing, behind vertex far
                                  v(0, 0, 1), v(1, 0, 1), v(0, 1, 1)});         // in front
        check(q.records().size() == 1 && q.records()[0].crossing == 2 && q.records()[0].crossing_far == 1 &&
                  report_line(q.records()[0]).find("cross=2 cross_far=1") != std::string::npos,
              "crossing and crossing_far counts");
    }
    // Record-only raw pass: draw_vp records the program hash without a target; merge copies kind and hash.
    DrawProbe ids(nullptr, DrawProbe::Options{true, 8.0f});
    check(ids.gpu_ff() && ids.gpu_vp() && !p.gpu_vp(), "raw record-only probe takes raw draws; the stats probe declines them");
    NvVpDraw d;
    d.program_hash = 0xabcdef;
    d.vertices = 3;
    std::vector<std::uint32_t> idx = {0, 1, 2};
    d.idx = &idx;
    for (int i = 0; i < 4; ++i) ids.draw_vp(s, NvDrawState(), d);
    std::vector<DrawRecord> merged = p.records();
    check(merge_raw(&merged, ids.records()) && merged[2].kind == 'v' && merged[2].vp_hash == 0xabcdef && merged[2].outside,
          "merge by index keeps the stats and adds kind and hash");
    std::vector<DrawRecord> shorter(merged.begin(), merged.begin() + 2);
    check(!merge_raw(&shorter, ids.records()), "a count mismatch does not merge");

    // Review fixes: an empty draw and an all-NaN-w draw have no clip statistics (n/a, not small_w).
    DrawProbe e(nullptr, DrawProbe::Options{});
    e.draw(s, NvDrawState(), {});
    e.draw(s, NvDrawState(), {v(0, 0, nan), v(1, 0, nan), v(0, 1, nan)});
    check(e.records().size() == 2 && !e.records()[0].has_clip && !e.records()[0].small_w && !e.records()[1].has_clip &&
              !e.records()[1].small_w && e.records()[1].nan_inf > 0,
          "empty / all-NaN-w draws: no clip statistics, not small_w");
    check(report_line(e.records()[0]).find("min_abs_w=n/a") != std::string::npos, "report says n/a");
    // --guardband: positive finite numbers only.
    float g = 0;
    check(parse_guardband("8", &g) && g == 8.0f && parse_guardband("2.5", &g) && g == 2.5f, "guard band values");
    check(!parse_guardband("0", &g) && !parse_guardband("-4", &g) && !parse_guardband("8x", &g) && !parse_guardband("abc", &g) &&
              !parse_guardband("", &g) && !parse_guardband("inf", &g) && !parse_guardband("nan", &g),
          "bad guard band values refused");
    // merge_raw: per-draw alignment (surface, size, triangles), not only the count.
    {
        std::vector<DrawRecord> st2 = p.records(), raw2 = ids.records();
        check(merge_raw(&st2, raw2), "aligned passes merge");
        raw2[2].surface = 0x9999;
        std::vector<DrawRecord> st3 = p.records();
        std::size_t bad = 99;
        check(!merge_raw(&st3, raw2, &bad) && bad == 2 && st3[2].kind == p.records()[2].kind, "a per-draw mismatch is caught and nothing merges");
    }

    std::uint64_t a = 0, b = 0;
    check(parse_range("12", &a, &b) && a == 12 && b == 12 && parse_range("3-9", &a, &b) && a == 3 && b == 9, "ranges");
    check(!parse_range("9-3", &a, &b) && !parse_range("x", &a, &b) && !parse_range("", &a, &b), "bad ranges refused");
    const std::string csv = verts_csv({v(1, 2, 2), v(0, 0, 0)}, nullptr);
    check(csv.find("0,1,2,0.5,2,0.5,1\n") != std::string::npos && csv.find("1,0,0,0.5,0,,\n") != std::string::npos, "vertex CSV");

    if (failures) return 1;
    std::printf("draw_probe: OK\n");
    return 0;
}
