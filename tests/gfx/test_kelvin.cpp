// SPDX-License-Identifier: GPL-3.0-or-later
// First renderer slice (ADR 0025): Kelvin decoder, CPU transform programs, texture decode, and the synthetic
// method-stream goldens (clear, triangle, textured quad) rendered by the CPU reference. Synthetic data only.
// NGB_BLESS=1 rewrites tests/gfx/golden/nv_*.pam (only in a PR that says why).
#include "nv_streams.hpp"
#include "test_util.hpp"

#include "../../src/gfx/image.hpp"

#include <cstdlib>
#include <cstring>
#include <cmath>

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
    // Out of range (10 + 190 = 200 > 191, and 10 - 20 < 0): read as 0 and counted (VpStats::rel_oob).
    VpStats st;
    in[1] = Vec4f{190.0f, 0, 0, 0};
    vp_run(program({a, b}), 0, k, in, &o, &st);
    CHECK_NEAR(o.o[kOutPos].x, 0.0, 1e-6);
    in[1] = Vec4f{-20.0f, 0, 0, 0};
    vp_run(program({a, b}), 0, k, in, &o, &st);
    CHECK_NEAR(o.o[kOutPos].w, 0.0, 1e-6);
    CHECK_EQ(st.rel_oob, 2u);
    in[1] = Vec4f{3.0f, 0, 0, 0};
    vp_run(program({a, b}), 0, k, in, &o, &st);
    CHECK_EQ(st.rel_oob, 2u);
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

TEST(combiner_dirty_bit_rebuilds_only_after_a_change) {
    // ADR 0041: the decoded combiner is cached until a method changes one of its inputs; every input method (the
    // combiner words, factors, final combiner, control) invalidates it, and other methods do not.
    NvCpuRenderer r;
    Kelvin k(r, nullptr);
    k.method(0x97, 0x1E60, 0x00011102);
    const CombinerConfig a = k.combiner_config();
    CHECK_EQ(a.num_stages, 2);
    k.method(0x97, 0x0304, 1);                          // blend enable: not a combiner input
    CHECK_EQ(k.combiner_config().num_stages, 2);
    k.method(0x97, 0x1E60, 0x00011103);                 // control: 3 stages
    CHECK_EQ(k.combiner_config().num_stages, 3);
    k.method(0x97, 0x0AC0, 0x08u << 24);                // stage 0 colour inputs
    CHECK(k.combiner_config().stages[0].rgb.a.reg == Reg::T0);
    k.method(0x97, 0x0A60, 0x00FF0000u);                // factor0 stage 0
    CHECK_NEAR(k.combiner_config().stages[0].c0.r, 1.0, 1e-9);
    k.method(0x97, 0x0288, 0x1Cu << 24);                // final cw0: A = r0
    CHECK(k.combiner_config().fin.a.reg == Reg::R0);
    k.method(0x97, 0x1E20, 0xFF000000u);                // specular-fog factor 0
    CHECK_NEAR(k.combiner_config().fin.c0.a, 1.0, 1e-9);
    (void)a;
}

TEST(unimplemented_counted_and_logged_once) {
    NvCpuRenderer r;
    Kelvin k(r, nullptr);
    int logs = 0;
    k.set_log([&](const std::string&) { ++logs; });
    for (int i = 0; i < 5; ++i) k.method(0x97, 0x1D84, 1);  // not handled
    k.method(0x44, 0x0310, 1);                              // another class
    k.method(0x97, 0x0304, 1);                              // handled
    CHECK_EQ(k.stats().unimplemented, 6u);
    CHECK_EQ(k.unimplemented().size(), 2u);
    CHECK_EQ(k.unimplemented().at(0x971D84u), 5u);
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

namespace {
// A renderer with the GPU vertex-program path (ADR 0028 amendment 4) that records what Kelvin hands it and draws the
// rest on the CPU reference.
struct VpSpy final : NvRenderer {
    NvCpuRenderer cpu;
    struct Call {
        std::uint64_t hash, gen;
        std::uint32_t start, c0x, vertices;
        std::size_t indices;
    };
    std::vector<Call> calls;
    int cpu_draws = 0;
    bool gpu_vp() const override { return true; }
    void draw_vp(const NvSurface&, const NvDrawState&, const NvVpDraw& d) override {
        calls.push_back({d.program_hash, d.const_gen, d.state[0], d.state[kNvVpHeaderWords], d.vertices,
                         d.idx ? d.idx->size() : 0});
    }
    void clear(const NvSurface& s, const IRect& r, const Vec4& c, unsigned m) override { cpu.clear(s, r, c, m); }
    void clear_zs(const NvSurface& s, const IRect& r, bool d, float z, bool st, std::uint8_t v) override {
        cpu.clear_zs(s, r, d, z, st, v);
    }
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& t) override {
        ++cpu_draws;
        cpu.draw(s, st, t);
    }
    bool read(const NvSurface& s, Image* out) override { return cpu.read(s, out); }
};
void vp_triangle(ngbt_nv::Stream& s) {
    s.op(0x17FC, 5);
    const float pos[3][4] = {{4, 4, 0, 1}, {60, 12, 0, 1}, {20, 44, 0, 1}};
    for (const auto& p : pos) {
        for (float f : p) s.opf(0x1818, f);
        s.op(0x1818, 0xFF80C040u);
    }
    s.op(0x17FC, 0);
}
}  // namespace

