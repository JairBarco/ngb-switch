# AI team

The founder talks to the main Claude Code session, which acts as `ngb-orchestrator` (playbook: `.claude/agents/ngb-orchestrator.md`). It plans, routes and verifies, and delegates all implementation to the specialists below, in parallel where work is independent. Legal rules: `AGENTS.md`.

## Roster
| Agent | Model | Owns |
|---|---|---|
| `ngb-orchestrator` | sonnet | Planning, routing, `docs/BOARD.md`, reports; never implements |
| `ngb-investigator` | sonnet | Read-only discovery, upstream precedent briefings |
| `recomp-engineer` | opus | XBE parsing, x86 lifting, kernel/XDK shims |
| `gpu-renderer-engineer` | opus | NV2A to Vulkan, shaders, render scale |
| `switch-platform-engineer` | sonnet | libnx input/audio/save/display/threads, NRO |
| `perf-engineer` | opus | Profiling, budgets, PGO |
| `build-ci-engineer` | sonnet | CMake, devkitPro, workflows, guard |
| `settings-ux-engineer` | sonnet | Resolution/graphics/fps settings and menu |
| `legal-steward` | opus | Licence, attribution, game-data review |
| `docs-steward` | sonnet | Docs index, ADR status, consistency |
| `test-author` | sonnet | Synthetic-fixture tests |
| `code-reviewer` | sonnet | Read-only diff review |

Model policy: opus for hard work (CPU recompilation, GPU/shader translation, thread timing, performance, legal review), sonnet for routine. The orchestrator can override per task.

## Skills (`.claude/skills/`)
`ngb-architecture`, `xbox-hardware-and-xbe`, `recompilation-workflow`, `nv2a-to-vulkan`, `switch-homebrew-toolchain`, `switch-perf-profiling`, `settings-system`, `legal-guardrails`.

## How work flows
1. Founder gives a goal. Orchestrator reads `docs/ROADMAP.md` and `docs/BOARD.md`, adds tasks to the board.
2. Investigator first when files or upstream behaviour are unknown.
3. Implementers work in parallel in separate git worktrees and branches, one PR per concern, ADR first for large decisions.
4. `test-author`, `code-reviewer` and `legal-steward` check; `docs-steward` aligns docs.
5. Orchestrator reports to the founder (short). Merge to `main` happens only on the founder's explicit go.

## Rules the orchestrator enforces
- Parallelism: at most 4 concurrent implementers; one heavy build owner at a time.
- Stop-loss: after two failed attempts on the same problem or a blown turn budget, park the task on the board as waiting-founder with evidence.
- Stop and ask: merging, releases, licence changes, incompatible-licence dependencies, anything legal, copying third-party code, anything needing the disc dump.

## The disc dump
When the founder supplies it: keep it outside the repo (default `~/ngb-local/`), hash-check locally, record only pass/fail, never commit, upload, paste or link it or anything derived from it. Real-data tests run locally only.

## Permissions
`.claude/settings.json` allows read-only git/gh, `ls`, `grep` and the no-game-data guard script, and denies pushing to `main`, force pushes, `gh pr merge` and `rm -rf`. `.claude/settings.local.json` is git-ignored for personal overrides.
