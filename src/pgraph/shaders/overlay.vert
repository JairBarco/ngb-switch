// SPDX-License-Identifier: GPL-3.0-or-later
// Overlay draw list on the GPU (src/pgraph/vk_compositor.cpp): one quad per rectangle or glyph, in output pixels.
#version 450
layout(location = 0) in vec2 in_pos;    // pixels, top-left origin
layout(location = 1) in vec2 in_uv;     // font atlas texels
layout(location = 2) in vec4 in_color;  // straight alpha
layout(push_constant) uniform Pc { vec2 inv_extent; } pc;
layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_color;
void main() {
    v_uv = in_uv;
    v_color = in_color;
    gl_Position = vec4(in_pos * pc.inv_extent * 2.0 - 1.0, 0.0, 1.0);
}
