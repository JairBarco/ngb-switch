# User build flow

Status: December 2026. Every step below exists in `tools/ngb`. `switch-build` finds the toolchain and is tested
with a fake one, but stops until the Switch Makefile compiles `gen/` (see
[RECOMP_PIPELINE.md](RECOMP_PIPELINE.md) §2 for the stage table, [ADR 0005](../adr/0005-recompiler-reuse.md) for the
toolkit and [ADR 0010](../adr/0010-user-build-driver.md) for the driver). The player-facing walkthrough is
[docs/USER_GUIDE.md](../USER_GUIDE.md).

The project never distributes the game or anything built from it. Each player turns **their own** copy into a Switch
homebrew build on their own computer. Nothing is uploaded, and the generated code and the finished `.nro` stay on
that machine. This page describes that journey from the player's side.

## What the player needs

- Their own legally owned *Ninja Gaiden Black* disc, already dumped to a disc image or an extracted folder with
  `default.xbe`. How it was dumped is outside this project's scope. We give no dumping or console-modification
  instructions, and we never accept dumps from anyone.
- A computer running macOS or Linux; Windows is expected to work through WSL2 (*unverified*). It needs Python 3.10+,
  git, CMake, Ninja, a C compiler, about 20 GB free (*estimate, unverified*), and devkitPro with devkitA64,
  libnx and switch-tools, or Docker with the pinned devkitPro image.
- A Switch that can run homebrew. How to get there is the player's own responsibility and is not covered here.

## The journey

```
 own disc image (.iso/.xiso, trimmed or full) / extracted folder / single-track .cue
          |
   tools/ngb build --input <dump> --out ~/ngb-local/build        (one command, resumable)
          |
   [1]  doctor ............. toolchain, disk, memory (advisory)        available
   [2]  verify ............. hash + header facts vs known-hashes.md   available
   [3]  extract ............ pure-Python XDVDFS -> game_files/        available
   [4]  fetch-recompiler ... pinned toolkit tarball -> cache          available
   [5]  parse .............. XBE layout -> analysis/xbe_summary.json  available
   [6]  lint-annotations ... this input's annotation set              available
   [7]  discover ........... toolkit function discovery               available
   [8]  lift ............... toolkit lifter -> gen/                   available
   [9]  apply-annotations .. local hook split of gen/                 available
   [10] switch-build ....... devkitA64 -> build/ngb-switch.nro        lifted C + src/recomp_rt + src/ (ADR 0022)
   [11] package ............ -> dist/sd/switch/ngb-switch/            available
```

