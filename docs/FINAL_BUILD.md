# Final build: the installable build, local only

The exact steps to turn **your own** *Ninja Gaiden Black* disc dump into the folder you copy to the Switch's SD card,
on an Apple Silicon Mac with Homebrew. Every command here was checked against `--help` and a dry run of the current
code (see "What was verified" at the end). After the build, run the checks in
[CONSOLE_TEST_CHECKLIST.md](CONSOLE_TEST_CHECKLIST.md). The general guide is [USER_GUIDE.md](USER_GUIDE.md); the design
is in [USER_BUILD_FLOW.md](architecture/USER_BUILD_FLOW.md) and [ADR 0010](adr/0010-user-build-driver.md).

> **Never share the built files.** `~/ngb-local/build/` (the `gen/` folder, `game_files/`, the `.nro` and
> `dist/sd/`) contains the game's own files and code generated from them. Do not upload, post, attach, commit or
> send any of it, not even "just the `.nro`". Share only logs, photos and hashes. This is not legal advice; see
> [LEGAL.md](LEGAL.md). Nothing here is published by the project, and nothing here is a release.

## What you get today (December 2026)

`tools/ngb build` ends with `dist/sd/switch/ngb-switch/ngb-switch.nro`, the **game NRO**. It boots
`game/default.xbe` through the kernel shim (ADR 0023) on its own thread and runs until the title ends, stops at the
first kernel service that is not implemented, or reaches the 60 s guest-time limit. Around it:

- **Presenter** (ADR 0024): Vulkan on NXVK when built with `--vulkan` (section 5), the libnx framebuffer otherwise
  or when the Vulkan device refuses. 1280x720 handheld, 1920x1080 docked.
- **Renderer** (ADR 0025, first slice): the title's NV2A methods are decoded on a render thread and drawn by the
  Vulkan renderer on the presenter's device (Vulkan builds with the compiled shaders) or by the CPU reference
  renderer. Every flip is shown with the overlay on top. Until the first flip, the boot status screen stands in.
  Slow bring-up code: expect low frame rates.
- **Settings overlay** (M6): Minus+R opens it, `settings.toml` lives next to the `.nro`, and an open menu parks the
  game at the scheduler's 60 Hz service tick (`GAME_PAUSE ... parked=1` in `boot-ui.log`).
- **Input**: the pad, after the overlay, goes to the Xbox gamepad bridge (`src/platform/xbox_pad_bridge.hpp`). The
  USB/XID device model that hands it to the game is still being built (M4 agent), so the title does not see the pad
  yet; rumble is wired back to the pad.
- **Save paths**: `saves/` (E:\), `saves/TDATA/<title id>` (T:\) and `saves/UDATA/<title id>` (U:\) are created
  next to the `.nro` before the boot (PLATFORM_CODE.md section 4).
- Logs next to the `.nro`: `boot-ui.log` (milestones, shareable) and `boot.log` (detailed, local only).

The **hello NRO** (section 7) is still the simplest presenter and overlay check in the console checklist.

## 1. Prerequisites (once)

```sh
brew install cmake colima docker docker-buildx shellcheck python@3.14
# Docker finds the buildx plugin only if ~/.docker/config.json lists it; `brew info docker-buildx` prints the line:
#   "cliPluginsExtraDirs": ["/opt/homebrew/lib/docker/cli-plugins"]
colima start --vm-type vz --vz-rosetta --cpus 4 --memory 12 --disk 100
docker info >/dev/null && echo "docker ok"
```

- `--vm-type vz --vz-rosetta` is required: the devkitA64 image is amd64 only and runs through Rosetta. Colima shares
  only `$HOME` with the VM, so keep everything under `~/ngb-local` (which is what the defaults do) and run the repo
  from any folder.
- `--memory 12` is our estimate: the lifted code is about 2.2 million lines of C, at about 2 GB per compile job. If
  the compiler is killed ("Killed", exit 137), raise the VM memory or run with `NGB_BUILD_JOBS=1`
  (`colima stop`, then `colima start ...` again with the new numbers).
