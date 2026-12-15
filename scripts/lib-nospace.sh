# shellcheck shell=bash
# Sourced by build scripts. If the repo path contains whitespace, mirror the tree into a no-space temp dir (devkitPro's
# switch_rules is not space-safe; a symlink does not help because make resolves CURDIR physically), run there, and copy
# the artifacts back. Sets NGB_BUILD_DIR (where to run make) and defines ngb_finish.
NGB_SRC_DIR="$PWD"
NGB_BUILD_DIR="$PWD"
NGB_MIRRORED=0
case "$PWD" in
  *[[:space:]]*)
    command -v rsync >/dev/null || { echo "repo path contains spaces and rsync is missing; move the repo to a path without spaces"; exit 1; }
    NGB_BUILD_DIR="${TMPDIR:-/tmp}/ngb-switch-build-$(id -u)"
    mkdir -p "$NGB_BUILD_DIR"
    echo "path has spaces; building in mirror $NGB_BUILD_DIR"
    rsync -a --delete --exclude .git --exclude build-host --exclude 'build-switch' "$NGB_SRC_DIR"/ "$NGB_BUILD_DIR"/
    NGB_MIRRORED=1
    ;;
esac
ngb_finish() {
  if [ "$NGB_MIRRORED" = 1 ]; then
    for f in ngb-switch.nro ngb-switch.nacp ngb-switch.elf; do
      [ -f "$NGB_BUILD_DIR/$f" ] && cp "$NGB_BUILD_DIR/$f" "$NGB_SRC_DIR/$f"
    done
  fi
  ls -l "$NGB_SRC_DIR"/ngb-switch.nro 2>/dev/null || true
}
