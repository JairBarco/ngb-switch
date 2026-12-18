#version 450
#extension GL_GOOGLE_include_directive : require
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch vertex-program uber vertex shader (ADR 0028 amendment 4, GFX-12). Written by us and game-independent: it
// interprets the NV2A transform program (words from a UBO, uniform across the draw) for each vertex, reading the guest's
// raw attributes from the vertex ring (pgraph_attr.glsl, shared with the FF shader) and the transform constants from a
// second UBO (layout: NvVpDraw in src/gfx/nv_renderer.hpp). Field decode, operation semantics and output rules mirror
// gfx::vp_run (src/gfx/nv_vertex_program.cpp, the CPU reference) and the epilogue mirrors Kelvin::transform's VP branch.
// Facts after xemu hw/xbox/nv2a/pgraph/glsl/vsh-prog.c (read for facts, no code copied; docs/ATTRIBUTION.md).
layout(std140, set = 0, binding = 7) uniform NgbVpProg { uvec4 prog[136]; } vp;
layout(std140, set = 0, binding = 8) uniform NgbVpState {
    ivec4 hdr;         // program start, flags (1 fog enable, 2 specular), fog mode, 0
    vec4 viewport;     // surface w, h, clip max
    vec4 fog_params;
    vec4 inline_v[16];
    vec4 c[192];
} vs;

layout(location = 0) out vec4 ngb_v0;
layout(location = 1) out vec4 ngb_v1;
layout(location = 2) out vec4 ngb_uv0;
layout(location = 3) out vec4 ngb_uv1;
layout(location = 4) out vec4 ngb_uv2;
layout(location = 5) out vec4 ngb_uv3;
layout(location = 6) out float ngb_fog;

vec4 ngb_inline(int i) { return vs.inline_v[i]; }
#include "pgraph_attr.glsl"

// Set in main(): older glslang does not fold uintBitsToFloat in a global initializer.
float kInf, kNaN;

vec4 V[16];    // inputs v0-v15
vec4 R[12];    // temporaries R0-R11 (R12 is oPos)
vec4 O[16];    // outputs, indexed as gfx::VpOut
int a0 = 0;

uint fld(uvec4 t, int word, int bit, int len) { return (t[word] >> uint(bit)) & ((1u << uint(len)) - 1u); }

vec4 reg_read(uint i) { return i == 12u ? O[0] : R[i < 12u ? i : 0u]; }
vec4 masked(vec4 d, vec4 v, uint m) {
    return vec4((m & 8u) != 0u ? v.x : d.x, (m & 4u) != 0u ? v.y : d.y, (m & 2u) != 0u ? v.z : d.z,
                (m & 1u) != 0u ? v.w : d.w);
}
void reg_write(uint i, vec4 v, uint m) {
    if (i == 12u) {
        O[0] = masked(O[0], v, m);
    } else {
        uint k = i < 12u ? i : 0u;
        R[k] = masked(R[k], v, m);
    }
}

// One source operand: register file (mux 1 R, 2 v, 3 c, 0 unused = zero), swizzle, negation.
vec4 operand(uvec4 t, uint mux, uint rnum, int nw, int nb, uint cidx, uint vidx, bool a0x) {
    vec4 s = vec4(0.0);
    if (mux == 1u) {
        s = reg_read(rnum);
    } else if (mux == 2u) {
        s = V[vidx & 15u];
    } else if (mux == 3u) {
        int ci = int(cidx) + (a0x ? a0 : 0);
        if (ci >= 0 && ci < 192) s = vs.c[ci];   // out of range reads 0
    }
    uint w = t[nw];
    uint s0 = (w >> uint(nb - 2)) & 3u, s1 = (w >> uint(nb - 4)) & 3u, s2 = (w >> uint(nb - 6)) & 3u,
         s3 = (w >> uint(nb - 8)) & 3u;
    vec4 v = vec4(s[s0], s[s1], s[s2], s[s3]);
    if (((w >> uint(nb)) & 1u) != 0u) v = -v;
    return v;
}

// "Anything times zero is zero", infinities included (gfx::vp_run mul0).
float mul0(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }
vec4 mul0v(vec4 a, vec4 b) { return vec4(mul0(a.x, b.x), mul0(a.y, b.y), mul0(a.z, b.z), mul0(a.w, b.w)); }
// C fmin/fmax: a NaN operand yields the other one.
float fminn(float a, float b) { return isnan(a) ? b : isnan(b) ? a : min(a, b); }
float fmaxn(float a, float b) { return isnan(a) ? b : isnan(b) ? a : max(a, b); }
bool sign_bit(float f) { return (floatBitsToUint(f) & 0x80000000u) != 0u; }
// 2^n, exact for an integral n in the normal range (the CPU's exp2 of an integer is exact).
float pow2i(float n) { return (abs(n) < 126.0) ? ldexp(1.0, int(n)) : exp2(n); }

