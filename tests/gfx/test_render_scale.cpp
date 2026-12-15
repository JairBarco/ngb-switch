// SPDX-License-Identifier: GPL-3.0-or-later
// Property-style tests for src/gfx/render_scale: random inputs from a fixed seed, invariants checked on each.
#include "../../src/gfx/hash.hpp"
#include "../../src/gfx/render_scale.hpp"
#include "test_util.hpp"

#include <algorithm>
#include <climits>
#include <cmath>

using namespace ngb::gfx;

TEST(preset_table_matches_renderer_doc) {
    // RENDERER.md §13: scene sizes for 16:9 / 4:3.
    struct Row { PresetId id; Size s169, s43; Size out; };
    const Row rows[] = {
        {PresetId::Handheld, {1280, 720}, {960, 720}, {1280, 720}},
        {PresetId::HandheldBattery, {960, 540}, {720, 540}, {1280, 720}},
        {PresetId::Docked, {1920, 1080}, {1440, 1080}, {1920, 1080}},
        {PresetId::DockedQuality, {2560, 1440}, {1920, 1440}, {1920, 1080}},
    };
    for (const auto& r : rows) {
        const Preset& p = preset(r.id);
        CHECK(scene_size_for_lines(p.scene_lines, Aspect::Wide16x9) == r.s169);
        CHECK(scene_size_for_lines(p.scene_lines, Aspect::Original4x3) == r.s43);
        CHECK(p.output == r.out);
    }
    CHECK(scene_size_for_lines(preset(PresetId::Original).scene_lines, Aspect::Original4x3) == (Size{640, 480}));
    CHECK(preset(PresetId::Original).point_upscale);
    CHECK(default_preset(OperationMode::Docked) == PresetId::Docked);
    CHECK(default_preset(OperationMode::Handheld) == PresetId::Handheld);
    // Only "Docked quality" uses MSAA (opt-in, flagged as GPU risk in the matrix).
    for (const auto& p : presets())
        if (p.id != PresetId::DockedQuality) CHECK(p.aa == AaMode::Off || p.aa == AaMode::Fxaa);
}

TEST(scene_sizes_even_and_aspect_close) {
    Rng rng(11);
    for (int i = 0; i < 2000; ++i) {
        double s = rng.uniform(0.2, 3.5);
        Aspect a = static_cast<Aspect>(rng.range(0, 2));
        Size sz = scene_size_for_scale(s, a);
        CHECK(sz.w % 2 == 0 && sz.h % 2 == 0);
        CHECK(sz.h >= 240 && sz.h <= 1440);
        CHECK(std::fabs(static_cast<double>(sz.w) / sz.h - aspect_ratio(a)) <= 2.0 / sz.h);
    }
    CHECK(scene_size_for_scale(2.0, Aspect::Original4x3) == (Size{1280, 960}));
    CHECK(scene_size_for_scale(1.0, Aspect::Wide16x9) == (Size{854, 480}));
    CHECK(scene_size_for_scale(0.0 / 0.0, Aspect::Original4x3) == (Size{640, 480}));
}

TEST(content_rect_fits_and_centres) {
    Rng rng(12);
    const Size outs[] = {{1280, 720}, {1920, 1080}, {1280, 800}, {1024, 768}};
    for (const Size& o : outs)
        for (int a = 0; a < 3; ++a) {
            IRect r = content_rect(o, static_cast<Aspect>(a));
            CHECK(r.x0 >= 0 && r.y0 >= 0 && r.x1 <= o.w && r.y1 <= o.h);
            CHECK(std::abs((r.x0) - (o.w - r.x1)) <= 1);
            CHECK(std::abs((r.y0) - (o.h - r.y1)) <= 1);
            CHECK(r.w() == o.w || r.h() == o.h);  // touches two sides
            CHECK(std::fabs(static_cast<double>(r.w()) / r.h() - aspect_ratio(static_cast<Aspect>(a))) < 0.01);
        }
    CHECK(content_rect({1280, 720}, Aspect::Original4x3) == (IRect{160, 0, 1120, 720}));
    CHECK(content_rect({1920, 1080}, Aspect::Wide16x10) == (IRect{96, 0, 1824, 1080}));
    (void)rng;
}

TEST(output_plans) {
    OutputPlan p = plan_output(preset(PresetId::Handheld), Aspect::Wide16x9);
    CHECK(p.kind == OutputPlan::Kind::Identity);
    p = plan_output(preset(PresetId::Original), Aspect::Original4x3);
    CHECK(p.kind == OutputPlan::Kind::Upscale);
    CHECK(p.upscale == UpscaleFilter::Nearest || p.upscale == UpscaleFilter::SharpBilinear);
    p = plan_output(preset(PresetId::HandheldBattery), Aspect::Wide16x9);
    CHECK(p.kind == OutputPlan::Kind::Upscale && p.upscale == UpscaleFilter::Bilinear);
    p = plan_output(preset(PresetId::DockedQuality), Aspect::Wide16x9);
    CHECK(p.kind == OutputPlan::Kind::Downscale && p.box_steps == 0 && p.final_area);
    p = plan_output({3840, 2160}, {1920, 1080}, Aspect::Wide16x9, false);
    CHECK(p.box_steps == 1 && !p.final_area);
    p = plan_output({3000, 1688}, {640, 480}, Aspect::Wide16x9, false);
    CHECK(p.box_steps >= 2);
}

