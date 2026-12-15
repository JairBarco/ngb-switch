// SPDX-License-Identifier: GPL-3.0-or-later
#include "ff_combiner.hpp"

#include <algorithm>

namespace ngb::gfx {

const char* ff_op_name(FfOp op) {
    static const char* n[] = {"disable", "selectarg1", "selectarg2", "modulate", "modulate2x", "modulate4x", "add",
                              "addsigned", "addsigned2x", "subtract", "addsmooth", "blenddiffusealpha",
                              "blendtexturealpha", "blendfactoralpha", "blendtexturealphapm", "blendcurrentalpha",
                              "modulatealpha_addcolor", "modulatecolor_addalpha", "modulateinvalpha_addcolor",
                              "modulateinvcolor_addalpha", "dotproduct3", "multiplyadd", "lerp", "premodulate",
                              "bumpenvmap", "bumpenvmapluminance"};
    return n[static_cast<int>(op)];
}

bool ff_op_color_only(FfOp op) {
    return op == FfOp::ModulateAlphaAddColor || op == FfOp::ModulateColorAddAlpha || op == FfOp::ModulateInvAlphaAddColor ||
           op == FfOp::ModulateInvColorAddAlpha || op == FfOp::BumpEnvMap || op == FfOp::BumpEnvMapLuminance;
}

namespace {

double sat(double x) { return std::min(std::max(x, 0.0), 1.0); }

Vec4 src_value(FfSrc s, int stage, const Vec4& current, const FfState& st, const FfInputs& in) {
    switch (s) {
        case FfSrc::Diffuse: return in.diffuse;
        case FfSrc::Current: return current;
        case FfSrc::Texture: return in.tex[stage];
        case FfSrc::TFactor: return st.tfactor;
        case FfSrc::Specular: return in.specular;
    }
    return current;
}

Vec4 arg_value(const FfArg& a, int stage, const Vec4& current, const FfState& st, const FfInputs& in) {
    Vec4 v = src_value(a.src, stage, current, st, in);
    if (a.complement) v = {1 - v.r, 1 - v.g, 1 - v.b, 1 - v.a};
    if (a.alpha_replicate) v = {v.a, v.a, v.a, v.a};
    return v;
}

// One channel of a D3D operation. a0/a1/a2: the channel values; x1a: alpha of arg1; blend: the blend alpha.
double op_channel(FfOp op, double a0, double a1, double a2, double x1a, double blend) {
    switch (op) {
        case FfOp::SelectArg1: return a1;
        case FfOp::SelectArg2: return a2;
        case FfOp::Modulate: return a1 * a2;
        case FfOp::Modulate2x: return 2 * a1 * a2;
        case FfOp::Modulate4x: return 4 * a1 * a2;
        case FfOp::Add: return a1 + a2;
        case FfOp::AddSigned: return a1 + a2 - 0.5;
        case FfOp::AddSigned2x: return (a1 + a2 - 0.5) * 2;
        case FfOp::Subtract: return a1 - a2;
        case FfOp::AddSmooth: return a1 + a2 * (1 - a1);
        case FfOp::BlendDiffuseAlpha:
        case FfOp::BlendTextureAlpha:
        case FfOp::BlendFactorAlpha:
        case FfOp::BlendCurrentAlpha: return a1 * blend + a2 * (1 - blend);
        case FfOp::BlendTextureAlphaPm: return a1 + a2 * (1 - blend);
        case FfOp::ModulateAlphaAddColor: return a1 + x1a * a2;
        case FfOp::ModulateColorAddAlpha: return a1 * a2 + x1a;
        case FfOp::ModulateInvAlphaAddColor: return (1 - x1a) * a2 + a1;
        case FfOp::ModulateInvColorAddAlpha: return (1 - a1) * a2 + x1a;
        case FfOp::MultiplyAdd: return a0 + a1 * a2;
        case FfOp::Lerp: return a0 * a1 + (1 - a0) * a2;
        default: return a1;
    }
}

double blend_alpha(FfOp op, int stage, const Vec4& current, const FfState& st, const FfInputs& in) {
    switch (op) {
        case FfOp::BlendDiffuseAlpha: return in.diffuse.a;
        case FfOp::BlendTextureAlpha:
        case FfOp::BlendTextureAlphaPm: return in.tex[stage].a;
        case FfOp::BlendFactorAlpha: return st.tfactor.a;
        case FfOp::BlendCurrentAlpha: return current.a;
        default: return 0;
    }
}

}  // namespace

Vec4 ff_reference(const FfState& st, const FfInputs& in) {
    Vec4 cur = in.diffuse;
    for (int i = 0; i < 4; ++i) {
        const FfStage& s = st.stages[static_cast<std::size_t>(i)];
        if (s.color_op == FfOp::Disable) break;
        Vec4 c0 = arg_value(s.color_arg0, i, cur, st, in), c1 = arg_value(s.color_arg1, i, cur, st, in),
             c2 = arg_value(s.color_arg2, i, cur, st, in);
        Vec4 out = cur;
        if (s.color_op == FfOp::DotProduct3) {
            double d = sat(4 * ((c1.r - 0.5) * (c2.r - 0.5) + (c1.g - 0.5) * (c2.g - 0.5) + (c1.b - 0.5) * (c2.b - 0.5)));
            out = {d, d, d, d};
        } else {
            double ba = blend_alpha(s.color_op, i, cur, st, in);
            out.r = sat(op_channel(s.color_op, c0.r, c1.r, c2.r, c1.a, ba));
            out.g = sat(op_channel(s.color_op, c0.g, c1.g, c2.g, c1.a, ba));
            out.b = sat(op_channel(s.color_op, c0.b, c1.b, c2.b, c1.a, ba));
            if (s.alpha_op == FfOp::Disable) {
                out.a = cur.a;
            } else {
                Vec4 a0 = arg_value(s.alpha_arg0, i, cur, st, in), a1 = arg_value(s.alpha_arg1, i, cur, st, in),
                     a2 = arg_value(s.alpha_arg2, i, cur, st, in);
                double bb = blend_alpha(s.alpha_op, i, cur, st, in);
                out.a = sat(op_channel(s.alpha_op, a0.a, a1.a, a2.a, a1.a, bb));
            }
        }
        cur = out;
    }
    if (st.specular_enable) {
        cur.r = sat(cur.r + in.specular.r);
        cur.g = sat(cur.g + in.specular.g);
        cur.b = sat(cur.b + in.specular.b);
    }
    if (st.fog_enable) {
        double f = in.fog_factor;
        cur.r = f * cur.r + (1 - f) * in.fog_color.r;
        cur.g = f * cur.g + (1 - f) * in.fog_color.g;
        cur.b = f * cur.b + (1 - f) * in.fog_color.b;
    }
    return {sat(cur.r), sat(cur.g), sat(cur.b), sat(cur.a)};
}

namespace {

const Input kOne{Reg::Zero, Map::UnsignedInvert, Chan::Rgb};
const Input kZero{Reg::Zero, Map::UnsignedIdentity, Chan::Rgb};

Input inv(Input in) {
    in.map = in.map == Map::UnsignedInvert ? Map::UnsignedIdentity : Map::UnsignedInvert;
    return in;
}
Input alpha_of(Input in) {
    in.chan = Chan::Alpha;
    return in;
}
Input with_chan(Input in, Chan c) {
    in.chan = c;
    return in;
}

Reg src_reg(FfSrc s, int stage) {
    switch (s) {
        case FfSrc::Diffuse: return Reg::V0;
        case FfSrc::Current: return stage == 0 ? Reg::V0 : Reg::R0;
        case FfSrc::Texture: return static_cast<Reg>(static_cast<int>(Reg::T0) + stage);
        case FfSrc::TFactor: return Reg::C0;
        case FfSrc::Specular: return Reg::V1;
    }
    return Reg::Zero;
}

Input arg_input(const FfArg& a, int stage, bool alpha_portion) {
    Input in;
    in.reg = src_reg(a.src, stage);
    in.map = a.complement ? Map::UnsignedInvert : Map::UnsignedIdentity;
    in.chan = (alpha_portion || a.alpha_replicate) ? Chan::Alpha : Chan::Rgb;
    return in;
}

// Fills one portion for a D3D op; returns "" or an error.
std::string build_portion(FfOp op, const FfArg& g0, const FfArg& g1, const FfArg& g2, int stage, bool alpha, Portion* p) {
    const Chan ch = alpha ? Chan::Alpha : Chan::Rgb;
    const Input one = with_chan(kOne, ch), zero = with_chan(kZero, ch);
    const Input x0 = arg_input(g0, stage, alpha), x1 = arg_input(g1, stage, alpha), x2 = arg_input(g2, stage, alpha);
    Input blend;
    switch (op) {
        case FfOp::BlendDiffuseAlpha: blend = {Reg::V0, Map::UnsignedIdentity, Chan::Alpha}; break;
        case FfOp::BlendTextureAlpha:
        case FfOp::BlendTextureAlphaPm: blend = {src_reg(FfSrc::Texture, stage), Map::UnsignedIdentity, Chan::Alpha}; break;
        case FfOp::BlendFactorAlpha: blend = {Reg::C0, Map::UnsignedIdentity, Chan::Alpha}; break;
        case FfOp::BlendCurrentAlpha: blend = {src_reg(FfSrc::Current, stage), Map::UnsignedIdentity, Chan::Alpha}; break;
        default: break;
    }
    p->a = p->b = p->c = p->d = zero;
    p->out = PortionOut{};
    p->out.sum = Reg::R0;
    switch (op) {
        case FfOp::SelectArg1: p->a = x1; p->b = one; break;
        case FfOp::SelectArg2: p->a = x2; p->b = one; break;
        case FfOp::Modulate: p->a = x1; p->b = x2; break;
        case FfOp::Modulate2x: p->a = x1; p->b = x2; p->out.map = OutMap::Shl1; break;
        case FfOp::Modulate4x: p->a = x1; p->b = x2; p->out.map = OutMap::Shl2; break;
        case FfOp::Add: p->a = x1; p->b = one; p->c = x2; p->d = one; break;
        case FfOp::AddSigned: p->a = x1; p->b = one; p->c = x2; p->d = one; p->out.map = OutMap::Bias; break;
        case FfOp::AddSigned2x: p->a = x1; p->b = one; p->c = x2; p->d = one; p->out.map = OutMap::Shl1Bias; break;
        case FfOp::Subtract: {
            // a1 - a2 = a1 * 1 + (0.5 - a2) * 1, then bias -0.5. With a complemented a2: (a2 - 0.5) instead.
            Input c = x2;
            c.map = x2.map == Map::UnsignedInvert ? Map::HalfBiasNormal : Map::HalfBiasNegate;
            p->a = x1; p->b = one; p->c = c; p->d = one; p->out.map = OutMap::Bias;
            break;
        }
        case FfOp::AddSmooth: p->a = x1; p->b = one; p->c = x2; p->d = inv(x1); break;
        case FfOp::BlendDiffuseAlpha:
        case FfOp::BlendTextureAlpha:
        case FfOp::BlendFactorAlpha:
        case FfOp::BlendCurrentAlpha: p->a = x1; p->b = blend; p->c = x2; p->d = inv(blend); break;
        case FfOp::BlendTextureAlphaPm: p->a = x1; p->b = one; p->c = x2; p->d = inv(blend); break;
        case FfOp::ModulateAlphaAddColor: p->a = x1; p->b = one; p->c = alpha_of(x1); p->d = x2; break;
        case FfOp::ModulateColorAddAlpha: p->a = x1; p->b = x2; p->c = alpha_of(x1); p->d = one; break;
        case FfOp::ModulateInvAlphaAddColor: p->a = x1; p->b = one; p->c = inv(alpha_of(x1)); p->d = x2; break;
        case FfOp::ModulateInvColorAddAlpha: p->a = inv(x1); p->b = x2; p->c = alpha_of(x1); p->d = one; break;
        case FfOp::MultiplyAdd: p->a = x1; p->b = x2; p->c = x0; p->d = one; break;
        case FfOp::Lerp: p->a = x1; p->b = x0; p->c = x2; p->d = inv(x0); break;
        case FfOp::DotProduct3: {
            if (alpha) return "dotproduct3 as an alpha op is not translated";
            Input a = x1, b = x2;
            a.map = x1.map == Map::UnsignedInvert ? Map::ExpandNegate : Map::ExpandNormal;
            b.map = x2.map == Map::UnsignedInvert ? Map::ExpandNegate : Map::ExpandNormal;
            p->a = a; p->b = b;
            p->out.sum = Reg::Discard;
            p->out.ab = Reg::R0;
            p->out.ab_dot = true;
            p->out.ab_blue_to_alpha = true;
            break;
        }
        default: return std::string("op not translated: ") + ff_op_name(op);
    }
    if (alpha && ff_op_color_only(op)) return std::string("colour-only op used as alpha op: ") + ff_op_name(op);
    return "";
}

}  // namespace

std::string ff_to_combiner(const FfState& st, CombinerConfig* out) {
    CombinerConfig c;
    int n = 0;
    for (int i = 0; i < 4; ++i) {
        const FfStage& s = st.stages[static_cast<std::size_t>(i)];
        if (s.color_op == FfOp::Disable) break;
        Stage& cs = c.stages[static_cast<std::size_t>(i)];
        cs.c0 = st.tfactor;
        std::string e = build_portion(s.color_op, s.color_arg0, s.color_arg1, s.color_arg2, i, false, &cs.rgb);
        if (!e.empty()) return "stage " + std::to_string(i) + ": " + e;
        if (s.color_op == FfOp::DotProduct3) {
            // Alpha comes from the dot product (blue-to-alpha); the alpha portion writes nothing.
            cs.alpha.a = cs.alpha.b = cs.alpha.c = cs.alpha.d = {Reg::Zero, Map::UnsignedIdentity, Chan::Alpha};
            cs.alpha.out = PortionOut{};
        } else if (s.alpha_op == FfOp::Disable) {
            FfArg cur{FfSrc::Current};
            e = build_portion(FfOp::SelectArg1, cur, cur, cur, i, true, &cs.alpha);
        } else {
            e = build_portion(s.alpha_op, s.alpha_arg0, s.alpha_arg1, s.alpha_arg2, i, true, &cs.alpha);
        }
        if (!e.empty()) return "stage " + std::to_string(i) + " alpha: " + e;
        ++n;
    }
    if (n == 0) {  // no texture stage: output the diffuse colour
        Stage& cs = c.stages[0];
        FfArg dif{FfSrc::Diffuse};
        build_portion(FfOp::SelectArg1, dif, dif, dif, 0, false, &cs.rgb);
        build_portion(FfOp::SelectArg1, dif, dif, dif, 0, true, &cs.alpha);
        n = 1;
    }
    c.num_stages = n;
    FinalStage& f = c.fin;
    f.a = st.fog_enable ? Input{Reg::Fog, Map::UnsignedIdentity, Chan::Alpha} : kOne;
    f.b = st.specular_enable ? Input{Reg::V1R0, Map::UnsignedIdentity, Chan::Rgb} : Input{Reg::R0, Map::UnsignedIdentity, Chan::Rgb};
    f.c = {Reg::Fog, Map::UnsignedIdentity, Chan::Rgb};
    f.d = f.e = f.f = kZero;
    f.g = {Reg::R0, Map::UnsignedIdentity, Chan::Alpha};
    f.clamp_sum = true;
    f.c0 = st.tfactor;
    std::string v = validate(c);
    if (!v.empty()) return "internal: " + v;
    *out = c;
    return "";
}

CombinerInputs ff_combiner_inputs(const FfInputs& in) {
    CombinerInputs c;
    c.v0 = in.diffuse;
    c.v1 = in.specular;
    for (int i = 0; i < 4; ++i) c.t[i] = in.tex[i];
    c.fog_factor = in.fog_factor;
    c.fog_color = in.fog_color;
    return c;
}

}  // namespace ngb::gfx
