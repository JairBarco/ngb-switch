# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-15. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs M4 and hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs M4

## Ready
- R-01 | Install-size packaging: opt-in `--game-files compress` (zstd) + read-through layer (ADR 0020) | switch-platform-engineer | opus | none | after M3 `package`/`build.py` work lands

## In progress
- P-03 | M3: `apply-annotations` and `switch-build` stages, #37 review nits | recomp-engineer | opus | feat/m3-apply-annotations | none (disc stays local)
- P-06 | M1 in the emulator + BENCH-1/MEM-1/PC-6 probes (ADR 0019) | switch-platform-engineer | opus | feat/emu-runs, PR #39 | none (emulator local only)
- P-08 | M4: kshim interrupts/DPCs, 60 Hz vblank, perf F1/F2 | recomp-engineer | opus | feat/kshim-interrupts | none
- P-09 | M6/M1: Switch presenter backend, hello path, Vulkan probe | gpu-renderer-engineer | opus | feat/switch-presenter | none

## In review
- P-05 | Perf gate G0 on proxy (ADR 0021) | perf-engineer | opus | feat/perf-g0, PR #38 | code-reviewer
- P-10 | Local devkitA64 toolchain (colima + pinned image) | build-ci-engineer | sonnet | feat/local-toolchain, PR #42 | code-reviewer

## Waiting founder
- W-02 | Switch hardware run of `ngb-diag` | switch-platform-engineer | sonnet | none | founder's console, at the end on the final build
- W-03 | Switch hardware run of `ngb-bench` | perf-engineer | opus | none | founder's console, at the end on the final build

## Done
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
