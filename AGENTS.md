# ngb-switch agent rules

Standing rules for every agent working in this repository (Claude Code, Codex or other).

## Goal and scope
Native Nintendo Switch port of Ninja Gaiden Black (Xbox, 2005). The founder will supply their own legally owned disc
dump later; until then agents build everything that does not need it: toolchain, build system, Switch platform layer
(input, audio, save, window/display, memory), renderer and settings design, tests with synthetic data, docs, CI.
Open source, public repo, GPL-3.0-or-later.

## Legal guardrails (non-negotiable)
- Never commit, upload, paste or link game data: disc images, `default.xbe` or any `.xbe`, assets, audio/video, textures,
  generated C/C++ or assembly from the game, shader caches, save files, firmware, keys. `scripts/check-no-game-data.sh` and
  the `guard` workflow enforce it; never weaken or bypass them.
- The founder's disc dump stays local, outside the repo (default `~/ngb-local/`, git-ignored paths only). Tools read it
  from a path argument or env var; never copy it into the tree. Never ask for pirated material; never search for dumps,
  firmware or keys.
- No instructions for modifying consoles or defeating copy protection. Keep legal and technical context high level.
- Reused open-source code: check its licence first, record it in `docs/ATTRIBUTION.md` (source, commit, licence, what
  was taken). No licence = all rights reserved = do not copy. Reading it for understanding is fine.
- Not legal advice; flag legal doubts in `docs/OPEN_QUESTIONS.md`, do not decide them.

## Workflow
- `main` is protected: work on a branch, open a PR, one concern per PR. Only the owner can push to `main`; everyone else forks and opens a PR, as on any public repo (workflow runs from outside contributors need the owner's approval). Never push to `main` directly.
- Docs first for design decisions: an ADR in `docs/adr/NNNN-title.md` before large code. Open questions go to
  `docs/OPEN_QUESTIONS.md` with a default and an empty Founder decision column; agents record, never decide.
- Every claim about an external project cites a URL or a path; unverified claims are labelled unverified.
- Tests: synthetic fixtures only (no game bytes). A change ships with a test or a stated reason it cannot have one.
- Commits: normal English, imperative, small. No secrets, no tokens.
- One build owner at a time for heavy builds; long outputs go to `vault/output/` (git-ignored), summaries to the PR.

## Standing founder policy (2026-12-15, chat)
The founder is away and has delegated decisions to the orchestrator:
- **Always take the recommended option** whenever an agent or the orchestrator would ask a question; record the choice (docs/OPEN_QUESTIONS.md and docs/DECISIONS_LOG.md, with the date and "standing policy") instead of asking. Do not interrupt the founder for routine choices.
- **Merging** PRs into `main` is authorised once every required check is green and the change follows these rules (squash only). Never use `--admin`, never weaken branch protection or the no-game-data guard.
- **Still never delegated:** anything legal (record it as a working assumption, "not legal advice, lawyer review owed"), publishing a release or binaries that contain game-derived code (never), changing the licence, spending money, anything that needs the disc dump (the founder supplies it; keep it local), and anything that modifies the founder's accounts or hardware.
- Goal: make the port work on a stock-clock Switch at a stable 30 fps minimum and up to 60 as soon as the founder supplies a legally owned disc dump.