- `shellcheck` is only for repository checks, not for the build. Ninja is not needed on the Docker path (`doctor`
  warns about it; that warning can be ignored).
- No local devkitPro is needed. `DEVKITPRO not set; Docker is available` is the expected warning.

### The devkitA64 image (used by the game build)

Nothing to do. `tools/ngb build` runs the **digest-pinned** image
`devkitpro/devkita64:20260219@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282` and Docker pulls
it on first use (about 1.4 GB). To pull it beforehand:

```sh
docker pull --platform linux/amd64 devkitpro/devkita64:20260219@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282
```

### The NXVK image (for `--vulkan` and the Vulkan hello NRO)

```sh
docker buildx build --platform linux/amd64 --load -t ngb-switch-toolchain:nxvk-c3abea1e docker/
```

It builds Mesa's NVK for Horizon at the pinned commit `c3abea1e` on top of the same pinned base
([docker/README.md](../docker/README.md), ADR 0024). Run it from the repository root. It takes a while and needs
the network once. The image also carries glslang 16.7.0 (pinned tag and commit, built in the image), and `ngb build`
compiles the renderer's shaders with it, so nothing needs installing on the Mac and the SPIR-V is the same on every
machine. An NXVK image built before this change has no glslang: rebuild it, or install glslang 16.7.0 on the Mac.

## 2. Your disc dump

```
~/ngb-local/disc/NGB.iso      your dump, outside the repository, never copied into it
~/ngb-local/annotations/      the local annotation sets (section 4)
~/ngb-local/build/            created by ngb build (work folder, logs, SD folder)
~/ngb-local/cache/            the pinned recompiler
```

`NGB_LOCAL=/other/disk/ngb-local` moves the whole area. The tools refuse an `--out` or cache inside any git
repository. A trimmed or full `.iso`/`.xiso` works; unpack archives first.

## 3. Check the machine and the dump

Run from the repository root.

```sh
tools/ngb doctor                                # installs nothing; exit 0 if nothing required is missing
tools/ngb verify-input ~/ngb-local/disc/NGB.iso # hashes default.xbe and reads its header; exit 0 = MATCH
```

`verify-input` exit codes: 0 match, 4 match on sections only (re-packed image, also fine), 1 unknown input,
3 hash list not populated, 2 error. The input is a positional path (there is no `--input` here). The NTSC-U row of
[known-hashes.md](known-hashes.md) is populated, so a correct dump says `MATCH`.

## 4. Local annotations (required)

The build needs the annotation set for your input. The reviewed ones live in `annotations/` in the repository. The
addresses found on the host boot harness that are not reviewed yet (the fiber hook, ADR 0023) live **only on your
machine**, in `~/ngb-local/annotations/<set>/` (for the NTSC-U v5 disc, `ntsc-u-5`: `hooks.json`,
`icall_targets.json`, `target.json`). Point the build at that folder:

```sh
export NGB_ANNOTATIONS_ROOT="$HOME/ngb-local/annotations"
```

Without it the build looks in the repository's `annotations/`. A game NRO or console package is **never** produced
without an annotation set for the input (PKG-6): `ngb install`, `ngb package --package-dir` and the `switch-build`
stage exit non-zero (5, "refused") when `NGB_ANNOTATIONS_ROOT` is unset, or the set is missing or empty. The console
package rc1 was built that way, the lift ran on the toolkit's own discovery and crashed with SIGBUS 0.26 s after boot.
The check runs at the `lint-annotations` stage, before the hours of discover and lift. The set's name and a hash of its
files (never their contents) go into `state.json` and into `MANIFEST.json` (`provenance.annotation_set`).
`ngb build --allow-no-annotations` is a developer escape for the synthetic lift; a console package is refused whatever
flag was used. `--annotation-set <name>` names the set when the input is not in `known-hashes.md`
(with `--accept-unknown`). The `lint-annotations` stage prints `annotation set ...: N file(s) ok` when it is picked up.
These files hold addresses only; still keep them out of the repository.

## 5. Build

