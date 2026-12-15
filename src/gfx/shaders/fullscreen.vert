#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch full-screen triangle (ours): three vertices from gl_VertexIndex, no vertex buffer.
layout(location = 0) out vec2 ngb_uv;
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    ngb_uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
