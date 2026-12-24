#!/usr/bin/env bash
# Build ngb-switch.nro with a local devkitPro install (DEVKITPRO, normally /opt/devkitpro).
# If the repo path contains spaces the tree is mirrored to a no-space temp dir automatically (scripts/lib-nospace.sh).
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
[[ -d "$DEVKITPRO/libnx" ]] || { echo "libnx not found under $DEVKITPRO. Install devkitPro (docs/BUILDING.md) or use scripts/build-switch-docker.sh"; exit 1; }
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
# shellcheck source=scripts/lib-nospace.sh
. "$(dirname "${BASH_SOURCE[0]}")/lib-nospace.sh"
make -C "$NGB_BUILD_DIR" "$@"
ngb_finish
