#!/bin/sh
# Compiles the first renderer slice's shaders (ADR 0025; our own GLSL in src/pgraph/shaders and src/gfx/shaders) into
# the SPIR-V headers src/pgraph/vk_renderer.cpp and vk_compositor.cpp include, for the Switch game build with Vulkan
# (make APP=ngb-switch NGB_GEN_DIR=... NGB_VULKAN=1 NGB_SPV_DIR=<out>). Same steps as src/pgraph/Makefile. `tools/ngb build` runs it inside the NXVK image, which carries a pinned glslang
# (docker/Dockerfile, PINNED_GLSLANG in tools/ngbtool/switchbuild.py); on a host it needs that same version for identical SPIR-V.
# Usage: scripts/gen-pgraph-spv.sh <out-dir> [repo-or-staged-tree]     needs glslangValidator (or GLSLANG=<path>)
# The output is generated, never committed.
set -eu
out=${1:?usage: gen-pgraph-spv.sh <out-dir> [tree]}
tree=${2:-$(cd "$(dirname "$0")/.." && pwd)}
glslang=${GLSLANG:-glslangValidator}
command -v "$glslang" >/dev/null 2>&1 || { echo "gen-pgraph-spv: $glslang not found (use the NXVK image, or install glslang 16.7.0)" >&2; exit 3; }
mkdir -p "$out"
sh "$tree/src/pgraph/shaders/make_pgraph_frag.sh" "$tree/src/gfx/shaders/uber_combiner.frag" \
  "$tree/src/pgraph/shaders/pgraph_tex.glsl" "$out/pgraph.frag"
"$glslang" -V --quiet --vn kPgraphFragSpv -o "$out/pgraph_frag_spv.h" "$out/pgraph.frag"
"$glslang" -V --quiet --vn kPgraphVertSpv -o "$out/pgraph_vert_spv.h" "$tree/src/pgraph/shaders/pgraph.vert"
# Fixed-function uber vertex shader (ADR 0028).
"$glslang" -V --quiet --vn kPgraphFfVertSpv -o "$out/pgraph_ff_vert_spv.h" "$tree/src/pgraph/shaders/pgraph_ff.vert"
# Vertex-program uber vertex shader (ADR 0028 amendment 4); both include pgraph_attr.glsl from their directory.
"$glslang" -V --quiet --vn kPgraphVpVertSpv -o "$out/pgraph_vp_vert_spv.h" "$tree/src/pgraph/shaders/pgraph_vp.vert"
# Specialised combiner (ADR 0028 option 4).
sh "$tree/src/pgraph/shaders/make_spec_combiner.sh" "$tree/src/gfx/shaders/uber_combiner.frag" "$out/spec_combiner.frag"
sh "$tree/src/pgraph/shaders/make_pgraph_frag.sh" "$out/spec_combiner.frag" "$tree/src/pgraph/shaders/pgraph_tex.glsl" \
  "$out/pgraph_spec.frag"
"$glslang" -V --quiet --vn kPgraphSpecFragSpv -o "$out/pgraph_spec_frag_spv.h" "$out/pgraph_spec.frag"
# Bump-env twin of the uber fragment shader (NGB_PGRAPH_BUMPMAP=1; pgraph.frag and pgraph_spec.frag stay as they are).
sh "$tree/src/pgraph/shaders/make_pgraph_bump_frag.sh" "$out/pgraph.frag" "$tree/src/pgraph/shaders/pgraph_bump.glsl" \
  "$out/pgraph_bump.frag"
"$glslang" -V --quiet --vn kPgraphBumpFragSpv -o "$out/pgraph_bump_frag_spv.h" "$out/pgraph_bump.frag"
# Zero-copy present: the overlay drawn on the GPU (src/pgraph/vk_compositor.cpp).
"$glslang" -V --quiet --vn kOverlayVertSpv -o "$out/overlay_vert_spv.h" "$tree/src/pgraph/shaders/overlay.vert"
"$glslang" -V --quiet --vn kOverlayFragSpv -o "$out/overlay_frag_spv.h" "$tree/src/pgraph/shaders/overlay.frag"
# Optional FSR1 upscaler of the compositor (Performance preset, Settings "Upscaling"); the fragment shaders include the
# vendored AMD FidelityFX FSR1 headers from src/pgraph/shaders/amd_fsr1 (MIT, docs/ATTRIBUTION.md).
"$glslang" -V --quiet --vn kFsrVertSpv -o "$out/fsr_vert_spv.h" "$tree/src/pgraph/shaders/fsr.vert"
"$glslang" -V --quiet --vn kFsrEasuFragSpv -o "$out/fsr_easu_frag_spv.h" "$tree/src/pgraph/shaders/fsr_easu.frag"
"$glslang" -V --quiet --vn kFsrRcasFragSpv -o "$out/fsr_rcas_frag_spv.h" "$tree/src/pgraph/shaders/fsr_rcas.frag"
test -s "$out/pgraph_frag_spv.h" && test -s "$out/pgraph_vert_spv.h" && test -s "$out/pgraph_ff_vert_spv.h" && test -s "$out/pgraph_vp_vert_spv.h" && test -s "$out/pgraph_spec_frag_spv.h" && test -s "$out/pgraph_bump_frag_spv.h" && test -s "$out/overlay_vert_spv.h" && \
  test -s "$out/overlay_frag_spv.h" && test -s "$out/fsr_vert_spv.h" && test -s "$out/fsr_easu_frag_spv.h" && \
  test -s "$out/fsr_rcas_frag_spv.h"
