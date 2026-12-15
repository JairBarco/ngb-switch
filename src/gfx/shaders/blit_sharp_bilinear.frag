#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch present-path upscale filter (ours), RENDERER.md §15 "sharp bilinear": nearest-neighbour prescale by
// the integer part of the scale, then bilinear for the fractional remainder. Implemented by moving the sample
// position inside each source texel so that bilinear filtering only blends across the last output pixel of a
// texel. `scale` = output size / source size (per axis, >= 1). Sampler: linear, clamp to edge.
layout(location = 0) in vec2 ngb_uv;
layout(binding = 0) uniform sampler2D ngb_src;
layout(push_constant) uniform NgbBlitPush {
    vec2 src_size;
    vec2 scale;
} pc;
layout(location = 0) out vec4 ngb_out;
void main() {
    vec2 texel = ngb_uv * pc.src_size;
    vec2 base = floor(texel);
    vec2 d = texel - base - 0.5;  // distance from the texel centre, -0.5..0.5
    vec2 prescale = max(floor(pc.scale), vec2(1.0));
    // Plateau of half-width r around the centre samples the centre (nearest); the remaining 0.5/prescale at each
    // side ramps linearly to the texel edge, where bilinear blends the two neighbours 50/50. Continuous across
    // texel borders.
    vec2 r = 0.5 - 0.5 / prescale;
    vec2 f = (d - clamp(d, -r, r)) * prescale + 0.5;
    vec2 uv = (base + f) / pc.src_size;
    ngb_out = texture(ngb_src, uv);
}