TEST(vp_gpu_routing_and_dirty_bits) {
    ngbt_nv::Stream s;
    ngbt_nv::surface_setup(s, 0);
    ngbt_nv::vp_passthrough(s, false);
    ngbt_nv::combiner_final(s, 0x04, 0x14u << 8);
    ngbt_nv::attr_formats(s, 4, true, 0, 20);
    ngbt_nv::vp::constant(s, 0, 2.0f, 0, 0, 0);
    vp_triangle(s);                                   // 0: inline array on the GPU path
    vp_triangle(s);                                   // 1: nothing changed: same hash and generation
    ngbt_nv::vp::constant(s, 0, 3.0f, 0, 0, 0);
    vp_triangle(s);                                   // 2: a constant changed: new generation, same program
    ngbt_nv::vp_passthrough(s, false);                // same words loaded again: same hash
    vp_triangle(s);                                   // 3
    ngbt_nv::vp_passthrough(s, true);                 // another program
    ngbt_nv::attr_formats(s, 4, true, 0, 20);
    vp_triangle(s);                                   // 4: new hash
    s.opf(0x0680, 1.0f);                              // composite row 0 is constant 0
    vp_triangle(s);                                   // 5: new generation, constant 0 now 1.0
    // Stay on the CPU interpreter: two-sided lighting, immediate mode.
    s.op(0x17C4, 1);
    vp_triangle(s);
    s.op(0x17C4, 0);
    s.op(0x17FC, 5);
    for (int v = 0; v < 3; ++v) {
        s.op(0x1A00 + 3 * 16 + 12, 0xFFFFFFFFu);      // (unused) colour slot write first
        s.opf(0x1518, 4.0f + 20 * v); s.opf(0x151C, 4.0f + 10 * v); s.opf(0x1520, 0); s.opf(0x1524, 1);
    }
    s.op(0x17FC, 0);
    VpSpy r;
    Kelvin k(r, &s.ram);
    for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    // Traced draws stay on the CPU too.
    k.set_trace_draws(1);
    k.set_log([](const std::string&) {});
    const std::size_t from = s.m.size();
    vp_triangle(s);
    for (std::size_t i = from; i < s.m.size(); ++i) k.method(0x97, s.m[i].first, s.m[i].second);
    CHECK_EQ(r.calls.size(), 6u);
    CHECK_EQ(k.stats().draws_vp_gpu, 6u);
    CHECK_EQ(k.stats().draws_vp, 9u);
    CHECK_EQ(r.cpu_draws, 3);
    if (r.calls.size() == 6) {
        const auto& c = r.calls;
        CHECK(c[0].hash != 0 && c[0].gen != 0);
        CHECK(c[1].hash == c[0].hash && c[1].gen == c[0].gen);
        CHECK(c[2].hash == c[0].hash && c[2].gen != c[1].gen);
        CHECK(c[3].hash == c[0].hash && c[3].gen == c[2].gen);
        CHECK(c[4].hash != c[0].hash && c[4].gen == c[2].gen);
        CHECK(c[5].hash == c[4].hash && c[5].gen != c[4].gen);
        float f0, f2, f5;
        std::memcpy(&f0, &c[0].c0x, 4);
        std::memcpy(&f2, &c[2].c0x, 4);
        std::memcpy(&f5, &c[5].c0x, 4);
        CHECK(f0 == 2.0f && f2 == 3.0f && f5 == 1.0f);
        CHECK(c[0].vertices == 3 && c[0].indices == 3);
    }
}

// rc8 draw-state diffing: the FF state block handed to the renderer, rewritten only in the groups a method touched,
// equals a full build at every FF draw. Reference for draw k: a fresh Kelvin that took every earlier method in
// state-only mode (no draw, so all groups still dirty) builds the whole block at draw k.
struct FfSpy final : NvRenderer {
    NvCpuRenderer cpu;
    std::vector<NvFfDraw> calls;
    bool gpu_ff() const override { return true; }
    void draw_ff(const NvSurface&, const NvDrawState&, const NvFfDraw& d) override {
        calls.push_back(d);
        calls.back().idx = nullptr;
    }
    void clear(const NvSurface& s, const IRect& r, const Vec4& c, unsigned m) override { cpu.clear(s, r, c, m); }
    void clear_zs(const NvSurface& s, const IRect& r, bool d, float z, bool st, std::uint8_t v) override {
        cpu.clear_zs(s, r, d, z, st, v);
    }
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& t) override { cpu.draw(s, st, t); }
    bool read(const NvSurface& s, Image* out) override { return cpu.read(s, out); }
};
bool same_ff(const NvFfDraw& a, const NvFfDraw& b) {
    return a.state == b.state && a.variant.lit == b.variant.lit && a.variant.skin == b.variant.skin &&
           a.variant.texgen == b.variant.texgen && a.variant.fog == b.variant.fog;
}
TEST(ff_state_diffed_equals_full_build_at_every_draw) {
    std::size_t checked = 0;
    for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        // A second pass of the scene with state changes between draws (matrix, light, constant, attribute, fog).
        const auto first = s.m;
        s.opf(0x0480 + 4, 0.25f);   // modelview 0, element 1
        s.opf(0x1000 + 0x0C, 0.5f); // light 0 diffuse red
        s.opf(0x0680 + 8, 0.75f);   // composite row 0, element 2 (constant 0)
        s.op(0x156C, 0xFF336699u);
        for (const auto& mp : first) s.m.push_back(mp);
        FfSpy r;
        Kelvin k(r, &s.ram);
        // Each closing BEGIN_END(0) that drew: its method index and the renderer calls it made (window-clip splits
        // make several, all with the same block).
        std::vector<std::pair<std::size_t, std::size_t>> draw_at;   // (method index, first call)
        for (std::size_t i = 0; i < s.m.size(); ++i) {
            const std::size_t before = r.calls.size();
            k.method(0x97, s.m[i].first, s.m[i].second);
            if (r.calls.size() > before) draw_at.emplace_back(i, before);
        }
        for (const auto& da : draw_at) {
            FfSpy rr;
            Kelvin ref(rr, &s.ram);
            std::size_t begin = da.first;
            while (begin > 0 && !(s.m[begin].first == 0x17FC && s.m[begin].second != 0)) --begin;
            ref.set_state_only(true);
            for (std::size_t i = 0; i < begin; ++i) ref.method(0x97, s.m[i].first, s.m[i].second);
            ref.set_state_only(false);
            for (std::size_t i = begin; i <= da.first; ++i) ref.method(0x97, s.m[i].first, s.m[i].second);
            CHECK(!rr.calls.empty());
            if (!rr.calls.empty()) CHECK(same_ff(rr.calls[0], r.calls[da.second]));
            ++checked;
        }
    }
    CHECK(checked > 0);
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

TEST(combiner_grid_cpu_reference) {
    // ADR 0028: the golden the Vulkan test compares the specialised and the uber combiner pipelines with.
    NvCpuRenderer r;
    const NvSurface s = ngbt_nv::combiner_grid(r);
    Image img;
    CHECK(r.read(s, &img));
    const std::string path = "golden/nv_combiner_grid.pam";
    if (std::getenv("NGB_BLESS")) {
        CHECK(write_file_bytes(path, encode_pam(img)));
        return;
    }
    std::vector<std::uint8_t> bytes;
    Image gold;
    CHECK_MSG(read_file_bytes(path, &bytes) && decode_pam(bytes, &gold), path);
    const CompareResult cr = compare_images(img, gold, nullptr, 1);
    CHECK_MSG(cr.pass(1), "combiner grid max delta " + std::to_string(cr.max_delta));
}

