// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: register-combiner -> GLSL 4.50 generator (RENDERER.md §6.2) and the packing helpers for the
// specialized and the uber (fallback) combiner shaders.
//
// Emitted code rules (RENDERER.md §6.2): explicit `layout(binding/location)` on everything (uam and glslang both
// accept it), clamps exactly as the combiner maths, no branches (mux uses mix/step), constants in a UBO so a
// pipeline does not specialize on constant values. The output uses a deliberately small GLSL subset so that the
// host test can execute it with a tiny interpreter (tests/gfx/glsl_mini.*) and compare with the CPU evaluator.
#pragma once
#include "combiner.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::gfx {

enum class TextureSource {
    Varying,  // t0-t3 arrive as interpolated vertex attributes (harness: textures are tested separately)
    Sampler,  // t0-t3 = texture(ngb_tex<i>, ngb_uv<i>.xy) with combined image samplers at bindings 1-4
};

struct GlslOptions {
    TextureSource textures = TextureSource::Varying;
    bool alpha_test = false;      // discard if quantized alpha fails `alpha_ref` (NV2A compares 8-bit integers)
    int alpha_func = 7;           // D3DCMP-style: 1 never, 2 less, 3 equal, 4 lessequal, 5 greater, 6 notequal, 7 greaterequal, 8 always
};

constexpr const char* kCombinerGlslVersion = "ngb-combiner-glsl 1";

// Fragment shader source. Inputs (locations): 0 v0, 1 v1, 2-5 t0-t3 (Varying) or uv0-uv3 (Sampler), 6 fog factor.
// UBO binding 0 `NgbCombinerConsts`: s0..s7 c0/c1, final c0/c1, fog colour, alpha ref (see pack_constants).
std::string generate_combiner_glsl(const CombinerConfig& cfg, const GlslOptions& opt = {});

// std140 contents of `NgbCombinerConsts`: 8 * 2 + 2 + 1 vec4, then vec4(alpha_ref / 255, 0, 0, 0).
constexpr std::size_t kCombinerConstFloats = (8 * 2 + 2 + 1 + 1) * 4;
std::vector<float> pack_constants(const CombinerConfig& cfg, const Vec4& fog_color, int alpha_ref = 0);

// Uber (fallback) shader state: the whole configuration as data in one std140 UBO, interpreted by
// src/gfx/shaders/uber_combiner.frag. Layout (each line one std140 slot of 16 bytes):
//   ivec4 header            : num_stages, mux_msb, final flags (bit0 clamp_sum, bit1 inv_v1, bit2 inv_r0), 0
//   per stage s (8 stages)  : ivec4 rgb_in, ivec4 alpha_in, ivec4 rgb_out, ivec4 alpha_out, vec4 c0, vec4 c1
//   ivec4 fin_abcd, ivec4 fin_efg_, vec4 fin_c0, vec4 fin_c1, vec4 fog_color
// Input word: reg | map << 4 | chan << 8. Output word x/y/z = ab/cd/sum register (14 = discard),
// w = outmap | ab_dot << 4 | cd_dot << 5 | mux << 6 | ab_b2a << 7 | cd_b2a << 8.
constexpr std::size_t kUberWords = 4 + 8 * 6 * 4 + 5 * 4;
std::vector<std::uint32_t> pack_uber_state(const CombinerConfig& cfg, const Vec4& fog_color);
// Same, into *out (cleared first; its capacity is reused: no allocation per draw).
void pack_uber_state(const CombinerConfig& cfg, const Vec4& fog_color, std::vector<std::uint32_t>* out);
std::uint32_t pack_input_word(const Input& in);

// Specialisation constants of the specialised combiner shader (ADR 0028 option 4; ids in
// src/pgraph/shaders/make_spec_combiner.sh): the configuration words of pack_uber_state without the per-draw constants
// (c0/c1, fog colour), with the stages beyond num_stages zeroed so equivalent states share one pipeline.
constexpr std::size_t kSpecConstants = 3 + 8 * 16 + 7;
using SpecConstants = std::array<std::int32_t, kSpecConstants>;
// From the words pack_uber_state wrote.
void pack_spec_constants(const std::vector<std::uint32_t>& uber_words, SpecConstants* out);

}  // namespace ngb::gfx
