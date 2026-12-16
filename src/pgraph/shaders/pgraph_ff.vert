#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch fixed-function uber vertex shader (ADR 0028 option 2). Written by us and game-independent: it reads the
// guest's raw vertex attributes from a storage buffer and the fixed-function state from a UBO (layout: NvFfDraw in
// src/gfx/nv_renderer.hpp) and does what the CPU reference does (src/gfx/kelvin.cpp: Kelvin::ff_transform,
// ff_lighting, fog_factor, transform's clip-space epilogue), so the two paths agree within the golden tolerance.
// Facts after xemu hw/xbox/nv2a/pgraph/glsl/vsh-ff.c (read for facts, no code copied; docs/ATTRIBUTION.md).
// Specialisation constants select the minimal path; a value of -1 (the default) reads the flag from the UBO instead,
// so the unspecialised module is the full uber shader.
layout(constant_id = 0) const int kLit = -1;     // lighting
layout(constant_id = 1) const int kSkin = -1;    // SET_SKIN_MODE 0..6
layout(constant_id = 2) const int kTexgen = -1;  // texgen or a texture matrix on some stage
layout(constant_id = 3) const int kFog = -1;     // fog enabled

struct NgbLight {
    vec4 amb;      // rgb, w = range
    vec4 dif;
    vec4 spc;
    vec4 hv;       // infinite light half vector
    vec4 dir;
    vec4 pos;
    vec4 atten;
    vec4 falloff;
    vec4 spot;
};
layout(std140, set = 0, binding = 7) uniform NgbFf {
    ivec4 flags0;      // colour material, light mask, light control, bits (1 lit, 2 specular, 4 normalise, 8 view model)
    ivec4 flags1;      // fog enable, fog mode, fog gen, skin mode
    ivec4 flags2;      // texture-matrix enable bits, texgen in use
    vec4 viewport;     // surface w, h, clip max
    vec4 composite[4];
    vec4 vp_offset;
    vec4 fog_params;
    vec4 fog_plane;
    vec4 material;     // emission rgb, alpha
    vec4 scene_ambient;
    vec4 eye;
    vec4 spec_lmn;
    vec4 inline_v[16];
    vec4 mv[16];
    vec4 imv[16];
    vec4 texm[16];
    ivec4 texgen[4];
    vec4 plane[16];
    NgbLight lights[8];
} ff;
layout(std140, set = 0, binding = 6) uniform NgbFfDraw { uvec4 attr[8]; } fd;
layout(std430, set = 0, binding = 5) readonly buffer NgbVtx { uint vw[]; };

layout(location = 0) out vec4 ngb_v0;
layout(location = 1) out vec4 ngb_v1;
layout(location = 2) out vec4 ngb_uv0;
layout(location = 3) out vec4 ngb_uv1;
layout(location = 4) out vec4 ngb_uv2;
layout(location = 5) out vec4 ngb_uv3;
layout(location = 6) out float ngb_fog;

bool lit() { return kLit >= 0 ? kLit != 0 : (ff.flags0.w & 1) != 0; }
int skin() { return kSkin >= 0 ? kSkin : ff.flags1.w; }
bool texgen_on() { return kTexgen >= 0 ? kTexgen != 0 : (ff.flags2.x != 0 || ff.flags2.y != 0); }
bool fog_on() { return kFog >= 0 ? kFog != 0 : ff.flags1.x != 0; }

// Byte-addressed reads (attributes need not be 4-byte aligned).
uint rd8(uint a) { return (vw[a >> 2u] >> ((a & 3u) * 8u)) & 0xFFu; }
uint rd32(uint a) {
    uint i = a >> 2u, s = (a & 3u) * 8u;
    uint w0 = vw[i];
    return s == 0u ? w0 : (w0 >> s) | (vw[i + 1u] << (32u - s));
}
uint rd16(uint a) { return (a & 3u) == 3u ? (rd8(a) | (rd8(a + 1u) << 8u)) : (vw[a >> 2u] >> ((a & 3u) * 8u)) & 0xFFFFu; }
float sx(uint x, int bits) {
    int s = int(x << uint(32 - bits)) >> (32 - bits);
    return max(-1.0, float(s) / float((1 << (bits - 1)) - 1));
}