float rcc(float x) {
    float r = 1.0 / x;
    const float lo = 5.42101e-20, hi = 1.884467e+19;
    float a = abs(r);
    if (a < lo) return sign_bit(r) ? -lo : lo;
    if (a > hi) return sign_bit(r) ? -hi : hi;
    return r;
}

void run_program() {
    int start = vs.hdr.x;
    for (int pc = start < 0 ? 0 : start; pc < 136; ++pc) {
        uvec4 t = vp.prog[pc];
        uint mac = fld(t, 1, 21, 4), ilu = fld(t, 1, 25, 3);
        uint cidx = fld(t, 1, 13, 8), vidx = fld(t, 1, 9, 4);
        bool a0x = fld(t, 3, 1, 1) != 0u;
        vec4 A = operand(t, fld(t, 2, 26, 2), fld(t, 2, 28, 4), 1, 8, cidx, vidx, a0x);
        vec4 B = operand(t, fld(t, 2, 11, 2), fld(t, 2, 13, 4), 2, 25, cidx, vidx, a0x);
        uint c_r = (fld(t, 2, 0, 2) << 2u) | fld(t, 3, 30, 2);
        uint c_mux = fld(t, 3, 28, 2);
        vec4 C = operand(t, c_mux, c_r, 2, 10, cidx, vidx, a0x);
        float c0 = C.x;   // the scalar ops read the first selected component (the replicated swizzle's x)

        vec4 M = vec4(0.0), I = vec4(0.0);
        bool arl = false;
        switch (mac) {
        case 1u: M = A; break;                                     // MOV
        case 2u: M = mul0v(A, B); break;                           // MUL
        case 3u: M = A + C; break;                                 // ADD
        case 4u: M = mul0v(A, B) + C; break;                       // MAD
        case 5u: M = vec4(mul0(A.x, B.x) + mul0(A.y, B.y) + mul0(A.z, B.z)); break;                      // DP3
        case 6u: M = vec4(mul0(A.x, B.x) + mul0(A.y, B.y) + mul0(A.z, B.z) + B.w); break;                // DPH
        case 7u: M = vec4(mul0(A.x, B.x) + mul0(A.y, B.y) + mul0(A.z, B.z) + mul0(A.w, B.w)); break;     // DP4
        case 8u: M = vec4(1.0, mul0(A.y, B.y), A.z, B.w); break;  // DST
        case 9u: M = vec4(fminn(A.x, B.x), fminn(A.y, B.y), fminn(A.z, B.z), fminn(A.w, B.w)); break;    // MIN
        case 10u: M = vec4(fmaxn(A.x, B.x), fmaxn(A.y, B.y), fmaxn(A.z, B.z), fmaxn(A.w, B.w)); break;   // MAX
        case 11u: M = vec4(lessThan(A, B)); break;                 // SLT
        case 12u: M = vec4(greaterThanEqual(A, B)); break;         // SGE
        case 13u: arl = true; break;                               // ARL
        default: break;
        }
        switch (ilu) {
        case 1u: I = C; break;                                     // MOV
        case 2u: I = vec4(1.0 / c0); break;                        // RCP
        case 3u: I = vec4(rcc(c0)); break;                         // RCC
        case 4u: I = vec4(c0 == 0.0 ? kInf : isinf(c0) ? 0.0 : inversesqrt(abs(c0))); break;   // RSQ
        case 5u: {                                                 // EXP
            float f = floor(c0);
            I = vec4(isnan(f) ? kNaN : pow2i(f), c0 - f, exp2(c0), 1.0);
            break;
        }
        case 6u: {                                                 // LOG
            float a = abs(c0);
            if (a == 0.0) {
                I = vec4(-kInf, 1.0, -kInf, 1.0);
            } else if (isinf(a) || isnan(a)) {
                I = vec4(a, kNaN, a, 1.0);
            } else {
                int e;
                float m = frexp(a, e);                             // a = m * 2^e, m in [0.5, 1)
                I = vec4(float(e - 1), 2.0 * m, log2(a), 1.0);
            }
            break;
        }
        case 7u: {                                                 // LIT
            const float eps = 1.0 / 256.0;
            float x = fmaxn(C.x, 0.0), y = fmaxn(C.y, 0.0);
            float w = fminn(fmaxn(C.w, -(128.0 - eps)), 128.0 - eps);
            float z = 0.0;
            if (x > 0.0) z = y == 0.0 ? (w > 0.0 ? 0.0 : w < 0.0 ? kInf : kNaN) : exp2(w * log2(y));
            I = vec4(1.0, x, z, 1.0);
            break;
        }
        default: break;
        }

        bool paired = mac != 0u && ilu != 0u;
        uint out_r = fld(t, 3, 20, 4);
        // Register writes after all reads (one step); a paired ILU writes R1 and its MAC never does.
        if (mac != 0u) {
            if (arl) a0 = int(floor(A.x + 0.001));
            else if (!(paired && out_r == 1u)) reg_write(out_r, M, fld(t, 3, 24, 4));
        }
        if (ilu != 0u) reg_write(paired ? 1u : out_r, I, fld(t, 3, 16, 4));
        uint omask = fld(t, 3, 12, 4);
        if (omask != 0u) {
            bool from_ilu = fld(t, 3, 2, 1) != 0u;
            // Writes to a constant (OUT_ORB = C) are not supported: skipped (the CPU path counts them).
            if (((from_ilu && ilu != 0u) || (!from_ilu && mac != 0u && !arl)) && fld(t, 3, 11, 1) != 0u) {
                uint o = fld(t, 3, 3, 8) & 15u;
                O[o] = masked(O[o], from_ilu ? I : M, omask);
            }
        }
        if (fld(t, 3, 0, 1) != 0u) break;                          // FINAL
    }
}

