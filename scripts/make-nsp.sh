#!/usr/bin/env bash
# Launcher NSP (no game data) via ngbtool.forwarder; see ADR 0044. Usage: scripts/make-nsp.sh OUT_DIR [prod.keys] [icon.jpg]
# The keys are read in place by hacBrewPack and never copied, logged or committed. Output stays outside the repo.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
out="${1:?usage: make-nsp.sh OUT_DIR [prod.keys] [icon.jpg]}"
args=(--out "$out")
[[ -n "${2:-}" ]] && args+=(--keys "$2")
[[ -n "${3:-}" ]] && args+=(--icon "$3")
cd "$here/tools" && exec python3 -m ngbtool.forwarder "${args[@]}"