// One attribute (Kelvin decode_attr): 0 D3DCOLOR (B, G, R, A bytes), 1 normalised short, 2 float, 4 unsigned byte,
// 5 short, 6 CMP 11:11:10.
vec4 fetch(int i, uint vi) {
    uvec4 q = fd.attr[i >> 1];
    uint base = (i & 1) == 0 ? q.x : q.z;
    uint desc = (i & 1) == 0 ? q.y : q.w;
    uint count = desc >> 24u;
    if (count == 0u) return ff.inline_v[i];
    uint type = (desc >> 16u) & 0xFFu;
    uint a = base + vi * (desc & 0xFFFFu);
    vec4 v = vec4(0.0, 0.0, 0.0, 1.0);
    if (type == 2u) {
        for (uint c = 0u; c < count && c < 4u; ++c) v[c] = uintBitsToFloat(rd32(a + 4u * c));
    } else if (type == 0u) {
        v = vec4(float(rd8(a + 2u)), float(rd8(a + 1u)), float(rd8(a)), float(rd8(a + 3u))) / 255.0;
    } else if (type == 4u) {
        for (uint c = 0u; c < count && c < 4u; ++c) v[c] = float(rd8(a + c)) / 255.0;
    } else if (type == 1u || type == 5u) {
        for (uint c = 0u; c < count && c < 4u; ++c) {
            float s = float(int(rd16(a + 2u * c) << 16u) >> 16);
            v[c] = type == 1u ? max(-1.0, s / 32767.0) : s;
        }
    } else if (type == 6u) {
        uint w = rd32(a);
        v = vec4(sx(w & 0x7FFu, 11), sx((w >> 11u) & 0x7FFu, 11), sx(w >> 22u, 10), 1.0);
    }
    return v;
}

vec4 mulm(vec4 v, vec4 r0, vec4 r1, vec4 r2, vec4 r3) { return vec4(dot(v, r0), dot(v, r1), dot(v, r2), dot(v, r3)); }
vec3 norm3(vec3 v) {
    float l = sqrt(dot(v, v));
    return l > 0.0 ? v / l : v;
}

// Fog factor from a distance per SET_FOG_MODE (Kelvin::fog_factor).
float fog_factor(float d) {
    int m = ff.flags1.y;
    float fallback = (m == 0x2601 || m == 0x804 || m == 0x800) ? 1.0 : 0.0;
    if (isinf(d)) return fallback;
    float p0 = ff.fog_params.x, p1 = ff.fog_params.y;
    float f;
    if (m == 0x800 || m == 0x802) f = p0 + exp2(d * p1 * 16.0) - 1.5;
    else if (m == 0x801 || m == 0x803) f = p0 + exp2(-d * d * p1 * p1 * 32.0) - 1.5;
    else f = p0 + d * p1 - 1.0;
    if (m == 0x802 || m == 0x803 || m == 0x804) f = abs(f);
    if (isnan(f)) f = fallback;
    return f;
}

float spec_factor(float ndvp, float ndhv) {
    vec3 lmn = ff.spec_lmn.xyz;
    if (!(ndvp > 0.0 && ndhv > -lmn.x)) return 0.0;
    float den = lmn.y * ndhv + lmn.z;
    if (den == 0.0) return 10000.0;
    if (den < 0.0) return 0.0;
    return clamp((ndhv + lmn.x) / den, 0.0, 10000.0);
}
vec3 vcol(int src, vec4 dif, vec4 spc) { return src == 1 ? dif.rgb : src == 2 ? spc.rgb : vec3(1.0); }

