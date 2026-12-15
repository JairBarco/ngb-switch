# ADR 0008: Legal stance and contribution terms

- Status: **Accepted** 2026-12-15 (founder, chat; legal stance is a working assumption, not legal advice, lawyer review still owed)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by legal-steward
- Not legal advice. See `docs/LEGAL.md` and `docs/OPEN_QUESTIONS.md`.

## Context
ngb-switch ports Ninja Gaiden Black (Xbox, 2005; copyright Koei Tecmo) to Switch. Comparable public projects differ in
what they distribute: most Switch ports of recompiled Xbox games ship a prebuilt NRO that embeds the compiled game
code, while doa3-nx ships none ("each user builds it"). Publishers took down other fan recomp ports in late 2026
(sources in `docs/LEGAL.md`). We want the lowest-risk model that still delivers the product.

## Options considered
1. Ship prebuilt binaries containing game-derived code: easiest for users, highest takedown risk.
2. Publish only our own code; each user builds locally from their own copy (doa3-nx model): more friction, lowest risk.
3. Publish nothing public: no community, defeats the goal.

## Decision
Option 2.
- **Own copy only.** The user supplies their own legally owned copy. We never provide, host, link to or discuss
  obtaining game files, keys, firmware or BIOS, and give no console-modification or copy-protection-defeating steps.
- **No game-derived artefacts published.** No disc images, `.xbe`, assets, generated code from the game, shader or
  pipeline caches, saves, or prebuilt binaries that embed any of it. Build outputs stay on the user's machine
  (git-ignored, `vault/output/`).
- **Hashes only.** To identify a supported build we publish cryptographic hashes (SHA-256) and sizes of the expected
  input, never content. Whether even hashes of the game are acceptable is Q2 in `docs/OPEN_QUESTIONS.md`.
- **Enforcement.** `scripts/check-no-game-data.sh`, the `guard` workflow, the PR checklist and issue templates.
- **Takedown and response policy: placeholder.** If a rights holder contacts the project, the maintainer acknowledges,
  removes the identified material promptly, and consults a lawyer before any further reply. The contact address,
  counter-notice stance and who may respond are undecided (Q6, Q9).
- **Licence.** Our code is GPL-3.0-or-later (`LICENSE`). Reused code needs a compatible licence and an entry in
  `docs/ATTRIBUTION.md`; no-licence code is never copied.
- **Contributor sign-off.** DCO 1.1: each commit carries `Signed-off-by` (`git commit -s`), checked by the `dco` CI job.
  No CLA. Contributions are under GPL-3.0-or-later.
- **Trademarks.** Not affiliated with Koei Tecmo, Team Ninja, Microsoft or Nintendo; names belong to their owners.

## Consequences
- Users must run a local build step; documentation and tooling must make that clear and easy.
- We cannot offer a one-click download. Accepted for risk reduction.
- Risk is reduced, not removed: a rights holder may still object to the project, and the legality of dumping and of
  console homebrew is the user's own responsibility and jurisdiction-dependent. Founder and lawyer questions are in
  `docs/OPEN_QUESTIONS.md`.
- The `dco` job must be made a required check by the maintainer; existing history before it exists is not retro-signed.
