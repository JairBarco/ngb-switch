#!/bin/bash
# Unattended stability suite on the host harness (ADR 0038). CPU only, no agents, no network.
#   scripts/stability.sh [--seed N] [--scenes K] [--budget-minutes M] [--quick|--full] [--plan]
# quick (default): 5 scenes, about 10 minutes. Output: ~/ngb-local/stability/<run>/report.md (+ failure artefacts).
# Heavy work runs at nice 19; it refuses to start while ~/ngb-local/.rc4-build.lock exists or / has under 15 GB free.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
"$here/ensure-inputs.sh" || exit 4
L="$HOME/ngb-local"
if [ -x "$L/clean.sh" ]; then bash "$L/clean.sh" >/dev/null 2>&1 || true; fi
free=$(df -g / | awk 'NR==2{print $4}')
if [ "$free" -lt 15 ]; then echo "stability: only ${free} GB free on /, stopping"; exit 3; fi
mkdir -p "$L/stability"
exec nice -n 19 python3 -I "$here/../tools/stability/stability.py" "$@"
