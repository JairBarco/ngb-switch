#!/bin/sh
# PGO training profile for the game NRO (ADR 0042). LOCAL ONLY: the profile is game-derived (execution counts per
# lifted function); it stays outside every repository and is never committed, uploaded or shared (AGENTS.md, RECOMP-3).
#
#   tools/host-boot/pgo-train.sh --out <ngb build folder> --script <input script> [--profile <dir>] [--ms N]
#                                [--movie-ms N] [--jobs N] [--cache <dir>] [--extra <input script>:<ms>]...
#
# What it does, in Docker on an arm64 host (Apple silicon with colima, or arm64 Linux):
#   1. builds the image in tools/host-boot/pgo (GCC 15.2.0 = devkitA64's GCC, Debian arm64);
#   2. builds the console-layout host harness (NGB_CONSOLE_MEM=1) with the lifted C compiled exactly as the Switch
#      Makefile compiles it (GEN_CFLAGS: -O2 ... -march=armv8-a+crc+crypto -mtune=cortex-a57 -fPIE -D__SWITCH__
#      -DNGB_GEN_HIDDEN=1, the prelude) plus -fprofile-generate, with the repository mounted at /work and the lift at
#      /gen: the Switch build's container paths, which GCC hashes into its per-function profile ids;
#   3. runs the training window: the intro with no input (movies), then your scripted gameplay (default 720 s of
#      guest time; the guest clock is simulated, so the run is deterministic), then each --extra script for its own
#      guest time (RC12 section 8: combat and scene transitions, e.g. --extra fight.txt:420000); every leg's counts
#      merge into the same .gcda files;
#   4. writes the flat .gcda files and pgo.json (what it was trained on) to --profile (default <out>/pgo).
# Then: tools/ngb install ... --pgo <profile>   (switch-build checks the profile against the lift; ADR 0042).
# --cache: a harness root's cache/ folder (the HDD partitions) copied into each run's fresh root, as for the A/B runs.
# Paths must be under $HOME when Docker runs in colima (it shares only $HOME). Needs ~2 GB of scratch in --profile.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd -P)
"$repo/scripts/ensure-inputs.sh" || exit 4
out="" script="" prof="" ms=720000 movie_ms=120000 jobs=4 cache="" extras="" nextra=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) out=$2; shift 2;;
    --script) script=$2; shift 2;;
    --profile) prof=$2; shift 2;;
    --ms) ms=$2; shift 2;;
    --movie-ms) movie_ms=$2; shift 2;;
    --jobs) jobs=$2; shift 2;;
    --cache) cache=$(cd "$2" && pwd -P); shift 2;;
    --extra)  # <input script>:<guest ms>, repeatable
      ef=${2%:*}; em=${2##*:}
      case "$em" in ''|*[!0-9]*) echo "pgo-train: --extra wants <input script>:<ms>, got $2"; exit 2;; esac
      [ -f "$ef" ] || { echo "pgo-train: --extra script $ef not found"; exit 2; }
      case "$ef" in *" "*) echo "pgo-train: --extra script path must not contain spaces"; exit 2;; esac
      extras="$extras $(cd "$(dirname "$ef")" && pwd -P)/$(basename "$ef"):$em"; shift 2;;
    *) echo "pgo-train: unknown option $1"; exit 2;;
  esac
