# ADR 0010: User build driver (`ngb build`), toolkit fetch, disc reading and packaging

- Status: Accepted (2026-12-15, standing policy)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by recomp-engineer
- Related: [ADR 0005](0005-recompiler-reuse.md) (which toolkit), [ADR 0006](0006-toolchain-build-ci.md) (Switch
  toolchain), [RECOMP_PIPELINE.md](../architecture/RECOMP_PIPELINE.md) (stages),
  [USER_BUILD_FLOW.md](../architecture/USER_BUILD_FLOW.md), [PLATFORM_LAYER.md](../architecture/PLATFORM_LAYER.md) §4
  (SD layout), [USER_GUIDE.md](../USER_GUIDE.md)

## Context

When the founder supplies his own disc dump, the path from "I have a file" to "I have a folder for the SD card"
must be one command that cannot leak anything into the repository, can be stopped and resumed, and explains every
failure in one line. Before this ADR, `tools/ngb` had `doctor`, `verify-input` and `xbe-info`; stages 3 to 11 were
"planned". Constraints:

- AGENTS.md: the dump and everything made from it stay outside the repo; no third-party code vendored.
- ADR 0005: the toolkit is fetched at a pinned commit; for ngbrecomp, only its `xboxrecomp/` subdirectory, so the
  repository's lifted `src/` files never reach the user's disk.
- ADR 0005 item 6: our tooling is Python standard library only (3.9+), tested with `unittest` and synthetic data.
- The player may hold an `.iso`/`.xiso` (trimmed or full disc), an extracted folder, or (rarely) a `.cue`/`.bin`.
  Requiring `extract-xiso` or the toolkit's own `tools.xiso` just to read `default.xbe` adds an install step.

## Options considered

1. **Shell scripts per stage**, chained by the user. Simple, but no resumable state, poor errors on macOS vs Linux,
   and the repo-escape check would be duplicated in each script.
2. **Make/CMake drives everything.** Good at incremental rebuilds of C, poor at the Python-and-network stages, and
   CMake is not installed on every player machine before `doctor` has told them to install it.
3. **One Python driver with a stage table and a state file** (chosen). Each stage declares a fingerprint of what it
   consumes; the driver skips unchanged stages and re-runs from the first changed one. Heavy C compilation stays in
   the Switch Makefile/CMake that ADR 0006 owns; the driver only invokes it (stage `switch-build`).

