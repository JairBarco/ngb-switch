// SPDX-License-Identifier: GPL-3.0-or-later
// Inserted after "#version 450" of src/gfx/shaders/uber_combiner.frag by make_pgraph_frag.sh: t0-t3 become texture
// samples (bindings 1-4) instead of varyings. Push constants per stage: x = mode (0 none, 1 project2d, 2 shadow map, 4 pass-through),
// bias.xyzw = the title own mip LOD bias per stage (levels). yz = coordinate scale (1/size for unnormalised textures; render targets sampled as textures, ADR 0025 amendment 8:
// see below), w = 1 when a texture is bound, 2 when bound and its alpha reads as 1. alpha: x = alpha test
// function (NV2A/GL low nibble, 7 = always), y = reference 0-255, z = mip-stage bit mask, w = LOD bias (Q-05) (slice 2; the test itself is appended by
// make_pgraph_frag.sh after the combiner's main).
layout(location = 2) in vec4 ngb_uv0;
layout(location = 3) in vec4 ngb_uv1;
layout(location = 4) in vec4 ngb_uv2;
layout(location = 5) in vec4 ngb_uv3;
layout(binding = 1) uniform sampler2D ngb_tex0;
layout(binding = 2) uniform sampler2D ngb_tex1;
layout(binding = 3) uniform sampler2D ngb_tex2;
layout(binding = 4) uniform sampler2D ngb_tex3;
// Render-to-texture stages (w = 100 + flags: 1 alpha reads 1, 2/4 repeat u/v, 8/16 mirror u/v): yz take the
// coordinates to texture space, rt holds the region of the target the texture covers (x, y per stage).
layout(push_constant) uniform NgbTexInfo { vec4 info[4]; vec4 alpha; vec4 rt[2]; vec4 bias; } ngb_ti;
float ngb_wrap(float t, int rep, int mir) {
    if (rep != 0) return fract(t);
    if (mir != 0) return 1.0 - abs(mod(t, 2.0) - 1.0);
    return clamp(t, 0.0, 1.0);
}
// Shadow maps (x = 2, NGB_PGRAPH_SHADOWS=map; w = 200 + compare function + 8 when filtered): the NV2A compares the
// depth texel with the reference, `texel OP ref` (gfx::nv_shadow_compare, the reverse of a Vulkan compare sampler), and
// a filtered stage blends the four 0/1 results bilinearly (gfx::nv_shadow_lookup). Texels are fetched (no filtering
// of depth formats needed); w < 200 (no zeta image) reads lit.
float ngb_shadow_cmp(int f, float d, float r) {
    bool p = f == 1 ? d < r : f == 2 ? d == r : f == 3 ? d <= r : f == 4 ? d > r : f == 5 ? d != r : f == 6 ? d >= r : f == 7;
    return p ? 1.0 : 0.0;
}
float ngb_shadow_at(sampler2D s, ivec2 c, ivec2 n, int f, float r) {
    return ngb_shadow_cmp(f, texelFetch(s, clamp(c, ivec2(0), n - 1), 0).r, r);
}
vec4 ngb_shadow(int i, sampler2D s, vec4 uv, vec4 inf) {
    if (inf.w < 200.0) return vec4(1.0);
    int f = int(inf.w) - 200;
    vec3 p = uv.w != 0.0 ? uv.xyz / uv.w : uv.xyz;
    vec4 rr = ngb_ti.rt[i / 2];
    vec2 region = (i % 2) == 0 ? rr.xy : rr.zw;
    vec2 t = clamp(p.xy * inf.yz, 0.0, 1.0) * region;
    float ref = p.z * ngb_ti.bias[i];
    ivec2 n = textureSize(s, 0);
    vec2 c = t * vec2(n);
    if ((f & 8) == 0) return vec4(ngb_shadow_at(s, ivec2(floor(c)), n, f & 7, ref));
    c -= 0.5;
    vec2 c0 = floor(c), fr = c - c0;
    ivec2 i0 = ivec2(c0);
    float a = ngb_shadow_at(s, i0, n, f & 7, ref), b = ngb_shadow_at(s, i0 + ivec2(1, 0), n, f & 7, ref);
    float d = ngb_shadow_at(s, i0 + ivec2(0, 1), n, f & 7, ref), e = ngb_shadow_at(s, i0 + ivec2(1, 1), n, f & 7, ref);
    return vec4(mix(mix(a, b, fr.x), mix(d, e, fr.x), fr.y));
}
vec4 ngb_sample(int i, sampler2D s, vec4 uv) {
    vec4 inf = ngb_ti.info[i];
    if (inf.x == 4.0) return vec4(clamp(uv.xy, 0.0, 1.0), 0.0, 1.0);
    if (inf.x == 2.0) return ngb_shadow(i, s, uv, inf);
    if (inf.x != 1.0 || inf.w == 0.0) return vec4(0.0, 0.0, 0.0, 1.0);
    vec2 st = uv.w != 0.0 ? uv.xy / uv.w : uv.xy;
    if (inf.w >= 100.0) {
        int f = int(inf.w) - 100;
        vec2 t = st * inf.yz;
        t = vec2(ngb_wrap(t.x, f & 2, f & 8), ngb_wrap(t.y, f & 4, f & 16));
        vec4 rr = ngb_ti.rt[i / 2];
        vec2 region = (i % 2) == 0 ? rr.xy : rr.zw;
        vec2 h = 0.5 / vec2(textureSize(s, 0));
        vec4 c = texture(s, clamp(t * region, h, max(region - h, h)));
        if ((f & 1) != 0) c.a = 1.0;
        return c;
    }
    // alpha.z: stages whose texture has mip levels; alpha.w: the texture-detail LOD bias (Q-05), 0 = the game's own LOD.
    float bias = (int(ngb_ti.alpha.z) & (1 << i)) != 0 ? ngb_ti.alpha.w + ngb_ti.bias[i] : 0.0;
    vec4 c = texture(s, st * inf.yz, bias);
    if (inf.w == 2.0) c.a = 1.0;
    return c;
}
#define ngb_in_t0 ngb_sample(0, ngb_tex0, ngb_uv0)
#define ngb_in_t1 ngb_sample(1, ngb_tex1, ngb_uv1)
#define ngb_in_t2 ngb_sample(2, ngb_tex2, ngb_uv2)
#define ngb_in_t3 ngb_sample(3, ngb_tex3, ngb_uv3)
