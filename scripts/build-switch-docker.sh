#!/usr/bin/env bash
# Build ngb-switch.nro inside the official devkitPro image. Needs Docker only (no devkitPro install).
# Works from a repo path with spaces: the repo is bind-mounted at /work inside the container (no spaces there).
# Usage: scripts/build-switch-docker.sh [make args]     e.g. scripts/build-switch-docker.sh clean
# Override the image: NGB_DEVKITA64_IMAGE=devkitpro/devkita64:20260219 scripts/build-switch-docker.sh
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
image="${NGB_DEVKITA64_IMAGE:-devkitpro/devkita64:20260219}"
command -v docker >/dev/null || { echo "docker not found; see docs/BUILDING.md"; exit 1; }
docker run --rm -v "$PWD":/work -w /work -e DEVKITPRO=/opt/devkitpro "$image" make "$@"
ls -l ngb-switch.nro 2>/dev/null || true
