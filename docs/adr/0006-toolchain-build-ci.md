# ADR 0006: Switch toolchain, build system and CI

Status: **Accepted** 2026-12-15 (founder, chat). Date: 2026-12-15. Owner: build-ci-engineer.

## Context
The port needs a reproducible way to build a Switch homebrew `.nro` for any contributor and in CI, and a way to test
portable code without a console. Reference ports (nfsmw-nx, defjam-sw) use devkitA64 + libnx, built via Docker
(see the feasibility notes; [nfsmw-nx toolchain.md](https://github.com/StevensND/nfsmw-nx/blob/main/docs/toolchain.md)).

## Decision
1. **Toolchain:** devkitPro devkitA64 + libnx ([libnx, ISC](https://github.com/switchbrew/libnx)), consumed through the
   official `devkitpro/devkita64` Docker image, pinned by dated tag (`20260219`, newest tag seen on Docker Hub on
   2026-12-15). Bumping the pin is a deliberate PR.
2. **Two build systems, split by target:**
   - Switch: a hand-written Makefile on libnx's `switch_rules` (the standard homebrew structure; the official template
     is [switch-examples/templates/application](https://github.com/switchbrew/switch-examples/tree/master/templates/application)).
     Output: `ngb-switch.nro` via `elf2nro` rules in `switch_rules`.
   - Host: CMake for the portable core (`src/core`) and tests (`tests/`, CTest).
   Rationale: the Makefile path is the best documented and is what the image is built for. CMake gives a normal
   IDE/CI test flow. A devkitPro CMake toolchain (switch-cmake) exists upstream but its presence in the image is
   unverified, so it is not relied on. Revisit when the recompiled code needs LTO/PGO/Ninja like nfsmw-nx; migrating
   Switch to CMake would then supersede this ADR.
3. **Layout:** `src/core` portable (no platform headers; compiled for both host and Switch), `src/switch` platform
   layer and `main`, `tests/` host unit tests with synthetic data only.
4. **CI:** `.github/workflows/build.yml`, jobs `host-tests` and `switch-nro` (artifact `ngb-switch-nro`). Job names
   avoid `no-game-data` (required check in `guard.yml`, untouched).
5. **No custom image** until needed (`docker/README.md`).

## Consequences
- Contributors need only Docker for the Switch build, plus CMake for host tests.
- The Switch Makefile does not support repo paths with spaces.
- The NRO is built from our code only; game data is supplied by the user at runtime in later work and never enters
  CI or the repo.
- Apple Silicon and Linux amd64 both have native image variants ([Docker Hub tags](https://hub.docker.com/r/devkitpro/devkita64/tags)).

## Unverified
- First real Switch build happens in CI; not built locally (no Docker/devkitPro on the author's machine).
- Whether the image ships CMake (the `toolchain-base` Dockerfile installs CMake from bookworm-backports:
  [Dockerfile](https://github.com/devkitPro/docker/blob/master/toolchain-base/Dockerfile)) and a switch CMake toolchain file.
- `actions/upload-artifact@v4` within a job container is standard but not exercised yet.