TEST(render_to_texture) {
    // The target is sampled, not the green bytes in guest memory at its address.
    ngbt_nv::Stream t = ngbt_nv::scene_rtt();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.rtt_hits, 3u);
    CHECK_EQ(st.rtt_cpu_writes, 0u);
    CHECK_EQ(st.texture_failures, 0u);
    const std::uint8_t* p = img.px(3, 3);    // texel (1, 1): the orange clear
    CHECK_EQ(int(p[0]), 0xE0);
    CHECK_EQ(int(p[1]), 0x40);
    CHECK_EQ(int(p[2]), 0x20);
    p = img.px(33, 3);                       // texel (31, 1): the blue clear
    CHECK_EQ(int(p[0]), 0x20);
    CHECK_EQ(int(p[2]), 0xC0);
    p = img.px(62, 23);                      // magnified texel (31, 0)
    CHECK_EQ(int(p[2]), 0xC0);
    // The CPU rewrites the target's memory (a new texture there): the stage decodes guest memory again.
    ngbt_nv::Stream u = ngbt_nv::scene_rtt();
    NvCpuRenderer r2;
    Kelvin k(r2, &u.ram);
    Image out;
    k.set_present([&](const NvSurface& surf) { r2.read(surf, &out); });
    for (const auto& mp : u.m) k.method(0x97, mp.first, mp.second);
    for (std::uint32_t o = 0; o < 128 * 16; o += 4) u.ram.put32(ngbt_nv::kRtOffset + o, 0xFF0000FFu);
    std::size_t first_tex = 0;
    for (std::size_t i = 0; i < u.m.size(); ++i)
        if (u.m[i].first == 0x1B00) first_tex = i;   // the main pass's texture set-up starts at the last 0x1B00
    std::size_t main_start = 0;
    for (std::size_t i = 0; i < u.m.size(); ++i)
        if (u.m[i].first == 0x0210 && u.m[i].second == 0x0) main_start = i;
    CHECK(first_tex > main_start);
    for (std::size_t i = main_start; i < u.m.size(); ++i) k.method(0x97, u.m[i].first, u.m[i].second);
    CHECK_EQ(k.stats().rtt_cpu_writes, 1u);
    CHECK_EQ(int(out.px(3, 3)[2]), 0xFF);   // blue from guest memory
    CHECK_EQ(int(out.px(3, 3)[0]), 0x00);
}

TEST(render_to_texture_refuses_other_layouts) {
    // A linear texture with another pitch, or a texel layout other than the surface's, would read the target's bytes
    // differently on the hardware: refused and counted, the stage decodes guest memory. The swizzled quad still hits;
    // both linear quads (1:1 and the repeated corner) are refused.
    for (int variant = 0; variant < 2; ++variant) {
        ngbt_nv::Stream t = ngbt_nv::scene_rtt();
        for (auto& mp : t.m) {
            if (variant == 0 && mp.first == 0x1B10) mp.second = 256u << 16;          // pitch 256, surface 128
            if (variant == 1 && mp.first == 0x1B04 && ((mp.second >> 8) & 0xFF) == 0x12)
                mp.second = (mp.second & ~0xFF00u) | 0x11u << 8;                    // LU_IMAGE_R5G6B5 over A8R8G8B8
        }
        NvCpuRenderer r;
        Image img;
        KelvinStats st;
        CHECK(ngbt_nv::run(t, r, &img, &st));
        CHECK_EQ(st.rtt_hits, 1u);
        CHECK_EQ(st.rtt_rejects, 2u);
    }
}

TEST(ff_lighting_and_skinning) {
    ngbt_nv::Stream t = ngbt_nv::scene_ff_light();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.draws_ff_lit, 2u);
    // Skinned right edge: x = 12 + 24 = 36. Pixel 34 is inside the quad, 37 is not.
    CHECK(img.px(34, 12)[0] > 0);
    CHECK_EQ(int(img.px(37, 12)[0]), 0);
    // Left edge lit: scene ambient 0.05 + light ambient 0.1 + diffuse (0.8, 0.6, 0.4) x 1 = (0.95, 0.75, 0.55).
    const std::uint8_t* p = img.px(4, 12);
    CHECK(std::abs(int(p[0]) - 242) <= 8);
    CHECK(std::abs(int(p[1]) - 191) <= 8);
    CHECK(std::abs(int(p[2]) - 140) <= 8);
    // Right edge ambient only: 0.15.
    p = img.px(35, 12);
    CHECK(std::abs(int(p[0]) - 38) <= 10);
}

TEST(two_sided_colour) {
    ngbt_nv::Stream t = ngbt_nv::scene_two_sided();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    auto near = [&](int x, int y, int rr, int g, int b) {
        const std::uint8_t* p = img.px(x, y);
        return std::abs(int(p[0]) - rr) <= 4 && std::abs(int(p[1]) - g) <= 4 && std::abs(int(p[2]) - b) <= 4;
    };
    // Back colours: scene 0.1/0/0.2 + light ambient 0/0.1/0 + diffuse 0.6/0.2/0.1 x 1 (negated normal faces the light).
    CHECK(near(8, 12, 179, 77, 77));
    // Front colours: ambient only (the normal faces away from the light): 0.05 + 0.1.
    CHECK(near(24, 12, 38, 38, 38));
    // Unlit: back colours are black, front the vertex colour.
    CHECK(near(40, 12, 0, 0, 0));
    CHECK(near(56, 12, 255, 255, 255));
    // Two-sided off: the back-wound quad shows the front colours.
    CHECK(near(8, 36, 38, 38, 38));
    CHECK_EQ(st.unsupported_features, 0u);
    CHECK_EQ(st.unimplemented, 0u);
}

TEST(window_clip_multi_rect_and_exclusive) {
    ngbt_nv::Stream t = ngbt_nv::scene_window_clip();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.unsupported_features, 0u);
    CHECK_EQ(st.unimplemented, 0u);
    CHECK(st.window_clip_splits >= 2);
    // Reference: a pixel is drawn once when it passes the clip (0x20 blended with white at alpha 0x80), never twice.
    const int drawn = int(std::lround(0x20 * (1.0 - 128.0 / 255.0) + 255.0 * (128.0 / 255.0)));
    int bad = 0, in_inc = 0, in_exc = 0;
    for (int y = 0; y < ngbt_nv::kH; ++y)
        for (int x = 0; x < ngbt_nv::kW; ++x) {
            bool expect = false;
            auto inside = [&](const int (&q)[4]) { return x >= q[0] && x <= q[2] && y >= q[1] && y <= q[3]; };
            if (y < 22) {
                for (const auto& q : ngbt_nv::kClipInc) expect = expect || inside(q);
                in_inc += expect;
            } else if (y >= 24 && y < 47) {
                expect = !inside(ngbt_nv::kClipExc[0]) && !inside(ngbt_nv::kClipExc[1]);
                in_exc += expect;
            }
            const int got = img.px(x, y)[0];
            if (std::abs(got - (expect ? drawn : 0x20)) > 2) ++bad;
        }
    CHECK_EQ(bad, 0);
    CHECK(in_inc > 300 && in_exc > 500);
}