`ngb build` runs the stages in order and records each one in `<out>/state.json` with a fingerprint of its inputs
(plus the previous stage's fingerprint). Re-running the same command skips what is up to date and resumes at the
first stage that changed or failed. Stage 10 compiles the lifted C with our runtime into
`build/ngb-switch.nro` (ADR 0022); it stops with exit code 7 if no Switch toolchain is found, and everything before
it is done and kept. The NRO links but does not boot the game yet (M4).

```sh
tools/ngb build --input ~/ngb-local/disc/NGB.iso --out ~/ngb-local/build --dry-run   # print the plan, write nothing
tools/ngb build --input ~/ngb-local/disc/NGB.iso --out ~/ngb-local/build             # run / resume
tools/ngb build ... --from parse      # re-run from a stage;  --until extract  stop after one;  --only package
tools/ngb build ... --force           # re-run everything
```

Every individual step is also its own command (below). Options shared with the driver: `--accept-unknown`,
`--offline`, `--archive`, `--cache`, `--source`, `--game-files copy|link|skip|compress`.

### Where things go

| What | Where | Notes |
|---|---|---|
| Work folder (`--out`) | default `$NGB_LOCAL/build` (`~/ngb-local/build`) | refused if inside this repo or any git work tree |
| State, provenance | `<out>/state.json`, `<out>/SOURCE.txt` | input SHA-256, accepted-unknown flag, toolkit commit |
| Logs | `<out>/logs/build-<time>.log` | one per run |
| Extracted disc | `<out>/game_files/` | only for image inputs; a folder input is used in place |
| Analysis | `<out>/analysis/` | addresses and sizes only |
| Toolkit cache | `$NGB_CACHE` or `$NGB_LOCAL/cache/recompiler/<source>@<commit>/` | refused inside a repository |
| SD-card folder | `<out>/dist/sd/` | copy its contents to the SD root |

### 1. Check the toolchain: available

```sh
tools/ngb doctor                       # all stages
tools/ngb doctor --stage switch        # only the devkitPro part
tools/ngb doctor --out ~/ngb-local     # measure free space where you will build
```

It reports `ok`, `warn` or `FAIL` for each tool, with a one-line fix: Python version (3.9 for these tools, 3.10+ for
the toolkit), `capstone`, git, CMake, Ninja, a C compiler, devkitPro (`DEVKITPRO`, devkitA64, libnx, `elf2nro`,
`nacptool`) or Docker as the alternative, free disk at the work folder (20 GB, *estimate*), RAM with a suggested
`NGB_BUILD_JOBS` (about 2 GB per compile job, *estimate*), and whether the work folder is outside any repository.
It exits 1 if anything required is missing. It installs nothing. Inside `ngb build` it is advisory.

### 2. Verify the input: available

```sh
tools/ngb verify-input ~/ngb-local/disc/            # a folder containing default.xbe
tools/ngb verify-input ~/ngb-local/disc/NGB.iso     # reads default.xbe from inside the image
tools/ngb verify-input ~/ngb-local/disc/default.xbe --accept-unknown
```

It hashes `default.xbe` (whole file and sections only) and reads the header: title ID, title name, region flags,
certificate version, disc number, certificate timestamp, retail or debug. It compares the hashes with
[`docs/known-hashes.md`](../known-hashes.md) and, separately, the header facts with that table's optional
`Region flags` and `XBE timestamp` columns, so it can say "the header says NTSC-U v1, but the bytes differ".

| Code | Verdict | Meaning and what to do |
|---|---|---|
| 0 | MATCH | Exactly the release the annotations were written for. Continue. |
| 4 | MATCH (sections only) | Same code and data, but a different header or certificate (a re-packed image). Generation is identical. Continue. |
| 1 | UNKNOWN INPUT | Not in the list. Prints the "not in the list, continue at your own risk with `--accept-unknown`" explanation. |
| 3 | UNVERIFIED | The hash list has no populated rows yet (true until the founder supplies them). Same `--accept-unknown` path. |
| 2 | error | The file, image or hash list cannot be read. |

With `--accept-unknown` (alias `--unverified-input`), codes 1 and 3 become 0 for an input that is an Xbox
executable, and `ngb build` records the acceptance in `SOURCE.txt` and the package manifest. A file that is not an
XBE is never accepted. If the input sits inside a git work tree, the tool warns.

### 3. Extract: available

```sh
tools/ngb extract ~/ngb-local/disc/NGB.iso --list                   # print the file tree
tools/ngb extract ~/ngb-local/disc/NGB.iso --out ~/ngb-local/build  # -> <out>/game_files/
```

A pure-Python, read-only XDVDFS reader (`tools/ngbtool/xiso.py`); no `extract-xiso` or other tool is needed. It
finds the game partition in a trimmed `.xiso` or a full disc image, walks the directory trees with loop, bounds and
unsafe-name checks, and writes each file through a `.part` temp name. A folder input is copied by `extract`, but
`ngb build` uses it in place. Archives (`.7z`, `.zip`, ...) must be unpacked first; a `.cue` is accepted only with
one `MODE1/2048` track.

### 4. Fetch the recompiler: available

```sh
tools/ngb fetch-recompiler --list       # sources in deps/recompiler.lock (* = default)
tools/ngb fetch-recompiler              # download, verify, cache
tools/ngb fetch-recompiler --verify     # re-check the cached tree against the lock
tools/ngb fetch-recompiler --offline    # never touch the network (also NGB_OFFLINE=1)
tools/ngb fetch-recompiler --archive ~/Downloads/<tarball>.tar.gz   # bring your own tarball, still verified
```

`deps/recompiler.lock` pins each source's repository, commit, tarball URL, tarball SHA-256, the subdirectory to keep
and a SHA-256 of the kept tree. The default is ngbrecomp's `xboxrecomp/` subdirectory at `7f88422` (ADR 0005; the
founder accepted this default as a working assumption, RECOMP-5); upstream `sp00nznet/xboxrecomp` at `e71693b` is the alternative
(`--source xboxrecomp`). The tarball is copied to a temporary file in the cache while it is hashed; nothing is
unpacked unless its SHA-256 matches the lock. Then only the kept subdirectory is unpacked into a staging folder that
becomes the cache entry only if the tree hash matches too, and the temporary copy is deleted. ngbrecomp's other folders
(which hold lifted game code) are never unpacked; they sit on the user's disk only inside that compressed temporary copy. Exit codes: 0 ok, 1 fetch or verification failed, 3 offline and not cached,
5 refused (cache inside a repository). The toolkit's own Python dependency (`capstone`) and its virtualenv are set up
by the `discover` stage.