// Front-face lighting (Kelvin::ff_lighting).
void lighting(vec4 dif, vec4 spc, vec4 tp, vec3 n, out vec4 od0, out vec4 od1) {
    int cm = ff.flags0.x;
    int es = cm & 3, as_ = (cm >> 2) & 3, ds = (cm >> 4) & 3, ss = (cm >> 6) & 3;
    float alpha = ds == 0 ? ff.material.w : ds == 2 ? spc.w : dif.w;
    vec3 em = ff.material.xyz;
    vec3 d0, d1 = vec3(0.0);
    if (es == 0 || as_ == 0) {
        d0 = ff.scene_ambient.xyz;
        int added = es != 0 ? es : as_;
        if (added != 0) d0 += vcol(added, dif, spc) * em;
    } else {
        d0 = vcol(es, dif, spc) + vcol(as_, dif, spc) * em;
    }
    int lc = ff.flags0.z;
    bool local_eye = (lc & (1 << 16)) != 0;
    float pw = tp.w != 0.0 ? tp.w : 1.0;
    vec3 vpeye = vec3(0.0);
    if (local_eye) {
        float ew = ff.eye.w != 0.0 ? ff.eye.w : 1.0;
        vpeye = norm3(ff.eye.xyz / ew - tp.xyz / pw);
    }
    vec3 ca = vcol(as_, dif, spc), cd = vcol(ds, dif, spc), cs = vcol(ss, dif, spc);
    for (int i = 0; i < 8; ++i) {
        int type = (ff.flags0.y >> (2 * i)) & 3;
        if (type == 0) continue;
        float atten = 1.0;
        vec3 vp, hv;
        if (type == 1) {
            vp = norm3(ff.lights[i].dir.xyz);
            hv = local_eye ? norm3(vp + vpeye) : ff.lights[i].hv.xyz;
        } else {
            vp = ff.lights[i].pos.xyz - tp.xyz / pw;
            float d = sqrt(dot(vp, vp));
            if (!(d <= ff.lights[i].amb.w)) continue;
            vp = norm3(vp);
            vec3 at = ff.lights[i].atten.xyz;
            atten = 1.0 / (at.x + at.y * d + at.z * d * d);
            hv = norm3(vp + vpeye);
            if (type == 3) {
                float s = dot(ff.lights[i].spot.xyz, vp) + ff.lights[i].spot.w;
                if (s <= 0.0) {
                    atten = 0.0;
                } else if (s < 1.0) {
                    vec3 fo = ff.lights[i].falloff.xyz;
                    float sf = 0.0;
                    if (s > -fo.x) {
                        float den = fo.y * s + fo.z;
                        if (den == 0.0) sf = 1.0;
                        else if (den > 0.0) sf = clamp((s + fo.x) / den, 0.0, 1.0);
                    }
                    atten *= sf;
                }
            }
        }
        float ndvp = max(0.0, dot(n, vp)), ndhv = max(0.0, dot(n, hv));
        float pf = spec_factor(ndvp, ndhv);
        d0 += ca * ff.lights[i].amb.xyz * atten;
        d0 += cd * ff.lights[i].dif.xyz * atten * ndvp;
        d1 += cs * ff.lights[i].spc.xyz * atten * pf;
    }
    od0 = vec4(d0, alpha);
    od1 = vec4(d1, spc.w);
    bool specular = (ff.flags0.w & 2) != 0;
    if (specular && (lc & 1) == 0) {   // not separate: specular folds into diffuse, D1 passes through
        od0.xyz += od1.xyz;
        od1 = spc;
    }
    if (specular && (lc & (1 << 17)) == 0) od1.w = 1.0;
}

float c01(float f) { return isnan(f) ? 1.0 : clamp(f, 0.0, 1.0); }

