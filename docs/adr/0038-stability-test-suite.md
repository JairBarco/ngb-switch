# ADR 0038: Unattended stability suite on the host harness (scene access, per-scene checks, frame-cost proxy)

- Status: Accepted (2026-12-17) by the orchestrator under the founder's standing policy (take the recommended option). Option (a) below is proposed for a design review, not built.
- Date: 2026-12-17
- Deciders: founder (accepts); proposed by the stability pass
- Related: [ADR 0019](0019-mac-pre-hardware-test-runs.md) (host runs before hardware), [ADR 0030](0030-performance-strategy-v2.md)
  (budgets, no content loss), [ADR 0021](0021-gate-g0-proxy.md) (proxy x 10 for the A57; 33.3 ms enforced, 16.7 ms reported),
  [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md), [MEMORY_BUDGET.md](../perf/MEMORY_BUDGET.md), [BOOT_TIME.md](../perf/BOOT_TIME.md),
  [MOVIE_DECODE.md](../perf/MOVIE_DECODE.md), [ADR 0008](0008-legal-stance.md)

Labels as in ADR 0021: (H) measured on the macOS host harness, (E) estimate, (U) unverified. Every frame-time number the suite
prints is **proxy, console unconfirmed**.

## Context

Regressions so far were found by a person or an agent watching a run: a blank frame after a codegen change, a stall in a
cutscene, a memory jump. We want a suite that runs unattended, with no LLM in the loop, over many scenes of the game, and
leaves one short report plus artefacts only for the scenes that failed. The harness already has what a route needs:
input scripts on the guest clock, `--frames` with `--frames-from-ms`, `--deterministic-capture`, `--console-memory`,
`--mem-sample-ms`, `--audio-timeline`, `--wall-limit-s`, and a determinism property (ADR 0014, the guest clock replaces the host
clock): the same build and script reach the same scene at the same guest time.

## Decision

### 1. Scene access, in order of preference

**(a) Checkpoints of the host process: not now.** The idea: during one long scripted playthrough, snapshot guest memory plus
device and scheduler state at scene boundaries, and restore to jump. Honest feasibility from the runtime's state (H, read from
`rt_boot.cpp`, `rt_fibers`, `sched`, `devices`, `pgraph`):
- Guest RAM (64 MiB committed plus the 128 MiB window) and the NV2A/APU/USB/OHCI register state are plain data: easy.
- Guest threads are **fibers on host stacks** (4 MiB each, 16+ live) holding the lifted code's native C frames. A restore must
  recreate those stacks at the same addresses with the same contents and every saved register; stacks hold host pointers
  (into the runtime, into `ngb_xslow` windows, `jmp_buf`-like contexts). It is doable only with address-stable stack
  allocation and a `ucontext` or assembly-level capture, and it ties snapshots to one binary.
- Kernel objects (events, semaphores, timers, DPCs, handles, file handles with host fds and positions) and the scheduler's
  wait queues, timer heap and simulated clock are in our own C++ structures with pointers between them. There is no
  serialisation layer today; each class would need one.
- The renderer is the worst part: the Vulkan/MoltenVK device, pipelines, texture cache with LRU state, ring buffers and the
  render thread are host state that cannot be dumped. The restore would have to rebuild them from the NV2A state (PGRAPH
  context, texture and vertex memory in guest RAM), which is possible in principle (the tap decodes from guest memory) but
  is a renderer feature of its own, and the audio thread and the optional pusher thread need to be quiesced first.
- Verdict: weeks, not days, and a source of its own bugs (a restore that diverges looks like a game bug). Not built now. A design
  spike could shrink it: snapshot only at a quiescent point (all fibers parked in the scheduler, renderer idle and drained),
  record the **state inventory** first (every class that holds guest-visible state) and decide from its size. An Opus review of
  that design is requested before any code is written.

**(b) Save-file injection: supported, as a local profile.** `--root` has `saves/{TDATA,UDATA}`. A scene may name a `save`
profile; the runner copies `~/ngb-local/stability/saves/<name>/` into a per-run root (the game dir stays a symlink, the cache is
copied), so the run starts at the chapter the save holds. Profiles come from `stability.py --harvest-save <root> <name>` (a save
the harness produced) or from the founder's own, copied in by hand. They never enter the repo and the founder's ISO folder is
never read or written. No profile exists yet: scenes that need one are listed as coverage gaps.

**(c) Scripted routes: the working method today.** A scene is a window `[start_s, start_s + dur_s]` of guest time on a named
input script from `~/ngb-local/input*/`. All scenes on one route share one boot run (the boot to a late scene is the cost, and
the guest runs several times faster than real time on the host, BOOT_TIME.md): a "poor man's checkpoint". Determinism makes
the window reproducible for a given build.

### 2. Coverage list and the seeded picker

`tools/stability/scenes.json` lists categories (chapters, bosses, cutscenes, movies, menus, pause/options, save/load) and
scenes with `status: ready` (a local route exists) or `needs-route` (a gap, printed in every report). The picker is a seeded
`random.Random`: shuffle, one scene per category first, then the rest, within the time budget. The **seed is in the report**
and `--seed N` reproduces the pick and the in-scene input.

### 3. Per scene checks

