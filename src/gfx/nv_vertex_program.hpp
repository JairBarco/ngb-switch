// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: NV2A transform ("vertex") program interpreter on the CPU, plus the fixed-function position path
// without lighting. First renderer slice (ADR 0025); the CPU form is the reference for a later GPU translation.
//
// Facts from xemu hw/xbox/nv2a/pgraph/glsl/vsh-prog.c and vsh.c, vsh-ff.c, pgraph/vsh_regs.h at 9896f073e739
// (LGPL-2.1-or-later, read for facts only, no code copied; docs/ATTRIBUTION.md) and the NV_vertex_program1_1
// specification (https://registry.khronos.org/OpenGL/extensions/NV/NV_vertex_program1_1.txt). Single source: (1);
// unverified on hardware: (U).
// - An instruction is 4 words (word 0 unused). Field positions: vsh-prog.c field table (1).
// - MAC and ILU may be paired; a paired ILU writes R1, a paired MAC never writes R1 (1).
// - The output register write takes the MAC or the ILU result (OUT_MUX); R12 reads back oPos (1).
// - 192 constants; inputs v0-v15; outputs oPos, oD0, oD1, oFog, oPts, oB0, oB1, oT0-oT3 (1).
// - Output positions are in screen space (pixels, before the w divide); the renderer converts to clip space (1).
#pragma once
#include <array>
#include <cstdint>

namespace ngb::gfx {

struct Vec4f {
    float x = 0, y = 0, z = 0, w = 0;
};

constexpr int kVpMaxInstructions = 136;  // NV2A_MAX_TRANSFORM_PROGRAM_LENGTH in xemu (1)
constexpr int kVpConstants = 192;
constexpr int kVpInputs = 16;

// Vertex attribute slots as Xbox D3D uses them (xemu NV2A_VERTEX_ATTR_*, (1)).
enum VertexAttr : int {
    kAttrPosition = 0, kAttrWeight = 1, kAttrNormal = 2, kAttrDiffuse = 3, kAttrSpecular = 4, kAttrFog = 5,
    kAttrPointSize = 6, kAttrBackDiffuse = 7, kAttrBackSpecular = 8, kAttrTex0 = 9, kAttrTex1 = 10, kAttrTex2 = 11,
    kAttrTex3 = 12
};

// Output registers (vsh-prog.c out_reg_name, (1)).
enum VpOut : int { kOutPos = 0, kOutD0 = 3, kOutD1 = 4, kOutFog = 5, kOutPts = 6, kOutB0 = 7, kOutB1 = 8, kOutT0 = 9 };

struct VpOutputs {
    std::array<Vec4f, 16> o{};  // indexed by VpOut
};

struct VpStats {
    std::uint64_t vertices = 0, instructions = 0;
    std::uint64_t const_writes = 0;   // instructions writing a constant (OUT_ORB = C): not supported, skipped
    std::uint64_t no_final = 0;       // runs that reached the end of program memory without a FINAL flag
    std::uint64_t rel_oob = 0;        // relative constant reads c[a0 + n] outside 0..191 (read as 0, as on the GPU path)
};

// Runs `program` (4 words per instruction, starting at `start`) for one vertex. Constants are read-only here.
void vp_run(const std::array<std::array<std::uint32_t, 4>, kVpMaxInstructions>& program, int start,
            const std::array<Vec4f, kVpConstants>& constants, const std::array<Vec4f, kVpInputs>& inputs,
            VpOutputs* out, VpStats* stats);

// Disassembly of one instruction in the vsh-prog.c spelling (tests and local logs only).
const char* vp_mac_name(int op);
const char* vp_ilu_name(int op);

// Instruction encoder for synthetic tests (field layout above). Register file: 1 = R, 2 = v, 3 = c.
struct VpSrc {
    int mux = 0, reg = 0;          // 0 unused, R index (mux 1), input index (mux 2) or constant index (mux 3)
    std::uint8_t swz[4] = {0, 1, 2, 3};
    bool neg = false;
};
struct VpInstr {
    int mac = 0, ilu = 0;
    VpSrc a, b, c;
    int out_r = 0, mac_mask = 0, ilu_mask = 0;  // masks: bit 3 = x .. bit 0 = w
    int out_o = 0, o_mask = 0;                   // output register and its mask
    bool o_from_ilu = false, final = false, a0x = false;
};
std::array<std::uint32_t, 4> vp_encode(const VpInstr& in);

// Fixed-function position (no lighting): oPos = position x composite (rows c[0..3]); xy /= w; xy += viewport offset
// (c[59]); z stays z / w as depth (vsh-ff.c, (1)). Returns screen-space x, y, z (depth) and w.
Vec4f ff_position(const std::array<Vec4f, kVpConstants>& constants, const Vec4f& position);

}  // namespace ngb::gfx
