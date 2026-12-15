// SPDX-License-Identifier: GPL-3.0-or-later
#include "combiner.hpp"

#include "hash.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <vector>

namespace ngb::gfx {

CombinerConfig::CombinerConfig() {
    // Defaults after NV_register_combiners tables .5 and .6: stage A = v0 * (1 - 0) ... outputs discarded;
    // final = mix(fog.rgb, v1 + r0, fog.a), alpha = r0.a. We default stage 0 to "r0 = v0" so an empty
    // configuration draws the vertex colour.
    for (Stage& s : stages) {
        s.rgb.a = {Reg::V0, Map::UnsignedIdentity, Chan::Rgb};
        s.rgb.b = {Reg::Zero, Map::UnsignedInvert, Chan::Rgb};
        s.alpha.a = {Reg::V0, Map::UnsignedIdentity, Chan::Alpha};
        s.alpha.b = {Reg::Zero, Map::UnsignedInvert, Chan::Alpha};
        s.rgb.c = s.rgb.d = {Reg::Zero, Map::UnsignedIdentity, Chan::Rgb};
        s.alpha.c = s.alpha.d = {Reg::Zero, Map::UnsignedIdentity, Chan::Alpha};
    }
    stages[0].rgb.out.ab = Reg::R0;
    stages[0].alpha.out.ab = Reg::R0;
    fin.a = {Reg::Fog, Map::UnsignedIdentity, Chan::Alpha};
    fin.b = {Reg::V1R0, Map::UnsignedIdentity, Chan::Rgb};
    fin.c = {Reg::Fog, Map::UnsignedIdentity, Chan::Rgb};
    fin.d = fin.e = fin.f = {Reg::Zero, Map::UnsignedIdentity, Chan::Rgb};
    fin.g = {Reg::R0, Map::UnsignedIdentity, Chan::Alpha};
}

const char* reg_name(Reg r) {
    static const char* n[] = {"zero", "c0", "c1", "fog", "v0", "v1", "t0", "t1", "t2", "t3", "r0", "r1", "ef", "sum", "discard"};
    return n[static_cast<int>(r)];
}
const char* map_name(Map m) {
    static const char* n[] = {"id", "inv", "exp", "expneg", "hb", "hbneg", "sid", "sneg"};
    return n[static_cast<int>(m)];
}
const char* outmap_name(OutMap m) {
    static const char* n[] = {"identity", "bias", "shl1", "shl1bias", "shl2", "shr1"};
    return n[static_cast<int>(m)];
}

namespace {

bool writable(Reg r) {
    return r == Reg::V0 || r == Reg::V1 || r == Reg::T0 || r == Reg::T1 || r == Reg::T2 || r == Reg::T3 ||
           r == Reg::R0 || r == Reg::R1;
}
bool general_readable(Reg r) { return r <= Reg::R1; }

double map1(Map m, double e) {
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
    return e;
}

double outmap(OutMap m, double x) {
    switch (m) {
        case OutMap::Identity: break;
        case OutMap::Bias: x = x - 0.5; break;
        case OutMap::Shl1: x = x * 2.0; break;
        case OutMap::Shl1Bias: x = (x - 0.5) * 2.0; break;
        case OutMap::Shl2: x = x * 4.0; break;
        case OutMap::Shr1: x = x * 0.5; break;
    }
    return std::min(std::max(x, -1.0), 1.0);
}

struct V3 {
    double x = 0, y = 0, z = 0;
};

struct Regs {
    Vec4 v[14];  // indexed by Reg (Zero..V1R0)
    Vec4& operator[](Reg r) { return v[static_cast<int>(r)]; }
    const Vec4& operator[](Reg r) const { return v[static_cast<int>(r)]; }
};

V3 read_rgb(const Regs& R, const Input& in) {
    const Vec4& v = R[in.reg];
    V3 o = in.chan == Chan::Alpha ? V3{v.a, v.a, v.a} : V3{v.r, v.g, v.b};
    return {map1(in.map, o.x), map1(in.map, o.y), map1(in.map, o.z)};
}
double read_a(const Regs& R, const Input& in) {
    const Vec4& v = R[in.reg];
    return map1(in.map, in.chan == Chan::Blue ? v.b : v.a);
}

bool mux_select_cd(double r0a, bool msb) {
    if (msb) return r0a >= 0.5;
    double q = std::floor(std::min(std::max(r0a, 0.0), 1.0) * 255.0 + 0.5);
    return std::fmod(q, 2.0) >= 1.0;
}

}  // namespace

std::string validate(const CombinerConfig& c) {
    if (c.num_stages < 1 || c.num_stages > kMaxCombinerStages) return "num_stages out of range";
    for (int i = 0; i < c.num_stages; ++i) {
        const Stage& s = c.stages[static_cast<std::size_t>(i)];
        const std::string at = "stage " + std::to_string(i) + ": ";
        for (int p = 0; p < 2; ++p) {
            const Portion& po = p == 0 ? s.rgb : s.alpha;
            for (const Input* in : {&po.a, &po.b, &po.c, &po.d}) {
                if (!general_readable(in->reg)) return at + "input register not readable in a general stage";
                if (p == 0 && in->chan == Chan::Blue) return at + "blue channel in rgb portion";
                if (p == 1 && in->chan == Chan::Rgb) return at + "rgb channel in alpha portion";
                if (in->reg == Reg::Fog && in->chan != Chan::Rgb) return at + "fog alpha only in the final combiner";
            }
            const PortionOut& o = po.out;
            for (Reg r : {o.ab, o.cd, o.sum})
                if (r != Reg::Discard && !writable(r)) return at + "output register not writable";
            if ((o.ab != Reg::Discard && (o.ab == o.cd || o.ab == o.sum)) || (o.cd != Reg::Discard && o.cd == o.sum))
                return at + "outputs not unique";
            if (p == 1 && (o.ab_dot || o.cd_dot || o.ab_blue_to_alpha || o.cd_blue_to_alpha))
                return at + "dot / blue-to-alpha in alpha portion";
            if ((o.ab_dot || o.cd_dot) && o.sum != Reg::Discard) return at + "sum output with a dot product";
            if (o.ab_blue_to_alpha && o.ab == Reg::Discard) return at + "blue-to-alpha on a discarded output";
            if (o.cd_blue_to_alpha && o.cd == Reg::Discard) return at + "blue-to-alpha on a discarded output";
        }
        const PortionOut& ro = s.rgb.out;
        const PortionOut& ao = s.alpha.out;
        for (Reg b2a : {ro.ab_blue_to_alpha ? ro.ab : Reg::Discard, ro.cd_blue_to_alpha ? ro.cd : Reg::Discard})
            if (b2a != Reg::Discard && (b2a == ao.ab || b2a == ao.cd || b2a == ao.sum))
                return at + "blue-to-alpha target also written by the alpha portion";
    }
    const FinalStage& f = c.fin;
    const Input* fin_in[] = {&f.a, &f.b, &f.c, &f.d, &f.e, &f.f, &f.g};
    for (int i = 0; i < 7; ++i) {
        const Input& in = *fin_in[i];
        if (in.reg == Reg::Discard) return "final: discard is not an input";
        if (in.map != Map::UnsignedIdentity && in.map != Map::UnsignedInvert) return "final: only unsigned mappings";
        const bool is_g = i == 6;
        if (is_g && in.chan == Chan::Rgb) return "final: G needs alpha or blue";
        if (!is_g && in.chan == Chan::Blue) return "final: blue only for G";
        if ((in.reg == Reg::EF || in.reg == Reg::V1R0) && (i >= 4 || in.chan != Chan::Rgb))
            return "final: ef/sum only as rgb A-D";
        if (i == 0 && in.reg == Reg::V1R0) return "final: sum not allowed for A";
    }
    return "";
}

Vec4 evaluate(const CombinerConfig& c, const CombinerInputs& in) {
    Regs R;
    R[Reg::Fog] = {in.fog_color.r, in.fog_color.g, in.fog_color.b, in.fog_factor};
    R[Reg::V0] = in.v0;
    R[Reg::V1] = in.v1;
    for (int i = 0; i < 4; ++i) R[static_cast<Reg>(static_cast<int>(Reg::T0) + i)] = in.t[i];
    R[Reg::R0] = {0, 0, 0, in.t[0].a};
    R[Reg::R1] = {0, 0, 0, 0};

    for (int si = 0; si < c.num_stages; ++si) {
        const Stage& s = c.stages[static_cast<std::size_t>(si)];
        R[Reg::C0] = s.c0;
        R[Reg::C1] = s.c1;
        const Regs I = R;  // all reads see the stage's input register set
        const bool sel_cd = mux_select_cd(I[Reg::R0].a, c.mux_msb);

        // RGB portion
        V3 A = read_rgb(I, s.rgb.a), B = read_rgb(I, s.rgb.b), C = read_rgb(I, s.rgb.c), D = read_rgb(I, s.rgb.d);
        V3 abp{A.x * B.x, A.y * B.y, A.z * B.z}, cdp{C.x * D.x, C.y * D.y, C.z * D.z};
        const PortionOut& ro = s.rgb.out;
        V3 ab = abp, cd = cdp;
        if (ro.ab_dot) { double d = abp.x + abp.y + abp.z; ab = {d, d, d}; }
        if (ro.cd_dot) { double d = cdp.x + cdp.y + cdp.z; cd = {d, d, d}; }
        V3 sm = ro.mux ? (sel_cd ? cd : ab) : V3{ab.x + cd.x, ab.y + cd.y, ab.z + cd.z};
        auto om3 = [&](V3 v) { return V3{outmap(ro.map, v.x), outmap(ro.map, v.y), outmap(ro.map, v.z)}; };
        ab = om3(ab);
        cd = om3(cd);
        sm = om3(sm);

        // Alpha portion
        const PortionOut& ao = s.alpha.out;
        double aa = read_a(I, s.alpha.a), ba = read_a(I, s.alpha.b), ca = read_a(I, s.alpha.c), da = read_a(I, s.alpha.d);
        double aba = aa * ba, cda = ca * da;
        double sma = ao.mux ? (sel_cd ? cda : aba) : aba + cda;
        aba = outmap(ao.map, aba);
        cda = outmap(ao.map, cda);
        sma = outmap(ao.map, sma);

        auto wr3 = [&](Reg r, V3 v) {
            if (r == Reg::Discard) return;
            R[r].r = v.x; R[r].g = v.y; R[r].b = v.z;
        };
        auto wra = [&](Reg r, double v) {
            if (r != Reg::Discard) R[r].a = v;
        };
        wr3(ro.ab, ab);
        wr3(ro.cd, cd);
        wr3(ro.sum, sm);
        wra(ao.ab, aba);
        wra(ao.cd, cda);
        wra(ao.sum, sma);
        if (ro.ab_blue_to_alpha) wra(ro.ab, ab.z);
        if (ro.cd_blue_to_alpha) wra(ro.cd, cd.z);
    }

    // Final combiner
    const FinalStage& f = c.fin;
    R[Reg::C0] = f.c0;
    R[Reg::C1] = f.c1;
    V3 E = read_rgb(R, f.e), F = read_rgb(R, f.f);
    R[Reg::EF] = {E.x * F.x, E.y * F.y, E.z * F.z, 0};
    auto un = [](double x, bool inv) { return inv ? 1.0 - std::min(std::max(x, 0.0), 1.0) : std::max(0.0, x); };
    Vec4 s{un(R[Reg::V1].r, f.inv_v1) + un(R[Reg::R0].r, f.inv_r0), un(R[Reg::V1].g, f.inv_v1) + un(R[Reg::R0].g, f.inv_r0),
           un(R[Reg::V1].b, f.inv_v1) + un(R[Reg::R0].b, f.inv_r0), 0};
    if (f.clamp_sum) {
        s.r = std::min(std::max(s.r, 0.0), 1.0);
        s.g = std::min(std::max(s.g, 0.0), 1.0);
        s.b = std::min(std::max(s.b, 0.0), 1.0);
    }
    R[Reg::V1R0] = s;
    V3 A = read_rgb(R, f.a), B = read_rgb(R, f.b), C = read_rgb(R, f.c), D = read_rgb(R, f.d);
    double G = read_a(R, f.g);
    auto fc = [](double a, double b, double c, double d) {
        return std::min(std::max(std::min(a * b + (1.0 - a) * c + d, 1.0), 0.0), 1.0);
    };
    return {fc(A.x, B.x, C.x, D.x), fc(A.y, B.y, C.y, D.y), fc(A.z, B.z, C.z, D.z), std::min(std::max(G, 0.0), 1.0)};
}

// ---- Text form ------------------------------------------------------------------------------------------

namespace {

std::string input_text(const Input& in) {
    std::string s = reg_name(in.reg);
    if (in.chan == Chan::Alpha) s += ".a";
    else if (in.chan == Chan::Blue) s += ".b";
    if (in.map != Map::UnsignedIdentity) s += std::string(":") + map_name(in.map);
    return s;
}

bool parse_reg(const std::string& s, Reg* r) {
    for (int i = 0; i <= static_cast<int>(Reg::Discard); ++i)
        if (s == reg_name(static_cast<Reg>(i))) { *r = static_cast<Reg>(i); return true; }
    return false;
}

bool parse_input(const std::string& tok, bool alpha_portion, bool g_slot, Input* in) {
    std::string t = tok, map;
    auto colon = t.find(':');
    if (colon != std::string::npos) { map = t.substr(colon + 1); t = t.substr(0, colon); }
    std::string chan;
    auto dot = t.find('.');
    if (dot != std::string::npos) { chan = t.substr(dot + 1); t = t.substr(0, dot); }
    if (!parse_reg(t, &in->reg)) return false;
    if (chan.empty()) in->chan = (alpha_portion || g_slot) ? Chan::Alpha : Chan::Rgb;
    else if (chan == "rgb") in->chan = Chan::Rgb;
    else if (chan == "a") in->chan = Chan::Alpha;
    else if (chan == "b") in->chan = Chan::Blue;
    else return false;
    in->map = Map::UnsignedIdentity;
    if (!map.empty()) {
        bool ok = false;
        for (int i = 0; i <= static_cast<int>(Map::SignedNegate); ++i)
            if (map == map_name(static_cast<Map>(i))) { in->map = static_cast<Map>(i); ok = true; }
        if (!ok) return false;
    }
    return true;
}

std::vector<std::string> split(const std::string& line) {
    std::istringstream is(line);
    std::vector<std::string> v;
    std::string t;
    while (is >> t) v.push_back(t);
    return v;
}

std::string fmt_num(double v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.17g", v);
    return b;
}

}  // namespace

std::string to_text(const CombinerConfig& c) {
    std::ostringstream o;
    o << "rc_stages " << c.num_stages << "\n";
    o << "rc_mux " << (c.mux_msb ? "msb" : "lsb") << "\n";
    for (int i = 0; i < c.num_stages; ++i) {
        const Stage& s = c.stages[static_cast<std::size_t>(i)];
        for (int p = 0; p < 2; ++p) {
            const Portion& po = p == 0 ? s.rgb : s.alpha;
            o << "rc_stage " << i << (p == 0 ? " rgb " : " alpha ") << input_text(po.a) << " " << input_text(po.b) << " "
              << input_text(po.c) << " " << input_text(po.d) << " -> " << reg_name(po.out.ab) << " "
              << reg_name(po.out.cd) << " " << reg_name(po.out.sum);
            if (po.out.map != OutMap::Identity) o << " map=" << outmap_name(po.out.map);
            if (po.out.ab_dot) o << " dot_ab";
            if (po.out.cd_dot) o << " dot_cd";
            if (po.out.mux) o << " mux";
            if (po.out.ab_blue_to_alpha) o << " b2a_ab";
            if (po.out.cd_blue_to_alpha) o << " b2a_cd";
            o << "\n";
        }
        for (int k = 0; k < 2; ++k) {
            const Vec4& v = k == 0 ? s.c0 : s.c1;
            o << "rc_const " << i << (k == 0 ? " c0 " : " c1 ") << fmt_num(v.r) << " " << fmt_num(v.g) << " "
              << fmt_num(v.b) << " " << fmt_num(v.a) << "\n";
        }
    }
    const FinalStage& f = c.fin;
    o << "rc_final " << input_text(f.a) << " " << input_text(f.b) << " " << input_text(f.c) << " " << input_text(f.d)
      << " " << input_text(f.e) << " " << input_text(f.f) << " " << input_text(f.g);
    if (!f.clamp_sum) o << " noclamp";
    if (f.inv_v1) o << " inv_v1";
    if (f.inv_r0) o << " inv_r0";
    o << "\n";
    for (int k = 0; k < 2; ++k) {
        const Vec4& v = k == 0 ? f.c0 : f.c1;
        o << "rc_const final " << (k == 0 ? "c0 " : "c1 ") << fmt_num(v.r) << " " << fmt_num(v.g) << " " << fmt_num(v.b)
          << " " << fmt_num(v.a) << "\n";
    }
    return o.str();
}

std::string parse_combiner_line(const std::string& line, CombinerConfig* c) {
    std::vector<std::string> t = split(line);
    if (t.empty()) return "";
    if (t[0] == "rc_stages" && t.size() == 2) {
        c->num_stages = std::atoi(t[1].c_str());
        return (c->num_stages >= 1 && c->num_stages <= kMaxCombinerStages) ? "" : "rc_stages out of range";
    }
    if (t[0] == "rc_mux" && t.size() == 2) {
        if (t[1] != "msb" && t[1] != "lsb") return "rc_mux needs msb|lsb";
        c->mux_msb = t[1] == "msb";
        return "";
    }
    if (t[0] == "rc_stage") {
        if (t.size() < 11 || t[7] != "->") return "rc_stage: expected <i> <rgb|alpha> A B C D -> ab cd sum [flags]";
        int i = std::atoi(t[1].c_str());
        if (i < 0 || i >= kMaxCombinerStages) return "rc_stage: bad index";
        bool alpha = t[2] == "alpha";
        if (!alpha && t[2] != "rgb") return "rc_stage: portion must be rgb or alpha";
        Portion& p = alpha ? c->stages[static_cast<std::size_t>(i)].alpha : c->stages[static_cast<std::size_t>(i)].rgb;
        Input* ins[] = {&p.a, &p.b, &p.c, &p.d};
        for (int k = 0; k < 4; ++k)
            if (!parse_input(t[3 + static_cast<std::size_t>(k)], alpha, false, ins[k])) return "rc_stage: bad input " + t[3 + static_cast<std::size_t>(k)];
        p.out = PortionOut{};
        if (!parse_reg(t[8], &p.out.ab) || !parse_reg(t[9], &p.out.cd) || !parse_reg(t[10], &p.out.sum))
            return "rc_stage: bad output register";
        for (std::size_t k = 11; k < t.size(); ++k) {
            const std::string& fl = t[k];
            if (fl.rfind("map=", 0) == 0) {
                bool ok = false;
                for (int m = 0; m <= static_cast<int>(OutMap::Shr1); ++m)
                    if (fl.substr(4) == outmap_name(static_cast<OutMap>(m))) { p.out.map = static_cast<OutMap>(m); ok = true; }
                if (!ok) return "rc_stage: bad map " + fl;
            } else if (fl == "dot_ab") p.out.ab_dot = true;
            else if (fl == "dot_cd") p.out.cd_dot = true;
            else if (fl == "mux") p.out.mux = true;
            else if (fl == "b2a_ab") p.out.ab_blue_to_alpha = true;
            else if (fl == "b2a_cd") p.out.cd_blue_to_alpha = true;
            else return "rc_stage: unknown flag " + fl;
        }
        return "";
    }
    if (t[0] == "rc_const" && t.size() == 7) {
        Vec4 v{std::atof(t[3].c_str()), std::atof(t[4].c_str()), std::atof(t[5].c_str()), std::atof(t[6].c_str())};
        Vec4* dst = nullptr;
        if (t[1] == "final") dst = t[2] == "c0" ? &c->fin.c0 : t[2] == "c1" ? &c->fin.c1 : nullptr;
        else {
            int i = std::atoi(t[1].c_str());
            if (i < 0 || i >= kMaxCombinerStages) return "rc_const: bad index";
            Stage& s = c->stages[static_cast<std::size_t>(i)];
            dst = t[2] == "c0" ? &s.c0 : t[2] == "c1" ? &s.c1 : nullptr;
        }
        if (!dst) return "rc_const: expected c0 or c1";
        *dst = v;
        return "";
    }
    if (t[0] == "rc_final") {
        if (t.size() < 8) return "rc_final: expected A B C D E F G [flags]";
        FinalStage& f = c->fin;
        Input* ins[] = {&f.a, &f.b, &f.c, &f.d, &f.e, &f.f, &f.g};
        for (int k = 0; k < 7; ++k)
            if (!parse_input(t[1 + static_cast<std::size_t>(k)], false, k == 6, ins[k])) return "rc_final: bad input " + t[1 + static_cast<std::size_t>(k)];
        f.clamp_sum = true;
        f.inv_v1 = f.inv_r0 = false;
        for (std::size_t k = 8; k < t.size(); ++k) {
            if (t[k] == "noclamp") f.clamp_sum = false;
            else if (t[k] == "inv_v1") f.inv_v1 = true;
            else if (t[k] == "inv_r0") f.inv_r0 = true;
            else return "rc_final: unknown flag " + t[k];
        }
        return "";
    }
    return "unknown combiner line: " + t[0];
}

std::string from_text(const std::string& text, CombinerConfig* c) {
    std::istringstream is(text);
    std::string line;
    while (std::getline(is, line)) {
        std::string e = parse_combiner_line(line, c);
        if (!e.empty()) return e;
    }
    return validate(*c);
}

// ---- Random generation ---------------------------------------------------------------------------------

CombinerConfig random_config(Rng& rng, int n) {
    for (;;) {
        CombinerConfig c;
        c.num_stages = n;
        c.mux_msb = rng.range(0, 1) == 0;
        auto rnd_vec = [&] { return Vec4{rng.uniform(), rng.uniform(), rng.uniform(), rng.uniform()}; };
        auto rnd_reg_read = [&](bool alpha) {
            for (;;) {
                Reg r = static_cast<Reg>(rng.range(0, static_cast<int>(Reg::R1)));
                if (alpha && r == Reg::Fog) continue;
                return r;
            }
        };
        auto rnd_in = [&](bool alpha) {
            Input in;
            in.reg = rnd_reg_read(alpha);
            in.map = static_cast<Map>(rng.range(0, 7));
            if (alpha) in.chan = rng.range(0, 3) == 0 ? Chan::Blue : Chan::Alpha;
            else in.chan = in.reg == Reg::Fog ? Chan::Rgb : (rng.range(0, 3) == 0 ? Chan::Alpha : Chan::Rgb);
            return in;
        };
        auto rnd_out = [&](bool alpha, PortionOut& o) {
            const Reg w[] = {Reg::R0, Reg::R1, Reg::R0, Reg::R1, Reg::V0, Reg::V1, Reg::T0, Reg::T1, Reg::T2, Reg::T3};
            auto pick = [&] { return rng.range(0, 2) == 0 ? Reg::Discard : w[rng.range(0, 9)]; };
            o.ab = pick();
            o.cd = pick();
            o.sum = pick();
            if (o.ab == Reg::Discard && o.cd == Reg::Discard && o.sum == Reg::Discard) o.sum = Reg::R0;
            o.map = static_cast<OutMap>(rng.range(0, 5));
            o.mux = rng.range(0, 3) == 0;
            if (!alpha) {
                o.ab_dot = rng.range(0, 4) == 0;
                o.cd_dot = rng.range(0, 4) == 0;
                if (o.ab_dot || o.cd_dot) o.sum = Reg::Discard;
                o.ab_blue_to_alpha = o.ab != Reg::Discard && rng.range(0, 5) == 0;
                o.cd_blue_to_alpha = o.cd != Reg::Discard && rng.range(0, 5) == 0;
            }
        };
        for (int i = 0; i < n; ++i) {
            Stage& s = c.stages[static_cast<std::size_t>(i)];
            s.rgb.a = rnd_in(false); s.rgb.b = rnd_in(false); s.rgb.c = rnd_in(false); s.rgb.d = rnd_in(false);
            s.alpha.a = rnd_in(true); s.alpha.b = rnd_in(true); s.alpha.c = rnd_in(true); s.alpha.d = rnd_in(true);
            rnd_out(false, s.rgb.out);
            rnd_out(true, s.alpha.out);
            s.c0 = rnd_vec();
            s.c1 = rnd_vec();
        }
        auto fin_in = [&](int slot) {
            Input in;
            for (;;) {
                in.reg = static_cast<Reg>(rng.range(0, static_cast<int>(Reg::V1R0)));
                if (slot >= 4 && (in.reg == Reg::EF || in.reg == Reg::V1R0)) continue;
                if (slot == 0 && in.reg == Reg::V1R0) continue;
                break;
            }
            in.map = rng.range(0, 2) == 0 ? Map::UnsignedInvert : Map::UnsignedIdentity;
            if (slot == 6) in.chan = rng.range(0, 3) == 0 ? Chan::Blue : Chan::Alpha;
            else if (in.reg == Reg::EF || in.reg == Reg::V1R0) in.chan = Chan::Rgb;
            else in.chan = rng.range(0, 3) == 0 ? Chan::Alpha : Chan::Rgb;
            return in;
        };
        FinalStage& f = c.fin;
        f.a = fin_in(0); f.b = fin_in(1); f.c = fin_in(2); f.d = fin_in(3); f.e = fin_in(4); f.f = fin_in(5); f.g = fin_in(6);
        f.clamp_sum = rng.range(0, 3) != 0;
        f.inv_v1 = rng.range(0, 3) == 0;
        f.inv_r0 = rng.range(0, 3) == 0;
        f.c0 = rnd_vec();
        f.c1 = rnd_vec();
        if (validate(c).empty()) return c;
    }
}

CombinerInputs random_inputs(Rng& rng) {
    CombinerInputs in;
    auto v = [&] { return Vec4{rng.uniform(), rng.uniform(), rng.uniform(), rng.uniform()}; };
    in.v0 = v();
    in.v1 = v();
    for (auto& t : in.t) t = v();
    in.fog_factor = rng.uniform();
    in.fog_color = v();
    return in;
}

}  // namespace ngb::gfx
