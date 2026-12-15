// SPDX-License-Identifier: GPL-3.0-or-later
// Register-combiner tests: the CPU reference evaluator against hand-computed values from the
// NV_register_combiners formulas, the GLSL generator against the evaluator on random synthetic configurations
// (the generated text is executed by tests/gfx/glsl_mini), and the D3D fixed-function translation against an
// independent D3D-semantics reference. Optional: glslangValidator syntax check when it is installed.
#include "../../src/gfx/combiner.hpp"
#include "../../src/gfx/combiner_glsl.hpp"
#include "../../src/gfx/ff_combiner.hpp"
#include "../../src/gfx/hash.hpp"
#include "glsl_mini.hpp"
#include "test_util.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace ngb::gfx;

namespace {

ngbt::GVal g4(const Vec4& v) {
    ngbt::GVal g;
    g.n = 4;
    g.v[0] = v.r; g.v[1] = v.g; g.v[2] = v.b; g.v[3] = v.a;
    return g;
}

// Runs the generated shader in the interpreter with the same inputs and constants the evaluator sees.
bool run_glsl(const std::string& src, const CombinerConfig& c, const CombinerInputs& in, Vec4* out, bool* discarded,
              std::string* err, int alpha_ref = 0) {
    ngbt::GlslRun run;
    run.env["ngb_in_v0"] = g4(in.v0);
    run.env["ngb_in_v1"] = g4(in.v1);
    for (int i = 0; i < 4; ++i) run.env["ngb_in_t" + std::to_string(i)] = g4(in.t[i]);
    ngbt::GVal fog;
    fog.n = 1;
    fog.v[0] = in.fog_factor;
    run.env["ngb_in_fog"] = fog;
    for (int s = 0; s < 8; ++s) {
        run.env["ngb_s" + std::to_string(s) + "_c0"] = g4(c.stages[static_cast<std::size_t>(s)].c0);
        run.env["ngb_s" + std::to_string(s) + "_c1"] = g4(c.stages[static_cast<std::size_t>(s)].c1);
    }
    run.env["ngb_final_c0"] = g4(c.fin.c0);
    run.env["ngb_final_c1"] = g4(c.fin.c1);
    run.env["ngb_fog_color"] = g4(in.fog_color);
    run.env["ngb_alpha_ref"] = g4({alpha_ref / 255.0, 0, 0, 0});
    ngbt::GVal o;
    o.n = 4;
    run.env["ngb_out"] = o;
    if (!ngbt::glsl_mini_run(src, run)) {
        *err = run.error;
        return false;
    }
    const auto& r = run.env["ngb_out"];
    *out = {r.v[0], r.v[1], r.v[2], r.v[3]};
    if (discarded) *discarded = run.discarded;
    return true;
}

double maxdiff(const Vec4& a, const Vec4& b) {
    return std::max(std::max(std::fabs(a.r - b.r), std::fabs(a.g - b.g)), std::max(std::fabs(a.b - b.b), std::fabs(a.a - b.a)));
}

std::string vstr(const Vec4& v) {
    char b[128];
    std::snprintf(b, sizeof(b), "(%.6f %.6f %.6f %.6f)", v.r, v.g, v.b, v.a);
    return b;
}

}  // namespace

