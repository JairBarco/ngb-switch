#!/bin/bash
# Fails loudly when the local harness inputs are missing (a disk cleanup once deleted them).
# Call at the top of every harness/gate script. NGB_LOCAL overrides ~/ngb-local.
set -u
L="${NGB_LOCAL:-$HOME/ngb-local}"
missing=0
for f in "$L/build/game_files/default.xbe" "$L/build/gen-promoted" \
         "$L/host-boot-mvk3/gen" "$L/host-boot-mvk3/x/game_files/default.xbe"; do
  if [[ ! -e "$f" ]]; then echo "ensure-inputs: MISSING $f" >&2; missing=1; fi
done
[[ "$missing" -eq 0 ]] && exit 0
cat >&2 <<MSG
##########################################################################
ensure-inputs: harness inputs are MISSING. Restore them (needs the disc, long lift):
  NGB_ANNOTATIONS_ROOT=~/ngb-local/annotations tools/ngb build --input ~/ngb-local/disc/NGB.iso --out ~/ngb-local/build --until promote-registers
  ln -sfn ~/ngb-local/build/gen-promoted ~/ngb-local/host-boot-mvk3/gen; mkdir -p ~/ngb-local/host-boot-mvk3/x; ln -sfn ~/ngb-local/build/game_files ~/ngb-local/host-boot-mvk3/x/game_files
Never delete build/ or host-boot-mvk3 (mark inputs with a .keep file).
##########################################################################
MSG
exit 1