// Shadow-map stages (Kelvin::ShadowPolicy): Legacy keeps (0, 0, 0, 1) and the format in the census; Lit draws the
// PROJECT3D depth stage white, never maps the depth texture, and counts it as shadow_lit.
TEST(shadow_stage_policy) {
    for (int lit = 0; lit < 2; ++lit) {
        ngbt_nv::Stream s = ngbt_nv::scene_shadow(lit != 0);
        NvCpuRenderer r;
        Image img;
        Kelvin k(r, &s.ram);
        k.set_shadow_policy(lit ? Kelvin::ShadowPolicy::Lit : Kelvin::ShadowPolicy::Legacy);
        bool got = false;
        k.set_present([&](const NvSurface& surf) { got = r.read(surf, &img); });
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        CHECK(got);
        const std::uint8_t* a = img.px(16, 16);   // PROJECT3D quad
        const std::uint8_t* b = img.px(48, 16);   // PROJECT2D quad over the same undecoded depth texture
        const std::uint8_t* g = img.px(2, 40);    // the clear
        CHECK_EQ(int(a[0]), lit ? 255 : 0);
        CHECK_EQ(int(a[1]), lit ? 255 : 0);
        CHECK_EQ(int(b[0]), 0);
        CHECK_EQ(int(g[0]), 0x60);
        const std::string c = k.unsupported_census();
        CHECK_MSG(c.find("mode:2*1") != std::string::npos, c);
        CHECK_MSG((c.find("shadow_lit*1") != std::string::npos) == (lit != 0), c);
        CHECK_MSG(c.find(lit ? "fmt:2e*1" : "fmt:2e*2") != std::string::npos, c);
    }
}

// NV2A shadow compare: `texel OP ref` for every SET_SHADOW_DEPTH_FUNC (NvCompare order), 0 or 1.
TEST(shadow_compare_operand_order) {
    const double lo = 0.25, hi = 0.75;
    // func:                 never less equal lequal greater notequal gequal always
    const int texel_lo[8] = {0, 1, 0, 1, 0, 1, 0, 1};   // texel 0.25 OP ref 0.75
    const int texel_hi[8] = {0, 0, 0, 0, 1, 1, 1, 1};   // texel 0.75 OP ref 0.25
    const int same[8] = {0, 0, 1, 1, 0, 0, 1, 1};       // texel == ref
    for (unsigned f = 0; f < 8; ++f) {
        CHECK_EQ(int(nv_shadow_compare(f, lo, hi)), texel_lo[f]);
        CHECK_EQ(int(nv_shadow_compare(f, hi, lo)), texel_hi[f]);
        CHECK_EQ(int(nv_shadow_compare(f, 0.5, 0.5)), same[f]);
        CHECK_EQ(int(nv_shadow_compare(f | 0x200, lo, hi)), texel_lo[f]);   // GL-style 0x200 codes: low 3 bits
    }
}

// Shadow-map lookup: nearest is one compare; linear blends the four 0/1 compare results bilinearly (PCF), so a
// reference between two depths gives the share of lit texels, never a compare against an interpolated depth.
TEST(shadow_lookup_nearest_and_pcf) {
    const float z[4] = {0.2f, 0.8f,    // 2 x 2 map: row 0
                        0.2f, 0.8f};   // row 1
    const unsigned gequal = kCmpGequal;
    // Nearest: texel centres and edges.
    CHECK_EQ(nv_shadow_lookup(z, 2, 2, 0.25, 0.5, 0.5, gequal, false), 0.0);
    CHECK_EQ(nv_shadow_lookup(z, 2, 2, 0.75, 0.5, 0.5, gequal, false), 1.0);
    CHECK_EQ(nv_shadow_lookup(z, 2, 2, 0.4999, 0.5, 0.5, gequal, false), 0.0);
    CHECK_EQ(nv_shadow_lookup(z, 2, 2, 0.5, 0.5, 0.5, gequal, false), 1.0);
    CHECK_EQ(nv_shadow_lookup(z, 2, 2, -3.0, 9.0, 0.5, gequal, false), 0.0);   // clamped to the edge texels
    CHECK_EQ(nv_shadow_lookup(z, 2, 2, 3.0, -9.0, 0.5, gequal, false), 1.0);
    // Linear: halfway between the texel centres the results 0 and 1 blend to 0.5; a quarter of the way, 0.25.
    CHECK_NEAR(nv_shadow_lookup(z, 2, 2, 0.5, 0.5, 0.5, gequal, true), 0.5, 1e-9);
    CHECK_NEAR(nv_shadow_lookup(z, 2, 2, 0.375, 0.5, 0.5, gequal, true), 0.25, 1e-9);
    // Filtering the depths instead would give 0.5 >= 0.5 = 1 at the midpoint and 0.35 >= 0.5 = 0 at a quarter.
    CHECK_NEAR(nv_shadow_lookup(z, 2, 2, 0.5, 0.5, 0.9, gequal, true), 0.0, 1e-9);   // both texels in shadow
    CHECK_NEAR(nv_shadow_lookup(z, 2, 2, 0.5, 0.5, 0.1, gequal, true), 1.0, 1e-9);   // both lit
    // Inside a texel's centre region (outer half texel at the clamp edge) linear equals nearest.
    CHECK_NEAR(nv_shadow_lookup(z, 2, 2, 0.1, 0.1, 0.5, gequal, true), 0.0, 1e-9);
    CHECK_NEAR(nv_shadow_lookup(z, 2, 2, 0.9, 0.9, 0.5, gequal, true), 1.0, 1e-9);
    // No map: lit.
    CHECK_EQ(nv_shadow_lookup(nullptr, 0, 0, 0.5, 0.5, 0.5, gequal, true), 1.0);
}

// Map shadows end to end on the reference renderer (scene_shadow_map): GEQUAL nearest in the top half, LESS with PCF in
// the bottom half, the depth divided by the shadow pass's clip max; both stages counted as shadow_map.
TEST(shadow_map_policy_compares_with_the_zeta_buffer) {
    ngbt_nv::Stream s = ngbt_nv::scene_shadow_map();
    NvCpuRenderer r;
    Image img;
    Kelvin k(r, &s.ram);
    k.set_shadow_policy(Kelvin::ShadowPolicy::Map);
    bool got = false;
    k.set_present([&](const NvSurface& surf) { got = r.read(surf, &img); });
    for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    CHECK(got);
    auto at = [&](int x, int y) { return int(img.px(x, y)[0]); };
    CHECK_EQ(at(16, 10), 0);     // 0.25 >= 0.5: in shadow
    CHECK_EQ(at(48, 10), 255);   // 0.75 >= 0.5: lit
    CHECK_EQ(at(32, 10), 255);   // cleared depth 1.0: lit
    CHECK_EQ(at(1, 1), 255);
    CHECK_EQ(at(20, 36), 255);   // LESS: 0.25 < 0.5 (map x 10)
    CHECK_EQ(at(2, 36), 0);      // map x 1: 1.0
    CHECK_EQ(at(60, 36), 0);     // map x 30: 1.0
    CHECK_EQ(at(7, 36), 64);     // PCF edge, map x 3.75: a quarter of the taps on the block
    CHECK_EQ(at(8, 36), 191);    // map x 4.25: three quarters
    CHECK_EQ(at(55, 36), 191);   // map x 27.75
    CHECK_EQ(at(56, 36), 64);    // map x 28.25
    const std::string c = k.unsupported_census();
    CHECK_MSG(c.find("shadow_map*2") != std::string::npos, c);
    CHECK_MSG(c.find("shadow_miss") == std::string::npos, c);
    CHECK_MSG(c.find("shadow_lit") == std::string::npos, c);
    // Lit and Legacy are unchanged by the map path (the depth texture is never compared).
    for (int lit = 0; lit < 2; ++lit) {
        NvCpuRenderer r2;
        Image i2;
        Kelvin k2(r2, &s.ram);
        k2.set_shadow_policy(lit ? Kelvin::ShadowPolicy::Lit : Kelvin::ShadowPolicy::Legacy);
        k2.set_present([&](const NvSurface& surf) { r2.read(surf, &i2); });
        for (const auto& mp : s.m) k2.method(0x97, mp.first, mp.second);
        CHECK_EQ(int(i2.px(16, 10)[0]), lit ? 255 : 0);
        CHECK_EQ(int(i2.px(48, 10)[0]), lit ? 255 : 0);
    }
}