```sh
export NGB_ANNOTATIONS_ROOT="$HOME/ngb-local/annotations"
export NGB_BUILD_JOBS=2        # about 2 GB of VM memory per job; use 1 if the compiler is killed

tools/ngb build --input ~/ngb-local/disc/NGB.iso --dry-run    # plan only; reads headers, writes nothing
tools/ngb build --input ~/ngb-local/disc/NGB.iso              # run; Ctrl-C is safe, re-running resumes
```

`--out` defaults to `~/ngb-local/build`. Useful options (all in `tools/ngb build --help`):

| Option | Use |
|---|---|
| `--game-files copy` | Default. Copies your disc files into the SD folder. |
| `--game-files compress` | Opt-in zpack containers, about 17 % smaller ([ADR 0020](adr/0020-install-size.md)). Slow to encode (minutes). The console decodes on read and the decode cost is **not measured on the console yet**, so keep `copy` unless you are testing exactly that (ZPACK-1). |
| `--game-files link` | Hard links instead of copies (same disk only). |
| `--from <stage>` / `--until <stage>` / `--only <stage>` | Re-run from, stop after, or run just one stage (for example `--from switch-build`). |
| `--force` | Redo every stage. |
| `--offline` | Never use the network (the recompiler must be cached). |
| `--accept-unknown` | Only if `verify-input` says UNKNOWN or UNVERIFIED and you are sure it is your disc. |

Stages: doctor, verify, extract, fetch-recompiler, parse, lint-annotations, discover, lift, apply-annotations,
switch-build, package. Each is recorded in `~/ngb-local/build/state.json`; unchanged stages are skipped.
The log of each run is `~/ngb-local/build/logs/build-<time>.log` and the compile output is
`~/ngb-local/build/logs/switch-build.log`.

### Vulkan and the NXVK image

`switch-build` picks Vulkan like this (`tools/ngb build --help`):

| Option | Result |
|---|---|
| none (default) | Vulkan **on** when Docker has the NXVK image `ngb-switch-toolchain:nxvk-c3abea1e`; otherwise **off**, and the log says so and prints the command that builds the image. |
| `--vulkan` (or `NGB_VULKAN=1`) | Vulkan on: `make ... NGB_VULKAN=1` in the NXVK image. Without the image it stops with `TOOLCHAIN MISSING` (exit 7) and the build command. |
| `--no-vulkan` (or `NGB_VULKAN=0`) | Framebuffer presenter and CPU renderer, plain pinned devkitA64 image. |

With Vulkan on, `ngb build` also compiles the renderer's shaders (`scripts/gen-pgraph-spv.sh`) with the pinned glslang
16.7.0 inside the NXVK image and passes `NGB_SPV_DIR`. If the image has none, it uses the host's `glslangValidator` only
when that reports exactly 16.7.0 (`NGB_ALLOW_UNPINNED_GLSLANG=1` accepts another and records its version). Without a
usable glslang the game NRO still presents with Vulkan but renders on the CPU; the log line `Vulkan renderer off: ...`
says why. `NGB_NXVK_DOCKER_IMAGE`
names another NXVK tag; an explicit `NGB_DEVKIT_DOCKER_IMAGE` is always used as given (auto then leaves Vulkan off
unless it is the NXVK tag). To rebuild only the NRO with Vulkan:

```sh
NGB_LOCAL=~/ngb-local tools/ngb build --input ~/ngb-local/disc/NGB.iso --from switch-build --vulkan
```

### Profile-guided optimisation (optional, local profile; ADR 0042)

`switch-build` can compile the lifted C with a **training profile** from your own disc: GCC then lays out hot and cold
code and inlines along the paths the game really takes (the A57's instruction cache and TLB are the target; the gain
shows only on the console). The profile is game-derived: it stays in your `--out` folder, never in the repository.

