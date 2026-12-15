// SPDX-License-Identifier: GPL-3.0-or-later
// A tiny interpreter for the GLSL subset our combiner generator emits (test utility, host only).
// It runs the body of `void main()` on scalar/vector values in double precision so the generated text can be
// compared against the CPU reference evaluator without a GPU. Supported: float/vec3/vec4 declarations,
// assignment with write masks, + - * / unary -, <, swizzles (rgba/xyzw), and the calls
// vec3 vec4 max min clamp dot mix step floor mod abs; `if (<expr>) discard;`. Anything else is an error, which
// keeps the generator honest about the subset.
#pragma once
#include <map>
#include <string>

namespace ngbt {

struct GVal {
    int n = 1;  // 1..4 components
    double v[4] = {0, 0, 0, 0};
};

struct GlslRun {
    std::map<std::string, GVal> env;  // inputs and uniforms before; all variables after
    bool discarded = false;
    std::string error;
};

// Executes `main` of `source`. Variables named in `run.env` beforehand act as inputs/uniforms.
bool glsl_mini_run(const std::string& source, GlslRun& run);

}  // namespace ngbt
