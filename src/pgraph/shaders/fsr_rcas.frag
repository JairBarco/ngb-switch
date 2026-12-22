// SPDX-License-Identifier: GPL-3.0-or-later
// FSR1 RCAS (robust contrast-adaptive sharpening) pass of the compositor: the EASU output sharpened into the target's
// picture rectangle. The filter is AMD FidelityFX FSR1 (amd_fsr1/, MIT, docs/ATTRIBUTION.md); this file only binds it.
#version 450
#extension GL_GOOGLE_include_directive : require
layout(set = 0, binding = 0) uniform sampler2D src;   // the EASU output, read with texelFetch
layout(push_constant) uniform Pc {
    vec4 size;      // unused here (EASU)
    ivec2 origin;   // target pixel of the picture's (0,0)
    float sharp;    // RCAS sharpness in stops: 0 = strongest, each +1 halves it
} pc;
layout(location = 0) out vec4 o_color;

#define A_GPU 1
#define A_GLSL 1
#include "amd_fsr1/ffx_a.h"
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(src, clamp(ivec2(p), ivec2(0), textureSize(src, 0) - 1), 0); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "amd_fsr1/ffx_fsr1.h"

void main() {
    AU4 con;
    FsrRcasCon(con, pc.sharp);
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, AU2(max(ivec2(gl_FragCoord.xy) - pc.origin, ivec2(0))), con);
    o_color = vec4(c, 1.0);
}
