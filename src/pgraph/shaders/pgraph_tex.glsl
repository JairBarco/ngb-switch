// SPDX-License-Identifier: GPL-3.0-or-later
// Inserted after "#version 450" of src/gfx/shaders/uber_combiner.frag by make_pgraph_frag.sh: t0-t3 become texture
// samples (bindings 1-4) instead of varyings. Push constants per stage: x = mode (0 none, 1 project2d, 4 pass-through),
// yz = coordinate scale (1/size for unnormalised textures; render targets sampled as textures, ADR 0025 amendment 8:
// the texture's share of the surface), w = 1 when a texture is bound, 2 when bound and its alpha reads as 1. alpha: x = alpha test
// function (NV2A/GL low nibble, 7 = always), y = reference 0-255 (slice 2; the test itself is appended by
// make_pgraph_frag.sh after the combiner's main).
layout(location = 2) in vec4 ngb_uv0;
layout(location = 3) in vec4 ngb_uv1;
layout(location = 4) in vec4 ngb_uv2;
layout(location = 5) in vec4 ngb_uv3;
layout(binding = 1) uniform sampler2D ngb_tex0;
layout(binding = 2) uniform sampler2D ngb_tex1;
layout(binding = 3) uniform sampler2D ngb_tex2;
layout(binding = 4) uniform sampler2D ngb_tex3;
layout(push_constant) uniform NgbTexInfo { vec4 info[4]; vec4 alpha; } ngb_ti;
vec4 ngb_sample(int i, sampler2D s, vec4 uv) {
    vec4 inf = ngb_ti.info[i];
    if (inf.x == 4.0) return vec4(clamp(uv.xy, 0.0, 1.0), 0.0, 1.0);
    if (inf.x != 1.0 || inf.w == 0.0) return vec4(0.0, 0.0, 0.0, 1.0);
    vec2 st = uv.w != 0.0 ? uv.xy / uv.w : uv.xy;
    vec4 c = texture(s, st * inf.yz);
    if (inf.w == 2.0) c.a = 1.0;
    return c;
}
#define ngb_in_t0 ngb_sample(0, ngb_tex0, ngb_uv0)
#define ngb_in_t1 ngb_sample(1, ngb_tex1, ngb_uv1)
#define ngb_in_t2 ngb_sample(2, ngb_tex2, ngb_uv2)
#define ngb_in_t3 ngb_sample(3, ngb_tex3, ngb_uv3)
