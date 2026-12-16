#!/bin/bash
# Local disk hygiene for agents working on the port. Removes only rebuildable scratch
# output under $NGB_LOCAL (default ~/ngb-local). Never touches disc/, notes/,
# annotations/, input scripts, the package folder or any git work tree.
# Usage: scripts/clean-local.sh [--aggressive]   (idempotent)
#   NGB_LOCAL       scratch root (default: $HOME/ngb-local)
#   KEEP_DAYS       scratch dirs untouched this many days are removed (default 1)
#   MIN_FREE_GB     below this, also remove the keepable build dirs (default 25)
#   STOP_FREE_GB    exit 2 when free space stays below this (default 15)
set -u
L="${NGB_LOCAL:-$HOME/ngb-local}"
KEEP_DAYS="${KEEP_DAYS:-1}"
MIN_FREE_GB="${MIN_FREE_GB:-25}"
STOP_FREE_GB="${STOP_FREE_GB:-15}"
if [ "${1:-}" = "--aggressive" ]; then KEEP_DAYS=0; MIN_FREE_GB=999; fi

free_gb() { df -Pk "$L" 2>/dev/null | awk 'NR==2{print int($4/1048576)}'; }
[ -d "$L" ] || { echo "no scratch root at $L"; exit 0; }
echo "free before: $(free_gb) GB"

shopt -s nullglob
for d in "$L"/host-boot-* "$L"/zpack "$L"/zpack-root "$L"/io "$L"/lto "$L"/build-regs* \
         "$L"/build-strat "$L"/build-devirt "$L"/build-m4input; do
  [ -d "$d" ] || continue
  if [ "$KEEP_DAYS" -eq 0 ] || [ -n "$(find "$d" -maxdepth 0 -mtime +"$KEEP_DAYS" 2>/dev/null)" ]; then
    rm -rf "$d" && echo "removed $d"
  fi
done

dd="$HOME/Library/Developer/Xcode/DerivedData"
[ -d "$dd" ] && find "$dd" -maxdepth 1 -mindepth 1 -mtime +2 -exec rm -rf {} + 2>/dev/null

if [ "$(free_gb)" -lt "$MIN_FREE_GB" ]; then
  for d in "$L"/build "$L"/build-fx2 "$L"/build-gameplay; do
    [ -d "$d" ] && rm -rf "$d" && echo "removed (low space) $d"
  done
fi

echo "free after: $(free_gb) GB; scratch: $(du -sh "$L" 2>/dev/null | cut -f1)"
if [ "$(free_gb)" -lt "$STOP_FREE_GB" ]; then
  echo "free space below ${STOP_FREE_GB} GB: stop and report" >&2
  exit 2
fi
