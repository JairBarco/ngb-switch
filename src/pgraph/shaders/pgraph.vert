#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch first renderer slice (ADR 0025): vertices arrive already transformed on the CPU (Vulkan clip space,
// gfx::NvVertex layout), so this only forwards the combiner inputs.
layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_v0;
layout(location = 2) in vec4 in_v1;
layout(location = 3) in vec4 in_t0;
layout(location = 4) in vec4 in_t1;
layout(location = 5) in vec4 in_t2;
layout(location = 6) in vec4 in_t3;
layout(location = 7) in float in_fog;
layout(location = 0) out vec4 ngb_v0;
layout(location = 1) out vec4 ngb_v1;
layout(location = 2) out vec4 ngb_uv0;
layout(location = 3) out vec4 ngb_uv1;
layout(location = 4) out vec4 ngb_uv2;
layout(location = 5) out vec4 ngb_uv3;
layout(location = 6) out float ngb_fog;
void main() {
    gl_Position = in_pos;
    ngb_v0 = in_v0;
    ngb_v1 = in_v1;
    ngb_uv0 = in_t0;
    ngb_uv1 = in_t1;
    ngb_uv2 = in_t2;
    ngb_uv3 = in_t3;
    ngb_fog = in_fog;
}