TEST(edge_rounding_tiles_without_gaps) {
    // Property: a random partition of the guest width/height into adjacent rects stays a partition of the
    // scaled target after scaling (no gaps, no overlaps, full coverage).
    Rng rng(13);
    for (int iter = 0; iter < 3000; ++iter) {
        double sx = rng.uniform(0.5, 3.0), sy = rng.uniform(0.5, 3.0);
        Size target{scale_edge(640, sx), scale_edge(480, sy)};
        std::vector<int> cuts = {0, 640};
        int k = rng.range(1, 12);
        for (int i = 0; i < k; ++i) cuts.push_back(rng.range(0, 640));
        std::sort(cuts.begin(), cuts.end());
        int prev_end = 0;
        for (std::size_t i = 0; i + 1 < cuts.size(); ++i) {
            IRect r = scale_rect({cuts[i], 0, cuts[i + 1], 480}, sx, sy, target);
            CHECK(r.x0 == prev_end);
            CHECK(r.w() >= 0);
            CHECK(r.y0 == 0 && r.y1 == target.h);
            prev_end = r.x1;
        }
        CHECK(prev_end == target.w);
    }
}

TEST(edge_rounding_monotonic_identity_and_clamped) {
    Rng rng(14);
    for (int i = 0; i < 5000; ++i) {
        double s = rng.uniform(0.5, 3.0);
        int a = rng.range(-100, 800), b = rng.range(-100, 800);
        if (a > b) std::swap(a, b);
        CHECK(scale_edge(a, s) <= scale_edge(b, s));
        CHECK(scale_edge(a, 1.0) == a);
        Size t{scale_edge(640, s), scale_edge(480, s)};
        IRect r = scale_rect({a, a / 2, b, b / 2}, s, s, t);
        CHECK(r.x0 >= 0 && r.x1 <= t.w && r.y0 >= 0 && r.y1 <= t.h && r.w() >= 0 && r.h() >= 0);
        // Error of each edge is at most half a target pixel (before clamping).
        CHECK(std::fabs(scale_edge(a, s) - a * s) <= 0.5 + 1e-9);
    }
    IRect full = scale_rect({0, 0, 640, 480}, 2.0, 1.5, {1280, 720});
    CHECK(full == (IRect{0, 0, 1280, 720}));
    // Untrusted guest edges near the int limits saturate instead of overflowing the cast (UBSan).
    CHECK(scale_edge(INT_MAX, 4.5) == INT_MAX);
    CHECK(scale_edge(INT_MIN, 4.5) == INT_MIN);
    CHECK(scale_edge(-655360000, 4.5) == INT_MIN);
    IRect huge = scale_rect({INT_MIN, INT_MIN, INT_MAX, INT_MAX}, 4.5, 4.5, {1920, 1080});
    CHECK(huge == (IRect{0, 0, 1920, 1080}));
}

TEST(viewport_scales_exactly_and_half_pixel) {
    Viewport v = scale_viewport({10.25, 20, 320, 240, 0, 1}, 2.0, 1.5);
    CHECK_NEAR(v.x, 20.5, 1e-12);
    CHECK_NEAR(v.y, 30.0, 1e-12);
    CHECK_NEAR(v.w, 640.0, 1e-12);
    CHECK_NEAR(v.h, 360.0, 1e-12);
    CHECK_NEAR(half_pixel_offset(1.0), 0.5, 0);
    CHECK_NEAR(half_pixel_offset(3.0), 1.5, 0);
}

TEST(target_classification_table) {
    CHECK(classify({{640, 480}}) == TargetClass::MainScene);
    CHECK(classify({{640, 448}}) == TargetClass::MainScene);
    TargetDesc bb{{320, 240}};
    bb.is_back_buffer = true;
    CHECK(classify(bb) == TargetClass::MainScene);
    TargetDesc fx{{320, 240}};
    fx.sampled_later = true;
    CHECK(classify(fx) == TargetClass::Effect);
    TargetDesc sh{{512, 512}};
    sh.depth_only = true;
    CHECK(classify(sh) == TargetClass::SmallSim);  // unconfirmed: no compare sampler use yet
    sh.compare_sampled = true;
    CHECK(classify(sh) == TargetClass::Shadow);
    TargetDesc glow{{128, 128}};
    glow.sampled_later = true;
    CHECK(classify(glow) == TargetClass::Glow);
    CHECK(classify({{64, 64}}) == TargetClass::SmallSim);
    CHECK(classify({{1, 1}}) == TargetClass::SmallSim);
}