done
[ -n "$out" ] && [ -n "$script" ] || { echo "usage: pgo-train.sh --out <build folder> --script <input script> [--profile <dir>]"; exit 2; }
if [ -n "${CI:-}" ] || [ -n "${GITHUB_ACTIONS:-}" ]; then echo "pgo-train: local only, not run in CI"; exit 3; fi
out=$(cd "$out" && pwd -P)
prof=${prof:-$out/pgo}
mkdir -p "$prof"
prof=$(cd "$prof" && pwd -P)
script=$(cd "$(dirname "$script")" && pwd -P)/$(basename "$script")
case "$prof/" in "$repo"/*) echo "pgo-train: refusing a profile folder inside the repository"; exit 3;; esac
# The lift, toolkit and game files of the build folder (state.json).
gen="" kit="" kit_commit="" game=""
eval "$(PYTHONPATH="$repo/tools" python3 - "$out" <<'PY'
import json, os, shlex, sys
from ngbtool import build
s = build._load_state(os.path.join(sys.argv[1], build.STATE_FILE))["stages"]
o = lambda n: s.get(n, {}).get("outputs", {})
for k, v in (("gen", build.lift_dir(s)), ("kit", o("fetch-recompiler").get("toolkit")),
             ("kit_commit", o("fetch-recompiler").get("commit")),
             ("game", o("extract").get("game_files") or os.path.join(sys.argv[1], "game_files"))):
    print("%s=%s" % (k, shlex.quote(v or "")))
PY
)"
[ -d "$gen" ] && [ -d "$kit" ] && [ -f "$game/default.xbe" ] || { echo "pgo-train: $out has no lift, toolkit or game files (run ngb build first)"; exit 2; }
work="$prof.work"
rm -rf "$work"; mkdir -p "$work/tree" "$work/out" "$work/prof" "$work/runs"
# The repository as the Switch build stages it (tracked files only), mounted at /work.
(cd "$repo" && git ls-files -co --exclude-standard | grep -v '^deps/' | tar -cf - -T -) | tar -xf - -C "$work/tree"
img=ngb-pgo-linux:gcc15.2.0
docker build -q -t "$img" "$here/pgo" >/dev/null
run() {
  docker run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp --mount "type=bind,src=$work/tree,dst=/work,readonly" --mount "type=bind,src=$gen,dst=/gen,readonly" \
    --mount "type=bind,src=$kit,dst=/toolkit,readonly" --mount "type=bind,src=$work/out,dst=/out" \
    --mount "type=bind,src=$work/prof,dst=/prof" --mount "type=bind,src=$work/runs,dst=/runs" \
    --mount "type=bind,src=$game,dst=/game_files,readonly" --mount "type=bind,src=$script,dst=/input/play.txt,readonly" \
    "$img" "$@"
}
gcc_v=$(docker run --rm "$img" gcc -dumpfullversion)
echo "pgo-train: GCC $gcc_v; building the instrumented harness (lifted C with the Switch flags)"
run sh -c "CC=gcc CXX=g++ NGB_CONSOLE_MEM=1 NGB_GEN_DIR=/gen NGB_TOOLKIT_DIR=/toolkit NGB_HOST_OUT=/out JOBS=$jobs NGB_RT_JOBS=3 \
  GEN_OPT='-O2 -ffunction-sections -march=armv8-a+crc+crypto -mtune=cortex-a57 -fPIE -D__SWITCH__ -DNGB_GEN_HIDDEN=1 \
  -fprofile-generate=/prof -fno-profile-values -fprofile-update=single' NGB_RT_CFLAGS=-DNGB_PGO_TRAIN=1 \
  NGB_HOST_LDFLAGS=-fprofile-generate sh /work/tools/host-boot/build.sh" > "$work/build.log" 2>&1 \
  || { echo "pgo-train: harness build failed, see $work/build.log"; exit 1; }
echo "# no input" > "$work/none.txt"
# train_leg <name> <guest ms> <input script in the container>: one training run (counts merge into the .gcda files).
train_leg() {
  mkdir -p "$work/runs/$1/root"
  if [ -n "$cache" ]; then cp -Rp "$cache" "$work/runs/$1/root/cache"; fi
  echo "pgo-train: training run $1 ($2 ms of guest time)"
  run sh -c "ln -sfn /game_files /runs/$1/root/game && NGB_ICALL_STRICT=1 /out/ngb-host-boot \
    --xbe /game_files/default.xbe --root /runs/$1/root --time-limit-ms $2 --input-script $3 --pusher sync \
    --console-memory > /runs/$1/report 2> /runs/$1/err" || { echo "pgo-train: run $1 failed, see $work/runs/$1/err"; exit 1; }
}
cp "$work/none.txt" "$work/runs/none.txt"
train_leg movie "$movie_ms" /runs/none.txt
train_leg play "$ms" /input/play.txt
for x in $extras; do   # paths have no spaces (checked at --extra)
  nextra=$((nextra + 1))
  cp "${x%:*}" "$work/runs/extra$nextra.txt"
  train_leg "extra$nextra" "${x##*:}" "/runs/extra$nextra.txt"
done
extra_desc=""
for x in $extras; do extra_desc="$extra_desc + $(basename "${x%:*}") 0-${x##*:} ms"; done
rm -f "$prof"/*.gcda
find "$work/prof" -name '*.gcda' -exec cp {} "$prof"/ \;
PYTHONPATH="$repo/tools" python3 -m ngbtool pgo manifest --profile "$prof" --gen "$gen" --switch-src "$repo" \
  --toolkit-commit "$kit_commit" --gcc "$gcc_v" \
  --window "console-layout host harness, Linux arm64 GCC $gcc_v: intro 0-$movie_ms ms (no input) + $(basename "$script") 0-$ms ms$extra_desc"
rm -rf "$work"
echo "pgo-train: profile in $prof (local only; never commit it). Use: tools/ngb install ... --pgo $prof"