TEST(input_mappings_match_spec_table) {
    // NV_register_combiners table .4 applied to e = -0.25, 0.3, 1.0 through a one-stage config: r0 = A * 1.
    const Map maps[] = {Map::UnsignedIdentity, Map::UnsignedInvert, Map::ExpandNormal, Map::ExpandNegate,
                        Map::HalfBiasNormal, Map::HalfBiasNegate, Map::SignedIdentity, Map::SignedNegate};
    auto expect = [](Map m, double e) {
        switch (m) {
            case Map::UnsignedIdentity: return std::max(0.0, e);
            case Map::UnsignedInvert: return 1.0 - std::min(std::max(e, 0.0), 1.0);
            case Map::ExpandNormal: return 2.0 * std::max(0.0, e) - 1.0;
            case Map::ExpandNegate: return -2.0 * std::max(0.0, e) + 1.0;
            case Map::HalfBiasNormal: return std::max(0.0, e) - 0.5;
            case Map::HalfBiasNegate: return -std::max(0.0, e) + 0.5;
            case Map::SignedIdentity: return e;
            case Map::SignedNegate: return -e;
        }
        return 0.0;
    };
    for (Map m : maps)
        for (double e : {-0.25, 0.3, 1.0}) {
            CombinerConfig c;
            c.num_stages = 1;
            c.stages[0].c0 = {e, e, e, e};
            c.stages[0].rgb.a = {Reg::C0, m, Chan::Rgb};
            c.stages[0].rgb.b = {Reg::Zero, Map::UnsignedInvert, Chan::Rgb};
            c.stages[0].rgb.out = PortionOut{};
            c.stages[0].rgb.out.ab = Reg::R1;
            // Final: out = r1 (signed value read unsigned would clamp, so put it through as 0.5 + 0.5 * x).
            c.fin.a = {Reg::Zero, Map::UnsignedIdentity, Chan::Rgb};
            c.fin.b = {Reg::Zero, Map::UnsignedIdentity, Chan::Rgb};
            c.fin.c = {Reg::R1, Map::UnsignedIdentity, Chan::Rgb};
            c.fin.d = {Reg::Zero, Map::UnsignedIdentity, Chan::Rgb};
            CHECK(validate(c).empty());
            Vec4 o = evaluate(c, {});
            CHECK_NEAR(o.r, std::max(0.0, std::min(1.0, expect(m, e))), 1e-12);
        }
}

TEST(hand_computed_configs) {
    CombinerInputs in;
    in.v0 = {0.5, 0.25, 1.0, 0.8};
    in.v1 = {0.1, 0.2, 0.3, 0.0};
    in.t[0] = {0.5, 0.5, 0.5, 0.25};
    in.t[1] = {1.0, 0.5, 0.0, 1.0};
    in.fog_factor = 0.75;
    in.fog_color = {0, 0, 1, 0};
    CombinerConfig c;
    std::string e = from_text(
        "rc_stages 1\n"
        "rc_stage 0 rgb t0 v0 zero zero -> discard discard r0\n"
        "rc_stage 0 alpha t0.a v0.a zero zero -> discard discard r0\n"
        "rc_final fog.a sum fog zero zero zero r0.a\n",
        &c);
    CHECK_MSG(e.empty(), e);
    Vec4 o = evaluate(c, in);
    // r0 = t0 * v0 = (0.25, 0.125, 0.5), a = 0.2; sum = r0 + v1 = (0.35, 0.325, 0.8); fog: 0.75*sum + 0.25*fog
    CHECK_NEAR(o.r, 0.75 * 0.35, 1e-12);
    CHECK_NEAR(o.g, 0.75 * 0.325, 1e-12);
    CHECK_NEAR(o.b, 0.75 * 0.8 + 0.25, 1e-12);
    CHECK_NEAR(o.a, 0.2, 1e-12);

    // Dot3 with expand, blue-to-alpha.
    e = from_text(
        "rc_stages 1\n"
        "rc_stage 0 rgb t1:exp v0:exp zero zero -> r0 discard discard dot_ab b2a_ab\n"
        "rc_stage 0 alpha zero zero zero zero -> discard discard discard\n"
        "rc_final zero zero r0 zero zero zero r0.a\n",
        &c);
    CHECK_MSG(e.empty(), e);
    o = evaluate(c, in);
    double d = (1.0) * (0.0) + (0.0) * (-0.5) + (-1.0) * (1.0);  // = -1 -> clamps, read unsigned -> 0
    CHECK_NEAR(o.r, std::max(0.0, d), 1e-12);
    CHECK_NEAR(o.a, 0.0, 1e-12);

    // Mux: r0.a (from t0.a = 0.25 initially) < 0.5 selects AB.
    e = from_text(
        "rc_stages 1\n"
        "rc_stage 0 rgb v0 zero:inv t1 zero:inv -> discard discard r1 mux\n"
        "rc_stage 0 alpha zero zero zero zero -> discard discard discard\n"
        "rc_final zero zero r1 zero zero zero zero.a:inv\n",
        &c);
    CHECK_MSG(e.empty(), e);
    o = evaluate(c, in);
    CHECK_NEAR(o.r, 0.5, 1e-12);
    in.t[0].a = 0.5;  // now CD
    o = evaluate(c, in);
    CHECK_NEAR(o.r, 1.0, 1e-12);
    CHECK_NEAR(o.a, 1.0, 1e-12);
    // LSB mux: 0.5 * 255 = 127.5 -> 128 (even) -> AB; 1/255 -> 1 (odd) -> CD.
    c.mux_msb = false;
    o = evaluate(c, in);
    CHECK_NEAR(o.r, 0.5, 1e-12);
    in.t[0].a = 1.0 / 255.0;
    o = evaluate(c, in);
    CHECK_NEAR(o.r, 1.0, 1e-12);

    // Output mappings and the [-1,1] clamp: (0.25 + 0.5 bias...) shl2 of 0.5 -> 2 -> 1.
    e = from_text(
        "rc_stages 1\n"
        "rc_stage 0 rgb v0 zero:inv zero zero -> r0 discard discard map=shl2\n"
        "rc_stage 0 alpha zero zero zero zero -> discard discard discard\n"
        "rc_final zero zero r0 zero zero zero zero.a:inv\n",
        &c);
    CHECK_MSG(e.empty(), e);
    o = evaluate(c, in);
    CHECK_NEAR(o.r, 1.0, 1e-12);
    CHECK_NEAR(o.g, 1.0, 1e-12);

    // Final: E*F, inverted sum terms, noclamp.
    e = from_text(
        "rc_stages 1\n"
        "rc_stage 0 rgb v0 zero:inv zero zero -> r0 discard discard\n"
        "rc_stage 0 alpha zero zero zero zero -> discard discard discard\n"
        "rc_final zero zero ef sum v0 t1 zero.a noclamp inv_v1\n",
        &c);
    CHECK_MSG(e.empty(), e);
    o = evaluate(c, in);
    // C = v0 * t1 = (0.5, 0.125, 0); D = (1 - v1) + r0 = (0.9 + 0.5, 0.8 + 0.25, 0.7 + 1.0)
    CHECK_NEAR(o.r, 1.0, 1e-12);
    CHECK_NEAR(o.g, 1.0, 1e-12);
    CHECK_NEAR(o.b, 1.0, 1e-12);
}

