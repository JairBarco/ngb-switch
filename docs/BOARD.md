# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-16. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`. Models follow the [routing policy](../.claude/agents/ngb-orchestrator.md#model-routing-policy-founder-2026-12-16).

## Next 3 (resume here after a pause or usage limit)
1. Size-reduction study, measurement phase (lossless only; ADR draft, round-trip + harness verification plan) | perf-engineer | sonnet | in progress
2. Diagnostics for the founder's report (boot.log: version/build id, memory peaks, frame-time histogram per preset, texture cache hits/evictions, crash reason; "how to report"), shipped in v0.9.0-rc2 built into a scratch dir, NOT the ISO folder until the founder confirms rc1 is transferred | switch-platform-engineer | sonnet
3. Q-01 push-buffer parse off the guest thread | perf-engineer | opus spec, sonnet impl

## Console package
- PKG-6 | annotation guard + package smoke run (root cause of the rc1 SIGBUS: built without NGB_ANNOTATIONS_ROOT); rc2 must be built with the set and pass `--smoke` | in PR
- rc1 (v0.9.0-rc1, build 9c23d206, NRO sha256 8274a8c7...) is in the founder's ISO folder, tree layout, verified (`--verify --deep --dry-run`). Do not change it. rc2 goes to a scratch dir until the founder confirms rc1 is on the card.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs the console run

## In progress (2 implementers, 3 only for an independent critical-path task)
- P-51 | Size study (measurement, ADR draft) | perf-engineer | sonnet | - | none
- P-52 | vkprobe-nro CI: BuildKit mirror / drop buildx; Sonar S7636 | build-ci-engineer | sonnet | PR #117 | none

