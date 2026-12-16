# Decisions log

One line per decision; the questions and their context are in [OPEN_QUESTIONS.md](OPEN_QUESTIONS.md). Founder, 2026-12-15,
chat: "Go with the recommended answers for questions". Each decision below is the default stated in that file.

Tags: `[A]` accepted. `[L]` legal: accepted as a working assumption only, not legal advice, **not cleared**, a lawyer
review is still owed. `[H]` accepted, blocked on the founder's disc dump or a hardware measurement.

ADR statuses moved from Proposed to Accepted on 2026-12-15: 0001-0008 (0001, 0003, 0005, 0008 keep their legal caveat). On 2026-12-15 (standing policy, AGENTS.md) 0009-0016 followed; 0009, 0015 and 0016 keep caveats (see the ADR index). ADR 0017 (kshim on the real scheduler, decision S1) is Accepted as standing policy, 2026-12-15.

Milestone M0 (Scaffold) closed by the founder, 2026-12-15 (relayed in chat).

Clocks (2026-12-16, founder, final; supersedes earlier same-day messages): ADR2-Q6 is now 'optional, off by default, user-chosen'. Default is stock clocks plus the official handheld boost only; the game never changes clocks on launch. An opt-in `Overclock (optional)` setting (Off / Mild / Boosted) with a heat/battery/stability warning, applied via libnx clock APIs only on user selection, always restored to stock on exit, crash and sleep, persisted only on 'remember'. Optimisation for stock-clock stability stays the priority.

Release scope (2026-12-16, relayed founder request): nothing is published; a public release, if any, contains only the builder/installer tool, instructions and build recipe. Publishing a prebuilt NRO is open as REL-1 (recommended: No), awaiting the founder. A local test package for the founder's own console is written outside the repo.

Emulator-based verification dropped by the founder, 2026-12-15 (relayed): the Mac cannot be kept unlocked, so no emulator jobs run. ADR 0019 option (a) is out of scope; options (b) host harness and (c) host tests and proxy benches remain. Existing emulator-verified results keep their label; all other on-device criteria are "awaiting console run".

