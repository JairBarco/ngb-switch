# Building ngb-switch

Two builds, both free of game data:

| Build | What | Needs | Command |
|---|---|---|---|
| Host | portable core + unit tests (`src/core`, `tests/`) | CMake, a C++17 compiler | `scripts/build-host.sh` |
| Switch | `ngb-switch.nro` hello-world homebrew (`src/switch`) | Docker **or** devkitPro | `scripts/build-switch-docker.sh` or `scripts/build-switch.sh` |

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

Output goes to `build-host/` (git-ignored). Tests use synthetic data only.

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

## Running the NRO

Copy `ngb-switch.nro` to `/switch/` on the SD card of a console that already runs homebrew and launch it from the
Homebrew Menu. Press `+` to exit. This repo does not document how to prepare a console. Emulator use (e.g. Ryujinx
forks) is untested here.

## CI

`.github/workflows/build.yml` has two jobs, `host-tests` (runs `scripts/build-host.sh`) and `switch-nro` (runs `make`
in `devkitpro/devkita64`, uploads artifact `ngb-switch-nro`, kept 14 days). The `guard` workflow's required check
`no-game-data` is separate and untouched. The artifact is our code only; `.nro`/`.nacp`/`.elf` are git-ignored, and
`scripts/check-no-game-data.sh` blocks a committed `.nro`.

## Status of verification

- Host build and unit test: run on macOS (Apple clang, CMake 4.5.1): passes.
- Switch build: **not run locally** (no Docker, no `/opt/devkitpro` on the author's Mac, nothing installed). CI is the
  first real run. The Makefile logic was checked with a stub rules file only; libnx calls were checked against the
  libnx headers on GitHub.
