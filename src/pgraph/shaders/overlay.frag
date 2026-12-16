// SPDX-License-Identifier: GPL-3.0-or-later
// Overlay draw list on the GPU: a glyph pixel is set where the atlas texel is set (the atlas holds the overlay's own
// 8x16 bitmap font, src/overlay/font.cpp); rectangles use the solid slot. Blending (straight alpha) is fixed-function.
#version 450
layout(set = 0, binding = 0) uniform sampler2D atlas;
layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;
layout(location = 0) out vec4 out_color;
void main() {
    if (texelFetch(atlas, ivec2(floor(v_uv)), 0).r < 0.5) discard;
    out_color = v_color;
}
