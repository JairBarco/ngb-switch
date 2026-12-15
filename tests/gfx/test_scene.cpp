// SPDX-License-Identifier: GPL-3.0-or-later
// Scene harness tests: parser, CPU reference rasterizer (coverage, interpolation, scissor, fill rule), image
// formats (PAM round trip, PNG structure), comparison/diff, box downscale, and the committed scenes themselves.
// Run from tests/gfx (the Makefile does) so the relative scene paths resolve.
#include "../../src/gfx/hash.hpp"
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/scene.hpp"
#include "test_util.hpp"

#include <cstring>

using namespace ngb::gfx;

static const char* kScenes[] = {"s01_triangle", "s04a_modulate_mux", "s04b_dot3", "s04c_random8",
                                "s04d_final_ef", "s05_ff_fog_specular", "s06_ff_chain", "s09_hud_rects"};

TEST(parser_accepts_and_rejects) {
    Scene s;
    CHECK(parse_scene("scene a\nsize 8 8\nrect 0 0 8 8 v0=1,0,0,1\n", &s).empty());
    CHECK_EQ(s.tris.size(), 2u);
    CHECK(!parse_scene("size 8 8\n", &s).empty());                    // no name
    CHECK(!parse_scene("scene a\nv 0 0\nv 1 1\n", &s).empty());        // incomplete triangle
    CHECK(!parse_scene("scene a\nwhat 1\n", &s).empty());              // unknown directive
    // rc_random with a stage count outside 1..8 used to write past the stage array or loop forever
    CHECK(!parse_scene("scene a\nrc_random 1 9\n", &s).empty());
    CHECK(!parse_scene("scene a\nrc_random 1 0\n", &s).empty());
    CHECK(parse_scene("scene a\nsize 8 8\nrc_random 1 8\nrect 0 0 8 8 v0=1,0,0,1\n", &s).empty());
    // a bare "desc" (or "desc" followed only by a comment) used to throw std::out_of_range
    CHECK(parse_scene("scene a\ndesc\nsize 8 8\nrect 0 0 8 8 v0=1,0,0,1\n", &s).empty() && s.desc.empty());
    CHECK(parse_scene("scene a\n  desc# note\nsize 8 8\nrect 0 0 8 8 v0=1,0,0,1\n", &s).empty());
    CHECK(parse_scene("scene a\ndesc hello\nsize 8 8\nrect 0 0 8 8 v0=1,0,0,1\n", &s).empty() && s.desc == "hello");
    CHECK(!parse_scene("scene a\nv 0 0 v0=1,2\nv 1 1\nv 2 2\n", &s).empty());  // short vector
    CHECK(!parse_scene("scene a\nsize 0 4\n", &s).empty());
    CHECK(!parse_scene("scene a\nff_stage 0 color bumpenvmap tex current current alpha disable tex current current\n", &s).empty());
    CHECK(parse_scene("scene a # comment\n# full comment\nrc_random 7 3\n", &s).empty());
    CHECK_EQ(s.combiner.num_stages, 3);
}

TEST(rasterizer_coverage_and_fill_rule) {
    // Two triangles sharing a diagonal cover every pixel of the square exactly once (top-left rule).
    Scene s;
    CHECK(parse_scene("scene q\nsize 16 16\nclear 0 0 0 0\n"
                      "rc_stages 1\nrc_stage 0 rgb v0 zero:inv zero zero -> r0 discard discard\n"
                      "rc_stage 0 alpha v0.a zero.a:inv zero.a zero.a -> r0 discard discard\n"
                      "rc_final zero.a:inv r0 zero zero zero zero r0.a\n"
                      "v 0 0 v0=0.2,0,0,1\nv 16 0 v0=0.2,0,0,1\nv 16 16 v0=0.2,0,0,1\n"
                      "v 0 0 v0=0.2,0,0,1\nv 16 16 v0=0.2,0,0,1\nv 0 16 v0=0.2,0,0,1\n",
                      &s).empty());
    RenderOutput r = render_reference(s);
    int covered = 0;
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x) covered += r.image.px(x, y)[3] == 255;
    CHECK_EQ(covered, 256);
    CHECK_EQ(r.image.px(7, 7)[0], 51);  // 0.2 * 255
}

TEST(rasterizer_interpolation_is_linear) {
    Scene s;
    CHECK(parse_scene("scene g\nsize 64 4\n"
                      "v 0 0 v0=0,0,0,1\nv 64 0 v0=1,0,0,1\nv 64 4 v0=1,0,0,1\n"
                      "v 0 0 v0=0,0,0,1\nv 64 4 v0=1,0,0,1\nv 0 4 v0=0,0,0,1\n",
                      &s).empty());
    RenderOutput r = render_reference(s);
    for (int x = 0; x < 64; ++x) {
        double expect = (x + 0.5) / 64.0;
        CHECK(std::abs(int(r.image.px(x, 2)[0]) - int(std::floor(expect * 255 + 0.5))) <= 1);
    }
}

