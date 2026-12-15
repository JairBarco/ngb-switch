# Wave 1-2 review (2026-12-15)

> Follow-up (2026-12-15, branch `fix/review-followups`): the Status column now records which branch commit closed each item (the PR is squash-merged, so look them up in the PR).
> Still open after it: F7 (platform sanitizer job), F15, F17, F18, F22, F23, and parts of F25 and F27.

Reviewer: code-reviewer (with security and legal-hygiene passes). Scope: everything on `main` at `9bf3aa8`:
`tools/ngb` (ngbtool), `scripts/check_no_game_data.py`, `src/settings`, `src/platform`, `src/gfx`, the bench harness and
`docs/architecture/BENCH_RESULTS.md`, `.github/workflows`, the ADRs and docs, and attribution. Every fix in this branch
is its own signed-off commit with a regression test that fails on the old code. Design questions are left to the
owning roster agent and are marked **open**.

Severity: **blocker** = must fix before the disc dump is used; **major** = real defect or claim that misleads a
decision; **minor** = hardening, test-only code, or wording. File and line references are to `9bf3aa8` unless the
row says otherwise.

## Summary

| # | Sev | Area | Finding | Status |
|---|---|---|---|---|
| 1 | major | tools/fetch | Symlink chain in the toolkit tarball writes outside the cache before the hash is checked | fixed `1fad344` |
| 2 | major | settings | `config_version = 2147483648` indexes the migration table at -2^31 | fixed `b080881` |
| 3 | major | guard | Non-ASCII and newline file names are silently skipped in repo mode | fixed `9b49cb6` |
| 4 | major | guard | Default (pre-push) mode passes everything when `origin/main` is missing | fixed `9b49cb6` |
| 5 | major | guard/CI | PR history is not scanned; a dump added then deleted in a PR reaches `main` via merge or rebase | closed: repo is squash-only (ADR 0013 amendment) `74fdbe1` |
| 6 | major | gfx | Cache flush relies on rename-over-existing; `atomic_save.hpp` says the Switch SD does not guarantee it | fixed `ee2e58e` (SD-safe sequence + .bak recovery); on-hardware check still unverified |
| 7 | major | CI | UBSan recovered silently: host tests exited 0 on undefined behaviour | fixed `8d9675b` (gfx, settings); platform open |
| 8 | major | docs/bench | The gcc MIX 1.44x (and the "-25 %" Switch row) is a weighting artefact; about 1.25x on the M1 profile | fixed `f28548e` (≈ 1.25x at M1 weights) |
| 9 | major | docs | ADR 0009 says the gcc result is "above" gate G0; the G0 levers give 1.05-1.09x | fixed `f28548e` |
| 10 | major | docs/code | Overlay combo: code is L+R+Right, accepted decision ADR2-Q7 is Minus+R (configurable) | fixed `eb95be6` (Minus+R, `overlay_chord`) |
| 11 | major | docs/code | `fps_cap = 30` is a present-only cap, which ADR 0004 rejects; the 2-tick mode has no setting | fixed `63d2cd1` (settings v3 `fps_mode`; present cap labelled "no CPU saving") |
| 12 | minor | tools/xiso | Sibling folders sharing one large table: ~12 TB of reads within the caps | fixed `be232f2` |
| 13 | minor | tools/xiso | Overlapping file extents make `extract` a disk-filling bomb | fixed `be232f2` |
| 14 | minor | tools/build | Empty or zero-pid build lock locks the folder forever | fixed `ccb8c89` |
| 15 | minor | tools/build | `--out` pointed at an existing folder deletes its `game_files/` and `dist/` | open (recomp-engineer) |
| 16 | minor | guard | `--dir` on a missing folder printed "ok" | fixed `18c7fc4` |
| 17 | minor | guard | The allow-list waives blocked extensions and folders, contrary to its header | open (legal-steward) |
| 18 | minor | guard | Content bypasses: renamed archives, single-file compression, base64, NUL-prefixed text, LFS, `--dir` symlinks | open (build-ci-engineer) |
| 19 | minor | gfx | Scene parser: bare `desc` throws; `rc_random` with n outside 1..8 overflows or loops | fixed `73464b7`, `2ce8d82` |
| 20 | minor | gfx | UB float-to-int casts in `scale_edge` (runtime) and the reference rasterizer (tests) | fixed `a20a44c`, `63216dc`, `7f466ad` |
| 21 | minor | platform | `T:` maps to `saves/T`, but `E:\TDATA\<id>` maps to `saves/TDATA/<id>`: one Xbox location, two host paths | fixed `15dbfb9` |
| 22 | minor | platform | `<name>.tmp` and `<name>.bak` from `save_atomic` can collide with real guest file names | open (switch-platform-engineer) |
| 23 | minor | platform | `AudioRing::available()` read from a third thread can underflow | open (switch-platform-engineer) |
| 24 | minor | CI | Actions pinned by tag in 5 workflows (ADR 0013 section 6 says SHA); `guard.yml` has no `permissions:` | fixed `f38abf1` |
| 25 | minor | CI | Release: no tag ruleset; `package` job holds `contents: write` with a persisted token; images pinned by tag | code part fixed `f38abf1`; tag ruleset and SHA-pin policy are owner settings |
| 26 | minor | legal | `Makefile` says "not copied" but shares 21 lines with the switch-examples template; missing ATTRIBUTION "read" rows | fixed `f7c4bfe` |
| 27 | minor | docs/bench | Pass rule in `bench/README.md` is not the rule `analyze.py` applies; CI labels on n = 3; broken table | partly fixed `f28548e` (pass rule, ranges, table, noise floor, P99 bracket); raw CSVs and the K7 note open |
| 28 | minor | docs | Stale names in BUILD_MODEL/ROADMAP; ROADMAP status table; ADR 0004 overclock wording | fixed `f9f9c61` (ADR1-Q3 row in OPEN_QUESTIONS.md left to docs-steward) |

