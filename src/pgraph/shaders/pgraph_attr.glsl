// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch: the guest's raw vertex attributes, shared by the FF and VP uber vertex shaders (ADR 0028; included with
// GL_GOOGLE_include_directive). The vertex ring is bound as a storage buffer (binding 5) and the per-draw attribute
// layout as a UBO (binding 6; NvFfDraw/NvVpDraw in src/gfx/nv_renderer.hpp). The includer defines ngb_inline(i), the
// attribute's inline value when it has no array.
layout(std140, set = 0, binding = 6) uniform NgbFfDraw { uvec4 attr[8]; } fd;
layout(std430, set = 0, binding = 5) readonly buffer NgbVtx { uint vw[]; };

vec4 ngb_inline(int i);

// Byte-addressed reads (attributes need not be 4-byte aligned).
uint rd8(uint a) { return (vw[a >> 2u] >> ((a & 3u) * 8u)) & 0xFFu; }
uint rd32(uint a) {
    uint i = a >> 2u, s = (a & 3u) * 8u;
    uint w0 = vw[i];
    return s == 0u ? w0 : (w0 >> s) | (vw[i + 1u] << (32u - s));
}
uint rd16(uint a) { return (a & 3u) == 3u ? (rd8(a) | (rd8(a + 1u) << 8u)) : (vw[a >> 2u] >> ((a & 3u) * 8u)) & 0xFFFFu; }
float sx(uint x, int bits) {
    int s = int(x << uint(32 - bits)) >> (32 - bits);
    return max(-1.0, float(s) / float((1 << (bits - 1)) - 1));
}

// One attribute (Kelvin decode_attr): 0 D3DCOLOR (B, G, R, A bytes), 1 normalised short, 2 float, 4 unsigned byte,
// 5 short, 6 CMP 11:11:10.
vec4 fetch(int i, uint vi) {
    uvec4 q = fd.attr[i >> 1];
    uint base = (i & 1) == 0 ? q.x : q.z;
    uint desc = (i & 1) == 0 ? q.y : q.w;
    uint count = desc >> 24u;
    if (count == 0u) return ngb_inline(i);
    uint type = (desc >> 16u) & 0xFFu;
    uint a = base + vi * (desc & 0xFFFFu);
    vec4 v = vec4(0.0, 0.0, 0.0, 1.0);
    if (type == 2u) {
        for (uint c = 0u; c < count && c < 4u; ++c) v[c] = uintBitsToFloat(rd32(a + 4u * c));
    } else if (type == 0u) {
        v = vec4(float(rd8(a + 2u)), float(rd8(a + 1u)), float(rd8(a)), float(rd8(a + 3u))) / 255.0;
    } else if (type == 4u) {
        for (uint c = 0u; c < count && c < 4u; ++c) v[c] = float(rd8(a + c)) / 255.0;
    } else if (type == 1u || type == 5u) {
        for (uint c = 0u; c < count && c < 4u; ++c) {
            float s = float(int(rd16(a + 2u * c) << 16u) >> 16);
            v[c] = type == 1u ? max(-1.0, s / 32767.0) : s;
        }
    } else if (type == 6u) {
        uint w = rd32(a);
        v = vec4(sx(w & 0x7FFu, 11), sx((w >> 11u) & 0x7FFu, 11), sx(w >> 22u, 10), 1.0);
    }
    return v;
}
