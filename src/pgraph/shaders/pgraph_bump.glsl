// Bump-env twin of the uber fragment shader (make_pgraph_bump_frag.sh inserts this after the combiner's UBO of the
// generated pgraph.frag; only draws with a BUMPENVMAP / BUMPENVMAP_LUMINANCE stage use it, NGB_PGRAPH_BUMPMAP=1, so
// every other pipeline keeps the SPIR-V of pgraph.frag / pgraph_spec.frag unchanged). A bump stage i (1-3) takes
// du, dv = b, g of an earlier stage's result (signed texels: SZ_G8B8 is sampled as SNORM; other sources have their
// bytes reinterpreted as two's complement) and samples its own texture at its (s, t) plus the bump matrix times
// (du, dv): ngb_bump[2 (i - 1)] = m00 m01 m10 m11, offset = (m00 du + m10 dv, m01 du + m11 dv). The luminance variant
// scales rgb by clamp(r * scale + offset). ngb_bump[2 (i - 1) + 1] = scale, offset, input stage, flags (0 = not a
// bump stage, 1 = bump, 2 = bump with luminance, + 4 when the source is unsigned). The push constants name a bump
// stage as project2d, so ngb_sample does the lookup. The combiner reads t0-t3 in order: an earlier stage's result is
// in ngb_res when a later stage needs it.
vec4 ngb_res[3];
vec4 ngb_bump_sample(int i, sampler2D s, vec4 uv) {
    vec4 c;
    int f = 0;
    if (i > 0) f = int(ngb_bump[2 * (i - 1) + 1].w);
    if ((f & 3) == 0) {
        c = ngb_sample(i, s, uv);
    } else {
        vec4 m = ngb_bump[2 * (i - 1)], l = ngb_bump[2 * (i - 1) + 1];
        vec4 src = ngb_res[min(int(l.z), i - 1)];
        vec2 d = src.bg;
        if ((f & 4) != 0) {
            d = floor(clamp(d, 0.0, 1.0) * 255.0 + 0.5);
            d = max((d - 256.0 * step(128.0, d)) / 127.0, -1.0);
        }
        c = ngb_sample(i, s, vec4(uv.xy + vec2(m.x * d.x + m.z * d.y, m.y * d.x + m.w * d.y), 0.0, 0.0));
        if ((f & 3) == 2) c.rgb *= clamp(src.r * l.x + l.y, 0.0, 1.0);
    }
    if (i < 3) ngb_res[i] = c;
    return c;
}
#define ngb_in_t0 ngb_bump_sample(0, ngb_tex0, ngb_uv0)
#define ngb_in_t1 ngb_bump_sample(1, ngb_tex1, ngb_uv1)
#define ngb_in_t2 ngb_bump_sample(2, ngb_tex2, ngb_uv2)
#define ngb_in_t3 ngb_bump_sample(3, ngb_tex3, ngb_uv3)
