#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch synthetic-scene harness vertex shader (ours). Positions arrive in target pixels (y down, origin at
// the top-left corner, like Vulkan framebuffer coordinates) and are mapped to clip space with w = 1, so
// attribute interpolation is linear in screen space, exactly like the CPU reference rasterizer.
layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec4 in_v0;
layout(location = 2) in vec4 in_v1;
layout(location = 3) in vec4 in_t0;
layout(location = 4) in vec4 in_t1;
layout(location = 5) in vec4 in_t2;
layout(location = 6) in vec4 in_t3;
layout(location = 7) in float in_fog;
layout(push_constant) uniform NgbHarnessPush {
    vec2 target_size;
} pc;
layout(location = 0) out vec4 ngb_v0;
layout(location = 1) out vec4 ngb_v1;
layout(location = 2) out vec4 ngb_t0;
layout(location = 3) out vec4 ngb_t1;
layout(location = 4) out vec4 ngb_t2;
layout(location = 5) out vec4 ngb_t3;
layout(location = 6) out float ngb_fog;
void main() {
    gl_Position = vec4(in_pos / pc.target_size * 2.0 - 1.0, 0.0, 1.0);
    ngb_v0 = in_v0;
    ngb_v1 = in_v1;
    ngb_t0 = in_t0;
    ngb_t1 = in_t1;
    ngb_t2 = in_t2;
    ngb_t3 = in_t3;
    ngb_fog = in_fog;
}
