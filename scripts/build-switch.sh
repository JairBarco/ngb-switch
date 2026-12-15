#!/usr/bin/env bash
# Build ngb-switch.nro with a local devkitPro install (DEVKITPRO, normally /opt/devkitpro).
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
[ -d "$DEVKITPRO/libnx" ] || { echo "libnx not found under $DEVKITPRO. Install devkitPro (docs/BUILDING.md) or use scripts/build-switch-docker.sh"; exit 1; }
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
make "$@"
ls -l ngb-switch.nro 2>/dev/null || true