TEST(far_off_vertices_are_clamped) {
    // Vertices far outside the target used to overflow the float -> int bounding-box cast (UBSan).
    Scene s;
    CHECK(parse_scene("scene far\nsize 8 8\nclear 0 0 0 1\n"
                      "v -1e12 -1e12 v0=1,1,1,1\nv 1e12 -1e12 v0=1,1,1,1\nv 0 1e12 v0=1,1,1,1\n",
                      &s).empty());
    RenderOutput r = render_reference(s);
    CHECK_EQ(r.image.px(4, 4)[0], 255);
    // NaN colours (atof("nan") in a scene file) quantise to 0 instead of an undefined float -> u8 cast.
    CHECK(parse_scene("scene n\nsize 4 4\nclear nan 0 0 1\nrect 0 0 4 4 v0=nan,1,0,1\n", &s).empty());
    RenderOutput n = render_reference(s);
    CHECK_EQ(n.image.px(1, 1)[0], 0);
}

TEST(scissor_and_edge_mask) {
    Scene s;
    CHECK(parse_scene("scene sc\nsize 32 32\nclear 0 0 0 1\nscissor 8 8 24 24\nrect 0 0 32 32 v0=1,1,1,1\n", &s).empty());
    RenderOutput r = render_reference(s);
    CHECK_EQ(r.image.px(7, 16)[0], 0);
    CHECK_EQ(r.image.px(8, 16)[0], 255);
    CHECK_EQ(r.image.px(23, 23)[0], 255);
    CHECK_EQ(r.image.px(24, 23)[0], 0);
    // Scissor scales with the edge-rounding rule.
    RenderOutput r2 = render_reference(s, 2);
    CHECK_EQ(r2.image.px(15, 32)[0], 0);
    CHECK_EQ(r2.image.px(16, 32)[0], 255);
    CHECK_EQ(r2.image.px(47, 47)[0], 255);
    CHECK_EQ(r2.image.px(48, 47)[0], 0);
    // The diagonal of the rect is masked (inside the scissor), the middle of a half is not.
    CHECK_EQ(r.edge_mask[16 * 32 + 16], 1);
    CHECK_EQ(r.edge_mask[10 * 32 + 20], 0);
}

TEST(image_formats_and_compare) {
    Image a(5, 3);
    for (std::size_t i = 0; i < a.rgba.size(); ++i) a.rgba[i] = static_cast<std::uint8_t>(i * 7);
    Image b;
    CHECK(decode_pam(encode_pam(a), &b));
    CHECK(a.rgba == b.rgba && b.w == 5 && b.h == 3);
    std::vector<std::uint8_t> bad = encode_pam(a);
    bad.pop_back();
    CHECK(!decode_pam(bad, &b));
    auto png = encode_png(a);
    CHECK(png.size() > 8 && std::memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8) == 0);
    CHECK(std::memcmp(png.data() + png.size() - 8, "IEND", 4) == 0);
    // IDAT stored-block length = rows * (1 + w * 4).
    Image c = a;
    c.px(1, 1)[0] = static_cast<std::uint8_t>(c.px(1, 1)[0] + 3);
    CompareResult r = compare_images(a, c, nullptr, 2);
    CHECK_EQ(r.max_delta, 3);
    CHECK_EQ(r.over_tolerance, 1u);
    CHECK(!r.pass(2) && r.pass(3));
    std::vector<std::uint8_t> mask(15, 0);
    mask[1 * 5 + 1] = 1;
    r = compare_images(a, c, &mask, 0);
    CHECK_EQ(r.max_delta, 0);
    CHECK_EQ(r.masked, 1u);
    CHECK(compare_images(a, Image(4, 3), nullptr, 0).size_mismatch);
    Image d = diff_image(a, c, nullptr, 2);
    CHECK_EQ(d.px(1, 1)[0], 255);
    Image big(4, 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) big.px(x, y)[0] = static_cast<std::uint8_t>(x < 2 ? 10 : 20);
    Image small = box_downscale(big, 2);
    CHECK(small.w == 2 && small.px(0, 0)[0] == 10 && small.px(1, 1)[0] == 20);
}

TEST(committed_scenes_parse_render_and_match_goldens) {
    for (const char* name : kScenes) {
        Scene s;
        std::string err;
        bool ok = load_scene_file(std::string("scenes/") + name + ".scene", &s, &err);
        CHECK_MSG(ok, err);
        if (!ok) continue;
        CHECK(s.name == name);
        RenderOutput r = render_reference(s);
        std::vector<std::uint8_t> bytes;
        Image g;
        bool have = read_file_bytes(std::string("golden/") + name + ".pam", &bytes) && decode_pam(bytes, &g);
        CHECK_MSG(have, std::string("golden missing for ") + name);
        if (have) CHECK_MSG(compare_images(r.image, g, nullptr, 1).pass(1), name);
        // Coverage sanity: a scene draws something.
        std::size_t drawn = 0;
        for (const auto& tri : s.tris) drawn += tri.size();
        CHECK(drawn > 0);
        // Deterministic.
        CHECK(render_reference(s).image.rgba == r.image.rgba);
        // Vertex buffer layout matches the Vulkan runner.
        CHECK_EQ(scene_vertex_buffer(s).size(), s.tris.size() * 3 * kSceneVertexFloats);
    }
}

TEST_MAIN("scene")
