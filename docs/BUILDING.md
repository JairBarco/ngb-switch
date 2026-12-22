# Building ngb-switch

Two builds, both free of game data:

| Build | What | Needs | Command |
|---|---|---|---|
| Host | portable core, platform layer (`src/platform`), settings library and their unit tests (`src/core`, `src/platform`, `src/settings`, `tests/`) | CMake, a C++17 compiler, pthreads | `scripts/build-host.sh` |
| Switch | `ngb-switch.nro` hello-world and `ngb-diag.nro` console diagnostics (`src/switch`) | Docker **or** devkitPro | `scripts/build-switch-docker.sh` or `scripts/build-switch.sh` |

Repo paths with spaces: the Switch Makefile (devkitPro `switch_rules`, recursive `make -C`) is not space-safe, and a
symlink does not help because make resolves `CURDIR` physically. `scripts/build-switch-docker.sh` is unaffected (the repo
is bind-mounted at `/work`). `scripts/build-switch.sh` detects a space in the path, mirrors the tree with `rsync` into
`$TMPDIR/ngb-switch-build-<uid>`, builds there and copies the `.nro` back (`scripts/lib-nospace.sh`). Running plain
`make` in such a path stops early with an explanatory error. The mirror and the Docker path are **unverified** here (no
devkitPro or Docker on the author's Mac); the early error was checked with `make -n`.
Host builds with CMake are fine.

## Host build and tests (macOS, Linux, WSL)

```sh
# macOS:          brew install cmake            (Xcode command line tools give the compiler)
# Debian/Ubuntu:  sudo apt install cmake build-essential
scripts/build-host.sh
```

Output goes to `build-host/` (git-ignored). Tests use synthetic data only. CTest runs the version test, the settings
tests, seven platform test binaries (`platform_input`, `_audio`, `_adpcm`, `_paths`, `_save`, `_applet`, `_diag`; 103 test
cases, 508 checks at the time of writing) and `diag_readonly` (a script that fails if ngb-diag ever calls a clock or
performance setter). Each test binary prints `<name>: N tests, M checks, F failed`.

Quick loop with sanitizers and no CMake: `c++ -std=c++17 -fsanitize=address,undefined -Isrc/settings -Isrc/platform
src/platform/*.cpp src/settings/*.cpp tests/platform/test_input.cpp -o /tmp/t && /tmp/t` (swap in any other `tests/platform/test_*.cpp`).

## Switch build with Docker (recommended, same as CI)

Install Docker (Docker Desktop on macOS/Windows, Docker Engine on Linux), then:

```sh
scripts/build-switch-docker.sh        # produces ./ngb-switch.nro
scripts/build-switch-docker.sh clean
```

It runs `make` in `devkitpro/devkita64` (pinned tag, override with `NGB_DEVKITA64_IMAGE`). The image is built from
devkitPro's `toolchain-base` and installs the `switch-dev` group (devkitA64, libnx, switch-tools) and `switch-portlibs`
([Dockerfile](https://github.com/devkitPro/docker/blob/master/devkita64/Dockerfile)). Images exist for amd64 and arm64
([Docker Hub](https://hub.docker.com/r/devkitpro/devkita64/tags)), so Apple Silicon runs natively.

## Switch build with a local devkitPro install

devkitPro's installer is `dkp-pacman`. Per the [devkitPro/pacman release notes](https://github.com/devkitPro/pacman/releases/tag/v6.0.2):

- macOS: download `devkitpro-pacman-installer.pkg` from that release, then
  `sudo installer -pkg /path/to/devkitpro-pacman-installer.pkg -target /`
- Debian/Ubuntu (and WSL, "a symlink may need to be created first" per the same notes): read, then run
  `wget https://apt.devkitpro.org/install-devkitpro-pacman && chmod +x install-devkitpro-pacman && sudo ./install-devkitpro-pacman`
- Other Linux (Arch, Fedora, Gentoo): see <https://devkitpro.org/wiki/devkitPro_pacman> (unverified: the site refused
  automated fetches when this was written).

Then install the Switch toolchain and build:

```sh
sudo dkp-pacman -S switch-dev          # devkitA64 + libnx + tools (same group the Docker image installs)
export DEVKITPRO=/opt/devkitpro
scripts/build-switch.sh                # make -> ngb-switch.nro
```

Windows: use WSL2 (Ubuntu) and follow the Debian steps, with the repo inside the Linux filesystem (not `/mnt/c/...`).
Docker Desktop with the WSL2 backend also works for `scripts/build-switch-docker.sh`.

devkitPro advises against running `pacman` in CI and provides the Docker images instead, which is what CI does.

## What the Switch build produces

`make` (also what CI runs) builds both apps through the `APP` variable of the root `Makefile`:

| Command | Output | Sources |
|---|---|---|
| `make` | both NROs | |
| `make APP=ngb-switch` | `ngb-switch.nro` hello-world | `src/switch/main.cpp`, `src/core` |
| `make APP=ngb-diag` | `ngb-diag.nro` diagnostics | `src/switch/diag`, `src/switch/backend`, `src/platform`, `src/core` |
| `make APP=ngb-sched` | `ngb-sched.nro` scheduler replay check and bench ([SCHEDULER.md](architecture/SCHEDULER.md)) | `src/switch/sched`, `src/sched`, `src/core` |
| `make clean` | removes both | |

Build directories are `build-switch/` and `build-diag/` (git-ignored). Paths with spaces are still unsupported by the
Makefile structure (VPATH is a space-separated list; devkitPro's rules are unquoted): this is a known limitation, left to
the build-ci-engineer's Makefile hardening rather than patched here. Use a checkout path without spaces, or copy the repo.

## Running ngb-diag (hardware diagnostics)

Copy `ngb-diag.nro` (from `make`, or the `ngb-diag-nro` artifact of the CI run) to `/switch/ngb-diag/` on the SD card and
start it from the Homebrew Menu in application mode (hold R while launching a game; Album/applet mode gives too little
memory and the app records which mode it got). It runs its probes, shows a summary and writes `diag.json` and
`logs/diag.log` next to the NRO. **Send those two files back.** They hold firmware, clock, core, memory, executable-memory,
CPU-speed and controller data only (no serial number, console name, account or save data; the field list is in
[PLATFORM_CODE.md](architecture/PLATFORM_CODE.md) section 6). It never changes clocks or performance profiles. Controls
are printed on screen: `-` controller viewer, `Y` test tone, `A` repeat the CPU spin, `+` exit.

## Shader recipes

A shader recipe list (`cache/shader-recipes.bin` in the console package) lets the first launch prewarm the game's
Vulkan pipelines instead of compiling them in the middle of play. `ngb install --recipes <list>` ships a list you
already have. `ngb recipes record` makes one on your own dump: it reuses the lift `ngb install` built (no stage is run
twice; `--dry-run` lists the stages and routes and runs nothing), builds the host harness from it (cached per lift),
plays each input route once from an empty pipeline cache at the console's default preset, and merges the runs at 1x
with any `--merge` lists:

```sh
tools/ngb recipes record --input <your disc> --routes <folder of routes> --route <name> [--route <name> ...] \
    --out <file outside the repository> [--merge <older list>] [--package-dir <console package>] [--heavy-lock]
tools/ngb recipes diff <list A> <list B>    # counts at 1x, overlap, recipes only in each
```

`--package-dir` also replaces that package's list and updates its `MANIFEST.json`; `ngb install --record-recipes
<routes>` records before packaging (off by default: without it the package ships exactly the `--recipes` lists).
`--heavy-lock` holds `$NGB_LOCAL/.heavy.lock` for one route at a time, with a 30 s gap, on a machine shared with other
long jobs.

A route is an input script (`src/platform/input_script.hpp`), one timed press per line: `<at_ms> <hold_ms> <controls>`,
times in guest milliseconds from boot or `+<ms>` after the previous line, controls joined with `+` (`a`, `start`,
`up`, `lt`, sticks `lx-`/`lx+`/`ly-`/`ly+`, partial `lx=0.3`), `repeat <every_ms> <hold_ms> <controls> [from_ms]` for a
press that repeats, `#` comments. A route runs until its last press plus 20 s (60 s at least, 15 min at most). A
made-up example, not taken from any game:

```text
# example.txt: confirm two menus, then hold forward and press a button now and then
5000 150 start
+2000 150 a
+1500 150 a
30000 20000 ly+
repeat 4000 100 x 31000
```

Routes and recorded lists come from your game: keep them outside the repository (`$NGB_LOCAL`), never commit them.

## Running the NRO

Copy `ngb-switch.nro` to `/switch/` on the SD card of a console that already runs homebrew and launch it from the
Homebrew Menu. Press `+` to exit. This repo does not document how to prepare a console. Emulator use (e.g. Ryujinx
forks) is untested here.

## CI

Benchmark harness: `.github/workflows/bench.yml` (host smoke + Switch NROs, artifact `ngb-bench`); see [bench/README.md](../bench/README.md).

`.github/workflows/build.yml` has two jobs, `host-tests` (runs `scripts/build-host.sh`) and `switch-nro` (runs `make`
in `devkitpro/devkita64`, uploads artifact `ngb-switch-nro`, kept 14 days). The `guard` workflow's required check
`no-game-data` is separate and untouched. The artifact is our code only; `.nro`/`.nacp`/`.elf` are git-ignored, and
`scripts/check-no-game-data.sh` blocks a committed `.nro`.

## Status of verification

- Host build and unit test: run on macOS (Apple clang, CMake 4.5.1): passes.
- Switch build: **not run locally** (no Docker, no `/opt/devkitpro` on the author's Mac, nothing installed). CI is the
  first real run. The Makefile logic was checked with a stub rules file only; libnx calls were checked against the
  libnx headers on GitHub.
- Platform layer and ngb-diag: host tests pass on macOS (Apple clang, CMake via a throwaway venv), also under
  ASan/UBSan, ring test under TSan. The Switch sources (`src/switch/backend`, `src/switch/diag`) were syntax-checked against
  libnx headers with host clang (`-fsyntax-only`, newlib lock types stubbed) and the Makefile driver with a stub rules file;
  the real devkitA64 compile happens first in CI and no code has run on a console.
