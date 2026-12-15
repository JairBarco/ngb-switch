#!/usr/bin/env bash
# Fails if the tree (or the staged/changed files) holds game data, dumps, keys or build outputs.
# Usage: scripts/check-no-game-data.sh [--all]   (default: files changed vs origin/main plus the index)
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
BAD_EXT='\.(iso|xiso|xbe|xbx|xpr|xmv|xwb|xsb|nro|nsp|xci|nca|keys?)$'
BAD_DIR='(^|/)(disc|game|gamedata|firmware|shader-cache|shadercache|recomp-out|generated)/'
MAX_BYTES=2000000
if [ "${1:-}" = "--all" ]; then files="$(git ls-files)"; else
  files="$( { git diff --name-only --cached; git diff --name-only origin/main...HEAD 2>/dev/null || true; } | sort -u)"
fi
fail=0
while IFS= read -r f; do
  [ -n "$f" ] && [ -f "$f" ] || continue
  if printf '%s' "$f" | grep -Eiq "$BAD_EXT|$BAD_DIR"; then echo "BLOCKED path: $f"; fail=1; continue; fi
  sz=$(wc -c < "$f"); if [ "$sz" -gt "$MAX_BYTES" ]; then echo "BLOCKED size ${sz}B > ${MAX_BYTES}B: $f (binary or data?)"; fail=1; fi
  if head -c 4 "$f" | grep -q 'XBEH'; then echo "BLOCKED Xbox executable magic: $f"; fail=1; fi
done <<< "$files"
[ "$fail" -eq 0 ] && echo "ok: no game data, keys or oversized files" || { echo "Game data and anything generated from it must stay out of the repository."; exit 1; }
