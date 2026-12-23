// SPDX-License-Identifier: GPL-3.0-or-later
#include "nv_vertex_program.hpp"

#include <cmath>
#include <limits>

namespace ngb::gfx {

namespace {

inline unsigned fld(const std::array<std::uint32_t, 4>& t, int word, int bit, int len) {
    return (t[word] >> bit) & ((1u << len) - 1u);
}
inline void put(std::array<std::uint32_t, 4>& t, int word, int bit, int len, unsigned v) {
    const std::uint32_t m = ((1u << len) - 1u) << bit;
    t[word] = (t[word] & ~m) | ((v << bit) & m);
}

enum { kMacNop, kMacMov, kMacMul, kMacAdd, kMacMad, kMacDp3, kMacDph, kMacDp4, kMacDst, kMacMin, kMacMax, kMacSlt,
       kMacSge, kMacArl };
enum { kIluNop, kIluMov, kIluRcp, kIluRcc, kIluRsq, kIluExp, kIluLog, kIluLit };

inline float comp(const Vec4f& v, unsigned i) { return i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w; }

// "anything times zero is zero", including infinities (xemu _MUL, (1)).
inline float mul0(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; }

Vec4f splat(float f) { return Vec4f{f, f, f, f}; }

float rcc(float x) {
    // RCC: reciprocal clamped away from zero and infinity (xemu clampAwayZeroInf bounds, (U) exact values).
    const float r = 1.0f / x;
    const float lo = 5.42101e-20f, hi = 1.884467e+19f;
    const float a = std::fabs(r);
    if (a < lo) return std::copysign(lo, r);
    if (a > hi) return std::copysign(hi, r);
    return r;
}

struct State {
    Vec4f r[12];
    VpOutputs* o;
    int a0 = 0;
    Vec4f& reg(unsigned i) { return i == 12 ? o->o[kOutPos] : r[i < 12 ? i : 0]; }
};

void write_masked(Vec4f& dst, const Vec4f& v, unsigned mask) {
    if (mask & 8) dst.x = v.x;
    if (mask & 4) dst.y = v.y;
    if (mask & 2) dst.z = v.z;
    if (mask & 1) dst.w = v.w;
}

}  // namespace

const char* vp_mac_name(int op) {
    static const char* n[] = {"NOP", "MOV", "MUL", "ADD", "MAD", "DP3", "DPH", "DP4", "DST", "MIN", "MAX", "SLT", "SGE", "ARL"};
    return op >= 0 && op < 14 ? n[op] : "?";
}
const char* vp_ilu_name(int op) {
    static const char* n[] = {"NOP", "MOV", "RCP", "RCC", "RSQ", "EXP", "LOG", "LIT"};
    return op >= 0 && op < 8 ? n[op] : "?";
}

void vp_run(const std::array<std::array<std::uint32_t, 4>, kVpMaxInstructions>& program, int start,
            const std::array<Vec4f, kVpConstants>& constants, const std::array<Vec4f, kVpInputs>& inputs,
            VpOutputs* out, VpStats* stats) {
    *out = VpOutputs{};
    out->o[kOutPos] = Vec4f{0, 0, 0, 1};
    out->o[kOutD0] = out->o[kOutD1] = out->o[kOutB0] = out->o[kOutB1] = Vec4f{0, 0, 0, 1};
    for (int t = 0; t < 4; ++t) out->o[kOutT0 + t] = Vec4f{0, 0, 0, 1};
    State s;
    s.o = out;
    if (stats) ++stats->vertices;
    bool final = false;
    for (int pc = start < 0 ? 0 : start; pc < kVpMaxInstructions; ++pc) {
        const auto& t = program[static_cast<std::size_t>(pc)];
        if (stats) ++stats->instructions;
        const unsigned mac = fld(t, 1, 21, 4), ilu = fld(t, 1, 25, 3);
        const unsigned cidx = fld(t, 1, 13, 8), vidx = fld(t, 1, 9, 4);
        const bool a0x = fld(t, 3, 1, 1) != 0;
        auto fetch = [&](unsigned mux, unsigned rnum, int neg_word, int neg_bit, bool scalar) -> Vec4f {
            Vec4f src;
            if (mux == 1) src = s.reg(rnum);
            else if (mux == 2) src = inputs[vidx & 15];
            else if (mux == 3) {
                const int ci = static_cast<int>(cidx) + (a0x ? s.a0 : 0);
                if (ci >= 0 && ci < kVpConstants) src = constants[static_cast<std::size_t>(ci)];
                else if (stats) ++stats->rel_oob;
            }
            unsigned sw[4];
            for (int i = 0; i < 4; ++i) sw[i] = fld(t, neg_word, neg_bit - 2 - 2 * i, 2);
            if (scalar) sw[1] = sw[2] = sw[3] = sw[0];
            Vec4f v{comp(src, sw[0]), comp(src, sw[1]), comp(src, sw[2]), comp(src, sw[3])};
            if (fld(t, neg_word, neg_bit, 1)) v = Vec4f{-v.x, -v.y, -v.z, -v.w};
            return v;
        };
        // A: neg at word 1 bit 8, swizzle bits 7-0, R at word 2 bits 28-31, mux bits 26-27.
        // B: neg at word 2 bit 25, swizzle bits 24-17, R bits 13-16, mux bits 11-12.
        // C: neg at word 2 bit 10, swizzle bits 9-2, R = word 2 bits 0-1 << 2 | word 3 bits 30-31, mux word 3 bits 28-29.
        const bool scalar_ilu = ilu == kIluRcp || ilu == kIluRcc || ilu == kIluRsq || ilu == kIluExp || ilu == kIluLog;
        const Vec4f A = fetch(fld(t, 2, 26, 2), fld(t, 2, 28, 4), 1, 8, false);
        const Vec4f B = fetch(fld(t, 2, 11, 2), fld(t, 2, 13, 4), 2, 25, false);
        const unsigned c_r = (fld(t, 2, 0, 2) << 2) | fld(t, 3, 30, 2);
        const Vec4f C = fetch(fld(t, 3, 28, 2), c_r, 2, 10, false);
        const Vec4f Cs = scalar_ilu ? fetch(fld(t, 3, 28, 2), c_r, 2, 10, true) : C;

        Vec4f M, I;
        bool arl = false;
        switch (mac) {
        case kMacMov: M = A; break;
        case kMacMul: M = {mul0(A.x, B.x), mul0(A.y, B.y), mul0(A.z, B.z), mul0(A.w, B.w)}; break;
        case kMacAdd: M = {A.x + C.x, A.y + C.y, A.z + C.z, A.w + C.w}; break;
        case kMacMad: M = {mul0(A.x, B.x) + C.x, mul0(A.y, B.y) + C.y, mul0(A.z, B.z) + C.z, mul0(A.w, B.w) + C.w}; break;
        case kMacDp3: M = splat(mul0(A.x, B.x) + mul0(A.y, B.y) + mul0(A.z, B.z)); break;
        case kMacDph: M = splat(mul0(A.x, B.x) + mul0(A.y, B.y) + mul0(A.z, B.z) + B.w); break;
        case kMacDp4: M = splat(mul0(A.x, B.x) + mul0(A.y, B.y) + mul0(A.z, B.z) + mul0(A.w, B.w)); break;
        case kMacDst: M = {1.0f, mul0(A.y, B.y), A.z, B.w}; break;
        case kMacMin: M = {std::fmin(A.x, B.x), std::fmin(A.y, B.y), std::fmin(A.z, B.z), std::fmin(A.w, B.w)}; break;
        case kMacMax: M = {std::fmax(A.x, B.x), std::fmax(A.y, B.y), std::fmax(A.z, B.z), std::fmax(A.w, B.w)}; break;
        case kMacSlt: M = {A.x < B.x ? 1.f : 0.f, A.y < B.y ? 1.f : 0.f, A.z < B.z ? 1.f : 0.f, A.w < B.w ? 1.f : 0.f}; break;
        case kMacSge: M = {A.x >= B.x ? 1.f : 0.f, A.y >= B.y ? 1.f : 0.f, A.z >= B.z ? 1.f : 0.f, A.w >= B.w ? 1.f : 0.f}; break;
        case kMacArl: arl = true; break;
        default: break;
        }
        const float c0 = Cs.x;
        switch (ilu) {
        case kIluMov: I = C; break;
        case kIluRcp: I = splat(1.0f / c0); break;
        case kIluRcc: I = splat(rcc(c0)); break;
        case kIluRsq: I = splat(c0 == 0.0f ? std::numeric_limits<float>::infinity()
                                           : std::isinf(c0) ? 0.0f : 1.0f / std::sqrt(std::fabs(c0))); break;
        case kIluExp: { const float f = std::floor(c0); I = {std::exp2(f), c0 - f, std::exp2(c0), 1.0f}; break; }
        case kIluLog: {
            const float a = std::fabs(c0);
            if (a == 0.0f) { const float ninf = -std::numeric_limits<float>::infinity(); I = {ninf, 1.0f, ninf, 1.0f}; }
            else { const float e = std::floor(std::log2(a)); I = {e, a / std::exp2(e), std::log2(a), 1.0f}; }
            break;
        }
        case kIluLit: {
            const float eps = 1.0f / 256.0f;
            const float x = std::fmax(C.x, 0.0f), y = std::fmax(C.y, 0.0f);
            const float w = std::fmin(std::fmax(C.w, -(128.0f - eps)), 128.0f - eps);
            I = {1.0f, x, x > 0.0f ? std::exp2(w * std::log2(y)) : 0.0f, 1.0f};
            break;
        }
        default: break;
        }

        const bool paired = mac != kMacNop && ilu != kIluNop;
        const unsigned out_r = fld(t, 3, 20, 4);
        // Register writes happen after all reads (the instruction is one step).
        if (mac != kMacNop) {
            if (arl) s.a0 = static_cast<int>(std::floor(A.x + 0.001f));
            else if (!(paired && out_r == 1)) write_masked(s.reg(out_r), M, fld(t, 3, 24, 4));
        }
        if (ilu != kIluNop) write_masked(s.reg(paired ? 1u : out_r), I, fld(t, 3, 16, 4));
        const unsigned omask = fld(t, 3, 12, 4);
        if (omask) {
            const bool from_ilu = fld(t, 3, 2, 1) != 0;
            if ((from_ilu && ilu != kIluNop) || (!from_ilu && mac != kMacNop && !arl)) {
                if (fld(t, 3, 11, 1) == 0) {
                    if (stats) ++stats->const_writes;  // write to a constant: not supported (xemu asserts too)
                } else {
                    write_masked(out->o[fld(t, 3, 3, 8) & 15], from_ilu ? I : M, omask);
                }
            }
        }
        if (fld(t, 3, 0, 1)) {
            final = true;
            break;
        }
    }
    if (!final && stats) ++stats->no_final;
}

std::array<std::uint32_t, 4> vp_encode(const VpInstr& in) {
    std::array<std::uint32_t, 4> t{0, 0, 0, 0};
    put(t, 1, 25, 3, static_cast<unsigned>(in.ilu));
    put(t, 1, 21, 4, static_cast<unsigned>(in.mac));
    // Shared constant and input indices: taken from whichever source uses them.
    for (const VpSrc* s : {&in.a, &in.b, &in.c}) {
        if (s->mux == 3) put(t, 1, 13, 8, static_cast<unsigned>(s->reg));
        if (s->mux == 2) put(t, 1, 9, 4, static_cast<unsigned>(s->reg));
    }
    auto src = [&](const VpSrc& s, int nw, int nb) {
        put(t, nw, nb, 1, s.neg ? 1 : 0);
        for (int i = 0; i < 4; ++i) put(t, nw, nb - 2 - 2 * i, 2, s.swz[i]);
    };
    src(in.a, 1, 8);
    put(t, 2, 28, 4, in.a.mux == 1 ? static_cast<unsigned>(in.a.reg) : 0);
    put(t, 2, 26, 2, static_cast<unsigned>(in.a.mux));
    src(in.b, 2, 25);
    put(t, 2, 13, 4, in.b.mux == 1 ? static_cast<unsigned>(in.b.reg) : 0);
    put(t, 2, 11, 2, static_cast<unsigned>(in.b.mux));
    src(in.c, 2, 10);
    const unsigned cr = in.c.mux == 1 ? static_cast<unsigned>(in.c.reg) : 0;
    put(t, 2, 0, 2, cr >> 2);
    put(t, 3, 30, 2, cr & 3);
    put(t, 3, 28, 2, static_cast<unsigned>(in.c.mux));
    put(t, 3, 24, 4, static_cast<unsigned>(in.mac_mask));
    put(t, 3, 20, 4, static_cast<unsigned>(in.out_r));
    put(t, 3, 16, 4, static_cast<unsigned>(in.ilu_mask));
    put(t, 3, 12, 4, static_cast<unsigned>(in.o_mask));
    put(t, 3, 11, 1, 1);  // output to an O register
    put(t, 3, 3, 8, static_cast<unsigned>(in.out_o));
    put(t, 3, 2, 1, in.o_from_ilu ? 1 : 0);
    put(t, 3, 1, 1, in.a0x ? 1 : 0);
    put(t, 3, 0, 1, in.final ? 1 : 0);
    return t;
}

Vec4f ff_position(const std::array<Vec4f, kVpConstants>& c, const Vec4f& p) {
    auto dot = [&](const Vec4f& r) { return p.x * r.x + p.y * r.y + p.z * r.z + p.w * r.w; };
    Vec4f o{dot(c[0]), dot(c[1]), dot(c[2]), dot(c[3])};
    if (o.w == 0.0f) o.w = 1e-20f;
    o.x = o.x / o.w + c[59].x;
    o.y = o.y / o.w + c[59].y;
    o.z = o.z / o.w;
    return o;
}

}  // namespace ngb::gfx
