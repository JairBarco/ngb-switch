# Architecture decision records

Design decisions are recorded here before large code is written. One file per decision: `NNNN-short-title.md`.
Numbers are allocated by the orchestrator; never reuse one. An ADR is not edited after acceptance except for status;
supersede it with a new ADR instead.

Statuses: `Proposed`, `Accepted`, `Superseded by NNNN`, `Rejected`. Agents propose; the founder accepts
(see `docs/OPEN_QUESTIONS.md`).

Start from [`0000-template.md`](0000-template.md).

| No. | Title | Status |
|-----|-------|--------|
| 0001 | [Base strategy](0001-base-strategy.md) | Proposed |
| 0002 | [Native settings](0002-native-settings.md) | Proposed |
| 0003 | [Renderer backend on Switch](0003-renderer-backend-switch.md) | Proposed |
| 0004 | [Performance strategy and go/no-go gate](0004-performance-strategy.md) | Proposed |
| 0005 | [Recompiler reuse](0005-recompiler-reuse.md) | Proposed |
| 0006 | [Toolchain, build system and CI](0006-toolchain-build-ci.md) | Proposed |
| 0007 | [Settings architecture](0007-settings-architecture.md) | Proposed |
| 0008 | [Legal stance and contribution terms](0008-legal-stance.md) | Proposed |
| 0011 | [Module boundaries of the graphics library (`src/gfx`)](0011-gfx-module-boundaries.md) | Proposed |

Add a row when you add an ADR (rows from parallel PRs are merged by the maintainer).