// Fog factor from the program's fog distance per SET_FOG_MODE (Kelvin::fog_factor).
float fog_factor(float d) {
    int m = vs.hdr.z;
    float fallback = (m == 0x2601 || m == 0x804 || m == 0x800) ? 1.0 : 0.0;
    if (isinf(d)) return fallback;
    float p0 = vs.fog_params.x, p1 = vs.fog_params.y;
    float f;
    if (m == 0x800 || m == 0x802) f = p0 + exp2(d * p1 * 16.0) - 1.5;
    else if (m == 0x801 || m == 0x803) f = p0 + exp2(-d * d * p1 * p1 * 32.0) - 1.5;
    else f = p0 + d * p1 - 1.0;
    if (m == 0x802 || m == 0x803 || m == 0x804) f = abs(f);
    if (isnan(f)) f = fallback;
    return f;
}

float c01(float f) { return isnan(f) ? 1.0 : clamp(f, 0.0, 1.0); }

void main() {
    kInf = uintBitsToFloat(0x7F800000u);
    kNaN = uintBitsToFloat(0x7FC00000u);
    uint vi = uint(gl_VertexIndex);
    for (int i = 0; i < 16; ++i) V[i] = fetch(i, vi);
    for (int i = 0; i < 12; ++i) R[i] = vec4(0.0);
    for (int i = 0; i < 16; ++i) O[i] = vec4(0.0);
    O[0] = vec4(0.0, 0.0, 0.0, 1.0);                                    // oPos
    O[3] = O[4] = O[7] = O[8] = vec4(0.0, 0.0, 0.0, 1.0);               // oD0, oD1, oB0, oB1
    O[9] = O[10] = O[11] = O[12] = vec4(0.0, 0.0, 0.0, 1.0);            // oT0-oT3
    run_program();
    // Fog: the program's oFog.x is the fog distance.
    float fog = (vs.hdr.y & 1) != 0 ? fog_factor(O[5].x) : 1.0;
    // Screen space -> Vulkan clip space (Kelvin::transform: 1/16-pixel truncation, w kept away from 0).
    vec4 p = O[0];
    p.x = trunc(p.x * 16.0) / 16.0;
    p.y = trunc(p.y * 16.0) / 16.0;
    if (!(abs(p.w) >= 1e-20)) p.w = p.w < 0.0 ? -1e-20 : 1e-20;
    if (isinf(p.w)) p.w = p.w < 0.0 ? -3.4e38 : 3.4e38;
    float sw = vs.viewport.x, sh = vs.viewport.y, zr = vs.viewport.z;
    gl_Position = vec4((2.0 * p.x - sw) / sw * p.w, (2.0 * p.y - sh) / sh * p.w, clamp(p.z / zr, 0.0, 1.0) * p.w, p.w);
    vec4 d0 = O[3];
    vec4 d1 = (vs.hdr.y & 2) != 0 ? O[4] : vec4(0.0, 0.0, 0.0, 1.0);
    ngb_v0 = vec4(c01(d0.x), c01(d0.y), c01(d0.z), c01(d0.w));
    ngb_v1 = vec4(c01(d1.x), c01(d1.y), c01(d1.z), c01(d1.w));
    ngb_uv0 = O[9];
    ngb_uv1 = O[10];
    ngb_uv2 = O[11];
    ngb_uv3 = O[12];
    ngb_fog = c01(fog);
}
