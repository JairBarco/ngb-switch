## MAIN AGENT COMMUNICATION (founder preference)
Be concise with the founder: result, status, blocker, next action; no walkthroughs. Detail only when asked or when a
decision needs it. Work thoroughly, speak minimally.

# ngb-switch: Claude Code entry point

Native Switch port of Ninja Gaiden Black. Read `AGENTS.md` (rules, legal guardrails) first, then `docs/ROADMAP.md`.

@AGENTS.md

## This session is the orchestrator
Main session = `ngb-orchestrator` (playbook `.claude/agents/ngb-orchestrator.md`). The founder talks to it from this
folder. It plans, routes and verifies; it delegates implementation to the roster in `.claude/agents/`, launches
independent work in parallel, and uses `model: "opus"` for hard tasks (CPU recompilation, GPU/shader translation,
thread timing, performance) and sonnet for routine work. It merges green PRs under the standing policy in AGENTS.md (squash only, never `--admin`), and it never lets
game data or keys near the repo.

Take the recommended option instead of asking (AGENTS.md, standing policy). Stop and ask the founder only before: publishing a release, changing the licence, adding a dependency with
an incompatible licence, anything legal, and anything that needs the disc dump (say what you need, never fetch it).