### 5. Parse: available

Writes `<out>/analysis/xbe_summary.json` with our own parser: sections, entry point, kernel thunk address and
ordinals, library versions. Addresses and sizes only.

### 6. Annotations: available

```sh
tools/ngb lint-annotations                          # every set under annotations/ (none yet: passes)
tools/ngb lint-annotations annotations/ntsc-u-v1    # one set
```

Validates the seven files of RECOMP_PIPELINE.md §3 with closed schemas: unknown keys rejected, addresses as `"0x…"`
strings of at most 8 hex digits, bounded integers, short single-line text with no long hex or base64 runs, no
duplicate addresses, and no function list dense enough to be a per-instruction listing. It needs no disc, network
or toolchain, so CI can run it. In `ngb build` it lints the set named after the known-hashes row the input matched
(for example `annotations/ntsc-u-v1/`); with no set yet it notes that and continues.

### 7. Discover: available

Runs the pinned toolkit (`tools/ngbtool/toolkit.py`) from its cache folder: `tools.xbe_parser --json`, then
`tools.disasm --force` with our annotation seeds (`functions.json` and `icall_targets.json`, addresses only), then
`tools.func_id` and `tools.abi_analysis`. Every output path is explicit and under `<out>/analysis/`
(`default_analysis.json`, `disasm/`, `func_id/`, `abi/`); the toolkit's own default output folders are never used,
and Python runs with bytecode writing off, so `fetch-recompiler --verify` still passes afterwards. The toolkit's
output goes to `<out>/logs/discover-toolkit.log`; the console shows counts only.

The toolkit needs Python 3.10+ and `capstone`. The stage finds a Python 3.10+ (on PATH, then `uv python find`) and
makes a virtualenv once at `<cache>/venv/<source>@<commit>/` with the pinned `capstone` (`toolkit.REQUIREMENTS`).
`--offline` needs that virtualenv to exist already. Developers can set `NGB_TOOLKIT_PYTHON` to use an interpreter as
given.

### 8. Lift: available

