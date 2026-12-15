#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch last-resort fragment shader (ours): an 8-pixel magenta/black checker that makes a draw whose
// shader could not be built visible in captures, instead of silently skipping it. Debug builds only.
layout(location = 0) out vec4 ngb_out;
void main() {
    ivec2 cell = ivec2(gl_FragCoord.xy) / 8;
    float on = float((cell.x + cell.y) & 1);
    ngb_out = vec4(on, 0.0, on, 1.0);
}
