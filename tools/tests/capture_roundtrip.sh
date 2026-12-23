#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Frame capture host round trip (RENDERER.md 16.4), local only: the harness captures one frame of the game
# (NGB_PGRAPH_CAPTURE_FLIP) together with the GPU image of that frame's surface (<capture>.ref.png), ngb-vk-replay
# replays the capture on the same renderer, and the two images must match (per channel within 1: a draw may take the
# specialised pipeline in the harness and the uber one in the replay). The capture and the PNGs hold game data:
# they are written under WORK and never leave the machine (not for CI, never committed or attached).
# Usage: tools/tests/capture_roundtrip.sh HOST_BOOT GAME_FILES WORK [FLIP] [INPUT_SCRIPT]
#   HOST_BOOT   the ngb-host-boot binary (tools/host-boot/build.sh)
#   GAME_FILES  the extracted game directory (default.xbe inside)
#   WORK        an empty scratch directory
#   FLIP        the flip after which the frame is captured (default 1800)
# Needs ngb-vk-replay (make -C src/pgraph vk-replay). Exit 0 when the replay matches the harness's frame.
set -eu
hb=$1 gf=$2 work=$3 flip=${4:-1800} input=${5:-}
here=$(cd "$(dirname "$0")/../.." && pwd -P)
replay="$here/src/pgraph/build/ngb-vk-replay"
[ -x "$replay" ] || { echo "capture_roundtrip: build $replay first (make -C src/pgraph vk-replay)"; exit 2; }
mkdir -p "$work/root" "$work/frames" "$work/replay"
[ -e "$work/root/game" ] || ln -s "$gf" "$work/root/game"
cap="$work/frame.ngbcap"
rm -f "$cap" "$cap.ref.png"
set -- --xbe "$gf/default.xbe" --root "$work/root" --time-limit-ms $(( (flip / 60 + 20) * 1000 )) --pusher async \
  --console-memory --deterministic-capture --frames 100000 --frames-dir "$work/frames" --log "$work/log"
[ -n "$input" ] && set -- "$@" --input-script "$input"
# Synchronous pipeline builds: a draw never waits for (or skips) a compiling pipeline, so the frame is complete.
NGB_PGRAPH_SYNC_UBER=1 NGB_PGRAPH_CAPTURE_FLIP=$flip NGB_PGRAPH_CAPTURE_OUT=$cap "$hb" "$@" > "$work/report" 2> "$work/err" || true
grep 'pgraph: capture' "$work/report" || { echo "capture_roundtrip: no capture line in the report"; exit 1; }
[ -s "$cap" ] && [ -s "$cap.ref.pam" ] || { echo "capture_roundtrip: capture or reference missing"; exit 1; }
if NGB_PGRAPH_SYNC_UBER=1 "$replay" --capture "$cap" --out "$work/replay" --ref "$cap.ref.pam" --tolerance 1; then
  echo "capture_roundtrip: ok (replay matches the harness frame)"
else
  echo "capture_roundtrip: DIFFERENT (compare $work/replay/flip_00.png with $cap.ref.png)"
  exit 1
fi
