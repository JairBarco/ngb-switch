// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: NV2A register-combiner model, CPU reference evaluator, text form and random generator.
//
// Written by us from public documentation (facts only; no code copied):
// - OpenGL NV_register_combiners and NV_register_combiners2 specifications (Khronos registry):
//   https://registry.khronos.org/OpenGL/extensions/NV/NV_register_combiners.txt (input mappings, table .4;
//   general stage computations gcc1-6 and output clamp to [-1,1]; mux "spare0 alpha < 0.5 ? AB : CD" per the
//   2000-08-11 correction; final combiner A*B + (1-A)*C + D with E*F and spare0+secondary pseudo-registers;
//   register table .1; per-stage constants from NV_register_combiners2).
// - NV2A-specific extensions read (not copied) in xemu's hw/xbox/nv2a/pgraph/glsl/psh.c (GPL-2.0-or-later at
//   commit 9896f073e739): output mappings BIAS / SHIFTLEFT_1 / SHIFTLEFT_1_BIAS / SHIFTLEFT_2 / SHIFTRIGHT_1,
//   mux on the MSB or LSB of r0.a, AB/CD blue-to-alpha, and the final combiner's optional complement of v1 / r0
//   in the v1+r0 sum. See docs/ATTRIBUTION.md, task GFX.
//
// Names follow the Xbox D3D pixel-shader registers: v0 = primary (diffuse), v1 = secondary (specular),
// t0-t3 = textures, r0 = spare0, r1 = spare1, c0/c1 = constants, fog = fog colour (rgb) + fog factor (alpha).
//
// Choices we made where the sources do not settle a detail (each is "unverified on hardware"):
// - Evaluation in float with no intermediate quantisation (NV2A's internal precision is not documented publicly).
// - Undefined initial values are defined: r0.rgb = 0, r1 = 0, v1.a as supplied.
// - A stage may not write the sum output when a dot product is selected (spec versions disagree).
// - Blue-to-alpha may not target a register whose alpha the alpha portion also writes in that stage.
// - Mux LSB tests bit 0 of round(clamp(r0.a, 0, 1) * 255) (xemu truncates instead).
#pragma once
#include <array>
#include <cstdint>
#include <string>

namespace ngb::gfx {

class Rng;

struct Vec4 {
    double r = 0, g = 0, b = 0, a = 0;
};

enum class Reg : std::uint8_t { Zero, C0, C1, Fog, V0, V1, T0, T1, T2, T3, R0, R1, EF, V1R0, Discard };
enum class Map : std::uint8_t {
    UnsignedIdentity, UnsignedInvert, ExpandNormal, ExpandNegate, HalfBiasNormal, HalfBiasNegate, SignedIdentity, SignedNegate
};
enum class Chan : std::uint8_t { Rgb, Alpha, Blue };
enum class OutMap : std::uint8_t { Identity, Bias, Shl1, Shl1Bias, Shl2, Shr1 };

struct Input {
    Reg reg = Reg::Zero;
    Map map = Map::UnsignedIdentity;
    Chan chan = Chan::Rgb;
};

struct PortionOut {
    Reg ab = Reg::Discard, cd = Reg::Discard, sum = Reg::Discard;
    OutMap map = OutMap::Identity;
    bool ab_dot = false, cd_dot = false;  // RGB portion only
    bool mux = false;                     // sum output is "AB or CD" selected by r0.a
    bool ab_blue_to_alpha = false, cd_blue_to_alpha = false;  // RGB portion only (NV2A)
};

struct Portion {
    Input a, b, c, d;
    PortionOut out;
};

struct Stage {
    Portion rgb, alpha;
    Vec4 c0, c1;  // per-stage constants (NV_register_combiners2 / NV2A)
};

struct FinalStage {
    Input a, b, c, d, e, f, g;
    bool clamp_sum = true;  // clamp v1 + r0 to [0, 1]
    bool inv_v1 = false, inv_r0 = false;
    Vec4 c0, c1;
};

constexpr int kMaxCombinerStages = 8;

struct CombinerConfig {
    int num_stages = 1;
    std::array<Stage, kMaxCombinerStages> stages{};
    FinalStage fin{};
    bool mux_msb = true;
    CombinerConfig();
};

struct CombinerInputs {
    Vec4 v0, v1;
    Vec4 t[4];
    double fog_factor = 1.0;  // 1 when fog is off
    Vec4 fog_color;
};

const char* reg_name(Reg r);
const char* map_name(Map m);
const char* outmap_name(OutMap m);
// Empty string when the configuration is valid; otherwise the first rule it breaks.
std::string validate(const CombinerConfig& cfg);

// CPU reference evaluator, written directly from the formulas above. The oracle for the GLSL generator.
Vec4 evaluate(const CombinerConfig& cfg, const CombinerInputs& in);

// Text form used by the synthetic scenes (tests/gfx/scenes/*.scene). See docs/architecture/GFX_IMPLEMENTATION_PLAN.md.
std::string to_text(const CombinerConfig& cfg);
// Parses lines of the text form. Unknown lines are an error. Returns "" on success.
std::string parse_combiner_line(const std::string& line, CombinerConfig* cfg);
std::string from_text(const std::string& text, CombinerConfig* cfg);

// A random valid configuration (for differential tests). Deterministic for a given Rng state.
CombinerConfig random_config(Rng& rng, int num_stages);
CombinerInputs random_inputs(Rng& rng);

}  // namespace ngb::gfx
