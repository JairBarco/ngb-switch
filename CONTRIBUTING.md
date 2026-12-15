# Contributing to ngb-switch

Thanks for helping. Read `AGENTS.md` (the legal guardrails apply to humans too) and `docs/LEGAL.md` first.
By taking part you agree to the [Code of Conduct](CODE_OF_CONDUCT.md).

## The one rule that matters most
**Never put game data in the repository, an issue, a PR, a comment or a log.** That means disc images, `default.xbe` or
any `.xbe`, extracted assets, audio/video, textures, code generated from the game, shader caches, save files, firmware,
keys. Do not ask for them and do not offer them. Use hashes (for example SHA-256 of your own file) to identify a build.
`scripts/check-no-game-data.sh` and the `guard` workflow enforce this; do not weaken or bypass them.

**A pull request that contains game data in any commit is closed without merging, and its branch is deleted** (for a PR
from a fork, the maintainers ask you to delete it). This holds even if a later commit removes the data: the PR is closed,
not fixed in place. Start again from a fresh branch that never contained it. The repository merges by squash only, so
only the reviewed final tree of a PR ever reaches `main`.

## What we need
- Switch platform layer, renderer, settings, build system, tests with synthetic data, docs, CI.
- Bug reports and measurements without game data (see the issue templates).

## Workflow
1. Open an issue first for anything large. Design decisions get an ADR in `docs/adr/` (see `docs/adr/README.md`).
2. Branch from `main`, one concern per PR, small commits in imperative English.
3. Run `scripts/check-no-game-data.sh` before pushing.
4. Tests use synthetic fixtures only. A change ships with a test, or a stated reason it cannot have one.
5. Open a PR using the template. `main` is protected; maintainers merge.

## Sign-off (Developer Certificate of Origin)
Every commit must carry a `Signed-off-by: Your Name <you@example.com>` line, added with `git commit -s`. It certifies
the [DCO 1.1](https://developercertificate.org/): you wrote the change or have the right to submit it under the
project licence. A CI job named `dco` checks each commit in a PR. To fix a missing sign-off:
`git rebase --signoff origin/main` then push your own branch with `--force-with-lease`.

## Licence of contributions
The project is GPL-3.0-or-later (`LICENSE`). Your contribution is under the same licence. Do not copy code from a
project without a licence (all rights reserved) or with an incompatible one. If you reuse code whose licence allows it,
record it in `docs/ATTRIBUTION.md` (source URL, commit, licence, what was taken).

## Security
See [SECURITY.md](SECURITY.md).