TEST(validation_rules) {
    CombinerConfig c;
    CHECK(validate(c).empty());
    CombinerConfig b = c;
    b.num_stages = 9;
    CHECK(!validate(b).empty());
    b = c;
    b.stages[0].rgb.a.chan = Chan::Blue;
    CHECK(!validate(b).empty());
    b = c;
    b.stages[0].alpha.a = {Reg::Fog, Map::UnsignedIdentity, Chan::Alpha};
    CHECK(!validate(b).empty());
    b = c;
    b.stages[0].rgb.out.cd = Reg::R0;  // ab is already r0
    CHECK(!validate(b).empty());
    b = c;
    b.stages[0].rgb.out.sum = Reg::C0;
    CHECK(!validate(b).empty());
    b = c;
    b.stages[0].rgb.out.ab_dot = true;
    b.stages[0].rgb.out.sum = Reg::R1;
    CHECK(!validate(b).empty());
    b = c;
    b.stages[0].alpha.out.ab_dot = true;
    CHECK(!validate(b).empty());
    b = c;
    b.stages[0].rgb.out.ab_blue_to_alpha = true;  // alpha portion also writes r0.a
    CHECK(!validate(b).empty());
    b = c;
    b.fin.a = {Reg::V1R0, Map::UnsignedIdentity, Chan::Rgb};
    CHECK(!validate(b).empty());
    b = c;
    b.fin.e = {Reg::EF, Map::UnsignedIdentity, Chan::Rgb};
    CHECK(!validate(b).empty());
    b = c;
    b.fin.b.map = Map::ExpandNormal;
    CHECK(!validate(b).empty());
    b = c;
    b.fin.g.chan = Chan::Rgb;
    CHECK(!validate(b).empty());
    CHECK(!from_text("rc_stage 0 rgb q0 zero zero zero -> r0 discard discard\n", &b).empty());
    CHECK(!from_text("rc_bogus\n", &b).empty());
}

