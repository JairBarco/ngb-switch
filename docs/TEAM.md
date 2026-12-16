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

The Model column is the default owner model. Each delegation sets `model` explicitly by task type and risk ([routing policy](../.claude/agents/ngb-orchestrator.md#model-routing-policy-founder-2026-12-16)): opus only for new design with real trade-offs, hard debugging without a clear repro, and correctness-critical lifter/codegen/scheduler/kernel semantics; sonnet for well-specified ADR items, tests, CI fixes, merges, docs, refactors, settings, scripts, packaging and small/medium reviews; haiku for log triage, inventories, formatting, status and link checks. Opus specs, sonnet implements; reviews on sonnet unless the diff touches the lifter, scheduler or memory safety. Target: at least 60% of delegations on sonnet or haiku, tracked in the ledger in [BOARD.md](BOARD.md).

## Skills (`.claude/skills/`)
`ngb-architecture`, `xbox-hardware-and-xbe`, `recompilation-workflow`, `nv2a-to-vulkan`, `switch-homebrew-toolchain`, `switch-perf-profiling`, `settings-system`, `legal-guardrails`.

## How work flows
1. Founder gives a goal. Orchestrator reads `docs/ROADMAP.md` and `docs/BOARD.md`, adds tasks to the board.
2. Investigator first when files or upstream behaviour are unknown.
3. Implementers work in parallel in separate git worktrees and branches, one PR per concern, ADR first for large decisions.
4. `test-author`, `code-reviewer` and `legal-steward` check; `docs-steward` aligns docs.
5. Orchestrator reports to the founder (short). Merge to `main` happens only on the founder's explicit go.

## Rules the orchestrator enforces
- Parallelism: 2 concurrent implementers by default, 3 only for a clearly independent critical-path task, never 4; one heavy build owner at a time.
- Disk: `scripts/clean-local.sh` at the start and end of every task and before large builds; `~/ngb-local` under 40 GB; stop below 15 GB free.
- Stop-loss: after two failed attempts on the same problem or a blown turn budget, park the task on the board as waiting-founder with evidence.
- Stop and ask: merging, releases, licence changes, incompatible-licence dependencies, anything legal, copying third-party code, anything needing the disc dump.

## The disc dump
When the founder supplies it: keep it outside the repo (default `~/ngb-local/`), hash-check locally, record only pass/fail, never commit, upload, paste or link it or anything derived from it. Real-data tests run locally only.

## Permissions
`.claude/settings.json` allows read-only git/gh, `ls`, `grep` and the no-game-data guard script, and denies pushing to `main`, force pushes, `gh pr merge` and `rm -rf`. `.claude/settings.local.json` is git-ignored for personal overrides.
