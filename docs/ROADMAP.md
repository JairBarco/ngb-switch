# Roadmap

Milestones for the Switch port, in order. Each has exit criteria that can be checked, and a list of owner agents
from the roster. The founder approves each milestone's closure; agents do not close their own milestones.

Design basis: [architecture overview](architecture/OVERVIEW.md), [build model](architecture/BUILD_MODEL.md),
[ADR 0001](adr/0001-base-strategy.md) (base strategy), [ADR 0002](adr/0002-native-settings.md) (settings).

**Decisions (2026-12-15).** The founder accepted the default answers in [OPEN_QUESTIONS.md](OPEN_QUESTIONS.md) (see
[DECISIONS_LOG.md](DECISIONS_LOG.md)). No milestone order or ownership changes. Legal items remain uncleared pending a lawyer
review; items blocked on the disc or hardware gate M3-M5.

**Disc dependency.** M0-M2 need no game data. M3 and later need the founder's own disc dump, kept locally outside the
repository. No agent fetches, asks for or searches for one. Each agent says exactly what it needs and waits.

> **Names superseded (2026-12-15, review F28).** The tool and file names below predate [ADR 0010](adr/0010-user-build-driver.md).
> What exists: `tools/identify.py` + `tools/editions.toml` = `tools/ngb verify-input` + [`docs/known-hashes.md`](known-hashes.md);
> `tools/fetch-upstream.sh` + `third_party/upstream.lock` = `tools/ngb fetch-recompiler` + `deps/recompiler.lock`;
> `tools/lift.sh`, `tools/build.sh` (and the later stages) = `tools/ngb build`; `platform/` = `src/platform`.
> The model is unchanged; ADR 0010 and [USER_BUILD_FLOW.md](architecture/USER_BUILD_FLOW.md) are the current reference.

Status as of 2026-12-15 (agents report; the founder closes milestones):

**Verification scope (founder, 2026-12-15):** the Mac emulator is out of scope. Verification uses the host harness, proxy benches and CI only. Results already marked "emulator-verified, console unconfirmed" (BENCH-1, PC-6) keep that label; everything else on-device is "awaiting console run" for the founder's final install test.

