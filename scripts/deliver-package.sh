#!/usr/bin/env bash
# Deliver a verified console package into the folder the founder keeps next to the disc image, in one safe command.
#
#   scripts/deliver-package.sh [--dry-run] [--skip-deep] [--min-free-gb N] <package-dir> <iso-folder> <version>
#
# 1. Refuses unless <package-dir> passes `ngb package --verify` (plus --deep unless --skip-deep) and its MANIFEST.json
#    has smoke.ok = true, renderer = vulkan, an annotation_set and provenance game_speed = on (ADR 0040).
# 2. Builds ngb-switch-<version>.zip in a scratch dir next to the package (zip -r -0 -X of switch-sd/switch, run from
#    inside switch-sd) and runs `unzip -t` on it.
# 3. Checks free space stays above 15 GB (--min-free-gb) before every step.
# 4. Only then, in <iso-folder>: deletes switch-sd/ and any ngb-switch-*.zip, and moves in the fresh switch-sd/,
#    INSTALL.txt, TEST-CHECKLIST.txt, MANIFEST.json and the zip. Those are the ONLY names it may delete or replace
#    (the allowlist below); the disc image, icons, photos and everything else in the folder are never touched.
# 5. Runs `ngb package --verify` on <iso-folder> and prints the NRO and zip sha256, the sizes and the version.
#
# --dry-run: runs every check (verify, manifest, space) and prints what would be deleted and moved; changes nothing.
# Environment: NGB_TOOL overrides the ngb entry point (default: tools/ngb of this repo).
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ngb=${NGB_TOOL:-$here/../tools/ngb}

# The allowlist: the only names in <iso-folder> this script deletes or replaces. Nothing else is ever removed.
ALLOW_DIR="switch-sd"
ALLOW_FILES=(INSTALL.txt TEST-CHECKLIST.txt MANIFEST.json)
ALLOW_ZIP_GLOB="ngb-switch-*.zip"

dry=0
deep=1
min_free_gb=15
args=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --dry-run) dry=1 ;;
    --skip-deep) deep=0 ;;
    --min-free-gb) shift; min_free_gb=${1:?--min-free-gb needs a number} ;;
    -h|--help) sed -n '2,19p' "${BASH_SOURCE[0]}"; exit 0 ;;
    --) shift; args+=("$@"); break ;;
    -*) echo "deliver-package: unknown option $1" >&2; exit 2 ;;
    *) args+=("$1") ;;
  esac
  shift
done
if [[ "${#args[@]}" -ne 3 ]]; then
  echo "usage: deliver-package.sh [--dry-run] [--skip-deep] [--min-free-gb N] <package-dir> <iso-folder> <version>" >&2
  exit 2
fi
case "$min_free_gb" in ''|*[!0-9]*) echo "deliver-package: --min-free-gb must be a whole number" >&2; exit 2 ;; esac
pkg_in=${args[0]}
iso_in=${args[1]}
version=${args[2]}

die() { echo "deliver-package: REFUSED: $*" >&2; exit 1; }
say() { echo "deliver-package: $*"; }

# The version becomes part of a file name: letters, digits, dot, underscore, dash only.
case "$version" in
  ''|*[!0-9A-Za-z._-]*|.*) die "version '$version' must use only letters, digits, . _ - (and not start with a dot)" ;;