namespace {
// Records the raster state of every draw (Kelvin::draw_state as handed to a renderer).
struct RasterProbe final : NvRenderer {
    std::vector<NvRaster> rs;
    void clear(const NvSurface&, const IRect&, const Vec4&, unsigned) override {}
    void clear_zs(const NvSurface&, const IRect&, bool, float, bool, std::uint8_t) override {}
    void draw(const NvSurface&, const NvDrawState& st, const std::vector<NvVertex>&) override { rs.push_back(st.raster); }
    bool read(const NvSurface&, Image*) override { return false; }
};
}  // namespace

namespace {
// The reference renderer behind a Shadows switch (NvRenderer::shadow_maps(), as the Vulkan renderer reports the setting).
struct SwitchedCpu final : NvRenderer {
    NvCpuRenderer cpu;
    bool on = false;
    bool shadow_maps() const override { return on; }
    void clear(const NvSurface& s, const IRect& r, const Vec4& c, unsigned m) override { cpu.clear(s, r, c, m); }
    void clear_zs(const NvSurface& s, const IRect& r, bool d, float z, bool st, std::uint8_t v) override {
        cpu.clear_zs(s, r, d, z, st, v);
    }
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& t) override { cpu.draw(s, st, t); }
    bool read(const NvSurface& s, Image* out) override { return cpu.read(s, out); }
};
}  // namespace

// Auto (no NGB_PGRAPH_SHADOWS): Kelvin follows the renderer's Shadows switch from the next draw, both ways, with no
// reset in between (the menu toggle applies live).
TEST(shadow_auto_policy_follows_the_renderer_setting) {
    ngbt_nv::Stream s = ngbt_nv::scene_shadow_map();
    SwitchedCpu r;
    Kelvin k(r, &s.ram);
    k.set_shadow_policy(Kelvin::ShadowPolicy::Auto);
    Image img;
    k.set_present([&](const NvSurface& surf) { r.read(surf, &img); });
    for (int pass = 0; pass < 3; ++pass) {
        r.on = pass == 1;
        CHECK(k.effective_shadow_policy() == (r.on ? Kelvin::ShadowPolicy::Map : Kelvin::ShadowPolicy::Lit));
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        CHECK_EQ(int(img.px(16, 10)[0]), r.on ? 0 : 255);   // the 0.25 block: shadowed only with Shadows on
        CHECK_EQ(int(img.px(48, 10)[0]), 255);
    }
    const std::string c = k.unsupported_census();
    // The two main-pass stages compared once (Shadows on); every other evaluation read lit (the replayed stream leaves
    // stage 0 enabled during its shadow pass, where it is the zeta being drawn: shadow_miss).
    CHECK_MSG(c.find("shadow_map*2 ") != std::string::npos && c.find("shadow_miss*2") != std::string::npos, c);
}

// Polygon offset (SET_POLY_OFFSET_FILL_ENABLE / SCALE / BIAS) reaches the renderer with map shadows only: the default
// policies keep every draw's state (and so their pipelines and images) as before.
TEST(shadow_map_policy_passes_polygon_offset) {
    for (int pol = 0; pol < 3; ++pol) {
        ngbt_nv::Stream s;
        ngbt_nv::surface_setup(s, 0x0);
        ngbt_nv::ff_identity(s);
        ngbt_nv::combiner_final(s, 0x04, 0x14u << 8);
        s.opf(0x0384, 2.0f);    // scale (slope factor)
        s.opf(0x0388, 16.0f);   // bias (units)
        s.op(0x0338, 1);
        ngbt_nv::rect(s, 0, 0, 8, 8, 0.5f * ngbt_nv::kZr, 0xFFFFFFFFu);
        s.op(0x0338, 0);
        ngbt_nv::rect(s, 0, 0, 8, 8, 0.5f * ngbt_nv::kZr, 0xFFFFFFFFu);
        RasterProbe p;
        Kelvin k(p, &s.ram);
        k.set_shadow_policy(pol == 0 ? Kelvin::ShadowPolicy::Legacy : pol == 1 ? Kelvin::ShadowPolicy::Lit
                                                                             : Kelvin::ShadowPolicy::Map);
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        CHECK_EQ(p.rs.size(), std::size_t(2));
        if (p.rs.size() != 2) continue;
        CHECK_EQ(p.rs[0].poly_offset, pol == 2);
        CHECK_EQ(p.rs[1].poly_offset, false);
        if (pol == 2) {
            CHECK_EQ(p.rs[0].offset_factor, 2.0f);
            CHECK_EQ(p.rs[0].offset_units, 16.0f);
        }
    }
    // The reference renderer applies it: a draw at the same depth offset by +16 units fails a LEQUAL test against a
    // draw without offset... and passes once the offset is negative.
    for (int sign = -1; sign <= 1; sign += 2) {
        ngbt_nv::Stream s;
        ngbt_nv::surface_setup(s, 0x0);
        s.op(0x0198, 0x1000);
        s.op(0x0208, 0x08 | 2u << 4 | 1u << 8);
        s.op(0x0214, 0x8000);
        s.op(0x1D8C, 0xFFFFFF00u);
        ngbt_nv::clear(s, 0xFF000000u, 0, 0, ngbt_nv::kW - 1, ngbt_nv::kH - 1, 0xF3);
        ngbt_nv::ff_identity(s);
        ngbt_nv::combiner_final(s, 0x04, 0x14u << 8);
        s.op(0x030C, 1);
        s.op(0x0354, 0x203);   // LEQUAL
        s.op(0x035C, 1);
        ngbt_nv::rect(s, 0, 0, 16, 16, 0.5f * ngbt_nv::kZr, 0xFF0000FFu);
        s.opf(0x0388, 16.0f * static_cast<float>(sign));
        s.op(0x0338, 1);
        ngbt_nv::rect(s, 0, 0, 16, 16, 0.5f * ngbt_nv::kZr, 0xFFFF0000u);
        s.op(0x012C, 0);
        NvCpuRenderer r;
        Image img;
        Kelvin k(r, &s.ram);
        k.set_shadow_policy(Kelvin::ShadowPolicy::Map);
        k.set_present([&](const NvSurface& surf) { r.read(surf, &img); });
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        CHECK_EQ(int(img.px(8, 8)[0]), sign < 0 ? 255 : 0);   // red only where the offset pulled it in front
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

TEST(depth_stencil_state_and_buffer) {
    ngbt_nv::Stream t = ngbt_nv::scene_depth_stencil();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.unimplemented, 0u);
    CHECK_EQ(st.unsupported_features, 0u);
    NvSurface s;
    s.w = ngbt_nv::kW; s.h = ngbt_nv::kH; s.zeta_format = 2; s.zeta_offset = 0x40000;
    float d = 0;
    std::uint8_t sv = 0;
    CHECK(r.read_zs(s, 30, 15, &d, &sv));  // red over blue and green: nearest depth kept
    CHECK_NEAR(d, 0.25, 1e-6);
    CHECK(r.read_zs(s, 12, 15, &d, &sv));  // green over blue
    CHECK_NEAR(d, 0.5, 1e-6);
    CHECK(r.read_zs(s, 12, 25, &d, &sv));  // depth mask off: blue's depth stays
    CHECK_NEAR(d, 0.75, 1e-6);
    CHECK(r.read_zs(s, 1, 1, &d, &sv));    // cleared
    CHECK_NEAR(d, 1.0, 1e-6);
    CHECK(r.read_zs(s, 20, 40, nullptr, &sv));
    CHECK_EQ(int(sv), 2);
    CHECK(r.read_zs(s, 50, 40, nullptr, &sv));
    CHECK_EQ(int(sv), 0);
    const std::uint8_t* p = img.px(30, 15);
    CHECK(p[0] == 0xE0 && p[1] == 0x30);     // red
    p = img.px(12, 15);
    CHECK(p[1] == 0xC0);                     // green
    p = img.px(35, 42);
    CHECK(p[0] == 0x80 && p[1] == 0x80);     // grey: stencil 2 and NOTEQUAL 0
    p = img.px(45, 42);
    CHECK(p[0] == 0 && p[1] == 0);           // stencil 0: untouched
}

TEST(cull_and_alpha_test) {
    ngbt_nv::Stream t = ngbt_nv::scene_cull_alpha();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.unimplemented, 0u);
    auto lit = [&](int x, int y) { return img.px(x, y)[0] > 0x20 || img.px(x, y)[2] > 0x40; };
    CHECK(lit(2, 3) && lit(10, 3));    // no culling
    CHECK(!lit(18, 3) && lit(26, 3));  // front CCW, cull back: the clockwise one goes
    CHECK(lit(34, 3) && !lit(42, 3));  // cull front
    CHECK(!lit(50, 3) && lit(58, 3));  // front CW, cull front
    CHECK(!lit(2, 11));                // front and back
    CHECK(!lit(31, 24) && lit(32, 24)); // GREATER 0x80
    CHECK(lit(19, 38) && !lit(20, 38)); // LEQUAL 0x40
}