No blockers. Nothing game-derived is in the tree, and no copied code without attribution was found (section 5).

## 1. Security and robustness (tools, guard, runtime parsers)

### F1 (major, fixed): symlink-chain escape in `fetch-recompiler`
- **Where:** `tools/ngbtool/fetch.py:230-236` (symlink check) and `:289-295` (hash compared after extraction).
- **Problem:** each symlink was checked lexically against its own archive path, but not against links created by
  earlier members. With `a/b -> ..` (resolves to the top, accepted), then `a/b/c -> ../..` (lexically "the top",
  accepted, but it really lives at `<top>/c`), a later `a/b/c/evil.txt` is written two levels above the staging
  folder. The tarball is unpacked while it streams, before its SHA-256 is compared. Any archive served at the pinned
  URL, or passed with `--archive`, could therefore write outside the cache.
- **Repro (old code):** `tools/tests/test_fetch.py::HostileArchives::test_symlink_chain_escape`. A standalone PoC
  confirmed that the file appeared outside the staging folder.
- **Fix:** every member is checked against its real, symlink-resolved parent. Link targets are resolved against the
  real parent. An existing link is never written through (`test_member_written_through_existing_symlink`).
- **Further suggestion:** hash first, then extract. Spooling the tarball to a temp file costs about one archive
  of disk. **Done** in the follow-up PR (`ea7eed0`).

### F2 (major, fixed): `config_version` narrowing
- **Where:** `src/settings/settings.cpp:222`.
- **Problem:** `config_version = 2147483648` passes `v->i >= 1`, then narrows to `INT_MIN`. The migration loop then
  calls `kMigrations[-2147483648]`, an out-of-bounds `std::function` called through garbage (UBSan at `:236`). The
  file is on the SD card and user-editable.
- **Fix:** clamp to `INT_MAX` before narrowing, so the file reads as "newer than supported".
- **Test:** `huge_config_version_is_newer_not_wrapped`. The mutation fuzzer found this within seconds.

### F3, F4, F16 (major, major, minor; fixed): game-data guard repo-mode holes
- **F3 (`:281`, `:283-284`):** `git ls-files` and `git diff --name-only` quote names that hold non-ASCII bytes or
  newlines (`"t/caf\303\251.dat"`). The quoted string is not a file, so `run()` skipped it without a message.
  - Repro: commit `t/café.dat` holding `XBEH`. `--all` returned 0 on the old script and returns 1 now.
  - Fix: `-z` together with `core.quotePath=false`.
- **F4:** with no `origin/main` (no remote, or a fork whose remote is called `upstream`), the default mode diffed
  nothing and printed "ok". It now says so and scans every tracked file.
