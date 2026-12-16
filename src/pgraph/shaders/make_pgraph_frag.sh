#!/bin/sh
# Builds the first-slice fragment shader from the game-independent uber combiner shader (ADR 0025): the varyings
# t0-t3 are replaced by texture samples (pgraph_tex.glsl). Usage: make_pgraph_frag.sh <uber_combiner.frag> <pgraph_tex.glsl> <out.frag>
set -eu
uber=$1 tex=$2 out=$3
{
  head -n 1 "$uber"
  cat "$tex"
  tail -n +2 "$uber" | grep -v -E 'in vec4 ngb_in_t[0-3];'
} > "$out"
grep -q 'ngb_sample' "$out"