TEST(text_roundtrip_random) {
    Rng rng(31);
    for (int i = 0; i < 300; ++i) {
        CombinerConfig c = random_config(rng, rng.range(1, 8));
        std::string t = to_text(c);
        CombinerConfig d;
        std::string e = from_text(t, &d);
        CHECK_MSG(e.empty(), e);
        CHECK(to_text(d) == t);
        CombinerInputs in = random_inputs(rng);
        CHECK(maxdiff(evaluate(c, in), evaluate(d, in)) == 0.0);
    }
}

TEST(generator_matches_evaluator_on_random_configs) {
    // The core differential test: 2,000 random valid configurations x 6 random inputs each.
    Rng rng(32);
    int ran = 0;
    double worst = 0;
    for (int i = 0; i < 2000; ++i) {
        CombinerConfig c = random_config(rng, 1 + i % 8);
        std::string src = generate_combiner_glsl(c);
        CHECK(src.find("if (") == std::string::npos);  // branch-free without alpha test
        for (int k = 0; k < 6; ++k) {
            CombinerInputs in = random_inputs(rng);
            Vec4 ref = evaluate(c, in), got;
            std::string err;
            bool ok = run_glsl(src, c, in, &got, nullptr, &err);
            CHECK_MSG(ok, err);
            if (!ok) return;
            double d = maxdiff(ref, got);
            worst = std::max(worst, d);
            CHECK_MSG(d < 1e-9, "config:\n" + to_text(c) + "ref " + vstr(ref) + " glsl " + vstr(got));
            ++ran;
        }
    }
    CHECK_EQ(ran, 12000);
    if (std::getenv("NGB_VERBOSE")) std::printf("  generator vs evaluator: %d evaluations, worst |diff| %.3g\n", ran, worst);
}

TEST(generator_alpha_test) {
    CombinerConfig c;  // r0 = v0; out = v1 + r0 with fog 1
    for (int func = 1; func <= 8; ++func) {
        GlslOptions o;
        o.alpha_test = true;
        o.alpha_func = func;
        std::string src = generate_combiner_glsl(c, o);
        for (int a : {0, 99, 100, 101, 255}) {
            CombinerInputs in;
            in.v0 = {0.2, 0.2, 0.2, a / 255.0};
            Vec4 out;
            bool disc = false;
            std::string err;
            CHECK_MSG(run_glsl(src, c, in, &out, &disc, &err, 100), err);
            bool pass = false;
            switch (func) {
                case 1: pass = false; break;
                case 2: pass = a < 100; break;
                case 3: pass = a == 100; break;
                case 4: pass = a <= 100; break;
                case 5: pass = a > 100; break;
                case 6: pass = a != 100; break;
                case 7: pass = a >= 100; break;
                default: pass = true; break;
            }
            CHECK_MSG(disc == !pass, "func " + std::to_string(func) + " a " + std::to_string(a));
        }
    }
}

// ---- Fixed function -------------------------------------------------------------------------------------