For fetching: `git clone` + sparse checkout (ADR 0005's wording) needs git and a careful partial-clone dance;
a **pinned source tarball with SHA-256** needs only HTTPS, verifies byte-for-byte, and can be streamed so that only
the kept subdirectory is written. Chosen: tarball, with the ADR 0005 intent (subdirectory only) preserved.

For disc images: wrap `extract-xiso` (C, external install) or the toolkit's `tools.xiso` (needs the fetch first),
or **read XDVDFS in pure Python** (chosen; about 250 lines, read-only, bounds-checked).

## Decision

1. **`tools/ngb build --input <dump> --out <dir>`** runs, in order: `doctor` (advisory), `verify`, `extract`,
   `fetch-recompiler`, `parse`, `lint-annotations`, `discover`, `lift`, `apply-annotations`, `switch-build`,
   `package`. State lives in `<out>/state.json`; each stage's fingerprint hashes its own inputs plus the previous
   stage's fingerprint, so a change anywhere invalidates everything after it. Re-running the same command resumes.
   `--dry-run` prints the plan and writes nothing; `--from`, `--until`, `--only`, `--force` select stages; a lock
   file stops two runs sharing one work folder. Logs go to `<out>/logs/build-<time>.log`.
2. **Outputs never inside a repository.** `--out`, the toolkit cache and the package folder are refused if they are
   inside this repository or any git work tree (walk up for `.git`; no git binary needed). This is a third wall
   beside `scripts/check-no-game-data.sh` and `.gitignore`.
3. **Exit codes**: 0 done, 1 a stage failed (fix and re-run), 2 usage, 5 refused (output inside a repo, input not
   accepted, another run holds the lock), 6 reached a stage that is not implemented yet.
4. **Stages that need real game analysis are explicit stubs** (`discover`, `lift`, `apply-annotations`,
   `switch-build`): they raise "not implemented yet ... needs real game analysis on the founder's own disc" after
   every earlier stage has completed and been recorded. They are wired once the disc exists, because their
   command lines and outputs (toolkit CLI flags, `gen/` layout, build time and memory) cannot be tested honestly
   on synthetic data.
   *Amended 2026-12-15 (M3):* `discover` and `lift` are implemented (`tools/ngbtool/toolkit.py`), run on the
   founder's disc locally and tested against a fake toolkit in `tools/tests/synthetic_toolkit.py`;
   `apply-annotations` and `switch-build` remain stubs.
   *Amended 2026-12-15 (M3, standing policy):* `apply-annotations` is implemented (`tools/ngbtool/hooksplit.py`,
   ngbrecomp's `take_d3d.py` idea run locally). `switch-build` is implemented up to the build rules
   (`tools/ngbtool/switchbuild.py`). It stages `Makefile` and `src/` under `<out>/build/tree/` and runs `make` with
   native devkitPro, `NGB_SWITCH_BUILD_WRAPPER` or Docker, in that order. It stops with exit 6 while the Makefile
   does not compile `gen/`. New exit code **7**: no Switch toolchain found. Both are tested with synthetic `gen/`
   and a fake toolchain.
5. **Toolkit fetch**: `deps/recompiler.lock` (JSON: repo, 40-digit commit, tarball URL, `archive_sha256`,
   `archive_prefix`, `subdir`, `tree_sha256`). Default source `ngbrecomp-xboxrecomp` (ngbrecomp's `xboxrecomp/`
   at `7f88422`), alternative `xboxrecomp` (upstream at `e71693b`); the founder accepted this default as a
   working assumption (RECOMP-5, 2026-12-15). Download streams through SHA-256 and a member-by-member safe extractor into a staging folder; it is promoted only if both hashes
   match. (Amended 2026-12-15, review F1 follow-up: the tarball is first copied to a temporary file in the local cache while
   it is hashed, and nothing is unpacked unless that hash matches the lock; the temporary copy is deleted afterwards.) Cache: `$NGB_CACHE` or `$NGB_LOCAL/cache` (`~/ngb-local/cache`). `--offline`/`NGB_OFFLINE=1` never uses the
   network; `--archive` accepts a tarball the player downloaded by other means, verified the same way.
6. **Inputs**: folder with `default.xbe`; `default.xbe`; XDVDFS image detected by content (partition at 0,
   0x18300000, 0x0FD90000 or 0x02080000); a folder holding exactly one image; single-track `MODE1/2048` `.cue`.
   Archives and other `.cue` layouts stop with "unpack/convert first". `verify-input` and `xbe-info` read
   `default.xbe` straight from an image, so no extraction is needed to check a dump. (Amended 2026-12-15, ISO usage
   pass: `verify-input`, `xbe-info`, `extract --list` and `build --dry-run` accept the same layouts through one
   classifier; the dry run reads the image's headers so a bad input fails before a real run; a `.cue` may carry a
   byte-order mark, CRLF, a backslash path or different letter case; truncated images are named as such.)
7. **Version detection**: `verify-input` prints title ID, region flags, certificate version, disc number and
   certificate timestamp, and matches them against the optional `Region flags` and `XBE timestamp` columns of
   `docs/known-hashes.md` to say which release the header claims to be, even when the hash differs. A file that is
   not in the list stops the build with an explanation; `--accept-unknown` continues at the player's own risk and
   is recorded in `SOURCE.txt` and the package manifest. A file that is not an XBE is never accepted.
8. **Annotations**: closed-schema validators for the seven annotation files of RECOMP_PIPELINE.md §3 (addresses as
   `"0x…"` strings, bounded integers, short single-line text, no long hex/base64 runs, no per-instruction density).
   `tools/ngb lint-annotations` needs no disc, network or toolchain and passes on an empty `annotations/`, so CI can
   run it on every pull request.
9. **Package**: `<out>/dist/sd/switch/ngb-switch/` with `ngb-switch.nro`, `game/` (copy, hard link, or skip),
   empty `saves/`, `cache/`, `logs/`, per PLATFORM_LAYER.md §4; `dist/MANIFEST.json` and `dist/README.txt` beside
   it. Names are checked for FAT32/exFAT rules and case collisions; files over 4 GiB are flagged. The settings file
   is left for the game to create on first run.

## Consequences

- Positive: one command, resumable, with every non-game part implemented and unit-tested on synthetic data
  (a synthetic XDVDFS image, a synthetic toolkit tarball, a synthetic XBE and NRO). The repo cannot receive build
  output by accident. Bumping the toolkit is a reviewed edit of two hashes and a commit.
- Negative: the archive SHA-256 depends on GitHub's tarball generation staying byte-stable for a commit. GitHub
  has changed archive compression before (2023) and reverted; if it changes again, the fetch fails safely with a
  mismatch, and `tree_sha256` lets a maintainer confirm the content is unchanged before re-pinning (*risk noted,
  unverified how often this happens*).
- Negative: four stages are stubs until the disc arrives; the driver reaches them in minutes and stops with
  exit 6. That is the intended "ready for the disc" state, not a bug.
- Follow-ups: wire the stubs with the real toolkit CLI (recomp-engineer, with the disc); `switch-build` calls the
  ADR 0006 Makefile/Docker path (build-ci-engineer); CI should run `python3 -I -m unittest discover -s tools/tests
  -t tools` and `tools/ngb lint-annotations` (build-ci-engineer owns `.github/workflows`).

## Unverified

- Real dumps: the XDVDFS reader is tested against our synthetic images, and one synthetic image was cross-checked
  with extract-xiso 2.7.1 (https://github.com/XboxDev/extract-xiso, commit 3f5b62cf, built in a scratch folder;
  same 54 files and 3460 bytes listed, `default.xbe` byte-identical). It has not read a real Xbox disc image.
- The full-disc partition offset 0x18300000 for original-Xbox discs comes from extract-xiso's source
  (`XGD1_LSEEK_OFFSET`), not from a dump.
- Build-time memory per compile job (2 GB) and the 20 GB disk estimate are guesses until stage `switch-build` runs.
