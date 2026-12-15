# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-15. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs M4 and hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs M4

## Ready
- R-01 | Install-size packaging (zstd/LZ4 container + read-through layer) | switch-platform-engineer | opus | none | ADR 0020 outcome; after M3 lands in `tools/ngbtool/build.py`
- R-02 | Wire NV2A/APU backends to the device bus and kshim device table (no hardware needed) | gpu-renderer-engineer, recomp-engineer | opus | none | after #33 merges

## In progress
- P-03 | M3 recompile pipeline: discover and lift stages, local real-disc runs | recomp-engineer | opus | feat/m3-discover-lift | none (disc stays local in `~/ngb-local/`)
- P-04 | kshim glue review follow-ups from #28 (resume after failed create, ADR 0017 Accepted) | recomp-engineer | sonnet | fix/kshim-glue-followups | none
- P-05 | Performance: ADR 0009 recipe to gate G0 (30 fps minimum, 60 stretch) | perf-engineer | opus | feat/perf-g0 | none (hardware numbers only at the end)
- P-06 | Pre-hardware test runs on macOS (ADR 0019, MAC-1) then local emulator setup for boot and perf checks | ngb-investigator, then switch-platform-engineer | opus | docs/adr-0019-mac-testrun | none (emulator local-only; nothing emulator-related, firmware or keys committed)
- P-07 | Installed size study (ADR 0020) | switch-platform-engineer | opus | docs/adr-0020-install-size | none

## In review
- P-02 | M4/M2 groundwork: MMIO fault path (ADR 0018) | recomp-engineer | opus | feat/mmio-fault-path, PR #33 | none

## Waiting founder
- W-02 | Switch hardware run of `ngb-diag` | switch-platform-engineer | sonnet | none | founder's console, at the end on the final build
- W-03 | Switch hardware run of `ngb-bench` | perf-engineer | opus | none | founder's console, at the end on the final build

## Done
- P-01 | ISO input path hardening | recomp-engineer | opus | PR #30 (merged) | none
- K-01 | Kernel shim on the real scheduler (ADR 0017) | recomp-engineer | opus | PR #28 (merged) | none
- D-01 | NTSC-U known-hashes row from the founder's own disc (hashes only) | orchestrator | - | PR #31 (merged) | none
- L-01 | M3 guard audit, REV-2 fix, DISC-1 recorded | legal-steward | opus | PR #32 (merged) | none
- W-01 | Disc check: `verify-input` MATCH and `build --dry-run` exit 0 on the founder's local dump | orchestrator | - | local only | none

See `git log` and [DECISIONS_LOG.md](DECISIONS_LOG.md) for older completed work.
