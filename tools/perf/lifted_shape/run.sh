#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Lifted-shape microbenchmark for ADR 0026 (proxy, synthetic: no game data). Compares the lifted code reaching runtime
# globals and the TLS register block through the GOT (default visibility) with hidden references (the prelude's
# NGB_GEN_HIDDEN pragma). Run on any arm64 Linux with gcc, e.g. from this directory:
#   docker run --rm -v "$PWD":/m -w /m gcc:13 sh run.sh
set -e
N=${N:-4000}
REPS=${REPS:-3000}
out=${OUT:-/tmp/ngb-lifted-shape}
mkdir -p "$out"
python3 gen.py "$N" "$out/lifted.c" 2>/dev/null || { echo "needs python3 (or pre-generate lifted.c with gen.py)"; exit 2; }
B="-O2 -fPIE -fno-strict-aliasing -fwrapv -I."
gcc $B -c rt.c -o "$out/rt.o"
gcc $B -c "$out/lifted.c" -o "$out/l-def.o"
gcc $B -include hidden.h -c "$out/lifted.c" -o "$out/l-hid.o"
for v in def hid; do gcc -pie "$out/rt.o" "$out/l-$v.o" -o "$out/b-$v"; done
echo "GOT relocations in the lifted object: default $(objdump -r "$out/l-def.o" | grep -c GOT), hidden $(objdump -r "$out/l-hid.o" | grep -c GOT)"
pin=""; command -v taskset >/dev/null && pin="taskset -c 1"
for r in 1 2 3 4 5 6 7 8 9; do for v in def hid; do echo "$v $($pin "$out/b-$v" "$REPS")"; done; done
