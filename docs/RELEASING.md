# Releasing

## What a release contains
Only things built from this repository's own source:
- homebrew NROs (`ngb-switch.nro`, and the diagnostic/bench NROs when they exist), built in the pinned
  `devkitpro/devkita64` image;
- the user-side tools bundle `ngb-tools-<version>.tar.gz` (`tools/ngb`, `tools/ngbtool`, `LICENSE`, `docs/LEGAL.md`);
- `SHA256SUMS` for all of the above.

## What a release never contains
We never publish game-derived builds: no recompiled game code, no converted assets, no shader seeds recorded from play,
no disc images, keys or firmware. A playable build is produced **locally by the user** from their own legally owned
disc dump (see `docs/BUILDING.md`, `docs/LEGAL.md`, ADR 0008). Anyone asking for a prebuilt "full" build is declined.

## How
1. Make sure `main` is green (all required checks, ADR 0013).
2. Dry run: Actions, "release", "Run workflow" with a version label such as `0.1.0-test`. It builds, runs the guard on
   the tree and on the artifacts, and uploads a workflow artifact only (no GitHub release).
3. Release: `git tag -s v0.1.0 && git push origin v0.1.0` (maintainer). The same workflow runs; its `publish` job (the only
   one with `contents: write`, and it runs no repository code) re-checks `SHA256SUMS` and creates the GitHub release with
   `gh release create --verify-tag`. Before the first real release, add a repository tag ruleset that limits who can create
   `v*` tags (owner setting; without it anyone with write access could tag an unreviewed commit).
4. Check `SHA256SUMS` against the downloaded files: `sha256sum -c SHA256SUMS`.

The artifact guard (`scripts/check-no-game-data.sh --dir dist`) runs before checksums are written; if it fails nothing is
published. Run it yourself on anything you intend to attach manually.

## Not verified
The workflow has not run on GitHub yet; the `devkita64` container build of extra NROs depends on the Makefile targets that
other tasks add (the workflow ships every `*.nro` the Makefile leaves in the repo root).
