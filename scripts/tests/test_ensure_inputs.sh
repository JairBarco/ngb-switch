#!/bin/bash
# Selftest for scripts/ensure-inputs.sh on a fake tree. Synthetic data only.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
script="$here/../ensure-inputs.sh"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

export NGB_LOCAL="$T/ngb-local"
mkdir -p "$NGB_LOCAL"
rc=0; out=$("$script" 2>&1) || rc=$?
[[ "$rc" -ne 0 ]] || fail "empty tree must exit non-zero"
case "$out" in *"tools/ngb build --input"*"--until promote-registers"*) ;; *) fail "no restore command in: $out";; esac
case "$out" in *MISSING*) ;; *) fail "no MISSING line";; esac

mkdir -p "$NGB_LOCAL/build/game_files" "$NGB_LOCAL/build/gen-promoted" \
         "$NGB_LOCAL/host-boot-mvk3/gen" "$NGB_LOCAL/host-boot-mvk3/x/game_files"
: > "$NGB_LOCAL/build/game_files/default.xbe"
: > "$NGB_LOCAL/host-boot-mvk3/x/game_files/default.xbe"
"$script" || fail "present tree must exit 0"

rm -rf "$NGB_LOCAL/host-boot-mvk3/gen"
if "$script" 2>/dev/null; then fail "missing mvk3/gen must fail"; fi
echo "ensure-inputs selftest OK"