- **F16 (`:269-272`):** `--dir /typo` printed "ok", and `--dir` with no value raised an `IndexError`. Both now exit
  with code 2. This matters because `release.yml:59` runs `--dir dist`.
- **Tests:** the `--self-test` now builds a throwaway git repo and covers each case.

### F5 (major, open): PR history is not scanned
- **Where:** `guard.yml` runs `--all` on the PR tip only.
- **Problem:** a PR whose commit 1 adds a dump and whose commit 2 deletes it passes. The repo allows merge commits
  and rebase merges (`gh api repos/JairBarco/ngb-switch`: `allow_merge_commit` and `allow_rebase_merge` are both
  `true`), so that blob enters `main`'s history for good.
- **Suggested fix:**
  - A PR mode that scans every blob added in `base..head` (`git rev-list` plus `git diff-tree -r --diff-filter=AM`).
  - And/or set the repo to squash-only (founder setting).
- **Related (founder):** in branch protection, the required check `no-game-data` has `app_id: null`, so any
  integration that can post statuses can satisfy it. Bind it to GitHub Actions.

### F6 (major, open, unverified): cache flush and rename-over-existing
- **Where:** `src/gfx/cache_fs.cpp:25` (`write_file_atomic`) renames `<file>.tmp` over an existing `<file>`, and the
  `FileSystem` contract (`cache_fs.hpp:20`) says rename "replaces `to`".
- **Conflict:** `src/platform/atomic_save.hpp:6` says the Switch SD devoptab does not guarantee rename-over-existing.
- **Consequence if that holds:** every flush after the first fails, the cache stops updating after the first run, and
  the failure is silent.
- **Suggested fix:**
  - On the Switch backend, `remove(to)` and then rename. The cache is disposable, and `load()` already cleans a
    leftover `.tmp`.
  - Or reuse `platform::save_atomic`.
  - Verify on hardware with ngb-diag (unverified here).

### F7 (major, fixed for gfx and settings): sanitizer findings did not fail CI
- **Problem:** `-fsanitize=undefined` recovers by default. It prints `runtime error` and the test still exits 0, so
  F2 would not have turned CI red.
- **Fix:** `-fno-sanitize-recover=undefined` in `src/gfx/Makefile` and `src/settings/Makefile`. All existing tests
  pass with it.
- **Still open:** the platform tests (`CMakeLists.txt:30-33`) build with no sanitizer at all. They pass here under
  ASan+UBSan (no recover) and under TSan, including `ring_spsc_threads_preserve_order`. Suggest an ASan/UBSan job
  for them.

### F12, F13 (minor, fixed): resource limits in the XDVDFS reader
- **F12 (`xiso.py:149`):** only ancestor tables were rejected. Sibling folders sharing one 64 MiB table re-read it
  once per entry. 2000 folders over a 16 MiB table took 5.3 s, and the caps allow about 12 TB of reads. Tables are now
  tracked image-wide.
- **F13 (`xiso.py:246-265`):** entries that all claim the whole image made `extract` write N times the image size.
  `extract` now refuses before writing anything when file sizes add up to more than the image. Real images never
  overlap.
- **Tests:** `test_shared_directory_table` and `test_overlapping_files_refused_before_extract`.

### F14 (minor, fixed): stale build lock with no pid
- **Where:** `build.py:336-342`.
- **Problem:** an empty lock file (a crash between create and write) read as pid 0. `os.kill(0, 0)` signals the
  caller's own process group and succeeds, so every later build was refused.
- **Fix:** a pid of 0 or less is treated as stale. A `PermissionError` (the pid exists but belongs to another user)
  now counts as live instead of deleting the lock.
- **Test:** `test_empty_or_zero_pid_lock_is_stale`.

### F15 (minor, open): `--out` deletes `game_files/` and `dist/` inside the chosen folder
- **Where:** `build.py:186` and `package.py:197` call `shutil.rmtree`.
- **Problem:** `--out ~` passes the outside-repo check, and then `~/dist` is deleted.
- **Suggested fix:** require `--out` to be empty or to already hold `state.json`.

### F19, F20 (minor, fixed): scene harness and scale maths
Found by a mutation fuzzer over the committed `.scene` files.

**Scene harness fixes:**
- `scene.cpp:92`: a bare `desc` threw `std::out_of_range`.
- `scene.cpp:123`: `rc_random 1 9` wrote past the 8-entry stage array, and `rc_random 1 0` looped forever. Both are now
  parse errors.
