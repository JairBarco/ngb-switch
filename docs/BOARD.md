# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-15. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs M4 and hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs M4

## Ready
- R-03 | M1 emulator proof: run hello NRO (#45) and ngb-diag via `scripts/emu-run.sh` (#39) | switch-platform-engineer | sonnet | none | founder: Mac display awake and session unlocked (emulator stalls before GPU window when locked)
- R-04 | Kshim interrupts: follow-ups after #46 merges (game-facing IRQL exclusion KINT-3, if needed) | recomp-engineer | opus | none | evidence from M4 boot

## In progress (checkpoint 2026-12-15, usage limit: max 2 implementers)
- P-11 | M3 link: Makefile gen rules, link lifted C against runtime, synthetic CI fixture | recomp-engineer | opus | feat/m3-link (PR to open) | next: reach an NRO or report unresolved-symbol counts by category
- P-08 | M4: kshim interrupts/DPCs, 60 Hz vblank, perf F1/F2 | recomp-engineer | opus | feat/kshim-interrupts, PR #46 | next: align KeQuery* with tick-aligned data exports, then merge (code + legal reviewed)

## Parked (work in progress pushed; resume in this order)
- P-12 | R-01 install-size packaging: zpack container + kshim read-through (ADR 0020) | switch-platform-engineer | opus | feat/zpack (draft PR) | next step in PR body
- P-13 | NXVK toolchain image + Vulkan probe NRO (M1 Vulkan criterion, ADR 0024 follow-up) | build-ci-engineer | opus | feat/nxvk-toolchain (draft PR) | next step in PR body

## In review
- P-06 | Emulator runs, ngb-diag BENCH-1/MEM-1/PC-6 probes (ADR 0019) | switch-platform-engineer | opus | feat/emu-runs, PR #39 | reviewed; merging when green
- P-09 | Switch presenter (libnx framebuffer, ADR 0024), hello NRO | gpu-renderer-engineer | opus | feat/switch-presenter, PR #45 | reviewed (FIXED); merging after #39

## Waiting founder
- W-02 | Switch hardware run of `ngb-diag` (incl. MEM-1 fault probe: console-only) | switch-platform-engineer | sonnet | none | founder's console, at the end on the final build
- W-03 | Switch hardware run of `ngb-bench` | perf-engineer | opus | none | founder's console, at the end on the final build
- W-04 | Unlock the Mac session for emulator runs | - | - | - | founder

## Done
- P-05 | Perf gate G0 on proxy (ADR 0021): PASS, 7.37 / 10.5 ms projected | perf-engineer | opus | PR #38 (merged) | none
- P-10 | Local devkitA64 toolchain (colima + pinned image) | build-ci-engineer | sonnet | PR #42 (merged) | none
- P-03 | M3 apply-annotations + switch-build stages | recomp-engineer | opus | PR #44 (merged) | none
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
