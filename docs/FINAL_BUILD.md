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

`tools/ngb build` ends with `dist/sd/switch/ngb-switch/ngb-switch.nro`. That game NRO is the **M4 boot build** (ADR
0023): it boots `game/default.xbe` through the kernel shim, runs until the title ends or stops at the first kernel
service that is not implemented, shows a text report on the console and writes `boot.log` next to the `.nro`.
It has no video presenter or settings overlay yet. The presenter, the overlay menu and the Vulkan path live in the
separate **hello NRO** (section 7), which the console checklist also uses.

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

### The NXVK image (only for the Vulkan hello NRO, section 7)

```sh
docker buildx build --platform linux/amd64 --load -t ngb-switch-toolchain:nxvk-c3abea1e docker/
```

It builds Mesa's NVK for Horizon at the pinned commit `c3abea1e` on top of the same pinned base
([docker/README.md](../docker/README.md), ADR 0024). Run it from the repository root. It takes a while and needs
the network once.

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

Without it the build looks in the repository's `annotations/`, finds no set and continues without the hook; the
result will not boot. The `lint-annotations` stage prints `annotation set ...: N file(s) ok` when it is picked up.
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

**Mismatch to know about (reported to the owner):** `tools/ngb build` cannot select Vulkan. The `switch-build` stage
runs a fixed `make APP=ngb-switch NGB_GEN_DIR=... NGB_TOOLKIT_DIR=... -j<n>` (`tools/ngbtool/switchbuild.py`
`make_args`), and in the `Makefile` the `NGB_VULKAN=1` switch exists only in the hello branch (no `NGB_GEN_DIR`).
So `NGB_VULKAN=1` has no effect on the game NRO, and the game NRO links no NXVK. You may still point the stage at the
NXVK image, which is accepted and harmless but changes nothing:

```sh
NGB_DEVKIT_DOCKER_IMAGE=ngb-switch-toolchain:nxvk-c3abea1e tools/ngb build --input ~/ngb-local/disc/NGB.iso --from switch-build
```

Use the default pinned image for the game build. Vulkan is exercised by the hello NRO (section 7).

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
  saves/       empty; the game fills it (T: maps to saves/TDATA/<title id>)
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
  mode has too little memory). Settings are stored next to the `.nro` when the settings store is wired (see the
  checklist).
- How your Switch runs homebrew is your own responsibility and is not covered here.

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
| `boot.log` or the console report shows an unimplemented kernel service | Expected at this stage (M4). Attach `boot.log` (text only) to the issue. |

Every other `ngb` message is in the [USER_GUIDE.md](USER_GUIDE.md) troubleshooting table.

## What was verified

On 2026-12-15, in the repository at `origin/main` `59843bf`: `tools/ngb --help`, `build --help`, `doctor --help`,
`package --help`, `verify-input --help`; `tools/ngb doctor` (0 failed, 2 warnings: ninja, DEVKITPRO); and
`tools/ngb build --dry-run --input ~/ngb-local/disc/NGB.iso` (passes, exit 0; plan shows `switch-build` and
`package` would run). Not run: a real build, `verify-input` on the disc, the NXVK image build and the
`scripts/switch-build-local.sh` builds.
