#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the bump-env twin of the Vulkan renderer's uber fragment shader from the generated pgraph.frag
# (make_pgraph_frag.sh, which this script does not change: the SPIR-V of pgraph.frag and pgraph_spec.frag is what the
# shipped pipeline seed is keyed by). The twin has a bump-env block appended to the combiner's UBO (ngb_bump, filled by
# the renderer after the pack_uber_state words) and reads t0-t3 through ngb_bump_sample (pgraph_bump.glsl).
# Usage: make_pgraph_bump_frag.sh <pgraph.frag> <pgraph_bump.glsl> <out.frag>
set -eu
base=$1 bump=$2 out=$3
awk -v bump="$bump" '
  /^#define ngb_in_t[0-3] / { next }
  /^    vec4 fog_color;$/ { print; print "    vec4 ngb_bump[6];  // pgraph_bump.glsl: stages 1-3: bump matrix, then (scale, offset, input stage, flags)"; next }
  /^layout\(location = 0\) out vec4 ngb_out;$/ { while ((getline l < bump) > 0) print l; print; next }
  { print }' "$base" > "$out"
grep -q 'vec4 ngb_bump\[6\];' "$out"
grep -q 'ngb_bump_sample(3, ngb_tex3, ngb_uv3)' "$out"
! grep -q 'define ngb_in_t0 ngb_sample' "$out"
