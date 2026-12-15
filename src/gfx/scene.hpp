// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: synthetic scene descriptions (data we author, tests/gfx/scenes/*.scene) and the CPU reference
// renderer for simple scenes (RENDERER.md §16.1 "analytic CPU reference"). Skeleton scope: flat-shaded triangles
// in pixel coordinates with per-vertex v0/v1/t0-t3/fog attributes, a scissor, a clear, and a register-combiner or
// D3D fixed-function pixel stage. Texture sampling, depth and blending are later scenes (see the plan doc).
//
// Text format, one directive per line ('#' starts a comment):
//   scene <name>                     desc <free text>
//   size <w> <h>                     clear <r> <g> <b> <a>
//   scissor <x0> <y0> <x1> <y1>      fog_color <r> <g> <b> <a>
//   tolerance <0-255>                max_outliers <n>         scale_check on|off
//   v <x> <y> [v0=r,g,b,a] [v1=...] [t0=...] [t1=...] [t2=...] [t3=...] [fog=f]   (3 per triangle)
//   rect <x0> <y0> <x1> <y1> [same attributes]                                     (two triangles)
//   rc_* lines (combiner text form, combiner.hpp)   rc_random <seed> <stages>
//   ff_stage <i> color <op> <arg1> <arg2> <arg0> alpha <op> <arg1> <arg2> <arg0>
//   ff_tfactor <r> <g> <b> <a>       ff_specular on            ff_fog on
// ff args: diffuse current tex tfactor specular, with optional ":c" (complement) and/or ":a" (alpha replicate).
#pragma once
#include "combiner.hpp"
#include "ff_combiner.hpp"
#include "image.hpp"
#include "render_scale.hpp"

#include <array>
#include <string>
#include <vector>

namespace ngb::gfx {

struct SceneVertex {
    double x = 0, y = 0;
    Vec4 v0, v1;
    Vec4 t[4];
    double fog = 1.0;
};

struct Scene {
    std::string name, desc;
    int w = 64, h = 64;
    Vec4 clear{0, 0, 0, 1};
    IRect scissor{0, 0, 0, 0};  // empty = full target
    Vec4 fog_color;
    int tolerance = 2;          // per-channel, 8-bit units (RENDERER.md §16.1: <= 2/255 for unit scenes)
    std::size_t max_outliers = 0;
    bool scale_check = true;    // 2x render, box-downscaled, must match 1x
    std::vector<std::array<SceneVertex, 3>> tris;
    CombinerConfig combiner;
    bool uses_ff = false;
    FfState ff;
};

std::string parse_scene(const std::string& text, Scene* out);
bool load_scene_file(const std::string& path, Scene* out, std::string* err);

struct RenderOutput {
    Image image;
    std::vector<std::uint8_t> edge_mask;  // 1 = within one pixel of a triangle edge: excluded from comparisons
};
// Renders at an integer scale (positions and scissor scaled with the render_scale rules).
RenderOutput render_reference(const Scene& s, int scale = 1);

// Vertex layout shared with the Vulkan runner: pos.xy, v0, v1, t0-t3, fog = 27 floats.
constexpr int kSceneVertexFloats = 2 + 4 * 6 + 1;
std::vector<float> scene_vertex_buffer(const Scene& s, int scale = 1);
IRect scene_scissor(const Scene& s, int scale = 1);

}  // namespace ngb::gfx