TEST(near_plane_clip) {
    NvVertex v[3];
    v[0].pos[3] = 1; v[0].pos[2] = 0.5f;
    v[1].pos[3] = 1; v[1].pos[2] = 0.5f; v[1].pos[0] = 1;
    v[2].pos[3] = -1; v[2].pos[2] = -0.5f;
    NvVertex out[6];
    const int n = nv_clip_near(v, out);
    CHECK_EQ(n, 4);
    for (int i = 0; i < n; ++i) CHECK(out[i].pos[3] >= kNvNearW * 0.99f && out[i].pos[2] >= -1e-6f);
    v[0].pos[3] = v[1].pos[3] = -1;
    CHECK_EQ(nv_clip_near(v, out), 0);
    ngbt_nv::Stream t = ngbt_nv::scene_near_clip();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.triangles, 2u);
    int lit = 0;
    for (int y = 0; y < ngbt_nv::kH; ++y)
        for (int x = 0; x < ngbt_nv::kW; ++x) lit += img.px(x, y)[0] + img.px(x, y)[1] + img.px(x, y)[2] > 0;
    CHECK(lit > 400);  // the clipped triangle still covers a large part of the screen
}

TEST(palette_texture_and_window_clip) {
    // Decoder: 2x2 swizzled indices into a 2-entry palette; an index past the palette reads as 0.
    const std::uint8_t idx[4] = {0, 1, 1, 5};
    const std::uint32_t pal[2] = {0xFF102030u, 0x80405060u};
    std::vector<std::uint8_t> out;
    CHECK(nv_tex_decode(0x0B, idx, 4, 2, 2, 0, &out, reinterpret_cast<const std::uint8_t*>(pal), 2));
    CHECK(out[0] == 0x10 && out[1] == 0x20 && out[2] == 0x30 && out[3] == 0xFF);
    CHECK(out[4] == 0x40 && out[7] == 0x80);
    CHECK(out[12] == 0 && out[15] == 0);
    CHECK(!nv_tex_decode(0x0B, idx, 4, 2, 2, 0, &out));  // no palette
    ngbt_nv::Stream t = ngbt_nv::scene_palette();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.texture_failures, 0u);
    CHECK_EQ(st.unimplemented, 0u);
    CHECK_EQ(int(img.px(2, 10)[0]), 0x20);   // left of the window clip: clear colour
    CHECK_EQ(int(img.px(10, 1)[0]), 0x20);   // above it
    CHECK_EQ(int(img.px(4, 8)[0]), 0xE0);    // texel (0, 1): index (0 + 0) % 3 = 0 -> red
    CHECK_EQ(int(img.px(6, 6)[3]), 0x80);    // texel (1, 1): diagonal, index 3 -> alpha 0x80
    CHECK_EQ(int(img.px(14, 6)[1]), 0xE0);   // texel (2, 1): index 1 -> green
    CHECK_EQ(int(img.px(50, 30)[0]), 0x20);  // right of the quad (x >= 48)
}

// The decoded-texture cache (GFX-9): reused within a frame, re-validated against the guest bytes on the next frame.
TEST(texture_cache_revalidates_per_frame) {
    ngbt_nv::Stream t = ngbt_nv::scene_palette();
    NvCpuRenderer r;
    Kelvin k(r, &t.ram);
    Image img;
    k.set_present([&](const NvSurface& surf) { r.read(surf, &img); });
    for (const auto& mp : t.m) k.method(0x97, mp.first, mp.second);
    CHECK_EQ(int(img.px(4, 8)[0]), 0xE0);
    t.ram.put32(0x9000, 0xFF0000FFu);  // palette entry 0 becomes blue
    for (const auto& mp : t.m) k.method(0x97, mp.first, mp.second);
    CHECK_EQ(int(img.px(4, 8)[0]), 0x00);
    CHECK_EQ(int(img.px(4, 8)[2]), 0xFF);
    CHECK_EQ(k.stats().texture_failures, 0u);
}