A seeded random-input segment (one press every 0.4 to 1.5 s, buttons and sticks; Start and Back only on pause/options scenes)
is appended to the route inside the window. Per scene:
- **Frame sanity**: up to 12 frames from the window, 8-bit PNG decoded in the standard library; stats on a pixel lattice
  (luma mean and stddev, share of the commonest colour, distinct 4-bit colours, neighbour difference). Flags: blank, solid
  (>= 98 % one colour), black, garbage (many colours and high neighbour noise); a scene fails when half or more of the checked
  frames are flagged. NaN cannot occur in an 8-bit PNG: the check is the renderer's counters (`texture_failures`,
  `vertex_fetch_failures`) plus these stats. Optional goldens are an 8x8 luma average hash per scene in
  `~/ngb-local/stability/goldens.json` (hash only, informational, `--update-goldens`).
- **Errors**: the report's `end=` (anything but `time-limit` fails), exit code and signal (the harness crash handler), the
  `--wall-limit-s` watchdog (exit 4, or a kill after the limit: hang), renderer counters, `flip_timeouts` (a stall), and stderr
  lines matching Vulkan validation or `VK_ERROR`. The validation layer is used when installed (`VK_LOADER_LAYERS_ENABLE`); when it
  is not (the case on the build host today), the report says so and VK errors are counted from stderr only.
- **Memory**: the runtime ledger's `total_peak_mib` against the planned application-mode total (1,403 MiB, MEMORY_BUDGET.md);
  over it fails, over 90 % flags. The process footprint is shown beside it but not judged (it includes MoltenVK and macOS
  frameworks). **Texture evictions** have no harness counter yet: reported as not measured. **Audio**: the harness has no
  device underrun counter; the suite reports the engine's dropped frames and flags a mix block over 5 ms after the x 10 scale (proxy).

### 4. Frame cost (proxy)

New harness option `--frame-log <csv> [--frame-log-from-ms N]` (a `BootOptions::vblank_probe` called on the guest thread at each
vblank): one row per vblank with the CPU ns of the guest thread and of the whole process since the previous row. Estimated frame
ms = (guest-thread CPU + the other threads' CPU, which is the render, audio and pusher work) x 10 (the A57 proxy factor of
ADR 0021). The suite reports p50/p95/p99/max per scene, the share of vblanks over 16.7 ms, the share of consecutive vblank
pairs over 33.3 ms (the 30 fps case), and **spikes** (a vblank over 16.7 ms and over 3x the scene median, with the worst one's
guest time). CPU time, not wall time, so a loaded host does not move it much; the cores differ (P or E core of the M1), so
compare scenes within one report and runs on the same machine only. The render thread runs in parallel on the console, so
summing it is a deliberate over-estimate (ADR 0030 rule: do not hide cost).

### 5. Output, entry point, hygiene, triage

`scripts/stability.sh [--seed N] [--scenes K] [--budget-minutes M] [--quick|--full] [--plan] [--clean]`. Quick: 5 scenes within about 10 minutes (the
default). Full: every ready scene within 120 minutes. It runs `~/ngb-local/clean.sh` only with `--clean` (amended
2026-12-19: agents never clean shared harness inputs unasked), stops under 15 GB free or while
`~/ngb-local/.rc4-build.lock` exists, runs the harness at `nice -n 19`, uses no agents and no network, writes only under
`~/ngb-local/stability/<run>/` (report.md, report.json, per failing scene: first-bad-frame.png, harness and stderr tails,
vk-errors.txt; the other frames are deleted after analysis), and exits 1 when any scene fails.

**Agent triage step.** An agent (or the founder) reads only `report.md`: the header (seed, mode, caveats) and the table. It
opens `<run>/<scene>/` for the FAIL rows only, and WARN rows only if a trend matters. It never reads logs of passing scenes.
To reproduce: `scripts/stability.sh --seed <seed> --scenes <K>` on the same build.

**Amendment 1 (2026-12-19): render from boot, cheapest run first.** The first quick run on rc6 code reported every frame of
the two gameplay scenes blank (0 textures bound, 368,453 texture failures, 206 M vertex-fetch failures). Cause (H): the
suite started the renderer mid-run with `--frames-from-ms`, so it missed the boot-time texture uploads and Kelvin/DMA state;
rc5 and rc6 builds fail the same way with that option and give normal frames without it. The suite now renders from boot
(frames are mapped to guest time by their flip number), reads only the `pgraph: frames=` summary line (the detail lines
used to overwrite it, so texture and vertex-fetch failures were never flagged; `textures=0` with draws is now flagged),
plans and runs per run group (route plus harness options), runs the groups cheapest first so the real-time game-speed run
cannot starve the menu and movie windows, and skips a group that no longer fits the budget instead of cutting it into a
false hang.

## Consequences

- One cheap run catches blank or garbage frames, stalls, crashes, memory over budget and frame-time regressions between builds.
- The coverage list is mostly gaps today (5 of 12 scenes have routes): recording routes and save profiles is the work that
  widens it; the report lists the gaps every time.
- Scene windows on the provisional list come from BOOT_TIME.md and FRAME_BUDGET.md notes and are confirmed by the first run.
- The harness gained one option; it costs nothing when off.

## Not decided here

- Whether to build (a). The inventory spike and its review come first.
- Console numbers: nothing in the suite is a Switch measurement.
