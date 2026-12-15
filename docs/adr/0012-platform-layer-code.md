# ADR 0012: Platform layer code split, diagnostics app

- Status: Accepted (2026-12-15, standing policy); PC-1..PC-6 blocked on hardware or the disc
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by switch-platform-engineer

## Context
[PLATFORM_LAYER.md](../architecture/PLATFORM_LAYER.md) was design only. We want everything that does not need the disc dump
written, tested and compiled before the game arrives, and we need real hardware facts (clocks, priorities, memory limits,
whether executable memory can be mapped) that no document can supply. There is no Switch in CI, only a compile.

## Options considered
1. Write the platform layer directly against libnx. Fast, but nothing is testable on macOS/Linux CI and every bug costs a
   console session.
2. Portable logic in `src/platform/` (pure C++17, injected interfaces for filesystem and directory listing) with a thin
   libnx backend in `src/switch/backend/`. More files, but 100 % of the decision logic runs in host tests.
3. A single combined NRO that also hosts the diagnostics. Smaller build, but the hello-world and the diagnostics would
   share a failure surface and the diagnostics must stay minimal and read-only.

## Decision
Option 2, and a separate `ngb-diag` NRO (same Makefile, `APP=ngb-diag`; `make` builds both and CI uploads both).
- Hardware-independent logic (input mapping, audio ring/resampler/mixer, Xbox ADPCM, path mapping, atomic saves, applet
  state machine, diag JSON) lives in `src/platform/`, has no platform includes and is tested by `tests/platform/`.
- libnx calls live only in `src/switch/backend/` and `src/switch/diag/`. Backend code checks libnx facts at compile time
  (`static_assert` on button bits).
- ngb-diag is read-only by construction: it never calls clock, performance or system-setting setters (enforced by
  `scripts/check-diag-readonly.sh` in CTest), reads no game data and no personal identifiers, and runs its only
  generated-code test on two instructions of our own after persisting its report.
- Audio output starts with `audout` and Black/White on L/R, SD-card-only saves (founder-accepted defaults PLATFORM-Q1..Q3).
- Xbox ADPCM is implemented from public documentation and tested with data we encode ourselves; the unverified stereo
  interleave is flagged in code and docs.

## Consequences
- Good: 103 host test cases (508 checks) run in CI on every PR; saves are crash-safe by construction and tested at every
  power-cut point; path traversal has a property test; the first console session yields a diag.json instead of guesses.
- Bad: the libnx backend is only compiled in CI, never run, until the founder runs ngb-diag. API details (hook timing,
  single Joy-Con rotation, audout queue behaviour) are unverified.
- The Makefile gained an `APP` switch and a driver rule; build-ci-engineer owns later hardening of it. The path-with-spaces
  limitation of the devkitPro Makefile structure remains and is documented in BUILDING.md.
- Follow-ups: open questions listed in PLATFORM_CODE.md section 9; wire `AppletMachine` and `AudioPump` threads into the
  real runtime once the renderer/runtime exists.
