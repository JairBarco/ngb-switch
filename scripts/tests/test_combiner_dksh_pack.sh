#!/bin/sh
# scripts/gen-combiner-dksh-pack.py on a recipe list made here (two synthetic constant sets, one listed twice, plus a
# request without constants): the pack holds one DKSH per distinct set, under the key of the template. Needs uam
# (devkitA64 image); skipped without it. Usage: test_combiner_dksh_pack.sh <dksh-dir from gen-pgraph-dksh.sh>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
dksh=${1:?usage: test_combiner_dksh_pack.sh <dksh-dir>}
command -v "${UAM:-uam}" >/dev/null 2>&1 || { echo "test_combiner_dksh_pack: SKIP (no uam)"; exit 0; }
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
python3 - "$repo" "$dksh" "$t" <<'PY'
import hashlib, os, struct, subprocess, sys
repo, dksh, tmp = sys.argv[1:4]
sys.path.insert(0, os.path.join(repo, "tools"))
from ngbtool import recipes
N = 3 + 8 * 16 + 7
def req(consts):
    return struct.pack("<6IQ3I", 1, 0, 1, 0, 0x8006, 0x01010101, 0, 0, 1, 0) + struct.pack(f"<{N}i", *consts)
a = [0] * N; a[0] = 1            # one stage
b = [0] * N; b[0] = 2; b[1] = 1  # two stages, another flag
lst = os.path.join(tmp, "recipes.bin")
open(lst, "wb").write(recipes.encode([req(a), req(b), req(a) + struct.pack("<I", 7), req([0] * N)]))
out = os.path.join(tmp, "pack.bin")
subprocess.run([sys.executable, os.path.join(repo, "scripts", "gen-combiner-dksh-pack.py"), dksh, lst, "-o", out], check=True)
d = open(out, "rb").read()
magic, ver, key, count, zero = struct.unpack_from("<4sIQII", d, 0)
text = open(os.path.join(dksh, "pgraph_spec.vk.frag"), encoding="utf-8").read()
want = struct.unpack("<Q", hashlib.sha256(text.encode()).digest()[:8])[0]
assert (magic, ver, count, zero) == (b"NGBD", 1, 2, 0), (magic, ver, count, zero)
assert key == want
assert f"0x{want:016x}ull" in open(os.path.join(dksh, "pgraph_spec_key.h")).read(), "the build's key header"
at = 24
got = []
for _ in range(count):
    consts = struct.unpack_from(f"<{N}i", d, at); at += 4 * N
    (size,) = struct.unpack_from("<I", d, at); at += 4
    assert d[at:at + 4] == b"DKSH" and size > 64
    at += (size + 3) & ~3
    got.append(list(consts))
assert at == len(d) and got == [a, b], "one program per distinct set, in first-seen order"
print("test_combiner_dksh_pack: ok")
PY
