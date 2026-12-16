// SPDX-License-Identifier: GPL-3.0-or-later
// First renderer slice (ADR 0025): Kelvin decoder, CPU transform programs, texture decode, and the synthetic
// method-stream goldens (clear, triangle, textured quad) rendered by the CPU reference. Synthetic data only.
// NGB_BLESS=1 rewrites tests/gfx/golden/nv_*.pam (only in a PR that says why).
#include "nv_streams.hpp"
#include "test_util.hpp"

#include "../../src/gfx/image.hpp"

#include <cstdlib>

using namespace ngb::gfx;

namespace {

std::array<Vec4f, kVpConstants> no_consts() { return {}; }

std::array<std::array<std::uint32_t, 4>, kVpMaxInstructions> program(const std::vector<VpInstr>& v) {
    std::array<std::array<std::uint32_t, 4>, kVpMaxInstructions> p{};
    for (std::size_t i = 0; i < v.size(); ++i) p[i] = vp_encode(v[i]);
    return p;
}

}  // namespace

TEST(vp_mad_dp4_and_swizzle) {
    // R0 = v0 * c[5] + c[6]; oPos = R0.yxzw (swizzle); oD0.x = dp4(v0, c[5]) final.
    VpInstr a;
    a.mac = 4; a.a.mux = 2; a.a.reg = 0; a.b.mux = 3; a.b.reg = 5; a.c.mux = 3; a.c.reg = 5; a.out_r = 0; a.mac_mask = 0xF;
    VpInstr b;
    b.mac = 1; b.a.mux = 1; b.a.reg = 0; b.a.swz[0] = 1; b.a.swz[1] = 0; b.out_o = kOutPos; b.o_mask = 0xF;
    VpInstr c;
    c.mac = 7; c.a.mux = 2; c.a.reg = 0; c.b.mux = 3; c.b.reg = 5; c.out_o = kOutD0; c.o_mask = 0x8; c.final = true;
    auto k = no_consts();
    k[5] = Vec4f{2, 3, 4, 5};
    std::array<Vec4f, kVpInputs> in{};
    in[0] = Vec4f{1, 2, 3, 4};
    VpOutputs o;
    VpStats st;
    vp_run(program({a, b, c}), 0, k, in, &o, &st);
    // MAD uses c[5] for B and C (one constant index per instruction): (2, 6, 12, 20) + (2, 3, 4, 5).
    CHECK_NEAR(o.o[kOutPos].x, 9.0, 1e-6);
    CHECK_NEAR(o.o[kOutPos].y, 4.0, 1e-6);
    CHECK_NEAR(o.o[kOutPos].z, 16.0, 1e-6);
    CHECK_NEAR(o.o[kOutPos].w, 25.0, 1e-6);
    CHECK_NEAR(o.o[kOutD0].x, 2 + 6 + 12 + 20, 1e-6);
    CHECK_NEAR(o.o[kOutD0].y, 0.0, 1e-6);  // masked: default
    CHECK_EQ(st.vertices, 1u);
    CHECK_EQ(st.no_final, 0u);
}

TEST(vp_paired_ilu_writes_r1_and_rcp) {
    // MAC MOV R2 = v0 paired with ILU RCP R1 = 1 / v0.w; then oPos = R1 (final).
    VpInstr a;
    a.mac = 1; a.a.mux = 2; a.a.reg = 0; a.out_r = 2; a.mac_mask = 0xF;
    a.ilu = 2; a.c.mux = 2; a.c.reg = 0; a.c.swz[0] = 3; a.ilu_mask = 0xF;
    VpInstr b;
    b.mac = 3; b.a.mux = 1; b.a.reg = 1; b.c.mux = 1; b.c.reg = 2; b.out_o = kOutPos; b.o_mask = 0xF; b.final = true;
    std::array<Vec4f, kVpInputs> in{};
    in[0] = Vec4f{1, 2, 3, 4};
    VpOutputs o;
    vp_run(program({a, b}), 0, no_consts(), in, &o, nullptr);
    CHECK_NEAR(o.o[kOutPos].x, 1.25, 1e-6);   // 0.25 + 1
    CHECK_NEAR(o.o[kOutPos].w, 4.25, 1e-6);   // 0.25 + 4
}

