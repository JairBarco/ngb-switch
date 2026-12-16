# ADR 0013: CI policy and the game-data guard

Status: Accepted (2026-12-15, standing policy); REV-2 (allow-list semantics) code change still open. Date: 2026-12-15. Owner: build-ci-engineer. Extends ADR 0006 (toolchain and build), ADR 0008 (legal).

## Context
The repository is public and must never hold game data or anything generated from it. A single extension/size check is
not enough: the recompiler pipeline emits huge C files, hex tables, resource blobs and shader seeds
(`docs/architecture/RECOMP_PIPELINE.md`; open question RECOMP-10). We also want fast, well-known, low-supply-chain-risk CI.

## Decision
1. **Guard by pattern, not by hash.** `scripts/check-no-game-data.sh` (stable path; required check `no-game-data` in
   `guard.yml` unchanged) wraps `scripts/check_no_game_data.py`. It blocks: blocked extensions and directories; known
   game-derived filenames (`d3d_orig*`, `dsound_orig*`, `*native_model*.inc`, `d3d-seed*`, `*seed*` blobs); magic bytes
   for XBE (`XBEH`), XISO (`MICROSOFT*XBOX*MEDIA` at 0x10000), ISO9660 (`CD001` at 0x8000), `XPR0/XPR1`, `XIP`; PE/ELF/NRO/NSO
   binaries over 64 KiB; source files over 1 MB; lifted-code markers (`RECOMP_ENTRY(0x`, `loc_XXXXXXXX:`, many
   `sub_XXXXXXXX`) in source files (answers RECOMP-10: yes); long hex tables or escaped-byte runs; any file over 2 MB.
   Archives (zip, tar, tgz) are scanned member by member. Runtime on this repo is well under a second.
2. **Deny-list file** `scripts/denylist.sha256` exists for the mechanism and stays empty: we do not record hashes of game
   files in the repo (they would also be a pointer to specific dumps). It cannot be waived.
3. **Allow-list** `scripts/no-game-data.allow`: `glob  # mandatory reason`; entries without a reason fail the guard. It
   can waive size/binary/table/marker rules only, never game formats, game-derived names or deny-listed hashes.
4. **Modes:** default (changed files), `--all`, `--dir DIR` (release artifacts: our own NRO/ELF/PE allowed, game magic,
   names, tables and hashes still blocked), `--self-test` (synthetic fixtures generated on the fly, no real data).
5. **Unified `ci.yml`:** jobs `guard-selftest`, `tools-tests (py3.9 / py3.12)`, `settings-tests (asan+ubsan)`, `shellcheck`,
   `markdown-links` (offline, `scripts/check_md_links.py`), `actionlint` (rhysd/actionlint, MIT, `go install` at a pinned tag).
6. **Actions policy:** only `actions/*` (GitHub-owned, pinned by commit SHA with a version comment); no third-party
   actions; releases use the preinstalled `gh` CLI. Dependabot (`github-actions`, weekly) proposes bumps.
   **Amended 2026-12-15 (review F24/F25):** five workflows still used `actions/*@v4`/`@v7` tags; every `uses:` is now a
   40-hex SHA with a trailing `# vX.Y.Z` comment (looked up with `gh api repos/<owner>/<repo>/git/ref/tags/<tag>`), and the
   `devkitpro/devkita64:20260219` container is pinned by its index digest. Every workflow has a top-level `permissions:`
   block (`guard.yml` had none). In `release.yml` no job that runs repo code holds a write token (`persist-credentials:
   false`, `package` is `contents: read`); a separate `publish` job with `contents: write` runs no repo code, re-checks
   `SHA256SUMS` and calls `gh release create --verify-tag`. Still for the owner (repo settings, not code): a tag ruleset
   for `v*`, "require actions to be pinned to a full-length commit SHA", and binding the `no-game-data` required check to
   GitHub Actions.
   **Amended 2026-12-16 (standing policy): toolchain image mirrored to GHCR.** From about 14:30 UTC every `container:` job
   failed at "Initialize containers" with "authentication required" from Docker Hub (anonymous pulls from shared runner
   IPs are rate-limited, HTTP 429 on `auth.docker.io`). `.github/workflows/mirror-devkita64.yml` (manual, or on push to
   that file) copies the pinned index with `docker buildx imagetools create` to
   `ghcr.io/jairbarco/devkita64:20260219` using only `GITHUB_TOKEN` (`packages: write`), trying `mirror.gcr.io` (Google's
   public Docker Hub cache, content-verified by digest) before Docker Hub, and fails unless the GHCR digest equals the
   pinned one. Result: the index digest is unchanged, `sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282`
   (source and GHCR identical), no `--annotation` is used because it would rewrite the index. Workflows (`build`, `bench`,
   `release`, `recomp-rt`) use the GHCR path pinned by that digest with `credentials: github.actor / GITHUB_TOKEN` and
   `packages: read`; `nxvk.yml` logs in to GHCR and passes it as `BASE_IMAGE` to `docker/Dockerfile`. Redistribution: the
   devkitPro images are public Docker Hub images; a mirror of an unmodified public image is assumed fine (not legal
   advice). `tools/ngbtool` `switchbuild` keeps Docker Hub as its local default (same digest). To bump the toolchain, change
   the digest in the mirror workflow and every `image:`, run the mirror, then merge.
   **Addendum 2026-12-16 (BuildKit, package access, Sonar):** `docker/setup-buildx-action` in `nxvk.yml` pulled
   `moby/buildkit` from Docker Hub and hit the same refusal. `nxvk` needs buildx (GHA layer cache, `load: true`), so
   BuildKit is mirrored the same way, linux/amd64 manifest only (the full index copy hit 429s; runners are amd64) (`ghcr.io/jairbarco/buildkit:v0.25.1`, digest-pinned, matrix in
   `mirror-devkita64.yml`) and passed as `driver-opts: image=...@sha256:...`. No other workflow or CI Dockerfile pulls from
   Docker Hub (the only other `FROM` is `BASE_IMAGE`, passed as the GHCR path). SonarCloud rule `githubactions:S7636`
   flagged `${{ secrets.GITHUB_TOKEN }}` expanded inside a `run:` block (real, medium); the token now goes through `env:`.
   Access: the packages are created by this repo's own workflow with `GITHUB_TOKEN`, and jobs here read them with
   `packages: read` through the repo link (inherited access). `imagetools create` cannot add the
   `org.opencontainers.image.source` label without rewriting the digest, so the link is the Actions-created one; the check
   and its result are in the PR. Making the packages public is an optional, one-click founder action at
   https://github.com/users/JairBarco/packages/container/devkita64/settings (and `/buildkit/settings`); CI does not need it.
