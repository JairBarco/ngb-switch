// SPDX-License-Identifier: GPL-3.0-or-later
// FSR1 EASU (edge-adaptive spatial upsampling) pass of the compositor: the game frame (render size) upscaled to the
// picture size. The filter is AMD FidelityFX FSR1 (amd_fsr1/, MIT, docs/ATTRIBUTION.md); this file only binds it.
// Push constants: the source size and the output size in pixels, and the output pixel of the pass's (0,0).
#version 450
#extension GL_GOOGLE_include_directive : require
layout(set = 0, binding = 0) uniform sampler2D src;   // linear, clamp to edge
layout(push_constant) uniform Pc {
    vec4 size;      // source w, h, output w, h
    ivec2 origin;   // output pixel at the pass's (0,0)
    float sharp;    // unused here (RCAS)
} pc;
layout(location = 0) out vec4 o_color;

#define A_GPU 1
#define A_GLSL 1
#include "amd_fsr1/ffx_a.h"
#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return textureGather(src, p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(src, p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(src, p, 2); }
#include "amd_fsr1/ffx_fsr1.h"

void main() {
    AU4 c0, c1, c2, c3;
    FsrEasuCon(c0, c1, c2, c3, pc.size.x, pc.size.y, pc.size.x, pc.size.y, pc.size.z, pc.size.w);
    AF3 c;
    FsrEasuF(c, AU2(max(ivec2(gl_FragCoord.xy) - pc.origin, ivec2(0))), c0, c1, c2, c3);
    o_color = vec4(c, 1.0);
}