- `scene.cpp:237-240`: the far-vertex float-to-int cast is clamped first.
- `scene.cpp:201`: a NaN colour quantised through an undefined cast; it now becomes 0.

**Runtime code:** `render_scale.cpp:111` `scale_edge` cast `edge * scale` straight to `int`. Guest scissor edges are
untrusted, so it now saturates. `scale_rect` clamps to the target afterwards, so in-range results are unchanged.

Each fix has a test in `tests/gfx/test_scene.cpp` or `tests/gfx/test_render_scale.cpp`.

### F21-F23 (minor, open): platform notes
- **F21 (`path_map.cpp:184`):** the two mappings disagree.
  - On the Xbox, `T:` is `E:\TDATA\<title id>`, but here `T:` maps to `saves/T`, while `E:\TDATA\<id>` maps to
    `saves/TDATA/<id>`.
  - `U:` is consistent (`saves/UDATA/<id>`).
  - A game that uses both spellings would see two different folders. Suggest `T:` maps to
    `saves/TDATA/<title id>`. This would also change PLATFORM_LAYER section 4 and `package.py`'s README text.
- **F22 (`atomic_save.hpp:33-34`):** `save_atomic("foo")` deletes and renames `foo.bak`. A game that keeps its own
  `foo.bak` would lose it. Suggest a suffix the path mapper can never produce, or a sibling folder.
- **F23 (`audio_ring.cpp:13`):** `available()` loads `head` and then `tail`. From the producer or consumer it is
  exact. From a third thread (overlay or diag stats), the tail can pass the stale head and the `size_t` subtraction
  wraps. Document it as SPSC-only, or clamp.

### F17, F18 (minor, open): guard policy and content bypasses
The size cap (2 MB) and the extension list still catch an accidentally committed XBE or ISO. These bypasses matter
mainly against a deliberate contributor.

**F17:** `check_no_game_data.py:130` (`if why or allowed`) runs before the extension and folder checks. An allow-list
entry therefore waives `.xbe` (without the magic) and `game/*`. The `no-game-data.allow` header says only the size,
binary, hex-table and marker rules can be waived. The fix is a policy choice: correct the header or move the checks.

**F18, all reproduced:**
- A zip renamed `.dat` is not unpacked, and nested archives are not recursed.
- `.gz`, `.xz`, `.7z` and `.rar` single-file compression is not inspected.
- Base64 or decimal tables pass.
- A NUL byte anywhere in a text file skips the text checks.
- XBE magic is only checked at offset 0. The full-disc XDVDFS offset is not checked (the size cap covers it).
- `.gitattributes` with `filter=lfs`: CI scans only the pointer file.
- In `--dir` mode, a symlink is skipped, but `upload-artifact` follows it.
- Tar scanning is O(n²).

**F18 suggestions:**
- Block `filter=lfs` and LFS pointer text.
- Block symlinks in `--dir` mode.
- Sniff archive magic regardless of extension.

### F24, F25 (minor, open): workflows
**No problems found in these areas:**
- No `pull_request_target`.
- No `${{ github.event.* }}` interpolated into `run:`. `dco.yml` and `release.yml` pass values through `env:`.
- No secrets beyond `github.token`.
- No caches.

**F24:**
- `bench.yml`, `build.yml`, `dco.yml`, `gfx.yml` and `guard.yml` use `actions/*@v4`, while ADR 0013 section 6 says
  SHA. The SHAs in `ci.yml` match the current tags.
- `guard.yml` has no `permissions:` block. The repo default is `read`, so it is not exposed today.

**F25:**
- No tag ruleset exists, so anyone with write access can push a `v*` tag on an unreviewed commit and publish.
- `release.yml`'s `package` job holds `contents: write` with a persisted checkout token. Suggest
  `persist-credentials: false` and a separate publish job.
- The `devkitpro/devkita64:20260219` image is pinned by tag, not digest (ROADMAP M1 asks for a digest).
- Repo settings allow all actions and do not require SHA pinning.

**Out of scope, for the bench owner:** `bench.yml:32-33` writes `--out ../build/bench/mini` and then reads
`build/bench/mini/summary.md`. Check which directory each path is relative to.

## 2. Bench harness and BENCH_RESULTS.md

### What holds up
- **Checksums:** each checksum is the variant's return value XOR an FNV hash of its guest output region. Kernels are
  called through function pointers with run-time `iters` and `seed`, and the result is written to the CSV, so nothing
  is optimised away.
