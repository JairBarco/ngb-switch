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
- `main` is protected: work on a branch, open a PR, one concern per PR. Merge only on the founder's explicit go in chat.
- Docs first for design decisions: an ADR in `docs/adr/NNNN-title.md` before large code. Open questions go to
  `docs/OPEN_QUESTIONS.md` with a default and an empty Founder decision column; agents record, never decide.
- Every claim about an external project cites a URL or a path; unverified claims are labelled unverified.
- Tests: synthetic fixtures only (no game bytes). A change ships with a test or a stated reason it cannot have one.
- Commits: normal English, imperative, small. No secrets, no tokens.
- One build owner at a time for heavy builds; long outputs go to `vault/output/` (git-ignored), summaries to the PR.
