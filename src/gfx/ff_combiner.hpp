// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: Direct3D 8 fixed-function texture stages (D3DTOP chain) -> register-combiner configuration,
// plus an independent CPU reference of the D3D semantics.
//
// Source of the semantics: Microsoft's public D3DTEXTUREOP documentation
// (https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dtextureop, read 2026-12-15; the D3D8 enum has the
// same operations). Our readings where that page is ambiguous (unverified against the Xbox runtime):
// - MULTIPLYADD = arg0 + arg1 * arg2 and LERP = arg0 * arg1 + (1 - arg0) * arg2, arg0 = D3DTSS_COLORARG0/ALPHAARG0.
// - DOTPRODUCT3 = saturate(4 * sum((arg1 - 0.5) * (arg2 - 0.5))) (signed inputs), written to rgb and, as a colour
//   op, to alpha as well ("replicate the sum to all color channels, including alpha").
// - Every stage result is saturated to [0, 1]; ALPHAOP DISABLE with an enabled COLOROP passes current alpha.
// - Specular add (D3DRS_SPECULARENABLE) happens before fog; fog = mix(fog colour, colour, fog factor).
// Our own enum, not the D3D numeric values (the Xbox D3D8 renumbers them).
#pragma once
#include "combiner.hpp"

#include <array>
#include <string>

namespace ngb::gfx {

enum class FfOp {
    Disable, SelectArg1, SelectArg2, Modulate, Modulate2x, Modulate4x, Add, AddSigned, AddSigned2x, Subtract, AddSmooth,
    BlendDiffuseAlpha, BlendTextureAlpha, BlendFactorAlpha, BlendTextureAlphaPm, BlendCurrentAlpha,
    ModulateAlphaAddColor, ModulateColorAddAlpha, ModulateInvAlphaAddColor, ModulateInvColorAddAlpha,
    DotProduct3, MultiplyAdd, Lerp,
    Premodulate, BumpEnvMap, BumpEnvMapLuminance  // not translated (error)
};
enum class FfSrc { Diffuse, Current, Texture, TFactor, Specular };

struct FfArg {
    FfSrc src = FfSrc::Current;
    bool complement = false;       // D3DTA_COMPLEMENT
    bool alpha_replicate = false;  // D3DTA_ALPHAREPLICATE
};

struct FfStage {
    FfOp color_op = FfOp::Disable, alpha_op = FfOp::Disable;
    FfArg color_arg0, color_arg1{FfSrc::Texture}, color_arg2{FfSrc::Current};
    FfArg alpha_arg0, alpha_arg1{FfSrc::Texture}, alpha_arg2{FfSrc::Current};
};

struct FfState {
    std::array<FfStage, 4> stages;
    Vec4 tfactor;
    bool specular_enable = false;
    bool fog_enable = false;
};

struct FfInputs {
    Vec4 diffuse, specular;
    Vec4 tex[4];
    double fog_factor = 1.0;
    Vec4 fog_color;
};

const char* ff_op_name(FfOp op);
bool ff_op_color_only(FfOp op);

// D3D semantics, evaluated directly (the oracle).
Vec4 ff_reference(const FfState& s, const FfInputs& in);
// Translation to one general combiner stage per enabled D3D stage plus the final combiner. "" on success.
std::string ff_to_combiner(const FfState& s, CombinerConfig* out);
// Inputs for the combiner evaluator / shader matching an FfInputs (v0 = diffuse, v1 = specular, t = tex).
CombinerInputs ff_combiner_inputs(const FfInputs& in);

}  // namespace ngb::gfx
