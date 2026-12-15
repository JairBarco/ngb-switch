# Board

Owned by `ngb-orchestrator`, formatted by `docs-steward`. Last updated 2026-12-15. Milestones live in [ROADMAP.md](ROADMAP.md).
Line format: `ID | title | owner agent | model | branch/PR | blocker`. Check PR state with `gh pr list`.

## Backlog
- B-01 | M5 stable-fps work | perf-engineer | opus | none | needs M4 and hardware
- B-02 | M6 settings menu on hardware | settings-ux-engineer | sonnet | none | needs M4

## Ready
(none)

## In progress
- P-01 | ISO input path hardening | recomp-engineer | opus | no PR open yet (checked gh pr list) | none
- P-02 | M4/M2 boot groundwork (kernel shim on scheduler glue) | recomp-engineer | opus | feat/sched-kshim-glue, PR #28 | none (final M4 boot needs the disc dump)

## In review
(none)

## Waiting founder
- W-01 | M3 recompile pipeline against the disc | recomp-engineer | opus | none | founder places their own disc dump at `~/ngb-local/disc/NGB.iso` (kept local, never committed)
- W-02 | Switch hardware run of `ngb-diag` | switch-platform-engineer | sonnet | none | founder's console
- W-03 | Switch hardware run of `ngb-bench` | perf-engineer | opus | none | founder's console

## Done
See `git log` and [DECISIONS_LOG.md](DECISIONS_LOG.md) for completed work.