namespace {
const FfOp kColorOps[] = {FfOp::SelectArg1, FfOp::SelectArg2, FfOp::Modulate, FfOp::Modulate2x, FfOp::Modulate4x,
                          FfOp::Add, FfOp::AddSigned, FfOp::AddSigned2x, FfOp::Subtract, FfOp::AddSmooth,
                          FfOp::BlendDiffuseAlpha, FfOp::BlendTextureAlpha, FfOp::BlendFactorAlpha,
                          FfOp::BlendTextureAlphaPm, FfOp::BlendCurrentAlpha, FfOp::ModulateAlphaAddColor,
                          FfOp::ModulateColorAddAlpha, FfOp::ModulateInvAlphaAddColor, FfOp::ModulateInvColorAddAlpha,
                          FfOp::DotProduct3, FfOp::MultiplyAdd, FfOp::Lerp};
const FfOp kAlphaOps[] = {FfOp::Disable, FfOp::SelectArg1, FfOp::SelectArg2, FfOp::Modulate, FfOp::Modulate2x,
                          FfOp::Modulate4x, FfOp::Add, FfOp::AddSigned, FfOp::AddSigned2x, FfOp::Subtract,
                          FfOp::AddSmooth, FfOp::BlendDiffuseAlpha, FfOp::BlendTextureAlpha, FfOp::BlendFactorAlpha,
                          FfOp::BlendTextureAlphaPm, FfOp::BlendCurrentAlpha, FfOp::MultiplyAdd, FfOp::Lerp};

FfArg rnd_arg(Rng& r) {
    FfArg a;
    a.src = static_cast<FfSrc>(r.range(0, 4));
    a.complement = r.range(0, 3) == 0;
    a.alpha_replicate = r.range(0, 3) == 0;
    return a;
}
FfInputs rnd_ff_inputs(Rng& r) {
    auto v = [&] { return Vec4{r.uniform(), r.uniform(), r.uniform(), r.uniform()}; };
    FfInputs in;
    in.diffuse = v();
    in.specular = v();
    for (auto& t : in.tex) t = v();
    in.fog_factor = r.uniform();
    in.fog_color = v();
    return in;
}
}  // namespace

TEST(ff_every_op_matches_reference_three_ways) {
    // Every colour op x every alpha op on stage 1 of a 2-stage chain, random args/modifiers/inputs: the D3D
    // reference, the combiner evaluator on the translation, and the generated GLSL must agree.
    Rng rng(33);
    int ran = 0;
    for (FfOp cop : kColorOps)
        for (FfOp aop : kAlphaOps)
            for (int rep = 0; rep < 6; ++rep) {
                FfState st;
                st.tfactor = {rng.uniform(), rng.uniform(), rng.uniform(), rng.uniform()};
                st.specular_enable = rng.range(0, 1);
                st.fog_enable = rng.range(0, 1);
                st.stages[0].color_op = kColorOps[rng.range(0, 21)];
                st.stages[0].alpha_op = kAlphaOps[rng.range(0, 17)];
                st.stages[0].color_arg0 = rnd_arg(rng);
                st.stages[0].color_arg1 = rnd_arg(rng);
                st.stages[0].color_arg2 = rnd_arg(rng);
                st.stages[0].alpha_arg0 = rnd_arg(rng);
                st.stages[0].alpha_arg1 = rnd_arg(rng);
                st.stages[0].alpha_arg2 = rnd_arg(rng);
                st.stages[1] = st.stages[0];
                st.stages[1].color_op = cop;
                st.stages[1].alpha_op = aop;
                st.stages[1].color_arg0 = rnd_arg(rng);
                st.stages[1].color_arg1 = rnd_arg(rng);
                st.stages[1].color_arg2 = rnd_arg(rng);
                CombinerConfig c;
                std::string e = ff_to_combiner(st, &c);
                CHECK_MSG(e.empty(), e);
                if (!e.empty()) continue;
                std::string src = generate_combiner_glsl(c);
                for (int k = 0; k < 4; ++k) {
                    FfInputs in = rnd_ff_inputs(rng);
                    Vec4 ref = ff_reference(st, in);
                    CombinerInputs ci = ff_combiner_inputs(in);
                    Vec4 ev = evaluate(c, ci), gl;
                    std::string err;
                    CHECK_MSG(run_glsl(src, c, ci, &gl, nullptr, &err), err);
                    const std::string ctx = std::string("ops ") + ff_op_name(cop) + "/" + ff_op_name(aop);
                    CHECK_MSG(maxdiff(ref, ev) < 1e-9, ctx + " ref " + vstr(ref) + " eval " + vstr(ev));
                    CHECK_MSG(maxdiff(ev, gl) < 1e-9, ctx);
                    ++ran;
                }
            }
    CHECK_EQ(ran, 22 * 18 * 6 * 4);
}

