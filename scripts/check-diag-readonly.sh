#!/usr/bin/env bash
# ngb-diag must only READ console state. Fail if its sources call any API that changes clocks or performance profiles.
# Run by CTest (diag_readonly) and usable standalone. Comments are ignored.
set -euo pipefail
cd "$(git rev-parse --show-toplevel 2>/dev/null || dirname "$0"/..)"
forbidden='clkrstSetClockRate|clkrstSetMinimumVoltageClockRate|pcvSetClockRate|pcvSetVoltageEnabled|apmSetPerformanceConfiguration|apmSetCpuBoostMode|appletSetCpuBoostMode|appletSetPerformanceConfiguration|ommSetOperationModePolicy|lblSetCurrentBrightnessSetting|setsysSet[A-Za-z]*|fsDeleteSaveDataFileSystem|nsDelete[A-Za-z]*'
bad=0
for f in src/switch/diag/*.cpp src/switch/diag/*.hpp; do
  # strip // comments and string literals before matching
  if sed -e 's://.*$::' -e 's:"[^"]*"::g' "$f" | grep -nE "\b($forbidden)\b" >/dev/null; then
    echo "FORBIDDEN call in $f:"; sed -e 's://.*$::' -e 's:"[^"]*"::g' "$f" | grep -nE "\b($forbidden)\b"; bad=1
  fi
done
[[ "$bad" -eq 0 ]] && echo "ok: ngb-diag sources contain no clock/performance/system-setting setters"
exit "$bad"