## Queued (after the above)
- Q-01 | PERF-10: push-buffer parse off the guest thread | perf-engineer | opus spec, sonnet impl | ADR 0033 implemented behind `NGB_PUSHER=async` (default `sync`); opus review, then the game NRO default flip as a separate one-liner after a console run
- Q-02 | Pipeline cache prewarm at first run (disk pipeline cache exists since #103) | gpu-renderer-engineer | sonnet
- Q-03 | PGO from a console profile | perf-engineer | sonnet | needs the console run
- Q-04 | Palette/YUV textures in shader (DXT as BC1-3 landed in #115) | gpu-renderer-engineer | sonnet
- Q-05 | Renderer honours fps lock 30/60 pacing; shadows/bloom/post/lower-detail knobs | settings-ux-engineer | sonnet
- Q-06 | Renderer follow-ups: two-sided colour (done, #133), multi-rect window clips (done); left: CPU-write detection within a frame and write-back on CPU read (the render thread reads guest memory asynchronously from the method ring, so both need a snapshot/sync design first, ADR-sized), cube/3D textures (sampler type through the CPU reference, uber combiner and glsl_mini), FXAA (settings schema bump plus a post pass) | gpu-renderer-engineer | sonnet
- Q-07 | OC-1 "Remember overclock" auto-apply with safe mode and skip combo | owned by the main session's overclock agent (not this orchestrator)

## Usage ledger (delegations since 2026-12-16 routing policy; target >= 60% sonnet/haiku)
| Model | Delegations | Share |
|---|---|---|
| opus | 1 | 7% |
| sonnet | 14 | 93% |
| haiku | 0 | 0% |

## Waiting founder
- W-02 | Console run: everything in [CONSOLE_TEST_CHECKLIST.md](CONSOLE_TEST_CHECKLIST.md) | founder | - | none | final install test
- W-06 | REL-1 / RECOMP-8: publish the standalone NRO; publish only on founder go | founder | - | none | end of project

## Ready (end of project, founder 2026-12-16)
- E-01 | Release: legal survey + release ADR (0027 is audio; use the next free number), RECOMP-8/REL-1, AGENTS.md release rule, compliant NRO, DRAFT release only | legal-steward, build-ci-engineer | opus | none | end of project
- E-02 | Local test package + installer | build-ci-engineer | opus | draft PR #82 | end of project

## Done
- D-PKG-6 | `ngb install`/`package`/switch-build refuse without an annotation set; `package --verify --smoke` (default after install) | PR (see DECISIONS_LOG PKG-6)
- D-2026-12-16 | #100 #103 #112 #113 #114 #115 #116 #118 #119 #120 #121 #122 #123 #124 merged; rc1 package delivered
- D-107 | Memory budget: per-subsystem caps, lazy guest-window commit (ADR 0030 item n) | PR #107 merged 2026-12-16
- D-82 | Console test package and installer | PR #82 merged 2026-12-16
- #84 language, #85 fresh-root boot + Switch relaunch, #87 gameplay perf G1, #88 draw path + zero-copy + graphics settings, #89 audio output, #90 input scripts/movement, #91 FF lighting/skinning + render-to-texture (character draws), #93 movie audio, #94 renderer perf + ADR 0028, #95 ADR2-Q6 overclock decision, #96 renderer memory budget, #97 ADR 0030, #98 control layouts + quality presets (ADR 0029)
- P-35 | M4: USB OHCI + XID gamepad, scripted input; title menu reached; T:\ saves | recomp-engineer | opus | PR #68 (merged) | none
- P-36 | M4: APU voice processor; Chapter 1 reached | recomp-engineer | opus | PR #76 (merged) | none
- P-37 | Renderer slice 2 (depth, FF, mips, P8/YUV, GPU snapshot) | gpu-renderer-engineer | opus | PRs #70 #71 #73 #74 (merged) | none
- P-38 | Render throughput: 0 ring drops, lost-device fallback | gpu-renderer-engineer | opus | PR #79 (merged) | none
- P-39 | IRQL enforcement in the scheduler | recomp-engineer | opus | PR #78 (merged) | none
- P-40 | Crash-safe save writes | recomp-engineer | opus | PR #80 (merged) | none
- P-41 | M7: LTO + build flags (ADR 0026) | perf-engineer | opus | PR #72 (merged) | none
- P-42 | Core pinning + pinned glslang | switch-platform-engineer | sonnet | PR #75 (merged) | none
- P-43 | REL-1 recorded | orchestrator | - | PR #81 (merged) | none
- P-23 | Game NRO integration: Vulkan presenter, renderer, overlay, pause, pad bridge, `ngb build --vulkan` | switch-platform-engineer | opus | PR #66 (merged) | none
- P-24 | Perf: inline entry checkpoint, blocking spin waits, fiber stack free/guard, opt-in crash handler | perf-engineer | opus | PR #67 (merged) | none
- P-25 | AC97 status W1C at any width | recomp-engineer | opus | PR #65 (merged) | none
- P-26 | Renderer slice 1: PGRAPH to Vulkan (ADR 0025) | gpu-renderer-engineer | opus | PR #57 (merged) | none
- P-27 | M4 advance past the present loop (audio, pseudo-handles, fibers, DPC fix) | recomp-engineer | opus | PR #61 (merged) | none
- P-28 | M6 overlay on the Switch path | settings-ux-engineer | sonnet | PR #62 (merged) | none
- P-29 | Final build recipe + console checklist | docs-steward | sonnet | PR #63 (merged) | none
- P-30 | Perf G1 counters on lifted code | perf-engineer | opus | PR #60 (merged) | none
- P-12 | Install-size packaging: NGBZ zstd container + kshim read-through (ADR 0020): 6.34 GB to 5.28 GB | switch-platform-engineer | opus | PR #48 (merged) | none
- P-13 | NXVK toolchain image + Vulkan probe NRO | build-ci-engineer | opus | PR #49 (merged) | none
- P-14 | M4 boot: XBE loader, thunks, guest range, VFS, per-thread regs (ADR 0023) | recomp-engineer | opus | PR #51 (merged) | none
- P-17 | M4: I/O manager; title reaches graphics init | recomp-engineer | opus | PR #53 (merged) | none
- P-18 | Vulkan presenter backend on NXVK (M1 criteria met in CI) | gpu-renderer-engineer | opus | PR #55 (merged) | none
- P-19 | NV2A PFIFO pusher/puller; title passes GPU init into a 60 Hz present loop | gpu-renderer-engineer | opus | PR #56 (merged) | none
- P-08 | M4: kshim interrupts/DPCs, 60 Hz vblank, perf F1/F2 | recomp-engineer | opus | PR #46 (merged) | none
- P-09 | Switch presenter (libnx framebuffer, ADR 0024), hello NRO | gpu-renderer-engineer | opus | PR #45 (merged) | none
- P-06 | Emulator runs + probes (ADR 0019) | switch-platform-engineer | opus | PR #39 (merged) | none
- P-05 | Perf gate G0 on proxy (ADR 0021): PASS, 7.37 / 10.5 ms projected | perf-engineer | opus | PR #38 (merged) | none
- P-10 | Local devkitA64 toolchain (colima + pinned image) | build-ci-engineer | sonnet | PR #42 (merged) | none
- P-03 | M3 apply-annotations + switch-build stages | recomp-engineer | opus | PR #44 (merged) | none
- P-11 | M3 link | recomp-engineer | opus | PR #50 (merged): real lift links into ngb-switch.nro, 0 unresolved | none
- M0 | Scaffold milestone | orchestrator | - | - | closed by the founder 2026-12-15
- P-02 | MMIO fault path (ADR 0018) | recomp-engineer | opus | PR #33 (merged) | none
- P-04 | kshim glue follow-ups (ADR 0017 Accepted) | recomp-engineer | sonnet | PR #35 (merged) | none
- P-07 | Installed size study (ADR 0020) | switch-platform-engineer | opus | PR #41 (merged) | none
- R-02 | NV2A/APU/AC97 on the device bus | gpu-renderer-engineer | opus | PR #40 (merged) | none
- M3a | M3 discover + lift stages | recomp-engineer | opus | PR #37 (merged) | none
- A-19 | macOS pre-hardware test runs (ADR 0019) | ngb-investigator | opus | PR #36 (merged) | none
- P-01 | ISO input path hardening | recomp-engineer | opus | PR #30 (merged) | none
- K-01 | Kernel shim on the real scheduler (ADR 0017) | recomp-engineer | opus | PR #28 (merged) | none
- D-01 | NTSC-U known-hashes row from the founder's own disc (hashes only) | orchestrator | - | PR #31 (merged) | none
- L-01 | M3 guard audit, REV-2 fix, DISC-1 recorded | legal-steward | opus | PR #32 (merged) | none
- W-01 | Disc check: `verify-input` MATCH and `build --dry-run` exit 0 on the founder's local dump | orchestrator | - | local only | none

See `git log` and [DECISIONS_LOG.md](DECISIONS_LOG.md) for older completed work.
