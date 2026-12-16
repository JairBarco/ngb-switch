# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-15. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs M4 and hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs M4

## Ready
- R-05 | Game NRO threads: pin boot/presenter/render threads to separate cores (equal-priority starvation risk on Horizon) | switch-platform-engineer | sonnet | none | from #66 review
- R-06 | Renderer: switch to CPU renderer if Vulkan fails mid-run; decouple render-thread decode from present vsync wait | gpu-renderer-engineer | opus | none | from #66 review
- R-07 | Pin glslang version for shader builds (or vendor-free deterministic SPIR-V) | build-ci-engineer | sonnet | none | from #66 review
- R-08 | Settings drive renderer quality (F2), GPU-side overlay composite (F3) | settings-ux-engineer / gpu-renderer-engineer | sonnet | none | after renderer slice 2

## In progress (max 3 implementers)
- P-20 | M4 input: OHCI + hub + XID gamepad on IXboxPadSource, scripted input; fix enumeration stall; then title menu, new game, saves | recomp-engineer | opus | feat/m4-input, draft PR #68 | none
- P-21 | Renderer slice 2: depth/stencil, cull, alpha test, clipping, FF T&L/fog/texgen, mipmaps/P8/YUV/cube/3D | gpu-renderer-engineer | opus | feat/renderer-2 | none
- P-22 | M7: LTO / compiler flags for the game build (ADR 0026), PGO plumbing | perf-engineer | opus | feat/m7-lto | none

## In review
(none)

## Waiting founder
- W-02 | Console run: everything in [CONSOLE_TEST_CHECKLIST.md](CONSOLE_TEST_CHECKLIST.md) | founder | - | none | final install test

## Done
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