esac
[[ -d "$pkg_in" ]] || die "package dir '$pkg_in' is not a directory"
[[ -d "$iso_in" ]] || die "iso folder '$iso_in' is not a directory"
pkg=$(cd "$pkg_in" && pwd -P)
iso=$(cd "$iso_in" && pwd -P)
[[ "$pkg" != "$iso" ]] || die "package dir and iso folder are the same folder"
case "$pkg/" in "$iso"/*) die "package dir is inside the iso folder" ;; esac
case "$iso/" in "$pkg"/*) die "iso folder is inside the package dir" ;; esac
[[ -x "$ngb" ]] || [[ -f "$ngb" ]] || die "ngb tool not found at $ngb"
for t in zip unzip python3; do command -v "$t" >/dev/null 2>&1 || die "$t is required"; done
if command -v sha256sum >/dev/null 2>&1; then sha() { sha256sum "$1" | cut -d' ' -f1; }
else sha() { shasum -a 256 "$1" | cut -d' ' -f1; }; fi

for n in switch-sd INSTALL.txt TEST-CHECKLIST.txt MANIFEST.json; do
  [[ -e "$pkg/$n" ]] || die "package dir has no $n"
done
[[ ! -L "$pkg/switch-sd" ]] && [[ -d "$pkg/switch-sd/switch" ]] || die "package dir has no real switch-sd/switch folder"

# Free space in GiB (whole, rounded down) of the volume holding $1.
free_gb() { df -Pk "$1" | awk 'NR==2 { printf "%d\n", $4 / 1048576 }'; }
volume_of() { df -Pk "$1" | awk 'NR==2 { print $1 }'; }
space_ok() { # label, then the folders to check
  local label=$1 d f
  shift
  for d in "$@"; do
    f=$(free_gb "$d")
    [[ "$f" -gt "$min_free_gb" ]] || die "free space on $(volume_of "$d") is ${f} GB (needs more than $min_free_gb GB) before: $label"
  done
  say "free space ok before: $label ($min_free_gb GB floor)"
}

# ---- 1. verify -------------------------------------------------------------------------------------------------
space_ok "verify" "$pkg" "$iso"
say "verifying $pkg"
"$ngb" package --verify --package-dir "$pkg" || die "package --verify failed"
if [[ "$deep" = 1 ]]; then
  "$ngb" package --verify --deep --package-dir "$pkg" || die "package --verify --deep failed"
fi

read_manifest() { # prints: nro_sha256 nro_bytes, or exits 1 with the reason
  python3 -I - "$1" <<'PY'
import json, sys
m = json.load(open(sys.argv[1] + "/MANIFEST.json"))
prov = m.get("provenance") or {}
repro = m.get("reproducibility") or {}
sm = m.get("smoke")
if not isinstance(sm, dict) or sm.get("ok") is not True:
    sys.exit("MANIFEST has no passing smoke run (smoke.ok must be true)")
renderer = prov.get("renderer") or repro.get("renderer")
if renderer != "vulkan":
    sys.exit("MANIFEST renderer is %r, not 'vulkan'" % (renderer,))
ann = prov.get("annotation_set")
if not ann:
    sys.exit("MANIFEST records no annotation_set")
if prov.get("game_speed") != "on":
    sys.exit("MANIFEST provenance game_speed is %r, not 'on': the annotation set lacks the ADR 0040 game-speed names "
             "(the console would run in slow motion below 60 fps); add them, rebuild, repackage and smoke again"
             % (prov.get("game_speed"),))
print(m["nro_sha256"], m["nro_bytes"])
PY
}
info=$(read_manifest "$pkg") || die "manifest check failed (see above)"
nro_sha=${info% *}
nro_bytes=${info#* }
nro="$pkg/switch-sd/switch/ngb-switch/ngb-switch.nro"
[[ -f "$nro" ]] || die "ngb-switch.nro missing from the package"
[[ "$(sha "$nro")" = "$nro_sha" ]] || die "NRO sha256 differs from the manifest"
say "manifest ok: smoke.ok, renderer=vulkan, annotation_set present, game_speed=on; NRO $nro_sha"

zipname="ngb-switch-$version.zip"
pkg_kb=$(du -sk "$pkg" | cut -f1)

# Where it will go: what the script would delete, from the allowlist only.
planned=()
if [[ -e "$iso/$ALLOW_DIR" ]] || [[ -L "$iso/$ALLOW_DIR" ]]; then planned+=("$iso/$ALLOW_DIR/ (whole folder)"); fi
for z in "$iso"/$ALLOW_ZIP_GLOB; do
  if [[ -f "$z" ]] || [[ -L "$z" ]]; then planned+=("$z"); fi
done
for n in "${ALLOW_FILES[@]}"; do
  if [[ -e "$iso/$n" ]] || [[ -L "$iso/$n" ]]; then planned+=("$iso/$n"); fi
done

if [[ "$dry" = 1 ]]; then
  say "DRY RUN: nothing was changed. Checks passed."
  say "would build $zipname in a scratch dir next to $pkg and run unzip -t"
  for p in ${planned[@]+"${planned[@]}"}; do say "would delete: $p"; done
  say "would move into $iso: switch-sd/ INSTALL.txt TEST-CHECKLIST.txt MANIFEST.json $zipname"
  say "version $version, NRO sha256 $nro_sha, NRO $nro_bytes bytes, package $((pkg_kb / 1024)) MiB"
  exit 0
fi

# ---- 2. zip in a scratch dir next to the package ---------------------------------------------------------------
scratch=
cleanup() { if [[ -n "$scratch" ]] && [[ -d "$scratch" ]]; then rm -rf -- "$scratch"; fi; }
trap cleanup EXIT
space_ok "zip" "$pkg" "$iso"
scratch=$(mktemp -d "$(dirname "$pkg")/.deliver-scratch.XXXXXX")
zip_path="$scratch/$zipname"
say "building $zipname (stored, no compression)"
(cd "$pkg/switch-sd" && zip -r -0 -X -q "$zip_path" switch) || die "zip failed"
space_ok "unzip -t" "$pkg" "$iso"
unzip -tq "$zip_path" >/dev/null || die "unzip -t reports a damaged zip"
say "zip tested ok"

# ---- 3. replace in the iso folder (allowlist only) -------------------------------------------------------------
# A different volume means the move is a copy: the iso volume must keep the floor after it.
if [[ "$(volume_of "$pkg")" != "$(volume_of "$iso")" ]]; then
  need_gb=$(( (pkg_kb + $(du -sk "$zip_path" | cut -f1)) / 1048576 + 1 ))
  f=$(free_gb "$iso")
  [[ $((f - need_gb)) -gt "$min_free_gb" ]] || die "moving ~${need_gb} GB onto $(volume_of "$iso") would leave less than $min_free_gb GB free (has ${f} GB)"
fi
space_ok "delete and move" "$pkg" "$iso"

[[ ! -L "$iso/$ALLOW_DIR" ]] || rm -f -- "$iso/${ALLOW_DIR:?}"
if [[ -d "$iso/$ALLOW_DIR" ]]; then rm -rf -- "$iso/${ALLOW_DIR:?}"; fi
for z in "$iso"/$ALLOW_ZIP_GLOB; do
  if [[ -f "$z" ]] || [[ -L "$z" ]]; then rm -f -- "$z"; fi
done
for n in "${ALLOW_FILES[@]}"; do
  if [[ -e "$iso/$n" ]] || [[ -L "$iso/$n" ]]; then rm -f -- "${iso:?}/$n"; fi
done
mv -- "$pkg/switch-sd" "$iso/switch-sd"
mv -- "$pkg/INSTALL.txt" "$iso/INSTALL.txt"
mv -- "$pkg/TEST-CHECKLIST.txt" "$iso/TEST-CHECKLIST.txt"
mv -- "$pkg/MANIFEST.json" "$iso/MANIFEST.json"
mv -- "$zip_path" "$iso/$zipname"

# ---- 4. verify in place and report -----------------------------------------------------------------------------
say "verifying in place: $iso"
"$ngb" package --verify --package-dir "$iso" || die "in-place verify FAILED: the folder is delivered but not valid, rebuild it"
if [[ "$deep" = 1 ]]; then
  "$ngb" package --verify --deep --package-dir "$iso" || die "in-place deep verify FAILED"
fi
unzip -tq "$iso/$zipname" >/dev/null || die "in-place unzip -t failed"
nro_here="$iso/switch-sd/switch/ngb-switch/ngb-switch.nro"
[[ "$(sha "$nro_here")" = "$nro_sha" ]] || die "NRO sha256 changed during delivery"
zip_bytes=$(wc -c <"$iso/$zipname" | tr -d ' ')
say "DELIVERED version $version into $iso"
say "NRO sha256 $(sha "$nro_here")  ($nro_bytes bytes)"
say "zip sha256 $(sha "$iso/$zipname")  ($zip_bytes bytes, $zipname)"
say "switch-sd $(du -sk "$iso/switch-sd" | cut -f1) KiB on disk"
