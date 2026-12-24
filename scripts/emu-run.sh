#!/usr/bin/env bash
# Run one of OUR homebrew NROs (ngb-diag, ngb-sched, ngb-bench-*) headless in a locally installed Switch emulator,
# with a timeout, and keep its log outside the repo. ADR 0019 option (a); results go to docs/architecture/EMULATOR_RUNS.md
# labelled "emulator-verified, console unconfirmed".
#
#   NGB_EMU=/path/to/Ryujinx.app scripts/emu-run.sh [-t SECONDS] [--handheld] [--autoexit] <file.nro> [extra emulator args...]
#   --autoexit: ngb-diag polls input for 2 s after its probes and exits cleanly (creates sdmc:/switch/ngb-switch/autoexit
#               in the emulator's own SD folder); the log then shows BOOT_OK, BUTTON_READ and EXIT_OK.
#   --no-fault-probe: ngb-diag skips its deliberate MMIO fault (the emulator aborts on it; see EMULATOR_RUNS.md).
#
# Environment:
#   NGB_EMU       required: the emulator executable or its .app bundle. This repo never bundles or downloads it.
#   NGB_EMU_DATA  emulator data dir (--root-data-dir), default ~/ngb-local/emu/data. Must be outside the repo.
#   NGB_EMU_LOGS  log dir, default ~/ngb-local/emu/logs. Must be outside the repo.
#
# Rules (AGENTS.md): homebrew .nro only; never pass game data. This script never reads, creates, copies or asks for
# keys or firmware, and needs none: the emulator starts homebrew NROs without them. Exit 124 = timeout (normal for the
# interactive NROs, which wait for a button press); anything else is the emulator's own exit code.
set -euo pipefail

usage() { sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
timeout_s=60
handheld=0
autoexit=0
nofault=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    -t) timeout_s="$2"; shift 2 ;;
    --handheld) handheld=1; shift ;;
    --autoexit) autoexit=1; shift ;;
    --no-fault-probe) nofault=1; shift ;;
    -h|--help) usage ;;
    --) shift; break ;;
    -*) echo "unknown option $1"; usage ;;
    *) break ;;
  esac
done
[[ $# -ge 1 ]] || usage
nro="$1"; shift
case "$timeout_s" in ''|*[!0-9]*) echo "-t needs whole seconds"; exit 2 ;; esac

[[ -n "${NGB_EMU:-}" ]] || { echo "NGB_EMU is not set: point it at a locally installed emulator (ADR 0019)"; exit 2; }
emu="$NGB_EMU"
if [[ -d "$emu" ]] && [[ -x "$emu/Contents/MacOS/Ryujinx" ]]; then emu="$emu/Contents/MacOS/Ryujinx"; fi
[[ -x "$emu" ]] || { echo "NGB_EMU is not an executable: $NGB_EMU"; exit 2; }

case "$nro" in *.nro) ;; *) echo "only homebrew .nro files are run by this script: $nro"; exit 2 ;; esac
[[ -f "$nro" ]] || { echo "no such file: $nro"; exit 2; }

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
data="${NGB_EMU_DATA:-$HOME/ngb-local/emu/data}"
logs="${NGB_EMU_LOGS:-$HOME/ngb-local/emu/logs}"
mkdir -p "$data" "$logs"
for d in "$data" "$logs"; do
  real="$(cd "$d" && pwd -P)"
  case "$real/" in "$repo"/*) echo "refusing: $d is inside the repo; emulator data and logs stay outside it"; exit 2 ;; esac
done

diagdir="$data/sdcard/switch/ngb-switch"
rm -f "$diagdir/autoexit" "$diagdir/nofault"
if [[ "$autoexit" = 1 ]] || [[ "$nofault" = 1 ]]; then mkdir -p "$diagdir"; fi
if [[ "$autoexit" = 1 ]]; then : > "$diagdir/autoexit"; fi
if [[ "$nofault" = 1 ]]; then : > "$diagdir/nofault"; fi
name="$(basename "$nro" .nro)"
stamp="$(date +%Y%m%d-%H%M%S)"
log="$logs/$name-$stamp.log"
args=(--no-gui --root-data-dir "$data" --graphics-backend Vulkan --skip-user-profiles-manager)
[[ "$handheld" = 1 ]] && args+=(--disable-docked-mode)

{
  echo "# emu-run: $name  $(date -u +%Y-%m-%dT%H:%M:%SZ)  timeout=${timeout_s}s"
  echo "# emulator: $emu"
  echo "# nro sha256: $(shasum -a 256 "$nro" | cut -d' ' -f1)"
  echo "# args: ${args[*]} $*"
} > "$log"

marker="$(mktemp "${TMPDIR:-/tmp}/emu-run.XXXXXX")"
rc=0
"$emu" "${args[@]}" "$@" "$nro" >> "$log" 2>&1 &
pid=$!
( sleep "$timeout_s"; kill -TERM "$pid" 2>/dev/null && { echo "# emu-run: timeout after ${timeout_s}s"; sleep 5; kill -KILL "$pid" 2>/dev/null; } ) >> "$log" 2>&1 &
watch=$!
wait "$pid" || rc=$?
kill "$watch" 2>/dev/null || true
wait "$watch" 2>/dev/null || true
grep -aq '^# emu-run: timeout' "$log" && rc=124

# Copy what our NRO wrote to the emulated SD card (diag.json, logs/*.log) next to the emulator log.
sd="$data/sdcard"
if [[ -d "$sd" ]]; then
  out="$logs/$name-$stamp.sd"
  mkdir -p "$out"
  find "$sd" -newer "$marker" -type f \( -name '*.json' -o -name '*.log' -o -name '*.csv' \) -exec cp {} "$out"/ \; 2>/dev/null || true
  rmdir "$out" 2>/dev/null || true
fi
rm -f "$marker"
if ! grep -aq 'PrintGpuInformation' "$log"; then
  echo "warning: the emulator never initialised its GPU (no window/swapchain). On 2026-12-15 runs stalled here at 0 % CPU" >&2
  echo "         after earlier runs had worked; check that the Mac display is awake and the session unlocked." >&2
fi
ver="$(grep -aom1 'Ryujinx Version: [^ ]*' "$log" | cut -d' ' -f3 || true)"
echo "exit=$rc emulator=${ver:-unknown} log=$log"
exit "$rc"
