#!/bin/sh
# Builds the specialised register-combiner fragment shader (ADR 0028 option 4) from the game-independent uber combiner
# (src/gfx/shaders/uber_combiner.frag): the stage configuration the uber shader reads from its UBO (stage count, mux
# select, final-combiner flags, every stage's input and output words, the final combiner's inputs) becomes
# specialisation constants, so a pipeline built for one combiner state folds the register indices and runs only its
# active stages. Per-draw constants (c0/c1 per stage, final c0/c1, fog colour) stay in the same UBO, so the two shaders
# share one descriptor layout and one packing (pack_uber_state). The loop over stages becomes a function called once
# per stage with constant arguments. Output is a fragment shader of the uber shader's form; make_pgraph_frag.sh then
# adds texture sampling and the alpha test as for the uber shader.
# Constant ids: 0 stage count, 1 mux MSB, 2 final flags, 3 + 16 s + k stage s (rgb_in xyzw, alpha_in xyzw, rgb_out
# xyzw, alpha_out xyzw), 131-134 final A-D, 135-137 final E-G (pack_spec_constants in src/gfx/combiner_glsl.hpp).
# Usage: make_spec_combiner.sh <uber_combiner.frag> <out.frag>
set -eu
uber=$1 out=$2
awk '
function sc(n) { return "kNgbSc" n }
function iv(b) { return "ivec4(" sc(b) ", " sc(b + 1) ", " sc(b + 2) ", " sc(b + 3) ")" }
BEGIN { part = 0 }
part == 0 && /^void main\(\) \{/ { part = 1; next }
part == 1 && /^    for \(int s = 0; s < 8; \+\+s\) \{/ { part = 2; next }
part == 2 && /^        if \(s >= hdr\.x\) break;/ { next }
part == 2 && /^    \}$/ { part = 3; next }
part == 0 { head[nh++] = $0; next }
part == 1 { pre[np++] = $0; next }
part == 2 { body[nb++] = $0; next }
part == 3 { post[nq++] = $0; next }
END {
    if (part != 3 || nb == 0) { print "make_spec_combiner: unexpected uber shader layout" > "/dev/stderr"; exit 1 }
    for (i = 0; i < nh; ++i) print head[i]
    print "// Specialisation constants (make_spec_combiner.sh)."
    for (i = 0; i < 138; ++i) print "layout(constant_id = " i ") const int " sc(i) " = 0;"
    print "void ngb_stage(int s, ivec4 ngb_ri, ivec4 ngb_ai, ivec4 ngb_ro, ivec4 ngb_ao) {"
    for (i = 0; i < nb; ++i) {
        l = body[i]
        gsub(/stages\[s\]\.rgb_in/, "ngb_ri", l); gsub(/stages\[s\]\.alpha_in/, "ngb_ai", l)
        gsub(/stages\[s\]\.rgb_out/, "ngb_ro", l); gsub(/stages\[s\]\.alpha_out/, "ngb_ao", l)
        gsub(/hdr\.y/, sc(1), l)
        sub(/^    /, "", l)
        print l
    }
    print "}"
    print "void main() {"
    for (i = 0; i < np; ++i) print pre[i]
    for (s = 0; s < 8; ++s) {
        b = 3 + 16 * s
        print "    if (" sc(0) " > " s ") ngb_stage(" s ", " iv(b) ", " iv(b + 4) ", " iv(b + 8) ", " iv(b + 12) ");"
    }
    for (i = 0; i < nq; ++i) {
        l = post[i]
        gsub(/hdr\.z/, sc(2), l)
        gsub(/fin_abcd\.x/, sc(131), l); gsub(/fin_abcd\.y/, sc(132), l)
        gsub(/fin_abcd\.z/, sc(133), l); gsub(/fin_abcd\.w/, sc(134), l)
        gsub(/fin_efg\.x/, sc(135), l); gsub(/fin_efg\.y/, sc(136), l); gsub(/fin_efg\.z/, sc(137), l)
        print l
    }
}' "$uber" > "$out"
# The transformed shader must no longer read the configuration from the UBO.
! grep -q -E 'hdr\.|stages\[s\]\.(rgb|alpha)_|fin_abcd\.|fin_efg\.' "$out"
grep -q 'void ngb_stage(' "$out"
