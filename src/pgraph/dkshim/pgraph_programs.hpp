// SPDX-License-Identifier: GPL-3.0-or-later
// The NV2A renderer's programs for the host deko3d stand-in: the SPIR-V of the GLSL that scripts/gen-pgraph-dksh.sh
// compiles to DKSH for the console, under the names the stand-in DKSH headers (scripts/gen-dkshim-dksh.py) carry.
// Renderer glue, not part of the stand-in itself (dkshim.hpp).
#pragma once

namespace ngb::dkshim {

// Registers pgraph.vert, pgraph.frag, pgraph_spec.frag, pgraph_bump.frag, pgraph_ff.vert, pgraph_vp.vert and the FSR1
// passes fsr.vert, fsr_easu.frag, fsr_rcas.frag. The
// push-constant block of the fragment shaders is uniform slot 15 on deko3d (glsl_vk_to_dk.py --pc-binding 15).
void register_pgraph_programs();

}  // namespace ngb::dkshim
