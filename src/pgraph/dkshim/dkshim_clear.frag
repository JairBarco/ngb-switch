#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
// deko3d stand-in (dkshim.cpp): the clear colour, written through the pipeline's colour mask.
layout(push_constant) uniform Pc { vec4 color; } pc;
layout(location = 0) out vec4 o;
void main() { o = pc.color; }
