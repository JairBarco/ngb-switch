#!/usr/bin/env bash
# Build the portable core and run its unit tests on the host (macOS/Linux/WSL). No Switch needed.
# Usage: scripts/build-host.sh [build-dir]    (default: build-host, git-ignored)
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
dir="${1:-build-host}"
command -v cmake >/dev/null || { echo "cmake not found. macOS: brew install cmake. Debian/Ubuntu: sudo apt install cmake build-essential"; exit 1; }
cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Release
cmake --build "$dir" -j
ctest --test-dir "$dir" --output-on-failure