// rc8 method_span: runs of index / inline-array words and of transform-program / constant words in one call draw the
// same picture with the same counters as one method() per word; other methods are refused.
TEST(method_span_matches_per_method) {
    std::size_t spans = 0;
    auto run = [&spans](bool bulk, Image* img, KelvinStats* st) {
        for (auto make : {ngbt_nv::scene_palette, ngbt_nv::scene_rtt, ngbt_nv::scene_vp_ops, ngbt_nv::scene_ff_light}) {
            ngbt_nv::Stream t = make();
            NvCpuRenderer r;
            Kelvin k(r, &t.ram);
            k.set_present([&](const NvSurface& surf) { r.read(surf, img); });
            std::vector<std::uint32_t> words;   // method, param, class: the consumer's item layout
            for (const auto& mp : t.m) { words.push_back(mp.first); words.push_back(mp.second); words.push_back(0x97); }
            const std::size_t n = t.m.size();
            for (std::size_t i = 0; i < n; ++i) {
                const std::uint32_t m = words[3 * i];
                if (bulk && Kelvin::may_span(0x97, m))
                    if (const std::size_t got = k.method_span(&words[3 * i], n - i)) { i += got - 1; spans += got; continue; }
                k.method(0x97, m, words[3 * i + 1]);
            }
            const KelvinStats& s = k.stats();
            st->methods += s.methods;
            st->kelvin_methods += s.kelvin_methods;
            st->draws += s.draws;
            st->vertices += s.vertices;
            st->triangles += s.triangles;
        }
    };
    Image a, b;
    KelvinStats sa, sb;
    run(true, &a, &sa);
    run(false, &b, &sb);
    CHECK(a.rgba == b.rgba);
    CHECK_EQ(sa.methods, sb.methods);
    CHECK_EQ(sa.kelvin_methods, sb.kelvin_methods);
    CHECK_EQ(sa.draws, sb.draws);
    CHECK_EQ(sa.vertices, sb.vertices);
    CHECK_EQ(sa.triangles, sb.triangles);
    NvCpuRenderer r;
    ngbt_nv::Stream t = ngbt_nv::scene_palette();
    Kelvin k(r, &t.ram);
    CHECK(spans > 0u);   // the scenes do take the span path
    const std::uint32_t w[9] = {0x0100, 1, 0x97, 0x0100, 2, 0x97, 0x0100, 3, 0x97};
    CHECK_EQ(k.method_span(w, 3), 0u);   // not a span method
    const std::uint32_t e[9] = {0x1800, 1, 0x97, 0x1800, 2, 0x97, 0x1808, 3, 0x97};
    CHECK_EQ(k.method_span(e, 1), 0u);   // a single item
    CHECK_EQ(k.method_span(e, 3), 2u);   // stops at the other method
    CHECK_EQ(k.stats().methods, 2u);
}

TEST(ff_fog_and_texgen) {
    ngbt_nv::Stream t = ngbt_nv::scene_ff_fog_texgen();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.unimplemented, 0u);
    CHECK_EQ(st.unsupported_features, 0u);
    // Fog: x = 0 keeps the vertex colour, x -> 64 approaches the fog colour (r 0xFF, g 0xC0, b 0x20).
    const std::uint8_t* p = img.px(0, 10);
    CHECK(std::abs(int(p[0]) - 0x22) <= 2 && std::abs(int(p[2]) - 0xA0) <= 2);
    p = img.px(63, 10);
    CHECK(std::abs(int(p[0]) - 0xFC) <= 3 && std::abs(int(p[1]) - 0xBF) <= 3 && std::abs(int(p[2]) - 0x21) <= 3);
    // Texgen: s = 2x / 64 over an 8-texel texture: texel column 0 at x = 1, 4 (blue-ish quadrant row 3) ...
    p = img.px(1, 25);    // s = 0.03, t = 0.39: texel (0, 3): x < 4, y < 4 -> 0xE04030 unless diagonal
    CHECK_EQ(int(p[0]), 0xE0);
    p = img.px(20, 25);   // s = 0.63 -> texel 5, t -> texel 3: 0x3050E0
    CHECK_EQ(int(p[2]), 0xE0);
    p = img.px(33, 25);   // s = 1.03 wraps -> texel 0
    CHECK_EQ(int(p[0]), 0xE0);
}

// EXP fog keeps fogParam.x: f = p0 + 2^(d * p1 * 16) - 1.5 (xemu vsh.c). With p1 = 0 and p0 = 1, f = 0.5 everywhere.
TEST(ff_exp_fog_uses_param0) {
    ngbt_nv::Stream t = ngbt_nv::scene_ff_fog_texgen();
    for (auto& mp : t.m) {
        if (mp.first == 0x029C) mp.second = 0x800;                                      // EXP
        if (mp.first == 0x09C0) { const float f = 1.0f; std::memcpy(&mp.second, &f, 4); }  // p0
        if (mp.first == 0x09C4) mp.second = 0;                                          // p1 = 0.0f
    }
    NvCpuRenderer r;
    Image img;
    CHECK(ngbt_nv::run(t, r, &img));
    const std::uint8_t* p = img.px(0, 10);  // 0.5 * 0x20 + 0.5 * 0xFF
    CHECK(std::abs(int(p[0]) - 0x90) <= 2);
    p = img.px(63, 10);
    CHECK(std::abs(int(p[0]) - 0x90) <= 2);
}

// A texture whose size exceeds the decoder's limit (log2 width/height 15: 2^32 bytes as A8R8G8B8) is a counted
// failure, never a truncated map() followed by a hash over the full length (ASan catches the over-read).
TEST(oversized_texture_is_rejected_before_mapping) {
    ngbt_nv::Stream t = ngbt_nv::scene_palette();
    for (auto& mp : t.m)
        if (mp.first == 0x1B04) mp.second = 1u | 2u << 4 | 0x06u << 8 | 1u << 16 | 15u << 20 | 15u << 24;
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK(st.texture_failures > 0u);
}

TEST(mipmaps_and_yuv) {
    ngbt_nv::Stream t = ngbt_nv::scene_mip_yuv();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.texture_failures, 0u);
    CHECK_EQ(st.unsupported_features, 0u);
    CHECK_EQ(int(img.px(9, 9)[0]), 0xE0);    // 1:1 -> level 0 (red)
    CHECK_EQ(int(img.px(25, 5)[1]), 0xE0);   // 1:2 -> level 1 (green)
    CHECK_EQ(int(img.px(35, 3)[2]), 0xE0);   // 1:4 -> level 2 (blue)
    // YUY2 texel (0, 0): Y 82, U 90, V 240 -> BT.601: r = 1.164 * 66 + 1.596 * 112 = 255 (clamped), b = 0.
    const std::uint8_t* p = img.px(3, 25);
    CHECK_EQ(int(p[0]), 255);
    CHECK_EQ(int(p[2]), 0);
    p = img.px(15, 29);  // texel (3, 1): Y 235, U 128, V 128 -> white
    CHECK(p[0] >= 254 && p[1] >= 254 && p[2] >= 254);
}