| Id | Decision | Source | Date |
|---|---|---|---|
| Q1 | Own-copy, build locally, no binaries with game code [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q2 | Yes, hashes of the expected input only, nothing else [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q3 | Yes, before any public promotion; until then repo stays low-profile [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q4 | USA retail only [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q5 | Reuse only with compatible licence and attribution; never copy no-licence code (nfsu2-sw, BLACK-NX-PORT) [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q6 | Comply promptly by removing the identified material, then consult a lawyer; no public argument [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q7 | DCO only; maintainer makes `dco` required [A] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q8 | Plain-text name only, with a non-affiliation notice, no logos or art [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q9 | GitHub private vulnerability reporting; ~7 days acknowledgement [A] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q10 | Publish personally as individual maintainer; no assumptions about law [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q11 | Yes, one-line disclaimer only [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q12 | Accept as proposed [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q13 | Keep the NV2A rational specular/spot approximation (patent US6417851B1 assumed expired, unverified); facts only [L] | [OPEN_QUESTIONS](OPEN_QUESTIONS.md) / [ATTRIBUTION](ATTRIBUTION.md) | 2026-12-16 |
| RECOMP-1 | Yes: function-level and variable-level facts only, reviewed; no per-instruction detail, no bytes [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-2 | Names plus addresses: yes. Byte signatures: no; use XbSymbolDatabase fetched at build time under its own licence [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-3 | From behaviour notes in our own words, never by editing lifted output. Small changes are `patches.json` address ops applied locally [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-4 | No. Build the cache on the player's first run, optionally in the background [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-5 | ngbrecomp's `xboxrecomp/` subtree, sparse-fetched at a pinned commit; attribute it as both MIT (xboxrecomp) and GPL-3.0 (ngbrecomp changes) until clarified, ideally by asking its author [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-6 | Only file by file, after an audit shows no lifted code; record each in ATTRIBUTION.md [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-7 | Yes, addresses and flags only, after review; never raw dumps, memory or register snapshots [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-8 | Never [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-9 | NTSC-U only for the first playable build [H] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-10 | Yes; propose it in that owner's PR [A] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| ADR1-Q1 | No distribution, so no GPL distribution duty; scripts are our own work [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q2 | Yes: never commit or ship them; build caches on the console (overlaps RECOMP-4) [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q3 | Edition hashes yes (`docs/known-hashes.md`; the old `tools/editions.toml` name never existed); address lists stay upstream and are fetched (overlaps RECOMP-1) [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q4 | Expected yes; unverified [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q5 | Yes: names and addresses only, no lifted bodies [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR2-Q6 | No: stock plus the official handheld boost only [A] | [ADR 0002](adr/0002-native-settings.md), [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| ADR2-Q7 | Minus + R, configurable in the TOML [A] | [ADR 0002](adr/0002-native-settings.md) | 2026-12-15 |
| ADR3-R1 | Only after legal-steward review; the spike may use it locally [L] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR3-R2 | Build from source in CI; never commit binaries [A] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR3-R3 | No; generate it locally from the player's XBE [L] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR3-R4 | Yes: an official mode, not an overclock [H] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR4-Q1 | Yes [H] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| ADR4-Q2 | As proposed [H] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| ADR4-Q3 | No: user-chosen only [A] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| ADR4-Q4 | Yes, kept local [H] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| SETTINGS-Q1 | xbox_position [A] | [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| SETTINGS-Q3 | "auto"; list needs disc data [H] | [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| SETTINGS-Q4 | Ship, labelled "presentation cap" [H] | [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| PLATFORM-Q1 | L/R [A] | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) | 2026-12-15 |
| PLATFORM-Q2 | audout [A] | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) | 2026-12-15 |
| PLATFORM-Q3 | SD only [A] | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) | 2026-12-15 |
| S1 | Locals for hot registers, a per-thread struct pointer swapped on switch [A] | [SCHEDULER.md §9](architecture/SCHEDULER.md), [ADR 0014](adr/0014-guest-thread-scheduler.md) | 2026-12-15 |
| S2 | PC port's rule; perf-engineer revisits after a game trace [H] | [SCHEDULER.md §9](architecture/SCHEDULER.md), [ADR 0014](adr/0014-guest-thread-scheduler.md) | 2026-12-15 |
| S3 | Yes, they hold no game bytes [L] | [SCHEDULER.md §9](architecture/SCHEDULER.md), [ADR 0014](adr/0014-guest-thread-scheduler.md) | 2026-12-15 |
| S4 | Yes [H] | [SCHEDULER.md §9](architecture/SCHEDULER.md), [ADR 0014](adr/0014-guest-thread-scheduler.md) | 2026-12-15 |
| K1 | Yes: CC0 source (nxdk, xboxdevwiki), names only, no Microsoft text [L] | [KERNEL_SHIM.md](architecture/KERNEL_SHIM.md), [ADR 0015](adr/0015-kernel-shim.md) | 2026-12-15 |
| K2 | Abort with an error screen in all builds until the first full playthrough log is clean [A] | [KERNEL_SHIM.md](architecture/KERNEL_SHIM.md), [ADR 0015](adr/0015-kernel-shim.md) | 2026-12-15 |
| K3 | Yes [A] | [KERNEL_SHIM.md](architecture/KERNEL_SHIM.md), [ADR 0015](adr/0015-kernel-shim.md) | 2026-12-15 |
| K4 | Yes, in a platform PR [A] | [KERNEL_SHIM.md](architecture/KERNEL_SHIM.md), [ADR 0015](adr/0015-kernel-shim.md) | 2026-12-15 |
| K5 | Yes [A] | [KERNEL_SHIM.md](architecture/KERNEL_SHIM.md), [ADR 0015](adr/0015-kernel-shim.md) | 2026-12-15 |
| GFX-1 | Yes, hint only (consistent with ADR4-Q3) [A] | [GFX_IMPLEMENTATION_PLAN.md §5](architecture/GFX_IMPLEMENTATION_PLAN.md) | 2026-12-15 |
| GFX-2 | Vsync event; unverified until validated on the console [H] | [GFX_IMPLEMENTATION_PLAN.md §5](architecture/GFX_IMPLEMENTATION_PLAN.md) | 2026-12-15 |
| GFX-3 | Keep float until a measured difference shows in a game scene [H] | [GFX_IMPLEMENTATION_PLAN.md §5](architecture/GFX_IMPLEMENTATION_PLAN.md) | 2026-12-15 |
| GFX-4 | Round; revisit with hardware evidence [H] | [GFX_IMPLEMENTATION_PLAN.md §5](architecture/GFX_IMPLEMENTATION_PLAN.md) | 2026-12-15 |
| GFX-5 | Rejected by `validate()` until evidence exists [H] | [GFX_IMPLEMENTATION_PLAN.md §5](architecture/GFX_IMPLEMENTATION_PLAN.md) | 2026-12-15 |
| GFX-6 | PAM for now [A] | [GFX_IMPLEMENTATION_PLAN.md §5](architecture/GFX_IMPLEMENTATION_PLAN.md) | 2026-12-15 |
| OVL-1 | Yes, read-only row [A] | [OVERLAY_MENU.md §12](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| OVL-2 | Yes; keep it, revisit if the accessibility toggles are not enough [A] | [OVERLAY_MENU.md §12](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| OVL-3 | Prompt, never save silently [A] | [OVERLAY_MENU.md §12](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| OVL-4 | Not now; the list is data (`Capabilities::languages`), add on request [A] | [OVERLAY_MENU.md §12](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| PC-1 | Document the assumption; needs hardware [H] | [PLATFORM_CODE.md §9](architecture/PLATFORM_CODE.md) | 2026-12-15 |
| PC-2 | Assume yes, as documented; needs the game [H] | [PLATFORM_CODE.md §9](architecture/PLATFORM_CODE.md) | 2026-12-15 |
| PC-3 | Keep the documented layout; needs the game or a user sample [H] | [PLATFORM_CODE.md §9](architecture/PLATFORM_CODE.md) | 2026-12-15 |
| PC-4 | `T:` maps to `saves/TDATA/<title id>` (done, #26); title id needs the XBE [H] | [PLATFORM_CODE.md §9](architecture/PLATFORM_CODE.md) | 2026-12-15 |
| PC-5 | Treat both as suspend; needs hardware [H] | [PLATFORM_CODE.md §9](architecture/PLATFORM_CODE.md) | 2026-12-15 |
| PC-6 | No runtime codegen; ahead-of-time only; ngb-diag reports it [H] | [PLATFORM_CODE.md §9](architecture/PLATFORM_CODE.md) | 2026-12-15 |
| BENCH-1 | Unknown; blocked on hardware (`ngb-diag`). Fallback: the page-checked path [H] | [BENCH_RESULTS.md §9](architecture/BENCH_RESULTS.md), [ADR 0009](adr/0009-optimisation-recipe-v1.md) | 2026-12-15 |
| BENCH-2 | Yes [H] | [BENCH_RESULTS.md §9](architecture/BENCH_RESULTS.md), [ADR 0009](adr/0009-optimisation-recipe-v1.md) | 2026-12-15 |
| BENCH-3 | No [A] | [BENCH_RESULTS.md §9](architecture/BENCH_RESULTS.md), [ADR 0009](adr/0009-optimisation-recipe-v1.md) | 2026-12-15 |
| PERF-1 | Yes: G0 is a proxy gate (ADR 0021), A57 criterion moved to G2; standing policy [A] | [ADR 0021](adr/0021-gate-g0-proxy.md) | 2026-12-15 |
| PERF-2 | Yes: projection factor 10 until G2 measures it; standing policy [H] | [ADR 0021](adr/0021-gate-g0-proxy.md) | 2026-12-15 |
| PERF-3 | Yes: recipe amendment B3a behind a lifter option, A/B at G1; standing policy [A] | [ADR 0021](adr/0021-gate-g0-proxy.md) | 2026-12-15 |
| PERF-4 | Yes: emulator runs labelled (EMU), never counted toward G0.3/G2; standing policy [H] | [ADR 0021](adr/0021-gate-g0-proxy.md) | 2026-12-15 |
| PERF-5 | Yes: measured G1 idle-loop counts published beside the gameplay (E) counts, not replacing them; B3a estimated from counts (no lifter option in the pinned toolkit); standing policy [A] | [FRAME_BUDGET.md](perf/FRAME_BUDGET.md#g1-measured-on-the-lifted-title-host-2026-12-15) | 2026-12-15 |
| CI-GHCR | CI toolchain container is mirrored to `ghcr.io/jairbarco/devkita64:20260219` (same digest) and pulled with `GITHUB_TOKEN`, replacing anonymous Docker Hub pulls (standing policy) [A] | [ADR 0013](adr/0013-ci-policy.md) | 2026-12-16 |
| REV-1 | Yes (done: ADR 0013 amendment, `74fdbe1`) [A] | [2026-12-wave2-review.md §6](reviews/2026-12-wave2-review.md) | 2026-12-15 |
| REV-2 | No; move those checks above the allow short-circuit. Done in `legal/m3-guard` [A] | [2026-12-wave2-review.md §6](reviews/2026-12-wave2-review.md) | 2026-12-15 |
| REV-3 | Yes (done in #26) [A] | [2026-12-wave2-review.md §6](reviews/2026-12-wave2-review.md) | 2026-12-15 |
| REV-4 | Yes (done: `tools/ngbtool/fetch.py`) [A] | [2026-12-wave2-review.md §6](reviews/2026-12-wave2-review.md) | 2026-12-15 |
| MEM-1 | Assume yes; verify on the console with `ngb-diag`; otherwise record and stop [H] | [GUEST_MEMORY_MMIO.md](architecture/GUEST_MEMORY_MMIO.md), [ADR 0018](adr/0018-mmio-fault-path.md) | 2026-12-15 |
| MEM-2 | 8 slots of 16 KB [A] | [GUEST_MEMORY_MMIO.md](architecture/GUEST_MEMORY_MMIO.md), [ADR 0018](adr/0018-mmio-fault-path.md) | 2026-12-15 |
| MEM-3 | Refused; fatal with the instruction logged [A] | [GUEST_MEMORY_MMIO.md](architecture/GUEST_MEMORY_MMIO.md), [ADR 0018](adr/0018-mmio-fault-path.md) | 2026-12-15 |
| DEV-1 | Use the single-source APU/AC97 windows and xemu NV2A offsets, labelled (1); cross-check before modelling more (standing policy) [A] | [RENDERER.md §18](architecture/RENDERER.md) | 2026-12-15 |
| DEV-2 | Drain the pushbuffer (`get = put`) while no gfx consumer is attached (standing policy) [A] | [RENDERER.md §18](architecture/RENDERER.md) | 2026-12-15 |
| DEV-3 | `IrqSink` seam with `IrqLatch` until the kshim interrupt path exists; NV2A narrow accesses rejected (standing policy) [A] | [RENDERER.md §18](architecture/RENDERER.md) | 2026-12-15 |
| DISC-1 | Yes: populate the NTSC-U `known-hashes.md` row with hashes and header facts only, from the founder's own disc (founder decision relayed by the orchestrator) [L] | [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| RECOMP-13 | M3 link: our own runtime for the lifted code (`src/recomp_rt`), toolkit used for lifting only, base stays ngbrecomp (no switch to ngbrecomp-nx); callable thunk slots = `0xFE000000 \| (0xE000 + 4*ordinal)`; stubs log once (standing policy) [A] | [ADR 0022](adr/0022-m3-link-runtime.md) | 2026-12-15 |
| RECOMP-12 | Hook ABI `int hook(void)` with lifted fallback; `patches.json` only `call-hook-at-entry`; switch-build staged tree, native > wrapper > Docker, exit 7 = no toolchain, exit 6 until the Makefile compiles gen/; hash-locked capstone, `python -I` (standing policy) [A] | [OPEN_QUESTIONS](OPEN_QUESTIONS.md), [USER_BUILD_FLOW.md](architecture/USER_BUILD_FLOW.md) | 2026-12-15 |
| RECOMP-11 | Toolkit virtualenv per commit under `<cache>/venv/`, `capstone==5.0.9` pinned, split 250 (standing policy) [A] | [OPEN_QUESTIONS](OPEN_QUESTIONS.md), [USER_BUILD_FLOW.md](architecture/USER_BUILD_FLOW.md) | 2026-12-15 |
| KINT-1 | Bus levels NV2A 3 / APU 5 / ACI 6, vector = level + 0x30, IRQL = 27 - level, single source labelled (standing policy) [A] | [KERNEL_SHIM.md §9a](architecture/KERNEL_SHIM.md) | 2026-12-15 |
| KINT-2 | Level-sensitive re-delivery bounded at 16 per service pass, then an error until the next edge (standing policy) [A] | [KSHIM_SCHED_GLUE.md §5a](architecture/KSHIM_SCHED_GLUE.md) | 2026-12-15 |
| KINT-3 | A raised guest IRQL does not hold back ISR/DPC delivery, as for DPCs (standing policy) [A] | [KSHIM_SCHED_GLUE.md §9](architecture/KSHIM_SCHED_GLUE.md) | 2026-12-15 |
| KINT-4 | ADR 0021 F2: clock data exports advance per 1 ms tick, tick-aligned; `KeQueryInterruptTime`/`KeQuerySystemTime` return the same values, only `KeQueryPerformanceCounter` exact (standing policy, review follow-up) [A] | [KERNEL_SHIM.md §5](architecture/KERNEL_SHIM.md) | 2026-12-15 |
| KINT-5 | ADR 0021 F1: messages below `min_sev` counted only; STUB exports logged once, then counted (standing policy) [A] | [KERNEL_SHIM.md §3](architecture/KERNEL_SHIM.md) | 2026-12-15 |
| KINT-6 | Vblank 60/1 Hz by default (configurable), missed periods skipped (standing policy) [A] | [KSHIM_SCHED_GLUE.md §5b](architecture/KSHIM_SCHED_GLUE.md) | 2026-12-15 |
| DEV-3 (follow-up) | The `IrqSink` seam now feeds the real kshim interrupt path (`SchedAdapter::irq_sink`); `IrqLatch` stays as the test sink [A] | [RENDERER.md §18.4](architecture/RENDERER.md) | 2026-12-15 |
| DEV-4 | NV2A RAMIN as device storage and a synchronous PFIFO pusher/puller in the MMIO write (standing policy) [A] | [RENDERER.md §18.3](architecture/RENDERER.md) | 2026-12-15 |
| PRES-1 | Presenter backend seam with the libnx framebuffer backend first; Vulkan on NXVK when the toolchain has it (standing policy) [A] | [ADR 0024](adr/0024-switch-presenter-backend.md) | 2026-12-15 |
| ZPACK-1 | R-01: zpack container v1 with a CRC-32 per block plus a SHA-256 of the file (not xxHash64); module `zpack.py`; no cross-file dedup; encoder order stdlib, zstandard, zstd CLI, then a hash-locked virtualenv from a separate `deps/zpack-requirements.txt`; `--game-files compress` opt-in, default stays `copy` until F3; no standalone zpack command line: packing is reached only through `ngb build`/`ngb package --game-files compress`, whose paths are validated, and the virtualenv child imports the module instead of parsing arguments (standing policy, 2026-12-15) [A] | [ADR 0020](adr/0020-install-size.md#container-format-version-1) | 2026-12-15 |
| PRES-2 | `VkBackend` behind `NGB_VULKAN=1` with framebuffer fallback; FIFO, RGBA8 UNORM, GPU first clear then staged upload of the composed frame (standing policy) [A] | [ADR 0024 follow-up](adr/0024-switch-presenter-backend.md) | 2026-12-15 |
| M4-ADV-1 | Guest time and preemption at lifted function entries: `RECOMP_ENTRY` armed through the capture flag, every 64 entries charge 100 ns each and run the scheduler's service and preemption (TIMING_AND_THREADS option A); harness flag `--no-entry-checkpoints` (standing policy) [A] | [PR #61](https://github.com/JairBarco/ngb-switch/pull/61) | 2026-12-15 |
| M4-ADV-2 | XAPI fibers: `ngb_xapi_SwitchToFiber` hook (hooks.json, fallback) gives each guest fiber a host fiber on the asm backend; the fiber TLS index is read from the hooked function's first instruction; the hook VA stays in the local annotation set until the annotation publishing question is settled (standing policy) [A] | [PR #61](https://github.com/JairBarco/ngb-switch/pull/61) | 2026-12-15 |
| M4-ADV-3 | APU GP DSP not emulated: the GP command mailbox (scratch offset 0x810) is acknowledged once per vblank while the GP runs; minimal APU/AC97 register models (standing policy) [A] | [PR #61](https://github.com/JairBarco/ngb-switch/pull/61) | 2026-12-15 |
| PERF-ENTRY-1 | Lifted files get `src/recomp_rt/ngb_gen_prelude.h` force-included in every game build (host-boot and the Switch Makefile's `GEN_CFLAGS`): inline entry-checkpoint countdown, spin pause every 64 back edges (standing policy) [A] | [PR #67](https://github.com/JairBarco/ngb-switch/pull/67) | 2026-12-15 |
| PERF-ENTRY-2 | Spin pauses block in `Scheduler::spin_wait`: woken by the next delivered interrupt, timer or DPC; at most 100 us while another thread is ready, up to the next deadline when none is (standing policy) [A] | [PR #67](https://github.com/JairBarco/ngb-switch/pull/67) | 2026-12-15 |
| PERF-ENTRY-3 | Guest-fiber host stacks are freed after `MmDeleteKernelStack` over their parked frame (no DeleteFiber hook VA needed); Switch fiber stacks get libnx virtmem guard space; the host-boot crash handler is opt-in (standing policy) [A] | [PR #67](https://github.com/JairBarco/ngb-switch/pull/67) | 2026-12-15 |
| M6-1 | Schema v4 adds keys for the ADR 0002 section 4 rows that had none (MSAA, lower detail, HUD, camera sensitivity/inversion, master volume); clocks and audio output are read-only rows; custom bindings deferred (standing policy) [A] | [OVERLAY_MENU.md §9](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| M6-2 | A config file that does not parse is moved to `settings.toml.bad`, defaults are used, the next save writes a fresh file (SETTINGS.md §4 rule, standing policy) [A] | [OVERLAY_MENU.md §9](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| M6-3 | Pause hook: `IGamePause`/`PauseGate` in `src/overlay/pause.hpp`; the scheduler call site is a follow-up for the kshim/glue owner; the UI never claims "paused" until the guest is parked (standing policy) [A] | [OVERLAY_MENU.md §9](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| M6-4 | The overlay is composited on the CPU over the game frame before `Backend::submit`, identical on the framebuffer and Vulkan backends; GPU composite later (standing policy) [A] | [PRESENTER.md §5](architecture/PRESENTER.md) | 2026-12-15 |
| GFX-7 | First renderer slice decodes PGRAPH (Kelvin) methods; the MMIO handler only records into a preallocated lock-free ring, decoding and Vulkan run on a render thread; flips wait (bounded) for the render thread (standing policy) [A] | [ADR 0025](adr/0025-pgraph-method-renderer.md) | 2026-12-15 |
| GFX-8 | Z24S8 surfaces use D24S8 where renderable, else D32S8; Z16 uses D16 (standing policy) [A] | [ADR 0025 amendment 1](adr/0025-pgraph-method-renderer.md) | 2026-12-15 |
| GFX-9 | Guest textures are decoded at most once per frame through a decoded-texture cache (standing policy) [A] | [ADR 0025 amendment 1](adr/0025-pgraph-method-renderer.md) | 2026-12-15 |
| GFX-10 | Window clip: one inclusive rectangle narrows the scissor; other shapes are counted, not applied (standing policy) [A] | [ADR 0025 amendment 1](adr/0025-pgraph-method-renderer.md) | 2026-12-15 |
| GFX-11 | Depth is clamped per vertex and triangles are clipped at w > 0, z in [0, w] (standing policy) [A] | [ADR 0025 amendment 1](adr/0025-pgraph-method-renderer.md) | 2026-12-15 |
| GFX-12 | Vertex programs stay on the CPU interpreter until a measured scene shows the transform dominating (standing policy) [A] | [ADR 0025 amendment 2](adr/0025-pgraph-method-renderer.md) | 2026-12-15 |
| GFX-13 | Readback-free present: renderer exports GPU snapshots; presenter wiring is a follow-up for the #66 owner (standing policy) [A] | [ADR 0025 amendment 4](adr/0025-pgraph-method-renderer.md) | 2026-12-15 |
| GFX-14 | Render to texture by address match with a sparse guest-byte hash; targets sampled at internal resolution, no guest write-back yet (standing policy) [A] | [ADR 0025 amendment 8](adr/0025-pgraph-method-renderer.md) | 2026-12-16 |
| GFX-15 | Fixed-function lighting and skinning per vertex on the CPU after xemu vsh-ff.c; two-sided back colours counted (standing policy) [A] | [ADR 0025 amendment 8](adr/0025-pgraph-method-renderer.md) | 2026-12-16 |
| GFX-16 | FF transform to a GPU uber vertex shader, then spec-constant combiner pipelines; recorded as ADR 0028 because 0027 is the audio ADR (standing policy) [A] | [ADR 0028](adr/0028-gpu-transform-and-cheaper-combiner.md) | 2026-12-16 |
| PERF-6 | Game NRO build profile: LTO of runtime + lifted C, hidden lifted references, `-O2`; PGO and function ordering wired as variables, awaiting a console profile (standing policy) [H] | [ADR 0026](adr/0026-game-build-optimisation-profile.md) | 2026-12-15 |
| PERF-7 | RDTSC and the PM timer read the guest clock (deterministic harness runs); `NGB_HOST_TSC=1` for A/Bs (standing policy) [A] | [FRAME_BUDGET.md](perf/FRAME_BUDGET.md#g1-from-gameplay-host-2026-12-16-pr-87) | 2026-12-16 |
| PERF-8 | Register block a plain global by default (ADR 0009 B4); `NGB_GLOBAL_REGS=0` restores `__thread`; console A/B at G2 (standing policy) [A] | [FRAME_BUDGET.md](perf/FRAME_BUDGET.md#g1-from-gameplay-host-2026-12-16-pr-87) | 2026-12-16 |
| PERF-9 | Indirect-call cache in the manual tier, not the lift's flat table (standing policy) [A] | [FRAME_BUDGET.md](perf/FRAME_BUDGET.md#g1-from-gameplay-host-2026-12-16-pr-87) | 2026-12-16 |
| PERF-10 | Asynchronous push-buffer parse off the guest thread: proposed, device-model ADR owed by the renderer/device owners (standing policy) [A] | [FRAME_BUDGET.md](perf/FRAME_BUDGET.md#g1-from-gameplay-host-2026-12-16-pr-87) | 2026-12-16 |
| PERF-11 | MMIO classified after the lift: constant addresses + local fault-site list (option A), range-checked every access without a list (option B); `NGB_MMIO_CLASSIFY=auto` (standing policy) [H] | [ADR 0021](adr/0021-gate-g0-proxy.md) | 2026-12-16 |
| MMIO-CLI | `tools/ngbtool/mmiosites.py` has no standalone command line (same rule as ZPACK-1): its library functions are reached only through `ngb build` stage apply-annotations (`NGB_MMIO_SITES`, `NGB_MMIO_SITES_BINARY`), which refuses either path inside the repository or a git work tree; `nm` gets the absolute binary path after `--`; the site list enters the stage fingerprint as a hash (standing policy) [A] | [ADR 0021](adr/0021-gate-g0-proxy.md), [PR #92](https://github.com/JairBarco/ngb-switch/pull/92) | 2026-12-16 |
| GN-1 | Game NRO renderer: VkNvRenderer shares VkBackend's device and queue, serialised by one process-wide queue lock (render thread while decoding, presenter around every Presenter call); CPU reference renderer when the presenter is the framebuffer or the build has no shaders (standing policy) [A] | [game_frames.hpp](../src/switch/boot/game_frames.hpp) | 2026-12-15 |
| GN-2 | Pause service point: a header-only `glue::ServiceTick` (scheduler timer, 1/60 s of guest time) installed through `BootOptions::service_point`; not installed in the host harness or replays (standing policy) [A] | [OVERLAY_MENU.md §9](architecture/OVERLAY_MENU.md) | 2026-12-15 |
| GN-3 | `ngb build` Vulkan default: auto (on when the NXVK image is present, a log line with the build command otherwise); `--vulkan` without NXVK is exit 7; SPIR-V headers compiled on the host with glslang (the images have none), CPU renderer without it (standing policy) [A] | [FINAL_BUILD.md §5](FINAL_BUILD.md) | 2026-12-15 |
| GN-5 | Game NRO threads (R-05): guest/boot on core 0, render on core 1, presenter (main) on core 2, all still priority 0x2C; core 3 is never requested (applications get cores 0-2 in application mode, the system keeps core 3; unverified, read the mask from `svcGetInfo(InfoType_CoreMask)` and relocate by `platform::plan_cores`); override with `-DNGB_CORES_DEFAULT='"g,r,p"'` (`"off"` disables pinning); verify on console (CONSOLE_TEST_CHECKLIST item 9) (standing policy) [A] | [thread_cores.hpp](../src/platform/thread_cores.hpp) | 2026-12-15 |
| GN-6 | Shader SPIR-V (R-07): glslang 16.7.0 pinned by tag and commit, built into the NXVK image, shaders compiled there; a host glslang must report exactly that version or the CPU renderer is used (`NGB_ALLOW_UNPINNED_GLSLANG=1` overrides); supersedes the host-glslang part of GN-3 (standing policy) [A] | [FINAL_BUILD.md §5](FINAL_BUILD.md), [docker/Dockerfile](../docker/Dockerfile) | 2026-12-15 |
| GN-4 | Game input bridge F5: `platform::IXboxPadSource` (lock-free snapshot per port, rumble back) found through `pad_source()`; the XID report layout follows xboxdevwiki/nxdk, unverified against the XDK (standing policy) [A] | [xbox_pad_bridge.hpp](../src/platform/xbox_pad_bridge.hpp) | 2026-12-15 |
| KINT-3 | Guest IRQL enforced at scheduler service points: ISR only above the current IRQL, DPCs and switches only below DISPATCH_LEVEL, delivery on lower; per-thread IRQL; raised spin waits never block (standing policy) | [OPEN_QUESTIONS](OPEN_QUESTIONS.md), [SCHEDULER.md §4a](architecture/SCHEDULER.md) | 2026-12-16 |
| AUD-1 | APU audio (ADR 0027): VP voice records to an audio thread over a lock-free SPSC ring; GP/EP DSP bypassed, mixbins mapped to stereo (0/4/6/8 L, 1/5/7/9 R, 2 centre -3 dB, LFE and effect sends dropped, effect-only voices at their loudest slot); single-source numbering (standing policy) [H] | [ADR 0027](adr/0027-apu-audio-output.md) | 2026-12-16 |
| AUD-2 | VP ADPCM play offsets address 64 samples per block, header sample first (xemu) (standing policy) [H] | [ADR 0027](adr/0027-apu-audio-output.md) | 2026-12-16 |
| AUD-3 | Audio thread on the presenter's core (2), priority 0x2B; audout 3 x 1024 frames drains a 4800-frame ring (standing policy) [H] | [thread_cores.hpp](../src/platform/thread_cores.hpp) | 2026-12-16 |
| AUD-4 | AC97 PCM out not mixed (handshake only on the harness); envelopes, filters, HRTF and submix headroom not applied (standing policy) [A] | [ADR 0027](adr/0027-apu-audio-output.md) | 2026-12-16 |
| PERF-12 | Function order from host-harness samples first; PGO from a console profile (standing policy) [A] | [ADR 0030](adr/0030-performance-strategy-v2.md) | 2026-12-16 |
| PERF-13 | Register promotion as a post-lift pass; B3a and cross-call flags as lifter patches (standing policy) [A] | [ADR 0030](adr/0030-performance-strategy-v2.md) | 2026-12-16 |
| PERF-14 | Packed SSE as NEON with x86-exact results; `-ffp-contract=off` for lifted C (standing policy) [A] | [ADR 0030](adr/0030-performance-strategy-v2.md) | 2026-12-16 |
| PERF-15 | Register promotion stage on by default for GPRs and XMM, x87 opt-in; direct MMIO bus calls are sync points (standing policy) [A] | [ADR 0030](adr/0030-performance-strategy-v2.md) | 2026-12-16 |
| PERF-16 | Devirtualisation stage on by default (hook only until a recorded target set is supplied), arms for sites with at most 4 targets, `NGB_DEVIRT_POLY=off` by default; `top` opt-in because it changed guest-visible counters (standing policy) [A] | [ADR 0030](adr/0030-performance-strategy-v2.md) | 2026-12-16 |
| ADR-0030 | Performance strategy v2: ranked queue, rules (no content loss, lossless default, no automatic quality switching, overclock opt-in and last) (standing policy) [A] | [ADR 0030](adr/0030-performance-strategy-v2.md) | 2026-12-16 |

2026-12-15: the founder asked to start the ISO usage pass and the port work; both were delegated to subagents (standing policy, AGENTS.md).
| CTRL-Q1 | Classic = working assumption, adjust after the founder checks the game [A] | [ADR 0029](adr/0029-controls-layouts-and-quality-presets.md) | 2026-12-16 |
| PRESET-Q1 | Keep the headroom thresholds until G2 [A] | [ADR 0029](adr/0029-controls-layouts-and-quality-presets.md) | 2026-12-16 |
| MEM-4 | Commit hook + accounting; POSIX lazy; Horizon chunked code-memory backing after BENCH-1/MEM-1 (standing policy) [A] | [MEMORY_BUDGET.md](perf/MEMORY_BUDGET.md) | 2026-12-16 |
| MEM-5 | 2 MiB alignment, no libnx page-size API; console A/B (standing policy) [A] | [MEMORY_BUDGET.md](perf/MEMORY_BUDGET.md) | 2026-12-16 |
| MEM-6 | Applet mode unsupported: boot-screen message, start at floors (standing policy) [A] | [MEMORY_BUDGET.md](perf/MEMORY_BUDGET.md) | 2026-12-16 |
| MEM-7 | Texture and ring caps advisory until the renderer exposes knobs (standing policy) [A] | [MEMORY_BUDGET.md](perf/MEMORY_BUDGET.md) | 2026-12-16 |
| MEM-7 (update) | Texture-cache byte cap **enforced** from the memory plan (`VkNvRenderer::set_texture_budget`, game NRO and host harness): textures unused in this and the previous frame are evicted least recently used first when a new texture would exceed the cap and at each flip; evicted images still referenced by a submitted batch are freed when its fence signals (no GPU wait). DXT textures stay BC1-3 on devices with `textureCompressionBC` (Q-04 part). Rings stay advisory below the application cap (standing policy) [A] | [MEMORY_BUDGET.md](perf/MEMORY_BUDGET.md) | 2026-12-16 |
| ADR-0031 | Frame pacing: 30 lock = hold each frame two vblanks (FIFO swap interval 2) with the guest's vblank at 60, not the game's 2-tick mode (not forceable yet); FIFO interval on NXVK and the framebuffer; real-time guest vblank; pad sampled at the guest vblank; vsync lock for queue depth 1; CPU/GPU work for the readout (standing policy) [A] | [ADR 0031](adr/0031-frame-pacing-and-input-latency.md) | 2026-12-16 |
| PACE-Q1 | "30_2tick" runs as the 30 lock until the game's mode can be forced [A] | [ADR 0031](adr/0031-frame-pacing-and-input-latency.md) | 2026-12-16 |
| PACE-Q2 | FIFO, not IMMEDIATE + pacer, until the console histogram [H] | [ADR 0031](adr/0031-frame-pacing-and-input-latency.md) | 2026-12-16 |
| PACE-Q3 | No guest/display phase alignment for now [H] | [ADR 0031](adr/0031-frame-pacing-and-input-latency.md) | 2026-12-16 |
| PKG-1 | Console package: `ngb install --input <disc> --package-dir <dir>` (build to switch-build, cached stages reused, then the package) and `ngb package --package-dir <dir>` write `<dir>/{ngb-switch.nro, INSTALL.txt, MANIFEST.json, switch-sd/}` with the default `settings.toml` (`src/settings/default_settings.toml`, kept equal to `to_toml` by a test); `--package-dir`/`NGB_PACKAGE_DIR` only, refused inside any git work tree, only those four names are replaced. Game files are zpack by default **for this package only** (founder request), `--no-compress` copies; `dist/` keeps `copy` (ZPACK-1). Compress only when the NRO carries `NGB-ZPACK-READER v1` (#111), otherwise copies with a warning; `default.xbe` is never packed (read outside the VFS) (standing policy) [A] | [ADR 0020](adr/0020-install-size.md#console-package-2026-12-16), [PR #82](https://github.com/JairBarco/ngb-switch/pull/82) | 2026-12-16 |
| PKG-2 | On-console installer (NRO reads a player's ISO from the SD, extracts and packs on the console): follow-up, not built. The NRO itself is built from the disc on a computer, so a console step only saves the SD copy of loose files; design recorded in OPEN_QUESTIONS PKG-2 (standing policy) [A] | [OPEN_QUESTIONS](OPEN_QUESTIONS.md), [PR #82](https://github.com/JairBarco/ngb-switch/pull/82) | 2026-12-16 |
| PKG-3 | `ngb package --verify --package-dir <dir>` (`--deep`, `--dry-run`) checks a console package; MANIFEST.json v2 lists every file with size and SHA-256 (zpack: original size and hash too) and records toolkit commit and toolchain image id; the package gets `TEST-CHECKLIST.txt` and a step-by-step `INSTALL.txt`, both from `tools/ngbtool/templates/`; `--dry-run` runs `tests/kshim/pkg_dryrun` (kernel file layer + ZpackVfs over the POSIX backend) on a sample of files (standing policy) [A] | [FINAL_BUILD.md](FINAL_BUILD.md#verify-the-package-before-it-goes-on-the-card), PKG-1 | 2026-12-16 |
| IO-1 | Overlapped `NtReadFile` (non-synchronous handle with an event or APC) completes from the I/O worker at a deferred guest-time point, oldest first, so completion order is issue order and simulated-clock runs replay bit for bit; other reads stay synchronous (standing policy) [A] | [IO_PREFETCH.md](architecture/IO_PREFETCH.md) | 2026-12-16 |
| IO-2 | One I/O worker on the presenter's core at priority 0x2D, below audio 0x2B and the presenter 0x2C (standing policy) [H] | [IO_PREFETCH.md](architecture/IO_PREFETCH.md) | 2026-12-16 |
| IO-3 | Decoded-block cache 16 MiB general + 4 MiB hot (files ≤ 256 KiB); sequential read-ahead 4 blocks doubling to 16; recorded list optional, local, next to the game folder (standing policy) [A] | [IO_PREFETCH.md](architecture/IO_PREFETCH.md) | 2026-12-16 |
| IO-4 | The kernel serves zpack containers under game/ whenever the build has libzstd (host harness today); enabling it in the game NRO stays with ADR 0020 (standing policy) [A] | [ADR 0020](adr/0020-install-size.md) | 2026-12-16 |
| ADR28-A1 | FF uber vertex shader: per-draw data in a dynamic UBO, not push constants (the 128-byte budget is used by the fragment stage); CPU transform kept as the reference and fallback (standing policy) [A] | [ADR 0028](adr/0028-gpu-transform-and-cheaper-combiner.md) | 2026-12-16 |
| ADR28-A2 | Specialised combiner pipelines: async by default with the uber pipeline while compiling; cache under the user cache dir / SD, epoch per shaders and driver; prewarm_recipes() as the ADR 0030 (i) hook (standing policy) [A] | [ADR 0028](adr/0028-gpu-transform-and-cheaper-combiner.md) | 2026-12-16 |
