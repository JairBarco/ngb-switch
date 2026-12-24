#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// deko3d stand-in (dkshim.cpp): a full-target triangle for colour clears with a channel mask (Vulkan's clears have none).
void main() {
    const vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = vec4(p[gl_VertexIndex], 0.0, 1.0);
}
