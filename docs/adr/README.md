# Architecture decision records

Design decisions are recorded here before large code is written. One file per decision: `NNNN-short-title.md`.
Numbers are allocated by the orchestrator; never reuse one. An ADR is not edited after acceptance except for status;
supersede it with a new ADR instead.

Statuses: `Proposed`, `Accepted`, `Superseded by NNNN`, `Rejected`. Agents propose; the founder accepts
(see `docs/OPEN_QUESTIONS.md`). ADRs 0001-0008 were accepted on 2026-12-15 (founder, chat) and 0009-0017 the same day under the standing policy in AGENTS.md (0009: proxy-benchmark caveat; 0015: legal working assumption, lawyer review owed); legal caveats are kept
in each ADR and the decisions are listed in [`../DECISIONS_LOG.md`](../DECISIONS_LOG.md).

Start from [`0000-template.md`](0000-template.md).

| No. | Title | Status |
|-----|-------|--------|
| 0001 | [Base strategy](0001-base-strategy.md) | Accepted (2026-12-15) |
| 0002 | [Native settings](0002-native-settings.md) | Accepted (2026-12-15) |
| 0003 | [Renderer backend on Switch](0003-renderer-backend-switch.md) | Accepted (2026-12-15) |
| 0004 | [Performance strategy and go/no-go gate](0004-performance-strategy.md) | Accepted (2026-12-15) |
| 0005 | [Recompiler reuse](0005-recompiler-reuse.md) | Accepted (2026-12-15) |
| 0006 | [Toolchain, build system and CI](0006-toolchain-build-ci.md) | Accepted (2026-12-15) |
| 0007 | [Settings architecture](0007-settings-architecture.md) | Accepted (2026-12-15) |
| 0008 | [Legal stance and contribution terms](0008-legal-stance.md) | Accepted (2026-12-15) |
| 0009 | [Optimisation recipe v1](0009-optimisation-recipe-v1.md) | Accepted (2026-12-15) with caveat |
| 0010 | [User build driver](0010-user-build-driver.md) | Accepted (2026-12-15) |
| 0011 | [Module boundaries of the graphics library (`src/gfx`)](0011-gfx-module-boundaries.md) | Accepted (2026-12-15) |
| 0012 | [Platform layer code split, diagnostics app](0012-platform-layer-code.md) | Accepted (2026-12-15) |
| 0013 | [CI policy and the game-data guard](0013-ci-policy.md) | Accepted (2026-12-15) |
| 0014 | [Guest-thread scheduler: deterministic fibers with preemption points](0014-guest-thread-scheduler.md) | Accepted (2026-12-15) |
| 0015 | [Kernel shim design and licensing](0015-kernel-shim.md) | Accepted (2026-12-15) with caveat |
| 0016 | [Overlay menu architecture](0016-overlay-menu.md) | Accepted (2026-12-15) |
| 0017 | [Kernel shim on the real scheduler, guest register state (S1)](0017-kshim-sched-glue.md) | Accepted (2026-12-15) |
| 0018 | [MMIO access path: one device bus, lift-time slow path first, fault-and-decode fallback](0018-mmio-fault-path.md) | Proposed |
| 0019 | [Pre-hardware test runs on macOS](0019-mac-pre-hardware-test-runs.md) | Proposed |
| 0020 | [Installed size: local compression and packaging](0020-install-size.md) | Proposed |
| 0021 | [Gate G0 on host and arm64 proxy](0021-gate-g0-proxy.md) | Accepted (2026-12-15, standing policy) |
| 0022 | [M3 link: our own lifted-code runtime on the fetched toolkit's lift](0022-m3-link-runtime.md) | Accepted (2026-12-15, standing policy) |
| 0023 | [M4 boot sequence, reserved guest space, per-thread registers, host boot harness](0023-m4-boot-sequence.md) | Accepted (2026-12-15, standing policy) |
| 0024 | [Switch presenter: backend seam, libnx framebuffer first, Vulkan on NXVK later](0024-switch-presenter-backend.md) | Accepted (2026-12-15, standing policy) |
| 0025 | [First renderer slice: PGRAPH method decoder rendered off the MMIO path](0025-pgraph-method-renderer.md) | Accepted (2026-12-15, standing policy) |
| 0026 | [Compile and link profile of the game NRO (LTO, hidden lifted references; PGO and ordering plumbing)](0026-game-build-optimisation-profile.md) | Accepted (2026-12-15, standing policy) |
| 0027 | [APU audio output (voice mixer on its own thread, GP/EP DSP bypassed)](0027-apu-audio-output.md) | Accepted (2026-12-16, standing policy) |
| 0028 | [Fixed-function transform on the GPU, combiner without dynamic register indexing](0028-gpu-transform-and-cheaper-combiner.md) | Accepted (2026-12-16, standing policy) |
| 0029 | [Controls layouts, quality presets and the frame-time readout](0029-controls-layouts-and-quality-presets.md) | Accepted (2026-12-16, standing policy) |
| 0030 | [Performance strategy v2 (a Switch-tuned build, ranked from gameplay measurements)](0030-performance-strategy-v2.md) | Accepted (2026-12-16, standing policy) |
| 0031 | [Frame pacing, the 30 fps lock and input latency](0031-frame-pacing-and-input-latency.md) | Accepted (2026-12-16, standing policy) |
| 0032 | [Installed size study, round 2 (measurements only)](0032-size-study.md) | Proposed (2026-12-16) |
| 0033 | [Push-buffer parsing off the guest thread](0033-push-buffer-parse-off-guest-thread.md) | Accepted (2026-12-16, standing policy); implemented behind `NGB_PUSHER=async`, default `sync` (Q-01) |
| 0034 | [zpack v2: reference blocks (delta and dedupe)](0034-zpack-v2-reference-blocks.md) | Accepted (2026-12-16, standing policy); design only, v1 stays the default until gates G1-G5 pass |
| 0035 | [Guest CPU writes and reads of GPU-resident memory](0035-guest-cpu-writes-and-reads-of-gpu-resident-memory.md) | Accepted (2026-12-17, standing policy); both items parked (measured 0), designs behind `NGB_GPU_MEM_TRACK` / `NGB_GPU_WRITEBACK`, defaults `rehash` / `off` |
| 0036 | [Console memory layout: every guest access bounds-checked, no fault path](0036-console-memory-layout.md) | Accepted (2026-12-17, standing policy); `NGB_CONSOLE_MEM` (on under `__SWITCH__`), switch-build guard, smoke run in the console layout; console fault handler a follow-up (CMEM-1) |
| 0037 | [Native kernels for the game's movie decoder, attached as hooks with the lifted code as fallback](0037-native-movie-decoder-kernels.md) | Accepted (2026-12-17); implementation gated by G1–G3 (MOVIE-1) |
| 0038 | [Unattended stability suite on the host harness](0038-stability-test-suite.md) | Accepted (2026-12-17, standing policy); checkpoints (a) not built |
| 0039 | [Real-time audio output: VP paced by the wall clock, jitter buffer, concealment, drift correction](0039-real-time-audio-output.md) | Accepted (2026-12-18, standing policy); console confirmation owed |
| 0041 | [Path to stable 30/60 fps (ranked plan, budgets, measurement plan)](0041-path-to-stable-30-60-fps.md) | Accepted (2026-12-18, standing policy) |
| 0042 | [PGO of the lifted C from a matching host profile](0042-pgo-from-a-matching-host-profile.md) | Accepted (2026-12-19), on with a matching local profile |
| 0043 | [Guest-fed streams on the wall clock (feed holds)](0043-guest-fed-streams-on-the-wall-clock.md) | Accepted (2026-12-19), default on |
| 0046 | [The paced voice processor on its own thread](0046-voice-processor-thread.md) | Accepted (2026-12-20), default on (`NGB_APU_VP=guest` back) |
| 0047 | [Room reverb on the I3DL2 send](0047-room-reverb.md) | Accepted (2026-12-21), default off (Settings "Room reverb", `NGB_APU_REVERB`) |
| 0048 | [Lex Project: layering and boundaries](0048-lex-project-layering-and-boundaries.md) | Proposed (2026-12-24); extraction starts after RC13 and "stable" |
| 0049 | [Split `src/platform` into audio, diag, input and system](0049-platform-folder-split.md) | Proposed (2026-12-25); applied after the RC13 queue drains |

Planned but not yet written decisions are listed in [BACKLOG.md](BACKLOG.md).

Add a row when you add an ADR (rows from parallel PRs are merged by the maintainer).
