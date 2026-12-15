---
name: legal-guardrails
description: "Operational checklist for the project's legal guardrails: what may never enter the repo, how the disc dump is handled locally, licence and attribution rules for reused code, and what to do when unsure. Use before any commit or push, when adding files or dependencies, when copying or studying upstream code, when the founder sends the disc dump, or for 'is this allowed', 'licence', 'attribution', 'game data'."
---
# legal-guardrails

Authority: `AGENTS.md` (non-negotiable). This is not legal advice; doubts go to `docs/OPEN_QUESTIONS.md` and the founder decides.

## Never in the repo, PRs, issues, logs or artifacts
Disc images, any `.xbe`, game assets, audio/video, textures, generated C/C++ or assembly from the game, shader caches, saves, firmware, keys, hashes of keys, screenshots of game content. The repo ignores these (`.gitignore`) and `scripts/check-no-game-data.sh` plus the `guard` workflow enforce it; never weaken or bypass them.

## The founder's dump
- Lives outside the repo (default `~/ngb-local/`). Tools take a path argument or env var; never copy it into the tree.
- Hash-check locally; record only pass/fail, except the founder-entered identity row in `docs/known-hashes.md` (DISC-1).
- Real-data tests are local-only and skipped when the env var is unset.
- Never ask anyone for pirated material; never search for dumps, firmware or keys.

## Reused code
1. Read the upstream licence file; no licence means all rights reserved: do not copy.
2. GPL-3.0-or-later project: compatible sources are GPL-3.0-compatible (MIT, BSD, Apache-2.0, LGPL, GPL-3). GPL-2.0-only is not compatible: stop and ask.
3. Record in `docs/ATTRIBUTION.md`: source URL, commit, licence, what was taken, where it lives.
4. Studying upstream by shallow clone into a scratch dir outside the repo is fine.

## Console topics
No instructions for modifying consoles or defeating copy protection. Describe only building and running homebrew artifacts at a high level.

## Pre-push checklist
- `scripts/check-no-game-data.sh` passes (run from repo root; quote paths because the repo path has a space).
- `git status` shows no unexpected binaries; `git diff --stat origin/main...HEAD` reviewed.
- New dependencies have licences recorded.
- Claims about external projects cite a URL or are marked unverified.

## Pitfalls
- Test fixtures cut from real files, even tiny: forbidden.
- Logs and CI artifacts containing game paths, offsets from real binaries, or hashes of dumps: scrub.
- Documenting game-specific constants without a public source: omit or mark unverified.

Links: `AGENTS.md`, `docs/ATTRIBUTION.md`, `docs/OPEN_QUESTIONS.md`, `legal-steward` agent.
