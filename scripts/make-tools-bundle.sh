#!/usr/bin/env bash
# Pack the user-side tools (tools/ngb, tools/ngbtool) with licence and legal notes into a tarball.
# Usage: scripts/make-tools-bundle.sh OUTDIR [VERSION]   -> OUTDIR/ngb-tools-VERSION.tar.gz (reproducible ordering/mtime)
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
out="${1:?usage: make-tools-bundle.sh OUTDIR [VERSION]}"
ver="${2:-dev}"
mkdir -p "$out"
stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
root="$stage/ngb-tools-$ver"
mkdir -p "$root/tools"
cp -R tools/ngb tools/ngbtool "$root/tools/"
find "$root" -name __pycache__ -prune -exec rm -rf {} +
cp LICENSE docs/LEGAL.md "$root/"
tar --sort=name --mtime='2000-01-01 00:00Z' --owner=0 --group=0 --numeric-owner -C "$stage" -czf "$out/ngb-tools-$ver.tar.gz" "ngb-tools-$ver" 2>/dev/null \
  || tar -C "$stage" -czf "$out/ngb-tools-$ver.tar.gz" "ngb-tools-$ver"   # bsdtar (macOS) lacks --sort
ls -l "$out/ngb-tools-$ver.tar.gz"
