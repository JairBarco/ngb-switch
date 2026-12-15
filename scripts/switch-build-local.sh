#!/usr/bin/env bash
# CI-equivalent local build of the Switch NROs (ngb-switch, ngb-diag, ngb-sched) in the pinned devkitA64 container.
# Runs `make` exactly like the `switch-nro` job in .github/workflows/build.yml. No devkitPro install, no sudo.
# The repo is streamed into the container (never modified); only the .nro files come back.
#
# Usage:   scripts/switch-build-local.sh [make args]        (default: all three NROs)
# Env:     NGB_DEVKIT_DOCKER_IMAGE  image ref (default: the CI-pinned tag@digest below). Set it to the NXVK toolchain
#                                   image from docker/Dockerfile (e.g. ngb-switch-toolchain:nxvk-c3abea1e, or its
#                                   image ID) to get Vulkan; then `scripts/switch-build-local.sh ngb-vkprobe` builds
#                                   the probe. The default stays the plain image until that image is the CI default.
#          NGB_SWITCH_OUT_DIR       output dir, must be OUTSIDE the repo (default ~/ngb-local/build/switch-nro)
#          NGB_DOCKER_PLATFORM      default linux/amd64 (the image is amd64 only; Apple Silicon uses Rosetta/QEMU)
# Keep the default image in sync with .github/workflows/build.yml (scripts/check-no-game-data.sh does not check this).
set -euo pipefail
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
image="${NGB_DEVKIT_DOCKER_IMAGE:-devkitpro/devkita64:20260219@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282}"
platform="${NGB_DOCKER_PLATFORM:-linux/amd64}"
out="${NGB_SWITCH_OUT_DIR:-$HOME/ngb-local/build/switch-nro}"
command -v docker >/dev/null || { echo "docker not found. See docs/BUILDING.md (brew install docker colima; colima start)." >&2; exit 1; }
docker info >/dev/null 2>&1 || { echo "docker daemon not running. Try: colima start --vm-type vz --vz-rosetta" >&2; exit 1; }
mkdir -p "$out"
out="$(cd "$out" && pwd -P)"
case "$out/" in "$repo"/*) echo "NGB_SWITCH_OUT_DIR must be outside the repo: $out" >&2; exit 1;; esac
# Source goes in and NROs come out as tar streams over stdin/stdout, so no bind mount is needed. This matters
# because colima only shares $HOME with the VM (not /Volumes/..., and not paths with spaces reliably).
export COPYFILE_DISABLE=1
# Ship only git-tracked files (never ignored or untracked ones such as disc/, game data or ~/ngb-local copies).
git -C "$repo" ls-files -z --cached --deduplicate | tar -C "$repo" --null -T - -cf - |
  docker run --rm -i --platform "$platform" -e DEVKITPRO=/opt/devkitpro "$image" bash -euc '
    w="$(mktemp -d)" && tar -xf - -C "$w" && cd "$w"
    make "$@" >&2
    tar -cf - ./*.nro' _ "$@" |
  tar -xf - -C "$out"
ls -l "$out"/*.nro