TEST(scaled_target_sizes) {
    ScaleSettings s{2.0, 1.5, 2, BloomMode::Corrected};
    CHECK(scaled_target_size({{640, 480}}, s) == (Size{1280, 720}));
    TargetDesc fx{{320, 240}};
    fx.sampled_later = true;
    CHECK(scaled_target_size(fx, s) == (Size{640, 360}));
    TargetDesc sh{{512, 512}};
    sh.depth_only = sh.compare_sampled = true;
    CHECK(scaled_target_size(sh, s) == (Size{1024, 1024}));
    TargetDesc glow{{128, 128}};
    glow.sampled_later = true;
    CHECK(scaled_target_size(glow, s) == (Size{128, 128}));
    s.bloom = BloomMode::High;
    CHECK(scaled_target_size(glow, s) == (Size{256, 192}));
    CHECK(scaled_target_size({{4, 4}}, s) == (Size{4, 4}));
    // Cap at 4096 for any class and scale.
    Rng rng(15);
    for (int i = 0; i < 1000; ++i) {
        TargetDesc d{{rng.range(1, 4096), rng.range(1, 4096)}};
        d.sampled_later = rng.range(0, 1);
        d.depth_only = rng.range(0, 1);
        d.compare_sampled = rng.range(0, 1);
        ScaleSettings ss{rng.uniform(0.5, 3.0), rng.uniform(0.5, 3.0), 1 << rng.range(0, 2), BloomMode::High};
        Size z = scaled_target_size(d, ss);
        CHECK(z.w >= 1 && z.h >= 1 && z.w <= kMaxTargetDim && z.h <= kMaxTargetDim);
    }
}

TEST(effect_rules) {
    CHECK(blit_filter({640, 480}, {640, 480}) == BlitFilter::Copy);
    CHECK(blit_filter({700, 480}, {640, 480}) == BlitFilter::Nearest);
    CHECK(blit_filter({1280, 960}, {640, 480}) == BlitFilter::Bilinear);
    CHECK(blit_filter({1920, 1440}, {640, 480}) == BlitFilter::Area);
    CHECK(blit_filter({320, 240}, {640, 480}) == BlitFilter::Bilinear);
    CHECK(corrected_bloom_size() == (Size{256, 256}));
    CHECK(!needs_resample(2.0, 2.0));
    CHECK(needs_resample(2.0, 1.0));
    DepthBias b = scale_depth_bias({4.0, 1.5}, 2.0);
    CHECK_NEAR(b.constant, 4.0, 0);
    CHECK_NEAR(b.slope, 3.0, 1e-12);
    PointSize ps = scale_point_size(16, 3, 64);
    CHECK(!ps.as_quad && ps.size == 48);
    ps = scale_point_size(64, 2, 64);
    CHECK(ps.as_quad && ps.size == 64);
    ps = scale_line_width(2, 2, 8, false);
    CHECK(ps.as_quad && ps.size == 1);
    ps = scale_line_width(1, 1, 8, false);
    CHECK(!ps.as_quad);
    CHECK_NEAR(lod_bias_for_scale(2.0, 15), -1.0, 1e-12);
    CHECK_NEAR(lod_bias_for_scale(1.0, 15), 0.0, 1e-12);
    CHECK_NEAR(lod_bias_for_scale(1e-9, 4), 4.0, 0);
}

TEST(blit_filter_monotone_in_ratio) {
    // Property: as the downscale ratio grows the filter never gets "cheaper" (Nearest < Bilinear < Area).
    auto rank = [](BlitFilter f) { return f == BlitFilter::Nearest ? 0 : f == BlitFilter::Bilinear ? 1 : 2; };
    int prev = -1;
    for (int w = 641; w <= 2560; ++w) {
        int r = rank(blit_filter({w, 480}, {640, 480}));
        CHECK(r >= prev);
        prev = r;
    }
}

TEST(memory_table_matches_renderer_doc) {
    // RENDERER.md §11: 1280x720 1 sample 7.4 MB, 4x 29 MB; 1920x1080 1 sample 16.6 MB.
    CHECK_NEAR(target_pair_bytes({1280, 720}, 1) / 1e6, 7.4, 0.05);
    CHECK_NEAR(target_pair_bytes({1280, 720}, 4) / 1e6, 29.5, 0.1);
    CHECK_NEAR(target_pair_bytes({1920, 1080}, 1) / 1e6, 16.6, 0.05);
    CHECK_NEAR(target_pair_bytes({640, 480}, 1) / 1e6, 2.5, 0.05);
}

TEST_MAIN("render_scale")
