# ngb-switch

An open-source effort to run **Ninja Gaiden Black** (original Xbox, 2005) natively on **Nintendo Switch**, in the style of
the existing community native ports: not an emulator, with user-adjustable resolution, graphics and frame-rate settings.

**Status: planning and scaffolding.** Nothing here runs yet.

## What this repository is not
- It contains **no game data**: no disc image, no `default.xbe`, no assets, no code generated from the game, no shader
  caches, no keys or firmware. CI blocks them (`scripts/check-no-game-data.sh`).
- You must supply **your own legally owned copy** of the game. This project never distributes it, and it will not link
  to anywhere that does.
- It does not contain or describe how to modify a console. Running homebrew on a Switch is your own responsibility.
- Details and open questions: `docs/LEGAL.md` (not legal advice) and `docs/adr/0008-legal-stance.md`. Contributions need a DCO sign-off (`CONTRIBUTING.md`).
- Not affiliated with or endorsed by Koei Tecmo, Team Ninja, Microsoft or Nintendo. Game and console names belong to their owners.

## Approach
Native build on the Switch homebrew toolchain (devkitPro / libnx), reusing open-source work with attribution
(see `docs/ATTRIBUTION.md`) and keeping every game-derived artefact on the user's machine: the user's own copy is
processed locally into a build; only our code is published.

## Layout
- `docs/` plans, architecture decision records (ADRs), research.
- `.claude/agents/`, `.claude/skills/` the AI team (orchestrator + specialists). Start with `CLAUDE.md` and `AGENTS.md`.
- `scripts/` tooling and guards.

## Licence
GPL-3.0-or-later (`LICENSE`). Contributions are accepted under the same licence.
