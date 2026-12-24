#!/usr/bin/env bash
# Full proxy campaign on this machine: build every flag set (plus PGO builds), run them in
# interleaved rounds (forward order on odd rounds, reverse on even), then analyse.
# Results are relative and proxy-measured; they are not Switch numbers.
#   bench/scripts/run_host.sh [--rounds 5] [--reps 8] [--out ../build/bench/results] [--flagsets "ref_nx lto"]
#                             [--no-pgo] [--scale 1.0]
# Do not run anything else heavy while it runs. SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd "$(dirname "$0")/.."
ROUNDS=5; REPS=8; SCALE=1.0; PGO=1
OUT=../build/bench/results
FLAGSETS="ref_nx ref_nx_ctl o3 o2_strict o2_nowrapv o2_fpfast a57 armv8 lto_thin lto nosi o3_lto fp recipe_v1"
PGO_BASES="ref_nx lto"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --rounds) ROUNDS=$2; shift 2;;
    --reps) REPS=$2; shift 2;;
    --scale) SCALE=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --flagsets) FLAGSETS=$2; shift 2;;
    --pgo-bases) PGO_BASES=$2; shift 2;;
    --no-pgo) PGO=0; shift;;
    *) echo "unknown arg $1"; exit 2;;
  esac
done
CC=${CC:-cc}
mkdir -p "$OUT"
BINS=()
for fs in $FLAGSETS; do
  make --no-print-directory -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" FLAGSET="$fs" >/dev/null
  BINS+=("$fs:../build/bench/$fs/ngb-bench")
done
if [[ "$PGO" = 1 ]]; then
  IS_CLANG=$($CC --version | grep -qi clang && echo 1 || echo 0)
  PROFDATA=$(command -v llvm-profdata || xcrun -f llvm-profdata 2>/dev/null || true)
  for fs in $PGO_BASES; do
    dir=../build/bench/$fs-pgo
    rm -rf "$dir"
    make --no-print-directory -j4 FLAGSET="$fs" PGO=gen >/dev/null
    # train on a different seed and a smaller scale than the measured runs
    if [[ "$IS_CLANG" = 1 ]]; then
      [[ -n "$PROFDATA" ]] || { echo "llvm-profdata not found; skipping PGO"; continue; }
      LLVM_PROFILE_FILE="$dir/train-%p.profraw" "$dir/ngb-bench" --reps 2 --warmup 0 --scale 0.3 --seed 7 --out /dev/null 2>/dev/null
      "$PROFDATA" merge -o "$dir/merged.profdata" "$dir"/train-*.profraw
      rm -f "$dir"/*.o "$dir/ngb-bench"
      make --no-print-directory -j4 FLAGSET="$fs" PGO=use PROFILE="$dir/merged.profdata" >/dev/null
    else
      "$dir/ngb-bench" --reps 2 --warmup 0 --scale 0.3 --seed 7 --out /dev/null 2>/dev/null
      rm -f "$dir"/*.o "$dir/ngb-bench"
      make --no-print-directory -j4 FLAGSET="$fs" PGO=use >/dev/null
    fi
    BINS+=("$fs+pgo:$dir/ngb-bench")
  done
fi
echo "campaign: ${#BINS[@]} binaries x $ROUNDS rounds x $REPS reps (scale $SCALE)"
for ((r = 1; r <= ROUNDS; r++)); do
  if ((r % 2 == 1)); then order=("${BINS[@]}"); else order=(); for ((i = ${#BINS[@]} - 1; i >= 0; i--)); do order+=("${BINS[$i]}"); done; fi
  for b in "${order[@]}"; do
    label=${b%%:*}; bin=${b#*:}
    echo "round $r: $label"
    "$bin" --reps "$REPS" --warmup 2 --scale "$SCALE" --seed 1 --out "$OUT/$label.r$r.csv" 2>/dev/null
  done
done
python3 scripts/check_csv.py "$OUT"/*.csv | tail -n 3
python3 scripts/analyze.py --ref ref_nx --json "$OUT/summary.json" "$OUT"/*.csv > "$OUT/summary.md"
echo "wrote $OUT/summary.md"