TEST(vp_arl_relative_constant) {
    VpInstr a;
    a.mac = 13; a.a.mux = 2; a.a.reg = 1;  // A0 = floor(v1.x)
    VpInstr b;
    b.mac = 1; b.a.mux = 3; b.a.reg = 10; b.a0x = true; b.out_o = kOutPos; b.o_mask = 0xF; b.final = true;
    auto k = no_consts();
    k[13] = Vec4f{7, 8, 9, 10};
    std::array<Vec4f, kVpInputs> in{};
    in[1] = Vec4f{3.0f, 0, 0, 0};
    VpOutputs o;
    vp_run(program({a, b}), 0, k, in, &o, nullptr);
    CHECK_NEAR(o.o[kOutPos].x, 7.0, 1e-6);
    CHECK_NEAR(o.o[kOutPos].w, 10.0, 1e-6);
}

TEST(texture_swizzle_and_dxt1) {
    CHECK_EQ(nv_swizzle_offset(1, 0, 4, 4), 1u);
    CHECK_EQ(nv_swizzle_offset(0, 1, 4, 4), 2u);
    CHECK_EQ(nv_swizzle_offset(3, 3, 4, 4), 15u);
    CHECK_EQ(nv_swizzle_offset(2, 1, 8, 2), 6u);  // x0 y0 x1 x2: x=2 -> bit 2; y=1 -> bit 1
    // DXT1 block: c0 = white (0xFFFF), c1 = black, all indices 1 except texel 0 = 0.
    std::uint8_t blk[8] = {0xFF, 0xFF, 0x00, 0x00, 0x54, 0x55, 0x55, 0x55};
    std::vector<std::uint8_t> out;
    CHECK(nv_tex_decode(0x0C, blk, sizeof blk, 4, 4, 0, &out));
    CHECK_EQ(int(out[0]), 255);
    CHECK_EQ(int(out[4]), 0);
    CHECK_EQ(int(out[7]), 255);
    // Linear X8R8G8B8 with a pitch larger than the row.
    std::uint8_t lin[16 + 8] = {};
    lin[16 + 2] = 200;  // row 1, texel 0: R
    CHECK(nv_tex_decode(0x1E, lin, sizeof lin, 2, 2, 16, &out));
    CHECK_EQ(int(out[2 * 4 + 0]), 200);
    CHECK_EQ(int(out[2 * 4 + 3]), 255);
    CHECK(!nv_tex_decode(0x0B, lin, sizeof lin, 2, 2, 16, &out));  // palettised: not yet
    // A8: alpha only, rgb reads as 1 (xemu's swizzle).
    const std::uint8_t a8[4] = {10, 20, 30, 40};
    CHECK(nv_tex_decode(0x19, a8, sizeof a8, 2, 2, 0, &out));
    CHECK(out[0] == 255 && out[3] == 10 && out[7] == 20);
}

TEST(combiner_registers_decode) {
    NvCpuRenderer r;
    Kelvin k(r, nullptr);
    k.method(0x97, 0x1E60, 0x00011102);                 // 2 stages, mux msb, unique c0 and c1
    k.method(0x97, 0x0AC0, 0x08u << 24 | 0x04u << 16 | 0x20u << 8 | 0x00);  // t0 * v0 + one * zero
    k.method(0x97, 0x1E40, 0x0Cu << 8 | 0x0Du << 4 | (0x10u | 0x2u) << 12);  // sum -> r0, ab -> r1, shl1, ab dot
    k.method(0x97, 0x0A64, 0x80FF0000u);               // stage 1 c0
    k.method(0x97, 0x028C, 0x80u | 0x1Cu << 8);        // final: clamp sum, G = r0.a
    const CombinerConfig c = k.combiner_config();
    CHECK_EQ(c.num_stages, 2);
    CHECK(c.mux_msb);
    CHECK(c.stages[0].rgb.a.reg == Reg::T0);
    CHECK(c.stages[0].rgb.b.reg == Reg::V0);
    CHECK(c.stages[0].rgb.c.map == Map::UnsignedInvert);
    CHECK(c.stages[0].rgb.out.sum == Reg::R0);
    CHECK(c.stages[0].rgb.out.ab == Reg::R1);
    CHECK(c.stages[0].rgb.out.cd == Reg::Discard);
    CHECK(c.stages[0].rgb.out.ab_dot);
    CHECK(c.stages[0].rgb.out.map == OutMap::Shl1);
    CHECK_NEAR(c.stages[1].c0.r, 1.0, 1e-9);
    CHECK_NEAR(c.stages[1].c0.a, 128 / 255.0, 1e-9);
    CHECK(c.fin.g.reg == Reg::R0 && c.fin.g.chan == Chan::Alpha);
    CHECK(c.fin.clamp_sum);
}