- **Variants really compute:** with each output region pre-filled with a pattern before every timed call, all 54
  variants still matched. A variant patched to skip its stores was flagged (`checksum_ok=0`).
- **Timing method:** `CLOCK_THREAD_CPUTIME_ID`, 2 discarded warm-ups, ABBA order, and a geometric-mean ratio with a
  block bootstrap. It is sound.
- **Reproduction on this M1:** a re-run (3 rounds × 8 reps, under load) reproduced every large effect: K1 0.50x, K3
  bsearch 0.35x, K4 6.8x, K5 1.31x, K6S 2.80x.
- **Section 3 numbers:** the within-binary numbers match the committed `summary.md` exactly.

### What is overstated
- **F8 (major):** the MIX iteration counts (`bench/src/mix.c:22-28`) were calibrated on the M1.
  - On gcc, the unvectorised K6S kernel is about 31 % of the baseline time, against about 5.6 % on the M1.
  - Applying gcc's per-kernel speed-ups to the M1 weights gives about 1.25x, not 1.44x. That is a ~15 % tick cut,
    not 23-25 %.
  - The linear model checks out: it predicts 1.216x for the M1 MIX, against 1.21x measured.
  - `BENCH_RESULTS.md:183,210-224` and `ADR 0009:79` need the "-25 %" projection relabelled.
- **F9 (major):** `ADR 0009:79-81` says the gcc result is "above" gate G0.
  - G0 (`ADR 0004:63`) is defined over levers 2, 3, 4 and 7, which give 1.09x (M1) and 1.05x (gcc) on MIX. That is
    under G0's own 15 % fallback line.
  - Most of the 1.44x comes from levers 8 and 9.
- **F27 (minor):** documentation and evidence gaps.
  - `bench/README.md:33` says a lever passes only if "the control's [interval] includes 1", but `analyze.py:130-152`
    uses a noise band. Under the written rule the M1 K1, K3, K7 and MIX controls, and the N2 K2 control, would void
    their runs.
  - Cross-build "95 % CI" values are percentile bootstraps over n = 3 or 6 rounds; with n = 3 that is just
    min..max. Label them as ranges.
  - `BENCH_RESULTS.md:249-250` duplicates a table header with a text line in between.
  - Noise-band wording at `:47` and `:166` gives ±0.1 % and ±0.2 %, but the floor is 1 %.
  - Raw CSVs are not committed, and the gcc CSVs live in a 14-day artifact, so `summary.md` cannot be rebuilt.
  - The K7 back-edge claim (`:98`) is M1-specific, and polls only fire in looping functions.
  - The P99 projection (`:219-224`) mixes optimistic and pessimistic scaling. At ADR 0004's 38.5 ms P99, -25 %
    leaves about 29 ms, and "mean yes" straddles the 21.6 ms limit.

## 3. Docs: contradictions and overstated verification
- **F10 (major):** decision ADR2-Q7 (`DECISIONS_LOG.md:41`, `ADR 0002:75,146`) says the overlay opens with Minus + R
  and is configurable in the TOML. The code and newer docs hardcode L+R+Right with no TOML key:
  `src/platform/input_map.hpp:84`, `PLATFORM_LAYER.md:47`, `SETTINGS.md:81`, `PLATFORM_CODE.md:41`.
  - It also collides with PLATFORM-Q1 (Black and White on L and R).
- **F11 (major):** `ADR 0004:48` makes "30 fps full speed via the game's 2-tick mode" the MVP. `:92` rejects a
  present-only 30 fps cap. Yet `settings.cpp:310` writes "Game logic is tied to 60 Hz; 30 only halves how often frames
  are shown" into the user's file (also `SETTINGS.md:49`), and no setting selects the 2-tick mode.
- **F28 (minor):**
  - BUILD_MODEL.md, ROADMAP.md, ADR 0001:152 and the ADR1-Q3 row name `tools/identify.py`, `tools/editions.toml`,
    `tools/fetch-upstream.sh`, `third_party/upstream.lock`, `tools/lift.sh`, `tools/build.sh` and `platform/`.
  - What exists is `tools/ngb verify-input`, `docs/known-hashes.md`, `tools/ngb fetch-recompiler`,
    `deps/recompiler.lock`, `tools/ngb build` and `src/platform`. A one-line "superseded by ADR 0010" note would do.
  - BUILD_MODEL:46 says unknown editions are refused, but ADR 0010 and `cli.py` add `--accept-unknown`.
  - The ROADMAP status table (`:18-25`) is stale.
  - ADR 0004:85 says overclocking is out of scope, but `:95` calls it the documented fallback.
  - ADR 0003's heading still says "Decision (proposed)" although its status is Accepted.
  - ADR 0013 says actions are SHA-pinned (see F24).
