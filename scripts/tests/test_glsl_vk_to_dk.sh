#!/bin/sh
# scripts/glsl_vk_to_dk.py: the textual rewrite of our Vulkan-dialect GLSL for uam (deko3d). No compiler needed: the
# test checks the rewrite itself, on a small shader made here and on the renderer's real sources.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
conv="python3 $repo/scripts/glsl_vk_to_dk.py"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
fail() { echo "FAIL: $1" >&2; exit 1; }

cat > "$t/inc.glsl" <<'G'
layout(std140, set = 0, binding = 6) uniform Draw { uvec4 attr[8]; } fd;
G
cat > "$t/in.vert" <<'G'
#version 450
#extension GL_GOOGLE_include_directive : require
#include "inc.glsl"
layout(constant_id = 0) const int kLit = -1;
layout(constant_id = 3) const int kFog = 0;
layout(push_constant) uniform Pc { vec4 v; } pc;
void main() { gl_Position = vec4(float(gl_VertexIndex + gl_InstanceIndex + kLit + kFog)) + pc.v; }
G
$conv --pc-binding 9 --spec 0=1 "$t/in.vert" "$t/out.vert"
grep -q '^#version 460$' "$t/out.vert" || fail "version"
grep -q 'GL_GOOGLE_include_directive\|#include' "$t/out.vert" && fail "include left"
grep -q '^layout(std140, binding = 6) uniform Draw' "$t/out.vert" || fail "set removed, include inlined"
grep -q '^const int kLit = 1;$' "$t/out.vert" || fail "spec value"
grep -q '^const int kFog = 0;$' "$t/out.vert" || fail "spec default"
grep -q '^layout(std140, binding = 9) uniform Pc' "$t/out.vert" || fail "push constants as a UBO"
grep -q 'gl_VertexID + gl_InstanceID' "$t/out.vert" || fail "vertex index names"
grep -q 'push_constant\|constant_id\|set *=\|gl_VertexIndex' "$t/out.vert" && fail "Vulkan construct left"
# A specialisation id the shader does not have is an error, not a silent no-op.
if $conv --spec 7=1 "$t/in.vert" "$t/bad.vert" 2>/dev/null; then fail "unknown constant_id accepted"; fi

# Selector arrays (uam gives each its own scratch slot) become select chains; arrays used otherwise are left alone.
cat > "$t/sel.frag" <<'G'
#version 450
layout(location = 0) out vec4 o;
float pick(int m, float x) {
    float v[3] = float[3](x, max(x, 0.5), -x);
    return clamp(v[m], -1.0, 1.0);
}
float twice(int m, float x) {
    float w[2] = float[2](x, -x);
    return w[m] + w[0];
}
float later(int m, float x) {
    float z[2] = float[2](x, -x);
    float r = z[m];
    return r + z[1];
}
void main() { o = vec4(pick(1, 0.25), twice(0, 1.0), later(1, 2.0), 1.0); }
G
$conv "$t/sel.frag" "$t/sel.dk.frag"
grep -q '^    return clamp((m == 0 ? (x) : m == 1 ? (max(x, 0.5)) : (-x)), -1.0, 1.0);$' "$t/sel.dk.frag" || fail "selector array as a select chain"
grep -q 'float v\[3\]' "$t/sel.dk.frag" && fail "selector declaration left"
grep -q '^    float w\[2\] = float\[2\](x, -x);$' "$t/sel.dk.frag" || fail "array read twice must stay"
grep -q '^    float z\[2\] = float\[2\](x, -x);$' "$t/sel.dk.frag" || fail "array read later must stay"

# The renderer's shaders: nothing Vulkan-only survives the rewrite.
sh "$repo/src/pgraph/shaders/make_pgraph_frag.sh" "$repo/src/gfx/shaders/uber_combiner.frag" "$repo/src/pgraph/shaders/pgraph_tex.glsl" "$t/pgraph.frag"
for f in "$t/pgraph.frag" "$repo/src/pgraph/shaders/pgraph.vert" "$repo/src/pgraph/shaders/pgraph_ff.vert" "$repo/src/pgraph/shaders/pgraph_vp.vert" \
         "$repo/src/pgraph/shaders/overlay.vert" "$repo/src/pgraph/shaders/overlay.frag"; do
  $conv "$f" "$t/o.glsl"
  sed 's,//.*,,' "$t/o.glsl" > "$t/o.code"   # comments may name the constructs
  grep -q 'push_constant\|constant_id\|[(,] *set *=\|gl_VertexIndex\|GL_GOOGLE_include_directive' "$t/o.code" && fail "Vulkan construct left in $(basename "$f")"
  grep -q '^#version 460' "$t/o.glsl" || fail "version in $(basename "$f")"
  grep -q 'float v\[[0-9]*\] = float\[' "$t/o.code" && fail "selector array left in $(basename "$f")"
done
echo "test_glsl_vk_to_dk: ok"