TEST(unimplemented_counted_and_logged_once) {
    NvCpuRenderer r;
    Kelvin k(r, nullptr);
    int logs = 0;
    k.set_log([&](const std::string&) { ++logs; });
    for (int i = 0; i < 5; ++i) k.method(0x97, 0x0310, 1);  // SET_DITHER_ENABLE: not handled
    k.method(0x44, 0x0310, 1);                              // another class
    k.method(0x97, 0x0304, 1);                              // handled
    CHECK_EQ(k.stats().unimplemented, 6u);
    CHECK_EQ(k.unimplemented().size(), 2u);
    CHECK_EQ(k.unimplemented().at(0x970310u), 5u);
    CHECK_EQ(logs, 2);
}

// Guest-controlled index and range lists are capped per BEGIN/END (1 Mi vertices); the excess is counted, not stored.
TEST(draw_batch_is_capped) {
    NvCpuRenderer r;
    Kelvin k(r, nullptr);
    for (int i = 0; i < 4096; ++i) k.method(0x97, 0x1810, 0xFF000000u);  // DRAW_ARRAYS 256 vertices: exactly 1 Mi
    CHECK_EQ(k.stats().unsupported_features, 0u);
    k.method(0x97, 0x1810, 0x00000000u);  // one more vertex: refused
    k.method(0x97, 0x1808, 7);            // ARRAY_ELEMENT32 has its own list: fits
    CHECK_EQ(k.stats().unsupported_features, 1u);
    k.method(0x97, 0x17FC, 0);            // END without BEGIN: no draw, lists reset
    k.method(0x97, 0x1810, 0xFF000000u);  // room again
    CHECK_EQ(k.stats().unsupported_features, 1u);
    CHECK_EQ(k.stats().draws, 0u);
}

TEST(golden_streams_cpu_reference) {
    const bool bless = std::getenv("NGB_BLESS") != nullptr;
    for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        NvCpuRenderer r;
        Image img;
        KelvinStats st;
        CHECK_MSG(ngbt_nv::run(s, r, &img, &st), s.name);
        CHECK_EQ(st.unimplemented, 0u);
        CHECK_EQ(st.flips, 1u);
        CHECK_EQ(img.w, ngbt_nv::kW);
        CHECK_EQ(img.h, ngbt_nv::kH);
        const std::string path = "golden/" + s.name + ".pam";
        if (bless) {
            CHECK(write_file_bytes(path, encode_pam(img)));
            continue;
        }
        std::vector<std::uint8_t> bytes;
        Image gold;
        CHECK_MSG(read_file_bytes(path, &bytes) && decode_pam(bytes, &gold), path);
        const CompareResult cr = compare_images(img, gold, nullptr, 1);
        CHECK_MSG(cr.pass(1), s.name + " max delta " + std::to_string(cr.max_delta));
    }
}

TEST(golden_streams_draw_counts) {
    ngbt_nv::Stream t = ngbt_nv::scene_textured_quad();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.draws, 2u);
    CHECK_EQ(st.triangles, 4u);
    CHECK_EQ(st.texture_failures, 0u);
    CHECK_EQ(st.vertex_fetch_failures, 0u);
    // Spot checks against hand-computed values: quad 1 at texel (0,0) (red-ish quadrant), the diagonal is white.
    const std::uint8_t* p = img.px(7, 30);  // texel (0, 5): x < 4, y >= 4 -> blue-ish
    CHECK_EQ(int(p[0]), 0x30);
    CHECK_EQ(int(p[2]), 0xE0);
    p = img.px(8, 8);  // texel (0, 0): diagonal white
    CHECK_EQ(int(p[1]), 255);
    p = img.px(2, 2);  // clear colour
    CHECK_EQ(int(p[0]), 0x20);
}

int main() { return ngbt::run_all("kelvin"); }