- **Index:** the ADR index is correct (0001-0008 Accepted, 0009-0013 Proposed).

## 4. Fuzzing done (macOS arm64, Apple clang 21; no libFuzzer runtime, so hand-written mutation loops)

| Target | Harness | Budget | Result |
|---|---|---|---|
| `xiso.Image` / `extract`, `xbe.parse` | Python byte/word mutator on the synthetic images | 120 s, 16.9k iters | No uncaught exceptions; F12 and F13 found by hand-crafted inputs |
| `toml_lite::parse` + `settings::load_from_string` + `to_toml` | C++ mutator with a token dictionary, ASan+UBSan no-recover | 120 s, 2.6M iters (after the F2 fix) | F2 found; then clean. 64 MiB of `[` and 200k keys parse in 0.45 s |
| `map_xbox_path` + `xadpcm_decode` | C++, property checks: host path under root/prefix, no `..`, no backslash | 60 s, 9.1M iters | Clean |
| `decode_cache_file` + `BlobCache::load/flush` + recipes | C++, CRC and size fixed up half the time | 60 s, 8.5M iters | Clean |
| `parse_scene` + `render_reference` + `decode_pam` | C++ over the 8 committed scenes | 90 s, 1.7M iters (after fixes) | F19 and F20 found; then clean |
| Platform unit tests | ASan+UBSan no-recover; TSan | Full suites | Clean |

The harnesses were scratch files outside the repo. Committing them as `tests/fuzz/` with a CI smoke run is suggested
(test-author).

## 5. Legal hygiene
- **Studied repos:** shallow clones outside the repo of ngbrecomp@7f884229, ngbrecomp-nx@eb138ef5,
  xboxrecomp@e71693bb, nfsmw-nx@900e8bdc, mkda-nx@d4ea8151 and extract-xiso@3f5b62cf. The commits match
  `docs/ATTRIBUTION.md`.
- **Method:** normalised-line matching on lines of 40+ characters, plus a 4-line window match.
- **Result:** every hit is a Vulkan, libnx or Python idiom (`Vk*CreateInfo{...}`, `padConfigureInput(1, ...)`,
  dataclass imports). `xbe.py`'s `Section` shares the standard field names with xboxrecomp's loader, but its
  structure differs. Not a finding.
- **F26:**
  - The Makefile comment needs rewording: `Makefile:8-9` says "written for this project, not copied", but 21 of its 61
    non-trivial lines match switchbrew/switch-examples `templates/application/Makefile` (`bench/switch/Makefile`: 4).
    That template is under the CC Public Domain Mark (README), so the reuse is allowed.
  - Add an ATTRIBUTION row for that template.
  - Add "read for facts" rows for extract-xiso (licence NOASSERTION; cited in `xiso.py:5-6`), xboxdevwiki.net and
    nxdk.
- **Game-derived content:** none in the tree.
  - `docs/known-hashes.md` rows are TODO; the only ID is the public title ID 5443000D from ngbrecomp's README.
  - `scripts/denylist.sha256` is empty.
  - The goldens are our own renders.
  - `OVERVIEW.md:188,250` and `REUSE_MAP.md:44` cite game code addresses taken from third-party repos. These are
    facts, not bytes, and consistent with the RECOMP-2 decision. Flagged for a legal-steward glance, not a finding.

## 6. Open questions (for the PR body; not added to OPEN_QUESTIONS.md)
1. Should the repo be squash-merge only, so that F5's history problem disappears without a history scanner?
   Default: yes.
2. Allow-list semantics (F17): may an entry waive a blocked extension or folder? Default: no; move the checks above
   the allow short-circuit.
3. `T:` mapping (F21): change it to `saves/TDATA/<title id>` before any save is written on hardware? Default: yes.
4. Fetch (F1 follow-up): verify the archive hash before unpacking, at the cost of a temporary copy? Default: yes.