Runs `tools.recomp --all --split 250` (the chunk size ngbrecomp's `tools/pipeline.sh` uses) into `<out>/gen/`, with
`--manual-functions` from our annotation set when it has `manual_functions.json`. It reports translated, total and
failed counts, lines of C and the number of `.c` files, and deletes chunk files a previous, larger lift left behind.
`gen/` is generated from the player's game: it stays on that machine and is never published (RECOMP_PIPELINE.md §4).

### 9. Hook split: available

`tools/ngbtool/hooksplit.py` reads the annotation set's `hooks.json`, `manual_functions.json` and `patches.json`.
It works out where each lifted function starts and ends in the `gen/recomp_NNNN.c` chunks, and stops if the
toolkit's layout is not what it expects. It then:

- moves each hooked body into `gen/hooks_orig.c` as `ngb_orig_<VA>`;
- writes `gen/hooks_table.c`, which defines the original symbol as a wrapper: `int hook(void)` first, then the
  lifted body if the hook returns 0. With `fallback: false` it calls `void hook(void)` only;
- removes any body still present for a hand-written function;
- inserts `call-hook-at-entry` patches.

Pristine copies of the edited chunks are kept in `analysis/apply-annotations/`, so a re-run gives the same result.
It reports counts only. Both generated files stay local, like the rest of `gen/`.

### 10. Switch build: toolchain ready, waits for the Makefile

`tools/ngbtool/switchbuild.py` copies `Makefile` and `src/` to `<out>/build/tree/`. Running the repo's Makefile in
place would put game-derived objects inside a git work tree. It then runs
`make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_TOOLKIT_DIR=<toolkit> -j<NGB_BUILD_JOBS>` with the first toolchain it finds:

- native devkitPro (`DEVKITPRO`, takes precedence);
- `NGB_SWITCH_BUILD_WRAPPER`;
- Docker (`docker run --platform linux/amd64`, image `NGB_DEVKIT_DOCKER_IMAGE`, default the CI tag and digest).

Set `NGB_SWITCH_TOOLCHAIN=native|wrapper|docker` to force one. If none is found, the stage exits with code 7 and
says what is missing. Until the Makefile compiles `gen/` (it must mention `NGB_GEN_DIR`), the stage stops first with
exit code 6. Expect a long, memory-hungry compile: about 2.2M lines of C, as ngbrecomp reports. Cap the jobs with
`NGB_BUILD_JOBS`.

### 11. Package: available

```sh
tools/ngb package --out ~/ngb-local/build                  # from the stage outputs
tools/ngb package --out ~/ngb-local/build --game-files link   # hard links instead of copies (same disk)
tools/ngb package --out ~/ngb-local/build --nro path/to/test.nro --game-files skip   # developers
tools/ngb package --out ~/ngb-local/build --game-files compress   # opt-in: zstd containers, ~17 % smaller (ADR 0020)
```

`--game-files compress` (also accepted by `ngb build`) writes each disc file as a zpack container with the same name:
zstd level 19, 128 KiB blocks, raw blocks where zstd saves less than 3 %, and a CRC-32 per block. The format is in
[ADR 0020](../adr/0020-install-size.md#container-format-version-1). On the console, `ZpackVfs` decompresses on read,
so the game sees the original bytes. `MANIFEST.json` records totals only (`game_compression`: files, original and
stored bytes, seconds, encoder). The encoder is the first one found of: Python 3.14's `compression.zstd`,
`zstandard`, or the `zstd` tool. With none of them, `ngb` installs `zstandard` into
`<cache>/venv/zpack-<digest>/` from the hash-locked `deps/zpack-requirements.txt` (with `--offline` that virtualenv
must already exist). Level 19 is slow to encode. The founder's disc took the time given in ADR 0020 on an M1 with 8
threads. The mode stays opt-in, and `copy` stays the default, until the decoder's cost is measured on the console.

It builds `<out>/dist/` atomically, laid out per [PLATFORM_LAYER.md](PLATFORM_LAYER.md) §4:

```
dist/
  MANIFEST.json            sizes, .nro SHA-256, input SHA-256, toolkit commit, warnings
  README.txt               where to copy it; do not share it
  sd/                      copy the CONTENTS of this folder to the SD card root
    switch/ngb-switch/
      ngb-switch.nro
      game/                the player's own disc files
      saves/  cache/  logs/  (empty; the game fills them)
```

`ngb-switch.toml` (settings) is created by the game on first run. Names are checked against FAT32/exFAT rules
(forbidden characters, length, trailing dot or space, case-insensitive collisions); files over 4 GiB are flagged
because FAT32 cannot hold them. Launch from the homebrew menu started through a game title (application mode):
other Xbox-era ports say applet mode "does not provide enough memory"
([mkda-nx](https://github.com/FOTLabs/mkda-nx), [nfsmw-nx](https://github.com/StevensND/nfsmw-nx)). Updating means
re-running `ngb build`, which regenerates only what changed, and copying `ngb-switch.nro` over the old one;
`saves/` stays.

## Errors and how they surface

| Situation | Detected at | Message (gist) | Exit |
|---|---|---|---|
| Path missing or not readable | 2 | "X does not exist" / OS error | 2 (build: 1) |
| Folder without `default.xbe` or a single image | 2 | "no default.xbe directly inside X, and no disc image there either" | 2 (build: 1) |
| Archive (`.7z`, `.zip`, ...) | 2 | "unpack it with your archive tool first" | 2 (build: 1) |
| Multi-track or raw `.cue` | 2 | "only MODE1/2048 single-track ... convert it to a plain .iso" | 2 (build: 1) |
| Damaged or hostile image | 3 | "trailing magic missing", "directory loop", "unsafe file name", "runs past the end of the image" | 2 (build: 1) |
| Not an Xbox executable | 2 | "not an Xbox executable"; never accepted | 1 (build: 5) |
| Truncated or corrupted XBE | 2 | "XBE header could not be parsed: …" plus UNKNOWN INPUT | 1 |
| Another region or version | 2 | "same title ID … another version or region"; header facts name the row it looks like | 1 |
| Not in the list / list empty | 2 | "not in docs/known-hashes.md … re-run with --accept-unknown" | 1 or 3 (build: 5) |
| Input inside a git repository | 2 | warning: keep game files outside any repository | (verdict) |
| Toolchain missing | 1 | per-tool FAIL with an install hint (advisory inside `build`) | 1 |
| Low disk space or RAM | 1 | warn with free GB / suggested `NGB_BUILD_JOBS` | 0 (warn) |
| Output, cache or package folder inside a git work tree | any | "refusing … inside the ngb-switch repository / a git work tree" | 5 |
| Another `ngb build` on the same `--out` | start | "another `ngb build` (pid N) is using …"; a stale lock is cleared | 5 |
| Offline and toolkit not cached | 4 | "offline mode: … not in the cache … run once online or pass --archive" | 3 (build: 1) |
| Tarball or tree hash differs from the lock | 4 | "SHA-256 mismatch … the download was discarded" | 1 |
| Unsafe archive member | 4 | "unsafe archive member" / "symlink … points outside the toolkit tree" | 1 |
| Bad annotation set | 6 | `file: where: problem` per finding | 1 |
| Stage not implemented yet | 7-10 | "not implemented yet: … needs real game analysis on the founder's own disc" | 6 |
| No `.nro` to package | 11 | "the Switch build has not produced it yet" | 1 |
| Game file names the SD card cannot hold | 11 | "contains ':'", "differ only by case" | 1 |
| Stale outputs for a different input | any | fingerprints differ, so the stage and every later one re-run | n/a |

## Region support

| Region | Status |
|---|---|
| NTSC-U (USA retail) | primary target; the only region the upstream projects support |
| PAL | stretch: needs its own known-hashes row, annotation set and 50/60 Hz decision |
| NTSC-J | stretch: same, plus the Japanese arcade build `NinjaTomoe.xbe` |

`verify-input` already reports the certificate's region flags (NA, JP, ROW), so a PAL or JP player sees what they
have even before their region is supported.

## Privacy

The tools read the player's files only from the path the player gives. They write only to `--out`, `--cache` and
their defaults under `$NGB_LOCAL` (default `~/ngb-local`), and refuse any of those inside a git work tree. They make
no network requests, except `fetch-recompiler` downloading the pinned public toolkit tarball (never with
`--offline`) and devkitPro's own package manager. Hashes are printed locally. The player can share a hash in an
issue to help add a region, but nothing is ever sent automatically.
