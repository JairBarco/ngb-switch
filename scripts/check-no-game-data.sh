#!/usr/bin/env bash
# Game-data guard (ADR 0013). Thin wrapper so the path and CI check name stay stable; logic is in check_no_game_data.py.
# Usage: scripts/check-no-game-data.sh [--all | --dir DIR | --artifacts | --files F... | --self-test]
set -euo pipefail
exec python3 "$(dirname "${BASH_SOURCE[0]}")/check_no_game_data.py" "$@"