```sh
# Once per lift (about 5 minutes on an M1 under colima; Docker on an arm64 host, everything under $HOME):
tools/host-boot/pgo-train.sh --out ~/ngb-local/build --script ~/ngb-local/input/gameplay-long.txt \
  --cache ~/ngb-local/plain-root/cache
# Then build or install with it:
tools/ngb install --input ~/ngb-local/disc/NGB.iso --package-dir <dir>      # uses ~/ngb-local/build/pgo
tools/ngb pgo check --profile ~/ngb-local/build/pgo --out ~/ngb-local/build    # does it match the lift?
```

| Option | Result |
|---|---|
| none (default) | PGO **on** when `<out>/pgo` holds a profile that matches the lift (`pgo-train.sh` writes it there by default); otherwise off, and when a profile is there but stale the log says `PGO off: ...` and why. `NGB_PGO=<dir>` names another folder. |
| `--pgo <dir>` (or `NGB_PGO=<dir>`) | `make ... NGB_PGO_USE=/pgo`: `-fprofile-use -fprofile-partial-training -freorder-blocks-and-partition` on the lifted C, plus the hot-function order when the folder holds a `func_order.ld` (`ngb profile --order`). The stage stops if the profile does not match the lift (other generated C, prelude headers, toolkit or GCC version): retrain after re-lifting. |
| `--no-pgo` (or `NGB_PGO=off`) | No PGO, even when `NGB_PGO` is set. |

How the profile matches a console build without a console: `pgo-train.sh` builds the console-layout host harness on
Linux arm64 with GCC 15.2.0 (devkitA64's GCC) and exactly the Switch Makefile's flags for the lifted C, with the lift
mounted at the same container paths (`/gen`, `/work`), then runs the intro and your scripted gameplay. GCC's
per-function checksums are then identical to the Switch build's (checked: 0 mismatches over all 13,139 lifted
functions); a function whose checksum differed would be a compile error, never a silent wrong profile.

### Expected time

Not measured end to end on this machine yet (the earlier stages were: `lift` about 2 minutes, `discover` about
1.5 minutes; the first full compile of `gen/` has not been timed). Estimates, all (E): extract, parse, lint,
discover, lift and apply-annotations together under 10 minutes; `switch-build` (about 2.2 million lines of C,
amd64 container under Rosetta, 2 jobs) tens of minutes to a couple of hours; `package` with `copy` a couple of
minutes, with `compress` plus 3 to 5 minutes (ADR 0020, M1, 8 threads). Plan for one long session the first time;
later runs only redo what changed.

## 6. Output and the SD card

```
~/ngb-local/build/dist/sd/switch/ngb-switch/
  ngb-switch.nro
  game/        your disc files (default.xbe and the rest)
  saves/       empty; the game NRO creates TDATA/<title id> (T:) and UDATA/<title id> (U:) at start
  cache/       empty
  logs/        empty; the game fills it
~/ngb-local/build/dist/MANIFEST.json   sizes, hashes, warnings (stays here)
```

Copy **the contents of `dist/sd/`** to the root of the SD card (so the card gets `switch/ngb-switch/...`). With the
card mounted, for example, as `/Volumes/SWITCHSD`:

```sh
rsync -rtv --exclude '.DS_Store' ~/ngb-local/build/dist/sd/ /Volumes/SWITCHSD/
sync && diskutil eject /Volumes/SWITCHSD
```

- Format the card **exFAT** (files over 4 GiB cannot live on FAT32; the build warns).
- To update later, rebuild and copy only `switch/ngb-switch/ngb-switch.nro`; keep `saves/`.
- Launch from the homebrew menu opened **through a game title** (application mode), not from the Album (applet
  mode has too little memory). Settings are stored in `settings.toml` next to the `.nro` (created on the first save
  from the overlay).
- How your Switch runs homebrew is your own responsibility and is not covered here.

### The console package (recommended for a test on the Switch)

```sh
export NGB_ANNOTATIONS_ROOT="$HOME/ngb-local/annotations"
tools/ngb install --input ~/ngb-local/disc/NGB.iso --package-dir "<a folder outside any repository>" --vulkan
```

