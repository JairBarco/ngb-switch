# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-15. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs M4 and hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs M4

## Ready
- R-03 | M1 emulator proof: hello (framebuffer + Vulkan), ngb-diag, ngb-vkprobe, ngb-sched via `scripts/emu-run.sh` | switch-platform-engineer | sonnet | none | founder at the Mac, screen unlocked and display on during the run (EMULATOR_RUNS.md section 3)

## In progress (max 3 implementers)
- P-15 | M4: why the title's 60 Hz present loop does not advance (waits, audio, USB/XID input, timers) and fix | recomp-engineer | opus | feat/m4-advance | next: root cause, then the next stage
- P-16 | Renderer slice: PGRAPH method sink (ring, outside the MMIO handler) to Vulkan on macOS (MoltenVK); local PNG frame dumps | gpu-renderer-engineer | opus | feat/pgraph-vk | next: first non-empty frames

## In review
(none)

## Waiting founder
- W-02 | Switch hardware run of `ngb-diag` (incl. MEM-1 fault probe: console-only) | switch-platform-engineer | sonnet | none | founder's console, at the end on the final build
- W-03 | Switch hardware run of `ngb-bench` | perf-engineer | opus | none | founder's console, at the end on the final build
- W-05 | Console run of the Vulkan hello NRO (M1: device, clear, button, exit) | gpu-renderer-engineer | - | none | founder's console; attach `hello.log`

## Done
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