| Milestone | Needs disc? | Status |
|---|---|---|
| M0 Scaffold | No | **Closed by the founder, 2026-12-15** |
| M1 Toolchain + hello-world NRO | No | In progress: `Makefile`, pinned devkitA64 image, `build.yml` builds the NROs in CI; hello NRO presents through the framebuffer presenter, reads a button and exits (ADR 0024); NXVK image (#49) builds the probe and the Vulkan hello NRO (`NGB_VULKAN=1`: device, swapchain, GPU clear, dock resize; CI compile and link); probe evaluation and swapchain policy host-tested; not yet run on a console |
| M2 Platform layer with synthetic input | No | In progress: `src/platform` portable logic with host tests and the `ngb-diag` NRO (ADR 0012); MMIO bus, AArch64 load/store decoder and fault path host-tested with real faults on arm64 (ADR 0018); guest arena mapping on Horizon, display not built |
| M3 Recompile pipeline against the user's disc | **Yes** | In progress: founder's disc verified locally (known-hashes MATCH, #31); `discover` and `lift` implemented and run locally (#37, 0 lift failures, output only in `~/ngb-local`); `apply-annotations` and `switch-build` in progress; local devkitA64 toolchain (#42) |
| M4 Boots | Yes | Groundwork: kshim on the real scheduler (#28, #35), MMIO fault path (ADR 0018, #33), NV2A/APU/AC97 on the device bus (#40); interrupts/vblank in progress |
| M5 Playable at stable fps | Yes | Not started; proxy evidence and optimisation recipe v1 in [BENCH_RESULTS.md](architecture/BENCH_RESULTS.md) / ADR 0009; gate G0 redefined as a proxy gate and passed on host and arm64 proxy ([ADR 0021](adr/0021-gate-g0-proxy.md), [FRAME_BUDGET.md](perf/FRAME_BUDGET.md)); G1/G2 open |
| M6 Settings menu | Partly (UI and store no; tuning yes) | In progress: settings library v4 (every ADR 0002 section 4 row has a key) and the overlay menu with goldens (ADR 0016); the overlay session (settings.toml load/save, corrupt file kept as `.bad`, handheld/docked profile switch, pause hook) runs in the hello NRO and the game boot path, composited over the game frame through the presenter (both backends); host-verified, console unconfirmed; criteria table in [OVERLAY_MENU.md section 9](architecture/OVERLAY_MENU.md) |
| M7 Enhancements | Yes | Not started |

---

## M0: Scaffold

Repository, rules, guards and the design documents.

- **Exit criteria:**
  - `AGENTS.md` and `CLAUDE.md` are in `main`, along with the legal guardrails, `scripts/check-no-game-data.sh` and
    the `guard` workflow.
  - The agent roster and skills are in `.claude/`.
  - The architecture docs are merged: OVERVIEW, REUSE_MAP and BUILD_MODEL.
  - ADR 0001 and ADR 0002 are accepted or amended by the founder.
  - `docs/ATTRIBUTION.md` and `docs/OPEN_QUESTIONS.md` exist.
  - The open questions Q1-Q7 from the ADRs are copied into OPEN_QUESTIONS with a default and an empty Founder
    decision column.
- **Owners:** ngb-orchestrator (lead), docs-steward, legal-steward (guardrails, open questions), build-ci-engineer
  (guard workflow).

## M1: Toolchain + hello-world NRO

A reproducible Switch build of our own code only.

- **Exit criteria:**
  - `docker/` builds a toolchain image from a **digest-pinned** `devkitpro/devkita64` base. ngbrecomp-nx pins
    `sha256:1fc388c3…c00282`.
  - NXVK is built at a pinned commit (`c3abea1e` per ngbrecomp-nx).
  - The image builds `hello.nro` from `platform/` stubs with `-Wall -Wextra -Werror`.
  - The NRO opens a Vulkan device on NXVK, clears the screen, reads a button and exits cleanly to hbmenu. Two sets
    of checks:
    - **On hardware.** Run by the founder in application mode. Logs and photos are attached to the PR, never
      binaries.
    - **In CI.** Compile and link only. The NRO is a CI artefact that is never published as a release. It has no
      game code, but `*.nro` is still kept out of git.
  - A Vulkan capability probe reports dynamic rendering, synchronization2, push descriptors and anisotropy, as
    `nx:packaging/switch/probe/vulkan.c` does.
  - `tools/fetch-upstream.sh` and `third_party/upstream.lock` fetch and verify ngbrecomp at a pinned SHA into
    `~/ngb-local/upstream/`.
  - The patch lint and the no-lifted-code lint run in CI (BUILD_MODEL §4).
- **Owners:** build-ci-engineer (lead), switch-platform-engineer, gpu-renderer-engineer (Vulkan probe),
  legal-steward (lint review).

## M2: Platform layer with synthetic input

Our Horizon layer is complete enough to host the runtime, and is tested without any game bytes.

- **Exit criteria:**
  - `platform/sched` runs N synthetic guest threads as cooperative fibers. Tests show:
    - a thread made ready above the running one runs at the next polling point;
    - timers fire at polling points;
    - no catch-up ticks after a stall.

    The tests run on the host (Linux/macOS arm64) and on the console.
  - `platform/mem` maps the guest arena within Horizon's mapping limits. The MMIO fault path works with an
    exception-stack pool, tested with synthetic loads and stores decoded by `mmio_decode_a64.h`.
  - `platform/fs` serves a synthetic read-only "disc" folder and a writable `data/` with tests for create, read,
    write, delete and directory search. The test fixtures are generated by the tests.
  - `platform/audio` plays a generated sine at 48 kHz with no underruns over 10 minutes, with the thread priority
    documented.
  - `platform/input` maps libnx pads to an Xbox pad state, with label and position layouts. It is tested with a
    scripted pad source on the host.
  - `platform/display` presents frames from a fake renderer at 60 Hz with stable pacing, logged as `[PACE]`-style
    lines.
  - `settings/` covers the schema, store and apply-class dispatch, with unit tests (ADR 0002 §Consequences).
- **Owners:** switch-platform-engineer (lead), gpu-renderer-engineer (display), settings-ux-engineer (store),
  test-author (fixtures and harness), code-reviewer.

## M3: Recompile pipeline against the user's disc

**Blocked on the founder's local disc dump.**

- **Exit criteria:**
  - `tools/identify.py` recognises the founder's `default.xbe` against `tools/editions.toml`. At least USA retail,
    title ID `5443000D`, is supported upstream.
  - `tools/lift.sh` produces the lifted C into `~/ngb-local/build/gen/`, using xboxrecomp's pipeline as in
    `ngb:tools/pipeline.sh`.
  - `tools/build.sh` compiles and links `ngb-switch.nro` from:
    - the lifted C;
    - the fetched and patched upstream;
    - our `platform/`.
  - Nothing is written inside the repo. The guard passes with `--all`.
  - The build manifest records the upstream SHAs, our commit and the XBE hash.
  - **Spike decision recorded** (ADR 0001 checkpoint): compare upstream's hook path with ngbrecomp-nx's native XDK
    boundary and standalone runtime for boot feasibility. If the base changes, write a new ADR.
- **Owners:** recomp-engineer (lead), build-ci-engineer, legal-steward (verifies nothing game-derived is staged),
  ngb-investigator (edition facts).

## M4: Boots

- **Exit criteria:**
  - On the founder's console, from their own SD card, the build reaches:
    1. the warnings and logo screens;
    2. the opening movie with sound;
    3. the title screen;
    4. the main menu.
  - A new game reaches Chapter 1 gameplay.
  - The kernel log has no unimplemented-service stops on that path.
  - A save written to `data/` loads after a restart.
  - Evidence attached to the PR: logs and photos only.
- **Owners:** recomp-engineer and switch-platform-engineer (co-leads), gpu-renderer-engineer, test-author.

## M5: Playable at stable fps

- **Exit criteria:**
  - Chapters 1-3 can be played start to finish without a crash.
  - Measured at **stock clocks**, in handheld and docked mode, on a documented test route, with a published
    `docs/performance-history.md` (nfsmw-nx method).
  - The frame rate is **stable**: either 60 fps, or a locked 30 fps (ADR 0002 "30 locked", once validated). The
    1%-low frame time must stay within the target's budget, and frame pacing variance is reported.
  - "60 fps at stock" is a stretch goal, not an exit criterion. The earlier research and ngbrecomp-nx's
    measurements suggest it is research-grade.
  - Shader and pipeline caches are built on the console. The second run of the route has no compile hitches over
    16 ms.
- **Owners:** perf-engineer (lead), gpu-renderer-engineer, recomp-engineer (native rewrites of hot paths, guarded,
  as nfsmw-nx and ngbrecomp-nx do), test-author.

## M6: Settings menu

- **Exit criteria:**
  - The overlay menu (ADR 0002 §3) opens with the reserved combo and pauses the game cleanly.
  - It edits every row in ADR 0002 §4, and each row shows its apply class.
  - Settings persist to `settings.toml` and survive a corrupt file.
  - Handheld and docked sets switch on a mode change.
  - The presets are tuned from the M5 measurements.
  - Each setting's cost is measured and noted in the docs.
- **Owners:** settings-ux-engineer (lead), gpu-renderer-engineer (renderer inputs), perf-engineer (cost
  measurements), docs-steward (commented TOML template).

## M7: Enhancements

These are optional, ordered by value against risk, and each one needs its own ADR before large code:

- docked 1080p and a non-integer scale polish;
- FXAA or SMAA as a cheaper alternative to MSAA;
- LTO, PGO and function ordering from a console profile (nfsmw-nx method);
- a deko3d backend spike;
- texture packs from SD (upstream mechanism);
- the SaltyNX FPS block;
- more editions (PAL/JP), if upstream supports them.

- **Exit criteria:** each enhancement ships behind a setting or a build flag, with a stock-clock measurement and no
  regression on the M5 route.
- **Owners:** perf-engineer, gpu-renderer-engineer, settings-ux-engineer, recomp-engineer, according to the item;
  code-reviewer for each.

---

Cross-cutting at every milestone:

- legal-steward reviews every PR that touches `tools/`, `third_party/` or anything that reads the disc.
- code-reviewer reviews all code.
- docs-steward keeps this roadmap's Status column current.
