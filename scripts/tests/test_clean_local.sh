#!/bin/bash
# Selftest for scripts/clean-local.sh on a fake NGB_LOCAL tree (aggressive and low-space modes,
# docker stubbed via PATH). Synthetic data only; never touches the real ~/ngb-local.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
clean="$here/../clean-local.sh"
T=$(mktemp -d)
holder=""
cleanup() { [[ -z "$holder" ]] || kill "$holder" 2>/dev/null || true; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

export HOME="$T/home"; mkdir -p "$HOME"
export NGB_LOCAL="$T/ngb-local"
export STOP_FREE_GB=0
mkdir -p "$T/bin"
cat > "$T/bin/docker" <<STUB
#!/bin/sh
echo "\$*" >> "$T/docker.log"
STUB
chmod +x "$T/bin/docker"
export PATH="$T/bin:$PATH"

old() { find "$1" -exec touch -t 202001010000 {} +; }
mk() { mkdir -p "$NGB_LOCAL/$1"; : > "$NGB_LOCAL/$1/f"; }

build_tree() {
  rm -rf "$NGB_LOCAL"; : > "$T/docker.log"
  for p in build host-boot-mvk3 pgo/build plain-root rc7b-runs input annotations disc art keys nsp \
           host-boot-keep host-boot-recent host-boot-open host-boot-old zpack; do mk "$p"; done
  : > "$NGB_LOCAL/host-boot-keep/.keep"
  for p in build host-boot-mvk3 pgo plain-root rc7b-runs input annotations disc art keys nsp \
           host-boot-keep host-boot-open host-boot-old zpack; do old "$NGB_LOCAL/$p"; done
  # host-boot-recent keeps its fresh mtime. Hold a file open in host-boot-open.
  holder=""
  if command -v lsof >/dev/null 2>&1; then
    sleep 60 3< "$NGB_LOCAL/host-boot-open/f" &
    holder=$!
    sleep 1
  fi
}

check() {
  local mode=$1 p
  for p in build host-boot-mvk3 pgo/build plain-root rc7b-runs input annotations disc art keys nsp \
           host-boot-keep host-boot-recent; do
    [[ -d "$NGB_LOCAL/$p" ]] || fail "$mode: protected dir removed: $p"
  done
  [[ -d "$NGB_LOCAL/host-boot-open" ]] || [[ -z "$holder" ]] || fail "$mode: open-file dir removed"
  [[ ! -d "$NGB_LOCAL/host-boot-old" ]] || fail "$mode: old scratch dir survived"
  [[ ! -d "$NGB_LOCAL/zpack" ]] || fail "$mode: old zpack survived"
  if [[ -s "$T/docker.log" ]]; then
    grep -qx 'builder prune -f' "$T/docker.log" || fail "$mode: unexpected docker call: $(cat "$T/docker.log")"
    [[ "$(grep -vcx 'builder prune -f' "$T/docker.log")" -eq 0 ]] || fail "$mode: forbidden docker call"
  fi
}

finish() { [[ -n "$holder" ]] && { kill "$holder"; wait "$holder"; } 2>/dev/null || true; holder=""; }

build_tree
"$clean" --aggressive >/dev/null
check aggressive
grep -qx 'builder prune -f' "$T/docker.log" || fail "aggressive: expected docker builder prune -f"
finish

build_tree
MIN_FREE_GB=999999 "$clean" >/dev/null
check low-space
grep -qx 'builder prune -f' "$T/docker.log" || fail "low-space: expected docker builder prune -f"
finish

# Idempotent second run.
"$clean" --aggressive >/dev/null
echo "clean-local selftest OK"
