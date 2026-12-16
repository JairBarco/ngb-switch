#!/bin/sh
# Builds the first-slice fragment shader from the game-independent uber combiner shader (ADR 0025): the varyings
# t0-t3 are replaced by texture samples (pgraph_tex.glsl), and the combiner's main() is wrapped so the alpha test
# (xemu psh.c: compare round(alpha * 255) with the reference, discard on failure; read for facts) runs after it. Usage: make_pgraph_frag.sh <uber_combiner.frag> <pgraph_tex.glsl> <out.frag>
set -eu
uber=$1 tex=$2 out=$3
{
  head -n 1 "$uber"
  cat "$tex"
  tail -n +2 "$uber" | grep -v -E 'in vec4 ngb_in_t[0-3];' | sed 's/^void main()/void ngb_uber_main()/'
  cat <<'EOF'
void main() {
    ngb_uber_main();
    int f = int(ngb_ti.alpha.x);
    if (f != 7) {
        int a = int(round(clamp(ngb_out.a, 0.0, 1.0) * 255.0)), r = int(ngb_ti.alpha.y);
        bool pass = f == 1 ? a < r : f == 2 ? a == r : f == 3 ? a <= r : f == 4 ? a > r : f == 5 ? a != r : f == 6 ? a >= r : false;
        if (!pass) discard;
    }
}
EOF
} > "$out"
grep -q 'ngb_sample' "$out"
grep -q 'void ngb_uber_main()' "$out"