// The title's own LOD bias (SET_TEXTURE_FILTER bits 0-12, signed 1/256 levels): -1 reads a sharper level, +1 a blurrier one.
TEST(texture_filter_lod_bias) {
    ngbt_nv::Stream t = ngbt_nv::scene_lod_bias();
    NvCpuRenderer r;
    Image img;
    KelvinStats st;
    CHECK(ngbt_nv::run(t, r, &img, &st));
    CHECK_EQ(st.texture_failures, 0u);
    CHECK_EQ(int(img.px(5, 5)[1]), 0xE0);     // 1:2, bias 0 -> level 1 (green)
    CHECK_EQ(int(img.px(17, 5)[0]), 0xE0);    // 1:2, bias -1 -> level 0 (red)
    CHECK_EQ(int(img.px(29, 5)[2]), 0xE0);    // 1:2, bias +1 -> level 2 (blue)
    CHECK_EQ(int(img.px(9, 21)[0]), 0xE0);    // 1:1, bias -1 -> magnified level 0 (red)
}

// YUY2 decodes texel pairs: an odd-width image needs its last pair whole, so the size covers it and a buffer one pair
// short is refused (ASan would catch the 2-byte over-read otherwise).
TEST(yuv_odd_width_reads_whole_pairs) {
    CHECK_EQ(nv_tex_bytes(0x24, 3, 1, 8), std::size_t(8));
    std::vector<std::uint8_t> exact(6, 128), out;  // 3 texels * 2 bytes: one pair short
    CHECK(!nv_tex_decode(0x24, exact.data(), exact.size(), 3, 1, 8, &out));
    std::vector<std::uint8_t> full(8, 128);
    CHECK(nv_tex_decode(0x24, full.data(), full.size(), 3, 1, 8, &out));
    CHECK_EQ(out.size(), std::size_t(12));
}

int main() { return ngbt::run_all("kelvin"); }

// Bump-env (NGB_PGRAPH_BUMPMAP=1): SZ_G8B8 decodes to signed bytes (r = 0, g = G, b = B, a = 1), and a BUMPENVMAP stage
// samples its texture at (s, t) + matrix * (du, dv) of stage 0. Here du = 0, dv = 1 (G = 127) and m10 = 1/8: the
// checker on stage 1 is read one texel to the right. The env is read once per process; only these stages read it.
TEST(bumpenv_g8b8_offset) {
    std::vector<std::uint8_t> out;
    const std::uint8_t g8b8[8] = {0x7F, 0x00, 0x80, 0x40, 0x00, 0x7F, 0x10, 0xF0};   // 2x2 swizzled: (B, G) per texel
    CHECK(nv_tex_decode(0x28, g8b8, 8, 2, 2, 0, &out));
    CHECK(out[0] == 0 && out[1] == 0x00 && out[2] == 0x7F && out[3] == 127);
    CHECK(out[5] == 0x40 && out[6] == 0x80);   // texel (1, 0): G = 0x40, B = -128
    CHECK(nv_tex_signed(0x28) && !nv_tex_signed(0x06));
    // The maths: offset = (m00 du + m10 dv, m01 du + m11 dv) with du = b, dv = g; an unsigned source is read as signed
    // bytes; the luminance factor is clamp(r * scale + offset).
    NvTexStage::NvBump nb;
    nb.mat[0] = 0.5f; nb.mat[1] = 0.25f; nb.mat[2] = -1.0f; nb.mat[3] = 2.0f;
    double ds = 0, dt = 0;
    nv_bump_offset(nb, Vec4{0, -0.5, 1.0, 1}, &ds, &dt);   // du = 1, dv = -0.5
    CHECK(std::fabs(ds - 1.0) < 1e-9 && std::fabs(dt - (-0.75)) < 1e-9);
    CHECK(std::fabs(nv_bump_signed(127.0 / 255.0) - 1.0) < 1e-9 && nv_bump_signed(0.0) == 0.0);
    CHECK(nv_bump_signed(128.0 / 255.0) == -1.0 && std::fabs(nv_bump_signed(1.0) + 1.0 / 127.0) < 1e-9);
    nb.src_signed = false;
    nv_bump_offset(nb, Vec4{0, 1.0, 64.0 / 255.0, 1}, &ds, &dt);   // du = 64/127, dv = -1/127
    CHECK(std::fabs(ds - (0.5 * 64.0 / 127.0 + 1.0 / 127.0)) < 1e-9);
    CHECK(std::fabs(dt - (0.25 * 64.0 / 127.0 - 2.0 / 127.0)) < 1e-9);
    nb.scale = 2.0f; nb.offset = -0.5f;
    CHECK(std::fabs(nv_bump_luminance(nb, Vec4{0.5, 0, 0, 1}) - 0.5) < 1e-9);
    CHECK(nv_bump_luminance(nb, Vec4{1.0, 0, 0, 1}) == 1.0 && nv_bump_luminance(nb, Vec4{0.0, 0, 0, 1}) == 0.0);
#if defined(_WIN32)
    _putenv_s("NGB_PGRAPH_BUMPMAP", "1");
#else
    setenv("NGB_PGRAPH_BUMPMAP", "1", 1);
#endif
    for (int bump = 0; bump < 2; ++bump) {
        ngbt_nv::Stream s = ngbt_nv::scene_bumpenv(bump != 0);
        NvCpuRenderer r;
        Image img;
        KelvinStats st;
        CHECK(ngbt_nv::run(s, r, &img, &st));
        CHECK_EQ(st.texture_failures, 0u);
        CHECK_EQ(st.unsupported_features, 0u);
        // Texel (3, 2) (pixel 21, 15): red 0xE0 unbumped; bumped it reads texel (4, 2), blue-ish (red 0x30).
        CHECK_EQ(int(img.px(21, 15)[0]), bump ? 0x30 : 0xE0);
        // Texel (1, 2): bumped it reads the diagonal (2, 2), white.
        CHECK_EQ(int(img.px(9, 15)[1]), bump ? 0xFF : 0x40);
    }
    // A combiner that reads the du/dv stage itself (rc11 console: the level-2 lake drew flat red): a flat map is black.
    for (int bump = 0; bump < 2; ++bump) {
        ngbt_nv::Stream s = ngbt_nv::scene_bumpenv(bump != 0, true);
        NvCpuRenderer r;
        Image img;
        KelvinStats st;
        CHECK(ngbt_nv::run(s, r, &img, &st));
        CHECK_EQ(int(img.px(21, 15)[0]), 0);
        CHECK_EQ(int(img.px(21, 15)[1]), 0);
        CHECK_EQ(int(img.px(21, 15)[2]), 0);
    }
    {   // BUMPENVMAP_LUMINANCE over the G8B8 map: the bumped texel (red 0x30) times clamp(0.5 + 0.25) = 0.75.
        ngbt_nv::Stream s = ngbt_nv::scene_bumpenv(true, false, true);
        NvCpuRenderer r;
        Image img;
        KelvinStats st;
        CHECK(ngbt_nv::run(s, r, &img, &st));
        CHECK_EQ(int(img.px(21, 15)[0]), 0x24);
    }
}
