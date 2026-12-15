---
name: switch-homebrew-toolchain
description: "How to build Switch homebrew with devkitPro (devkitA64, libnx), CMake and Ninja, package an NRO, and structure host-testable code; includes CI container notes. Use for 'build for Switch', 'devkitPro', 'libnx', 'nro', 'cross compile', 'CMake toolchain', 'Mesa on Switch', 'CI build fails'."
---
# switch-homebrew-toolchain

Owners: `build-ci-engineer`, `switch-platform-engineer`. Official homebrew toolchain only; no console modification, firmware or key handling steps are ever part of this project.

## Facts (cited)
- devkitA64 plus libnx produce `.nro` homebrew. https://www.gamebrew.org/index.php?title=Libnx_Switch and https://devkitpro.org
- Precedent toolchain for a comparable port: devkitA64, libnx, CMake, Ninja, Python, a patched Mesa, optional PGO. https://github.com/StevensND/nfsmw-nx/blob/main/docs/toolchain.md
- Graphics APIs: NVN (not usable), deko3d https://github.com/devkitPro/deko3d, switch-mesa/NVK. Choice is in `docs/adr/`.
- Memory: about 3.2 GB for an application-mode title; applet mode is too small for such ports (https://github.com/StevensND/nfsmw-nx/blob/main/docs/platform-notes.md). Stock CPU 1020 MHz, 3 usable cores; treat as unverified for this repo until measured.

## Method
1. Check `docs/BUILDING.md` and the CMake toolchain file (may not exist yet; create via `build-ci-engineer`).
2. Install via the official devkitPro pacman or the `devkitpro/devkita64` container image; pin versions in CI.
3. Configure with the devkitPro CMake toolchain file, build with Ninja, package with `nacptool`/`elf2nro` (names per devkitPro docs; verify in the installed `switch-tools`).
4. Keep a host build target that compiles portable code and runs tests without libnx.
5. Cache toolchain layers in CI; record tool versions in the build log.

## Pitfalls
- Spaces in the repo path (this repo lives under a path with a space): quote paths, avoid scripts that word-split.
- Mixing host and Switch includes; guard Switch-only code with a platform macro and keep it in `src/platform/switch/`.
- Release artifacts: verify no game-derived bytes before upload (`legal-guardrails`).
- Do not add steps about installing on a modified console; describe only building the artifact.

Links: `switch-perf-profiling`, `ngb-architecture`, `legal-guardrails`.