TEST(ff_chains_and_edge_cases) {
    Rng rng(34);
    // Random 0-4 stage chains.
    for (int i = 0; i < 600; ++i) {
        FfState st;
        st.tfactor = {rng.uniform(), rng.uniform(), rng.uniform(), rng.uniform()};
        st.specular_enable = rng.range(0, 1);
        st.fog_enable = rng.range(0, 1);
        int n = rng.range(0, 4);
        for (int s = 0; s < n; ++s) {
            FfStage& fs = st.stages[static_cast<std::size_t>(s)];
            fs.color_op = kColorOps[rng.range(0, 21)];
            fs.alpha_op = kAlphaOps[rng.range(0, 17)];
            fs.color_arg0 = rnd_arg(rng); fs.color_arg1 = rnd_arg(rng); fs.color_arg2 = rnd_arg(rng);
            fs.alpha_arg0 = rnd_arg(rng); fs.alpha_arg1 = rnd_arg(rng); fs.alpha_arg2 = rnd_arg(rng);
        }
        CombinerConfig c;
        std::string e = ff_to_combiner(st, &c);
        CHECK_MSG(e.empty(), e);
        CHECK_EQ(c.num_stages, std::max(1, n));
        FfInputs in = rnd_ff_inputs(rng);
        CHECK(maxdiff(ff_reference(st, in), evaluate(c, ff_combiner_inputs(in))) < 1e-9);
    }
    // Unsupported ops are reported, not mistranslated.
    FfState st;
    st.stages[0].color_op = FfOp::BumpEnvMap;
    CombinerConfig c;
    CHECK(!ff_to_combiner(st, &c).empty());
    st.stages[0].color_op = FfOp::Modulate;
    st.stages[0].alpha_op = FfOp::DotProduct3;
    CHECK(!ff_to_combiner(st, &c).empty());
    st.stages[0].alpha_op = FfOp::ModulateAlphaAddColor;
    CHECK(!ff_to_combiner(st, &c).empty());
}

TEST(packing_layouts) {
    Rng rng(35);
    CombinerConfig c = random_config(rng, 5);
    auto k = pack_constants(c, {0.1, 0.2, 0.3, 0.4}, 128);
    CHECK_EQ(k.size(), kCombinerConstFloats);
    CHECK_NEAR(k[4 * 2 * 2], c.stages[2].c0.r, 1e-6);
    CHECK_NEAR(k[kCombinerConstFloats - 4], 128.0 / 255.0, 1e-6);
    auto u = pack_uber_state(c, {0, 0, 0, 0});
    CHECK_EQ(u.size(), kUberWords);
    CHECK_EQ(u[0], 5u);
    CHECK_EQ(u[4], pack_input_word(c.stages[0].rgb.a));
    CHECK_EQ(u[4 + 24], pack_input_word(c.stages[1].rgb.a));
    CHECK_EQ(kUberWords * 4 % 16, 0u);  // whole std140 slots
}

TEST(glslang_syntax_check_when_available) {
    // Optional: CI installs glslang-tools. Locally this is skipped when glslangValidator is missing.
    if (std::system("command -v glslangValidator >/dev/null 2>&1") != 0) {
        std::printf("  (glslangValidator not installed: GLSL syntax check skipped)\n");
        return;
    }
    Rng rng(36);
    const char* tmp = std::getenv("TMPDIR");
    std::string dir = (tmp && *tmp) ? tmp : "/tmp";
    for (int i = 0; i < 12; ++i) {
        CombinerConfig c = random_config(rng, 1 + i % 8);
        GlslOptions o;
        o.textures = i % 2 ? TextureSource::Sampler : TextureSource::Varying;
        o.alpha_test = i % 3 == 0;
        std::string path = dir + "/ngb_combiner_" + std::to_string(i) + ".frag";
        std::ofstream(path) << generate_combiner_glsl(c, o);
        std::string cmd = "glslangValidator -V --quiet -o /dev/null " + path + " >/dev/null 2>&1";
        CHECK_MSG(std::system(cmd.c_str()) == 0, path);
    }
}

TEST_MAIN("combiner")