7. **Release workflow** (`release.yml`): manual dispatch or `v*` tag; builds only our NROs and the tools bundle, runs the
   guard on the tree and then on `dist/` before checksums, publishes `SHA256SUMS`. See `docs/RELEASING.md`.
8. **Paths with spaces:** a proper fix inside devkitPro's `switch_rules` is out of our hands. The Makefile fails early with a
   clear message; `scripts/build-switch.sh` mirrors to a no-space temp dir automatically; the Docker script mounts at `/work`.

**Amendment 2026-12-15 (review F5, standing policy):** the review found that `guard.yml` scans only the PR tip, so a PR
that adds a dump in one commit and deletes it in the next would pass, and a merge or rebase merge would carry that blob
into `main`'s history. The repository is now **squash-merge only** (`allow_merge_commit: false`,
`allow_rebase_merge: false`, `allow_squash_merge: true`, `delete_branch_on_merge: true`, checked with `gh api` on
2026-12-15), so only the PR's final tree, which the guard scans, can reach `main`. A PR-history scanner is therefore not
needed and is not built. A PR whose history contains game data is still closed unmerged and its branch deleted, because
the blob stays reachable on the PR ref on GitHub (CONTRIBUTING.md, LEGAL.md); purging it from GitHub needs GitHub
support. If merge or rebase merges are ever re-enabled, this amendment no longer holds and the scanner is needed first.
Still for the owner: bind the required `no-game-data` check to the GitHub Actions app (it has `app_id: null`).

## Required status checks (for the orchestrator to apply after the wave-2 PRs land)
Keep: `no-game-data`, `dco`, `host-tests`. Add from this PR: `guard-selftest`, `tools-tests (py3.9)`, `tools-tests (py3.12)`,
`settings-tests (asan+ubsan)`, `shellcheck`, `markdown-links`, `actionlint`. Consider `switch-nro` once stable. Matrix job
names are literal strings in the check list. The branch-protection API is not called by this PR.

## Consequences
- A heuristic guard has false positives (legit large tables); the allow-list with reasons is the release valve and is
  reviewed in PRs. Heuristics are a second wall: reviewers and AGENTS.md remain the first.
- Dependabot commits carry no DCO sign-off, so the `dco` job will fail on them unless it exempts the bot (it is owned
  elsewhere; open question below).

## Unverified
- Everything in the workflows is untested on GitHub until the PR runs. `shellcheck` was not available locally.
- Magic offsets for XIP are not documented in a source we cite; the check is a prefix match on `XIP` (unverified, cheap).
- The mirror and Docker paths for space-containing repo paths were not run.

## Open questions
- Should `dco.yml` skip `dependabot[bot]`? (owner: build-ci-engineer / founder)
- Should `ci.yml` jobs gate merges for docs-only PRs? Currently yes (all fast).
