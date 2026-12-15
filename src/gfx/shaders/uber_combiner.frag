#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch uber (fallback) register-combiner fragment shader. Written by us; game-independent, so it may be
// compiled ahead of time and shipped (RENDERER.md §6.3, §6.4). It interprets the whole combiner configuration from
// a UBO (layout: pack_uber_state() in src/gfx/combiner_glsl.hpp) so a draw can render before its specialized
// shader is compiled. Same inputs/outputs as the generated shaders (texture source "varying").
// The maths mirrors src/gfx/combiner.cpp; it is checked against the specialized shader on lavapipe in CI (gfx.yml).
layout(location = 0) in vec4 ngb_in_v0;
layout(location = 1) in vec4 ngb_in_v1;
layout(location = 2) in vec4 ngb_in_t0;
layout(location = 3) in vec4 ngb_in_t1;
layout(location = 4) in vec4 ngb_in_t2;
layout(location = 5) in vec4 ngb_in_t3;
layout(location = 6) in float ngb_in_fog;

struct NgbStage {
    ivec4 rgb_in;
    ivec4 alpha_in;
    ivec4 rgb_out;
    ivec4 alpha_out;
    vec4 c0;
    vec4 c1;
};
layout(std140, binding = 0) uniform NgbUber {
    ivec4 hdr;  // num_stages, mux_msb, final flags (1 clamp_sum, 2 inv_v1, 4 inv_r0), 0
    NgbStage stages[8];
    ivec4 fin_abcd;
    ivec4 fin_efg;
    vec4 fin_c0;
    vec4 fin_c1;
    vec4 fog_color;
};
layout(location = 0) out vec4 ngb_out;

// Register indices (enum Reg): 0 zero, 1 c0, 2 c1, 3 fog, 4 v0, 5 v1, 6-9 t0-t3, 10 r0, 11 r1, 12 ef,
// 13 v1+r0, 14 discard (writes land in a scratch slot that is never read).
vec4 R[15];
vec4 I[15];

float map1(int m, float e) {
    float u = max(e, 0.0);
    float v[8] = float[8](u, 1.0 - min(u, 1.0), 2.0 * u - 1.0, -2.0 * u + 1.0, u - 0.5, -u + 0.5, e, -e);
    return v[m];
}
vec3 map3(int m, vec3 e) { return vec3(map1(m, e.x), map1(m, e.y), map1(m, e.z)); }
vec3 rd_rgb(int w, bool from_input) {
    vec4 v = from_input ? I[w & 15] : R[w & 15];
    int ch = (w >> 8) & 15;
    return map3((w >> 4) & 15, ch == 1 ? v.aaa : v.rgb);
}
float rd_a(int w, bool from_input) {
    vec4 v = from_input ? I[w & 15] : R[w & 15];
    int ch = (w >> 8) & 15;
    return map1((w >> 4) & 15, ch == 2 ? v.b : v.a);
}
float omap(int m, float x) {
    float v[6] = float[6](x, x - 0.5, x * 2.0, (x - 0.5) * 2.0, x * 4.0, x * 0.5);
    return clamp(v[m], -1.0, 1.0);
}
vec3 omap3(int m, vec3 x) { return vec3(omap(m, x.x), omap(m, x.y), omap(m, x.z)); }

void main() {
    R[0] = vec4(0.0);
    R[1] = vec4(0.0);
    R[2] = vec4(0.0);
    R[3] = vec4(fog_color.rgb, ngb_in_fog);
    R[4] = ngb_in_v0;
    R[5] = ngb_in_v1;
    R[6] = ngb_in_t0;
    R[7] = ngb_in_t1;
    R[8] = ngb_in_t2;
    R[9] = ngb_in_t3;
    R[10] = vec4(0.0, 0.0, 0.0, ngb_in_t0.a);
    R[11] = vec4(0.0);
    R[12] = vec4(0.0);
    R[13] = vec4(0.0);
    R[14] = vec4(0.0);

    for (int s = 0; s < 8; ++s) {
        if (s >= hdr.x) break;  // uniform control flow
        R[1] = stages[s].c0;
        R[2] = stages[s].c1;
        I = R;
        float sel = hdr.y != 0 ? step(0.5, I[10].a) : mod(floor(clamp(I[10].a, 0.0, 1.0) * 255.0 + 0.5), 2.0);

        ivec4 ri = stages[s].rgb_in;
        ivec4 ro = stages[s].rgb_out;
        vec3 a = rd_rgb(ri.x, true), b = rd_rgb(ri.y, true), c = rd_rgb(ri.z, true), d = rd_rgb(ri.w, true);
        vec3 ab = mix(a * b, vec3(dot(a, b)), float((ro.w >> 4) & 1));
        vec3 cd = mix(c * d, vec3(dot(c, d)), float((ro.w >> 5) & 1));
        vec3 sm = mix(ab + cd, mix(ab, cd, sel), float((ro.w >> 6) & 1));
        int rm = ro.w & 15;
        ab = omap3(rm, ab);
        cd = omap3(rm, cd);
        sm = omap3(rm, sm);

        ivec4 ai = stages[s].alpha_in;
        ivec4 ao = stages[s].alpha_out;
        float aa = rd_a(ai.x, true) * rd_a(ai.y, true);
        float ca = rd_a(ai.z, true) * rd_a(ai.w, true);
        float sa = mix(aa + ca, mix(aa, ca, sel), float((ao.w >> 6) & 1));
        int am = ao.w & 15;
        aa = omap(am, aa);
        ca = omap(am, ca);
        sa = omap(am, sa);

        R[ro.x].rgb = ab;
        R[ro.y].rgb = cd;
        R[ro.z].rgb = sm;
        R[ao.x].a = aa;
        R[ao.y].a = ca;
        R[ao.z].a = sa;
        R[ro.x].a = mix(R[ro.x].a, ab.b, float((ro.w >> 7) & 1));
        R[ro.y].a = mix(R[ro.y].a, cd.b, float((ro.w >> 8) & 1));
        R[14] = vec4(0.0);
    }

    R[1] = fin_c0;
    R[2] = fin_c1;
    vec3 e = rd_rgb(fin_efg.x, false);
    vec3 f = rd_rgb(fin_efg.y, false);
    R[12] = vec4(e * f, 0.0);
    int ff = hdr.z;
    vec3 v1t = (ff & 2) != 0 ? 1.0 - clamp(R[5].rgb, 0.0, 1.0) : max(R[5].rgb, 0.0);
    vec3 r0t = (ff & 4) != 0 ? 1.0 - clamp(R[10].rgb, 0.0, 1.0) : max(R[10].rgb, 0.0);
    vec3 sum = v1t + r0t;
    R[13] = vec4((ff & 1) != 0 ? clamp(sum, 0.0, 1.0) : sum, 0.0);
    vec3 A = rd_rgb(fin_abcd.x, false), B = rd_rgb(fin_abcd.y, false), C = rd_rgb(fin_abcd.z, false), D = rd_rgb(fin_abcd.w, false);
    float G = rd_a(fin_efg.z, false);
    ngb_out = clamp(vec4(min(A * B + (1.0 - A) * C + D, 1.0), G), 0.0, 1.0);
}
