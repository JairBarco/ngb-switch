#!/usr/bin/env bash
# Records the shader recipe list a private package ships (rc10, first-launch prewarm): runs the lifted game in the Mac
# harness (tools/host-boot) over the local input routes, each from a fresh pipeline cache, with the console's default
# quality preset, then merges and dedupes every run's recipes.bin into OUT_DIR/shader-recipes.bin.
#
#   scripts/record-shader-recipes.sh OUT_DIR [HARNESS_BINARY] [HARNESS_ROOT]
#   ngb install ... --recipes OUT_DIR/shader-recipes.bin   (or NGB_SHADER_RECIPES=...)
#
# Local only, game-derived output: OUT_DIR must be outside the repository; the list is never committed or published
# (scripts/check_no_game_data.py blocks it by name and magic). Routes: $NGB_RECIPE_ROUTES (default below) from
# $NGB_ROUTE_DIR (default ~/ngb-local/input). One run at a time; set NGB_HEAVY_LOCK=1 to take ~/ngb-local/.heavy.lock
# around each run (shared machines).
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd -P)"
out="${1:?usage: record-shader-recipes.sh OUT_DIR [HARNESS_BINARY] [HARNESS_ROOT]}"
local_dir="${NGB_LOCAL:-$HOME/ngb-local}"
bin="${2:-}"
root="${3:-}"
if [[ -z "$bin" ]]; then   # the newest harness build
  for b in "$local_dir"/host-boot*/ngb-host-boot; do
    if [[ -x "$b" && ( -z "$bin" || "$b" -nt "$bin" ) ]]; then bin="$b"; fi
  done
fi
if [[ -z "$root" ]]; then
  for r in "$local_dir"/host-boot*/root; do
    if [[ -f "$r/game/default.xbe" ]]; then root="$r"; break; fi
  done
fi
[[ -x "$bin" ]] || { echo "record-shader-recipes: no harness binary (build tools/host-boot first)"; exit 2; }
[[ -f "$root/game/default.xbe" ]] || { echo "record-shader-recipes: no harness root with game/default.xbe"; exit 2; }
mkdir -p "$out"
out="$(cd "$out" && pwd -P)"
case "$out/" in "$here"/*) echo "record-shader-recipes: refusing OUT_DIR inside the repository"; exit 3;; esac
routes_dir="${NGB_ROUTE_DIR:-$local_dir/input}"
routes="${NGB_RECIPE_ROUTES:-none gameplay-long fight play1 play2}"

# Guest time a route needs: the largest number in its script (times in ms) plus 20 s, at most 15 min.
route_ms() {
  local m
  m="$(grep -v '^[[:space:]]*#' "$1" | tr -c '0-9\n' ' ' | tr ' ' '\n' | grep -E '^[0-9]+$' | sort -n | tail -1 || true)"
  m=$(( ${m:-60000} + 20000 ))
  (( m > 900000 )) && m=900000
  (( m < 60000 )) && m=60000
  echo "$m"
}

lists=()
for name in $routes; do
  script="$routes_dir/$name.txt"
  [[ -f "$script" ]] || { echo "skip $name: no $script"; continue; }
  run="$out/runs/$name"
  rm -rf "$run"
  mkdir -p "$run/root/saves/TDATA" "$run/root/saves/UDATA" "$run/frames"
  ln -s "$(cd "$root/game" && pwd -P)" "$run/root/game"
  if [[ -d "$root/cache" ]]; then
    cp -Rc "$root/cache" "$run/root/cache" 2>/dev/null || cp -R "$root/cache" "$run/root/cache"
  fi
  ms="$(route_ms "$script")"
  if [[ "${NGB_HEAVY_LOCK:-0}" == 1 ]]; then
    until mkdir "$local_dir/.heavy.lock" 2>/dev/null; do sleep 30; done
    trap 'rmdir "$local_dir/.heavy.lock" 2>/dev/null || true' EXIT
  fi
  echo "route $name: ${ms} ms of guest time"
  set +e
  NGB_PGRAPH_CACHE_DIR="$run/pipelines" NGB_PGRAPH_PRESET="${NGB_PGRAPH_PRESET:-balanced}" \
    nice -n 10 "$bin" --xbe "$run/root/game/default.xbe" --root "$run/root" --time-limit-ms "$ms" \
    --console-memory --deterministic-capture --input-script "$script" --frames 1000000 --frames-dir "$run/frames" \
    --wall-limit-s 900 --log "$run/harness.log" > "$run/report.txt" 2> "$run/stderr.txt"
  rc=$?
  set -e
  if [[ "${NGB_HEAVY_LOCK:-0}" == 1 ]]; then rmdir "$local_dir/.heavy.lock" 2>/dev/null || true; trap - EXIT; fi
  rm -rf "$run/frames" "$run/root/cache"
  found=0
  while IFS= read -r f; do lists+=("$f"); found=1; done < <(find "$run/pipelines" -name recipes.bin -type f 2>/dev/null)
  echo "route $name: rc=$rc, recipe lists $found"
done
(( ${#lists[@]} > 0 )) || { echo "record-shader-recipes: no recipes recorded"; exit 1; }
cd "$here/tools" && python3 -m ngbtool.recipes merge -o "$out/shader-recipes.bin" "${lists[@]}"
