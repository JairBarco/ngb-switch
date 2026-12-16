# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-15. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs M4 and hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs M4

## In progress (max 4 implementers)
- P-44 | M4: SIGBUS at ~89.8 s guest time on main (regression), bisect + fix | recomp-engineer | opus | fix/sigbus-90s | blocks long gameplay runs
- P-45 | M4: walk to save point, E:\\ save written and loaded after restart | recomp-engineer | opus | fix/save-path | needs the SIGBUS fix
- P-46 | ADR 0028: FF uber vertex shader, then spec-constant combiner pipelines with async compile + disk cache | gpu-renderer-engineer | opus | feat/adr0028 | none
- P-47 | ADR 0030 items 4+5: SSE as NEON in the prelude, post-lift register pass with differential tests | recomp-engineer | opus | feat/regs-neon | none

## In review
- R-09 | Lift-time MMIO classification (PERF-11) | recomp-engineer | opus | feat/mmio-classify, PR #92 | Sonar fix in progress

## Queued (ADR 0030 ranking, after the above)
- Q-01 | PERF-10: push-buffer parse off the guest thread
- Q-02 | Pipeline cache prewarm at install/first run (never shipped)
- Q-03 | Hot-function link order, then PGO from a console profile
- Q-04 | DXT as native BC1-3, palette/YUV in shader
- Q-05 | Renderer honours fps lock 30/60 pacing; shadows/bloom/post/lower-detail knobs (from #98 review)
- Q-06 | Renderer follow-ups: CPU-write detection, write-back on CPU read, tighter 2x test, two-sided colour, cube/3D textures, multi-rect window clips, FXAA

## Waiting founder
- W-02 | Console run: everything in [CONSOLE_TEST_CHECKLIST.md](CONSOLE_TEST_CHECKLIST.md) | founder | - | none | final install test
- W-06 | REL-1 / RECOMP-8: publish the standalone NRO; publish only on founder go | founder | - | none | end of project
- W-07 | Overclock (optional, off by default): build it? AGENTS.md says anything that modifies the founder's hardware is never delegated; needs the founder's direct confirmation and an AGENTS.md update | founder | - | none | held

## Ready (end of project, founder 2026-12-16)
- E-01 | Release: legal survey + release ADR (0027 is audio; use the next free number), RECOMP-8/REL-1, AGENTS.md release rule, compliant NRO, DRAFT release only | legal-steward, build-ci-engineer | opus | none | end of project
- E-02 | Local test package + installer | build-ci-engineer | opus | draft PR #82 | end of project

## Done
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
