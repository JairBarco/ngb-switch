#!/bin/bash
# Local disk hygiene for agents working on the port. Removes only rebuildable scratch
# output under $NGB_LOCAL (default ~/ngb-local). Never touches disc/, notes/,
# annotations/, input scripts, the package folder or any git work tree.
# Usage: scripts/clean-local.sh [--aggressive]   (idempotent)
#   NGB_LOCAL       scratch root (default: $HOME/ngb-local)
#   KEEP_DAYS       scratch dirs untouched this many days are removed (default 1)
#   RECENT_MIN      dirs with any file modified within this many minutes are kept, even
#                   with --aggressive (default 120)
#   MIN_FREE_GB     below this, also prune dangling docker build cache (default 25)
#   STOP_FREE_GB    exit 2 when free space stays below this (default 15)
#
# PROTECTED, never removed in any mode (a cleanup once deleted build/ and host-boot-mvk3,
# which cost a long re-lift; restore steps are in scripts/ensure-inputs.sh):
#   build, host-boot-mvk3, pgo/build, plain-root, rc7b-runs, input, annotations, disc, art,
#   keys, nsp, any dir holding a .keep file, any dir with open files, any dir with a file
#   modified within RECENT_MIN minutes.
# Docker: only `docker builder prune -f` (dangling build cache). Never image or system prune:
# the NXVK toolchain image takes a long rebuild.
set -u
L="${NGB_LOCAL:-$HOME/ngb-local}"
KEEP_DAYS="${KEEP_DAYS:-1}"
RECENT_MIN="${RECENT_MIN:-120}"
MIN_FREE_GB="${MIN_FREE_GB:-25}"
STOP_FREE_GB="${STOP_FREE_GB:-15}"
if [[ "${1:-}" = "--aggressive" ]]; then KEEP_DAYS=0; MIN_FREE_GB=999; fi

PROTECTED="build host-boot-mvk3 pgo plain-root rc7b-runs input annotations disc art keys nsp"

free_gb() { df -Pk "$L" 2>/dev/null | awk 'NR==2{print int($4/1048576)}'; }

has_open_files() {
  if command -v lsof >/dev/null 2>&1; then
    [[ -n "$(lsof +D "$1" 2>/dev/null | head -n 1)" ]]
  elif command -v fuser >/dev/null 2>&1; then
    fuser -s "$1"/* 2>/dev/null
  else
    return 1
  fi
}

# Returns 0 when the dir must be kept.
is_protected() {
  local d="$1" b w
  b=$(basename "$d")
  for w in $PROTECTED; do [[ "$b" = "$w" ]] && return 0; done
  [[ -e "$d/.keep" ]] && return 0
  [[ -n "$(find "$d" -mmin -"$RECENT_MIN" -print -quit 2>/dev/null)" ]] && return 0
  has_open_files "$d" && return 0
  return 1
}

[[ -d "$L" ]] || { echo "no scratch root at $L"; exit 0; }
echo "free before: $(free_gb) GB"

shopt -s nullglob
for d in "$L"/host-boot-* "$L"/zpack "$L"/zpack-root "$L"/io "$L"/lto "$L"/build-regs* \
         "$L"/build-strat "$L"/build-devirt "$L"/build-m4input; do
  [[ -d "$d" ]] || continue
  if is_protected "$d"; then echo "kept $d"; continue; fi
  if [[ "$KEEP_DAYS" -eq 0 ]] || [[ -n "$(find "$d" -maxdepth 0 -mtime +"$KEEP_DAYS" 2>/dev/null)" ]]; then
    rm -rf "$d" && echo "removed $d"
  fi
done

dd="$HOME/Library/Developer/Xcode/DerivedData"
[[ -d "$dd" ]] && find "$dd" -maxdepth 1 -mindepth 1 -mtime +2 -exec rm -rf {} + 2>/dev/null

# Low on space: build dirs are NOT removed (rebuilding needs the disc and a long lift).
# Only dangling docker build cache goes; never `docker image prune` or `docker system prune`.
if [[ "$(free_gb)" -lt "$MIN_FREE_GB" ]]; then
  command -v docker >/dev/null 2>&1 && docker builder prune -f >/dev/null 2>&1
fi

echo "free after: $(free_gb) GB; scratch: $(du -sh "$L" 2>/dev/null | cut -f1)"
if [[ "$(free_gb)" -lt "$STOP_FREE_GB" ]]; then
  echo "free space below ${STOP_FREE_GB} GB: stop and report" >&2
  exit 2
fi