void main() {
    uint vi = uint(gl_VertexIndex);
    vec4 pos = fetch(0, vi);
    vec4 dif = fetch(3, vi), spc = fetch(4, vi);
    vec4 t[4] = vec4[4](fetch(9, vi), fetch(10, vi), fetch(11, vi), fetch(12, vi));
    vec4 d0 = dif, d1 = spc;
    float fog = 1.0;
    int sk = skin();
    int count = sk == 1 || sk == 2 ? 2 : sk == 3 || sk == 4 ? 3 : sk == 5 || sk == 6 ? 4 : 0;
    bool sum_unity = sk == 1 || sk == 3 || sk == 5;
    bool fog_en = fog_on();
    int fog_gen = ff.flags1.z;
    bool fog_eye = fog_en && (fog_gen == 1 || fog_gen == 2 || fog_gen == 3);
    bool need_eye = lit() || count != 0 || fog_eye || (texgen_on() && ff.flags2.y != 0);
    vec4 tp = vec4(0.0), tn = vec4(0.0);
    if (need_eye) {
        vec4 nrm = fetch(2, vi);
        vec4 n4 = vec4(nrm.xyz, 0.0);
        if (count == 0) {
            tp = mulm(pos, ff.mv[0], ff.mv[1], ff.mv[2], ff.mv[3]);
            tn = mulm(n4, ff.imv[0], ff.imv[1], ff.imv[2], ff.imv[3]);
        } else {
            vec4 wv = fetch(1, vi);
            float rest = 1.0;
            for (int i = 0; i < count; ++i) {
                float w;
                if (sum_unity && i + 1 == count) {
                    w = rest;
                } else {
                    w = wv[i];
                    rest -= w;
                }
                int b = 4 * i;
                tp += mulm(pos, ff.mv[b], ff.mv[b + 1], ff.mv[b + 2], ff.mv[b + 3]) * w;
                tn.xyz += mulm(n4, ff.imv[b], ff.imv[b + 1], ff.imv[b + 2], ff.imv[b + 3]).xyz * w;
            }
        }
        tn.w = 0.0;
        if ((ff.flags0.w & 4) != 0) {
            float l = sqrt(dot(tn.xyz, tn.xyz));
            if (l > 0.0) tn.xyz /= l;
        }
    }
    // Composite matrix and viewport offset (ff_position); with skinning the eye position goes through it.
    vec4 src = count != 0 ? tp : pos;
    vec4 o = mulm(src, ff.composite[0], ff.composite[1], ff.composite[2], ff.composite[3]);
    if (o.w == 0.0) o.w = 1e-20;
    o.x = o.x / o.w + ff.vp_offset.x;
    o.y = o.y / o.w + ff.vp_offset.y;
    o.z = o.z / o.w;
    bool specular = (ff.flags0.w & 2) != 0;
    int lc = ff.flags0.z;
    if (lit()) lighting(dif, spc, tp, tn.xyz, d0, d1);
    else if (specular && (lc & (1 << 17)) == 0) d1.w = 1.0;
    if (need_eye) {
        if (texgen_on() && ff.flags2.y != 0) {
            vec3 u = vec3(0.0, 0.0, 1.0);
            if ((ff.flags0.w & 8) == 0) {
                float l = sqrt(dot(tp.xyz, tp.xyz));
                if (l > 0.0) u = tp.xyz / l;
            }
            float ud = dot(u, tn.xyz);
            vec3 r = u - 2.0 * ud * tn.xyz;
            float rm = sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0));
            float inv_m = rm > 0.0 ? 1.0 / (2.0 * rm) : 0.0;
            for (int s = 0; s < 4; ++s)
                for (int c = 0; c < 4; ++c) {
                    int g = ff.texgen[s][c];
                    if (g == 0x2400) t[s][c] = dot(ff.plane[4 * s + c], tp);
                    else if (g == 0x2401) t[s][c] = dot(ff.plane[4 * s + c], pos);
                    else if (g == 0x2402 && c < 2) t[s][c] = r[c] * inv_m + 0.5;
                    else if (g == 0x8512 && c < 3) t[s][c] = r[c];
                    else if (g == 0x8511 && c < 3) t[s][c] = tn[c];
                }
        }
        if (fog_en) {
            float d = 0.0;
            vec4 fp = ff.fog_plane;
            if (fog_gen == 1) d = sqrt(dot(tp.xyz, tp.xyz));
            else if (fog_gen == 2) d = dot(fp.xyz, tp.xyz) + fp.w;
            else if (fog_gen == 3) d = abs(dot(fp.xyz, tp.xyz) + fp.w);
            fog = fog_factor(d);
        }
    }
    if (fog_en && !fog_eye) {
        float d = fog_gen == 0 ? clamp(spc.w, 0.0, 1.0) : fetch(5, vi).x;   // specular alpha or the fog coordinate
        fog = fog_factor(d);
    } else if (!fog_en) {
        fog = 1.0;
    }
    if (texgen_on())
        for (int s = 0; s < 4; ++s)
            if ((ff.flags2.x & (1 << s)) != 0) {
                int b = 4 * s;
                t[s] = mulm(t[s], ff.texm[b], ff.texm[b + 1], ff.texm[b + 2], ff.texm[b + 3]);
            }
    // Screen space -> Vulkan clip space (Kelvin::transform: 1/16-pixel truncation, w kept away from 0).
    vec4 p = o;
    p.x = trunc(p.x * 16.0) / 16.0;
    p.y = trunc(p.y * 16.0) / 16.0;
    if (!(abs(p.w) >= 1e-20)) p.w = p.w < 0.0 ? -1e-20 : 1e-20;
    if (isinf(p.w)) p.w = p.w < 0.0 ? -3.4e38 : 3.4e38;
    float sw = ff.viewport.x, sh = ff.viewport.y, zr = ff.viewport.z;
    gl_Position = vec4((2.0 * p.x - sw) / sw * p.w, (2.0 * p.y - sh) / sh * p.w, clamp(p.z / zr, 0.0, 1.0) * p.w, p.w);
    ngb_v0 = vec4(c01(d0.x), c01(d0.y), c01(d0.z), c01(d0.w));
    vec4 v1 = specular ? d1 : vec4(0.0, 0.0, 0.0, 1.0);
    ngb_v1 = vec4(c01(v1.x), c01(v1.y), c01(v1.z), c01(v1.w));
    ngb_uv0 = t[0];
    ngb_uv1 = t[1];
    ngb_uv2 = t[2];
    ngb_uv3 = t[3];
    ngb_fog = c01(fog);
}
