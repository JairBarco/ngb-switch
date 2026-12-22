// SPDX-License-Identifier: GPL-3.0-or-later
// FSR1 passes of the compositor (src/pgraph/vk_compositor.cpp): one triangle over the viewport, no vertex buffer.
#version 450
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