It runs the stages up to `switch-build` (reusing what is done) and writes `ngb-switch.nro`, `INSTALL.txt`,
`MANIFEST.json` and `switch-sd/` (copy its contents to the SD card root) into the package folder, with the default
`settings.toml` and the game files as zpack containers (`--no-compress` for copies; `default.xbe` always stays as
it is). The packer compresses only when the `.nro` has the zpack reader (marker `NGB-ZPACK-READER v1`, PR #111);
an older `.nro` gets copies and a warning. The default is zpack v2 (ADR 0034, ZPACK-2b): reference blocks that
name blocks of other files (lossless, 5.29 GB to 4.70 GB, about 11 % smaller); it needs an `.nro` with the `NGB-ZPACK-READER v2` marker (an older one gets v1 with a warning). `--zpack-version 1` writes the v1 layout. From an existing build: `tools/ngb package --package-dir <dir>`. The
package folder is refused inside a git work tree, and only those four names are ever replaced in it. On macOS,
copy to the card with `rsync -rtv` as above, not by dragging `switch/` in Finder (that replaces the whole folder).

### Smoke run (part of the package verify)

```sh
tools/ngb package --verify --smoke --out <the build folder> --package-dir "<the package folder>" [--smoke-seconds 120]
```

`tools/ngb install` runs it by default after packaging (`--no-smoke` skips it; `--smoke-seconds N`). It checks that
`MANIFEST.json` records the annotation set and the lift hash, that the build state's lift folder (`gen-promoted/` etc.)
hashes to the same value and that the state's NRO is the package's NRO. Then it builds the host harness
(`tools/host-boot/build.sh`, cached under `$NGB_CACHE/smoke-host-boot/<lift hash>`, never in `~/ngb-local/build`) from
that lift and runs it on the package's own `game/` for N seconds of guest time (default 120) with no input and
`NGB_ICALL_STRICT=1`. It passes only if: the harness exits 0 (no signal, no abort, no strict icall miss), `end=time-limit`,
guest time is within 2 % of N, `icall_misses=0`, vblanks are at least 90 % of 60 x N, flips (frames presented) at least
20 x N and at least one game file was opened (the boot logos and the attract sequence; ADR 0034's runs reach the attract
movie at about 85 to 90 s; a real 120 s no-input run measured 7,181 flips, 7,200 vblanks, 271 files opened). It prints `smoke PASS: guest_s=... frames=... vblanks=... flips=... faults=0` and stores
the numbers under `smoke` in `MANIFEST.json`. `frames` is the renderer's frame count when the run had one, else the flips.
The harness runs on a throwaway root under `$NGB_CACHE/smoke-run/` (`game/` a symlink to the package's game files, `saves/`, `cache/`, `logs/` fresh and deleted afterwards): nothing is written inside the package, and `--verify` fails if the package's `saves/`, `cache/` or `logs/` are not empty. It is local only (the harness is never built in CI) and a lift change after packaging fails the provenance check.

### Home-menu forwarder (optional)

```sh
tools/ngb package --package-dir "<folder>" --forwarder [--prod-keys ~/.switch/prod.keys] [--nsp-icon icon.jpg]
```

(also `tools/ngb install ... --forwarder`) writes `ngb-switch.nsp`, a forwarder title that starts
`sdmc:/switch/ngb-switch/ngb-switch.nro` in application mode from the HOME menu. Sources are fetched at build time and
pinned by commit and SHA-256 in `tools/ngbtool/forwarder.lock.json` (nro-forwarder v2.4.1, ISC, built in the same
devkitA64 image as the game; hacBrewPack v3.05, GPL-2.0, built from source and run as a separate program). Title ID
`0x05` + 11 hex digits of `sha256("ngb-switch-forwarder:v1")` + `000`. The NSP is encrypted with the keys of your own
console (`--prod-keys`, `NGB_PROD_KEYS` or `~/.switch/prod.keys`, dumped with Lockpick_RCM); they are read in place and
never copied into the package, the logs or the manifest. Without keys, `--forwarder` still builds and caches the
unencrypted inputs (exefs, control, romfs) under `$NGB_CACHE/forwarder/`, prints one warning and skips the NSP; the
package step does not fail (or create the forwarder on the console with Sphaira). `--nsp-icon` / `NGB_NSP_ICON`: a
256x256 baseline JPEG without EXIF; default `assets/icon/ngb-icon.jpg` when present, else a plain dark icon.
Risks: needs Atmosphere with signature patches; installed unsigned titles can be flagged online, so stay offline or
use emuMMC; a firmware update can break the patches. Not legal advice; lawyer review owed. `--verify` checks the NSP's
PFS0 and NCA entries and the unencrypted inputs (NACP fields, `nextNroPath`).

### Verify the package before it goes on the card

```sh
tools/ngb package --verify --package-dir "<the package folder>"             # about a minute for a full game
tools/ngb package --verify --dry-run --package-dir "<the package folder>"   # also reads files through the loader
tools/ngb package --verify --deep --package-dir "<the package folder>"      # also decodes every zpack block (slow)
```

Exit 0 and `package OK`, or exit 1 and a list of problems (nothing is copied or changed). `--verify` checks:

- the paths the NRO resolves are there under `switch-sd/switch/ngb-switch/`: `ngb-switch.nro`, `settings.toml`,
  `game/default.xbe` (a plain file: the NRO reads it outside the VFS) and the folders `game/`, `saves/`, `cache/`, `logs/`
  (`src/platform/path_map.cpp`: D: is `game/`, E: `saves/`, X/Y/Z/C `cache/`; `tools/tests/test_pkgverify.py` pins them);
- the top-level `ngb-switch.nro` is byte-identical to the `switch-sd` copy and to `nro_sha256` in `MANIFEST.json`;
- every file in `MANIFEST.json`'s `file_list` exists with the listed size and SHA-256, and no other file is in
  the package (the list holds paths, sizes and hashes only; zpack files also carry the original size and SHA-256);
- every zpack container's header and block table validate (the checks `ZpackVfs` makes), its decoded size and hash
  match the manifest, and the NRO carries the `NGB-ZPACK-READER v1` marker (`v2` for a v2 package; a v2 container's base files must exist and
  match); `--deep` decodes every block (with its bases) as well;
- `settings.toml` parses and equals `src/settings/default_settings.toml`.

`--dry-run` is the host dry run of the loader. It compiles `tests/kshim/pkg_dryrun.cpp` (needs `make`, a C++17 compiler
and libzstd with headers; built into `$NGB_CACHE`, default `~/ngb-local/cache/pkg-dryrun`, outside the repository) and
runs it on `switch-sd/switch/ngb-switch`. For `default.xbe` plus a sample of game files (smallest, largest, evenly
spread, 12 in all) it does what the game's file calls do: `NtCreateFile` on `\Device\CdRom0\<path>`, the drive and path
mapper, case-insensitive lookup (the sample also asks for `DEFAULT.XBE`), `ZpackVfs` over the POSIX backend
(every block's CRC checked), then reads the file to its end (large files: head, middle and tail). The sizes must equal the
manifest's, and files stored as they are must read back byte-identical. It is not the console backend (libnx
file calls), so a pass does not prove the SD card or memory behave. CI runs it on a synthetic package
(`tools/tests/test_pkgverify.py`, job `package-dryrun`).

The package also holds `TEST-CHECKLIST.txt` (what to try on the console, how to report, the NRO sha256 and size filled
in) and a plain step-by-step `INSTALL.txt`. Both come from `tools/ngbtool/templates/` and are covered by tests.

### Deliver the package in one command

`scripts/deliver-package.sh [--dry-run] [--skip-deep] <package-dir> <iso-folder> <version>` refuses unless the package
passes `ngb package --verify` (and `--deep`) and its MANIFEST has `smoke.ok`, `renderer=vulkan` and an `annotation_set`;
builds `ngb-switch-<version>.zip` (stored, `unzip -t` checked) in a scratch dir next to the package, keeps more than 15 GB
free at every step, then replaces only `switch-sd/`, `ngb-switch-*.zip`, `INSTALL.txt`, `TEST-CHECKLIST.txt` and
`MANIFEST.json` in the folder (the disc image, icons and photos are never touched), verifies in place and prints the NRO and
zip sha256, sizes and version. `--dry-run` runs the checks and lists what it would delete and move.

To read what a console run wrote: `python3 -I scripts/diag-summary logs/diag-007.txt [more ...]` prints build, mode, dock,
preset, per-preset frame times, memory peaks against the budget, stalls, WAIT lines, the CRASH line and the first-boot restart.

### Reproducible NRO

The game NRO is built by the pinned devkitA64 image, from the generated C of your disc, with this command (the build
log `~/ngb-local/build/logs/switch-build.log` shows the exact line after `$`):

```sh
docker run --rm --platform linux/amd64 -u "$(id -u):$(id -g)" \
  --mount type=bind,src=<out>/build/tree,dst=/work --mount type=bind,src=<out>/gen,dst=/gen,readonly \
  --mount type=bind,src=<toolkit>,dst=/toolkit,readonly -w /work -e DEVKITPRO=/opt/devkitpro \
  devkitpro/devkita64:20260219@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282 \
  make APP=ngb-switch NGB_GEN_DIR=/gen NGB_TOOLKIT_DIR=/toolkit -j2
```

(with `--vulkan`, the NXVK image replaces the image and `NGB_VULKAN=1 NGB_SPV_DIR=...` is added). In practice run
`tools/ngb build --input <disc> --from switch-build` and it does exactly this. `MANIFEST.json` of the package records
`reproducibility`: the NRO sha256, this repository's commit, the toolkit commit, the toolchain kind, image name and
local image id. Two builds can only be compared with the same disc, the same repository commit and the same image id.
If their NRO hashes differ, compare the two `build/tree` folders and the `.nro` sections (`nacptool`/`elf` build ids)
before suspecting the toolchain. See "Reproducibility finding" at the end of this file.

## 7. The test NROs for the console checklist

These contain none of the game and come from this repository's code only. Build them with the repository script,
which streams only git-tracked files into the container and works from a path with spaces:

```sh
O=~/ngb-local/build/switch-nro
scripts/switch-build-local.sh                  # ngb-switch (hello), ngb-diag, ngb-sched -> $O
cp "$O/ngb-switch.nro" "$O/ngb-hello-fb.nro"   # keep the framebuffer hello; the next build overwrites ngb-switch.nro
# Vulkan hello NRO (needs the NXVK image from section 1):
NGB_DEVKIT_DOCKER_IMAGE=ngb-switch-toolchain:nxvk-c3abea1e scripts/switch-build-local.sh APP=ngb-switch NGB_VULKAN=1
mv "$O/ngb-switch.nro" "$O/ngb-hello-vk.nro"
```

The hello NROs are also named `ngb-switch.nro` before the renames: never copy one over the game NRO on the card. Put
each test NRO in its own folder, for example `/switch/ngb-hello/`, `/switch/ngb-diag/`, `/switch/ngb-sched/`. The
`ngb-bench-*.nro` files are CI artefacts: `gh run download <id> -n ngb-bench -D ~/ngb-local/bench-nro` (find `<id>`
with `gh run list --workflow bench.yml --branch main --limit 1`).

## 8. Troubleshooting

| You see | Do this |
|---|---|
| `docker daemon not running` or `TOOLCHAIN MISSING` (exit 7) | `colima start --vm-type vz --vz-rosetta --cpus 4 --memory 12`, then re-run the same command. |
| `exec format error` or the image refuses to start | Colima was started without Rosetta. `colima stop`, then start with the flags above. |
| `buildx` is unknown or the NXVK build fails on `COPY` | `brew install docker-buildx` and add the plugin directory to `~/.docker/config.json` (section 1). |
| compiler `Killed`, exit 137, in `switch-build.log` | Out of VM memory. Raise `--memory`, or `NGB_BUILD_JOBS=1`, then re-run (it resumes at `switch-build`). |
| "not wired yet" / "not implemented yet" (exit 6) | Your checkout is older than the stage. `git pull`, run again. |
| `lint-annotations` says no annotation set for this input | `NGB_ANNOTATIONS_ROOT` is not set in this shell, or the set name does not match; `ls ~/ngb-local/annotations`. |
| `UNKNOWN INPUT` (exit 1) or `UNVERIFIED` (exit 3) | Not the supported release, or a damaged dump. Re-dump, or `--accept-unknown` at your own risk. |
| "refusing --out ... inside the ngb-switch repository" (exit 5) | Use `--out ~/ngb-local/build` or another folder outside any repository. |
| "another `ngb build` (pid N) is using ..." | Wait, or use another `--out`. |
| "offline mode: ... not in the cache" | Run `tools/ngb fetch-recompiler` once online. |
| Switch build error in `switch-build.log` | Share only the error lines (never `gen/` or the log's quoted code). Re-run `--from switch-build`. |
| The NRO does not start from hbmenu | Launch through a game title (application mode). Check `switch/ngb-switch/game/default.xbe` exists on the card. |
| `boot.log` or the console report shows an unimplemented kernel service | Expected at this stage (M4). Photograph the report; share `boot-ui.log`, not `boot.log` (it can name game files). |
| `Vulkan off: the NXVK image ... is not present` in the build log | Build the NXVK image (section 1) or pass `--no-vulkan` to silence it. |
| `Vulkan renderer off: ... glslangValidator` (not found, or not the pinned 16.7.0) | Rebuild the NXVK image (section 1), then `--from switch-build --vulkan` again. |
| `RENDERER kind=cpu` in `boot-ui.log` on a Vulkan build | The Vulkan device did not open on the console (framebuffer fallback) or the shaders were missing at build time; the `reason=` says which. |

Every other `ngb` message is in the [USER_GUIDE.md](USER_GUIDE.md) troubleshooting table.

## What was verified

On 2026-12-15, in the repository at `origin/main` `59843bf`: `tools/ngb --help`, `build --help`, `doctor --help`,
`package --help`, `verify-input --help`; `tools/ngb doctor` (0 failed, 2 warnings: ninja, DEVKITPRO); and
`tools/ngb build --dry-run --input ~/ngb-local/disc/NGB.iso` (passes, exit 0; plan shows `switch-build` and
`package` would run). Not run: a real build, `verify-input` on the disc, the NXVK image build and the
`scripts/switch-build-local.sh` builds.

On 2026-12-15, on branch `feat/game-nro` (PR #66), on an Apple Silicon Mac with colima: `NGB_LOCAL=~/ngb-local tools/ngb
build --input ~/ngb-local/disc/NGB.iso --from switch-build --vulkan` exited 0 in 859 s wall time (this run also
redid `discover` and `lift` because the code had changed, then `switch-build` with `NGB_BUILD_JOBS` unset and
`package`). The log said `Vulkan on: NXVK image ngb-switch-toolchain:nxvk-c3abea1e found` and `SPIR-V headers
generated`. The game NRO was 39,131,333 bytes. It has not been run on a console.

## Reproducibility finding

On 2026-12-16, `scripts/switch-build-local.sh ngb-switch` (the repository's own hello NRO, the pinned devkitA64 image,
same commit, built twice in a row) gave two different NRO hashes (`0f08fd30...` and `7a47dfb9...`, both 940,229
bytes). `cmp` shows only 40 bytes differ: the 20-byte build id in the NRO header (offset 0x40) and the same 20 bytes in
the embedded ELF build-id note. All code and data are identical. The build id is a hash the linker computes over the
unstripped ELF, so something outside the loaded image changes between runs; the likely cause (not confirmed) is
the script's `mktemp -d` source folder, whose random name ends up in the debug info. `tools/ngb build` compiles in a
fixed `/work`, so its builds may be stable; that was not measured here (no disc). The game NRO was not rebuilt twice.
Compare packages by the file hashes in `MANIFEST.json` and treat a differing NRO hash with identical sizes as
this build-id effect before suspecting anything else.
