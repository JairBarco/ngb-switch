# User build flow

Status: design, December 2026. The steps marked **available** work today; the rest are planned (see
[RECOMP_PIPELINE.md](RECOMP_PIPELINE.md) §2 for the stage table and [ADR 0005](../adr/0005-recompiler-reuse.md)).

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
 own disc image / folder
          |
   [1] ngb doctor ............ is my toolchain ready?            (available)
   [2] ngb verify-input ...... is this the exact supported XBE?  (available)
   [3] ngb extract ........... disc image -> game_files/         (planned)
   [4] ngb fetch-recompiler .. pinned toolkit -> deps/           (planned)
   [5] ngb recompile ......... parse, discover, lift -> gen/     (planned)
   [6] ngb build --switch .... devkitA64 -> .elf -> .nro         (planned)
   [7] ngb package ........... -> dist/ngb-switch/ (copy to SD)  (planned)
```

Every planned command will check the previous step's output and stop with one clear message, not a stack of
errors. `ngb all <path>` (planned) runs 1 to 7 and can be resumed.

### 1. Check the toolchain: available

```sh
tools/ngb doctor                 # all stages
tools/ngb doctor --stage switch  # only the devkitPro part
```

It reports `ok`, `warn` or `FAIL` for each tool, with a one-line fix for each problem. It exits 1 if anything
required is missing. It installs nothing.

### 2. Verify the input: available

```sh
tools/ngb verify-input ~/ngb-local/disc/            # a folder containing default.xbe
tools/ngb verify-input ~/ngb-local/disc/default.xbe
```

It hashes the file (SHA-256) and also hashes the sections alone. It then compares both against
[`docs/known-hashes.md`](../known-hashes.md), which ships hashes only and no game data. It prints the title ID,
title name and regions read from the XBE certificate. Exit codes:

| Code | Verdict | Meaning and what to do |
|---|---|---|
| 0 | MATCH | Exactly the release the annotations were written for. Continue. |
| 4 | MATCH (sections only) | Same code and data, but a different header or certificate (a re-packed image). Generation is identical. Continue. |
| 1 | UNKNOWN INPUT | Not a known release. If the title ID matches a row, it is another version or region, or a modified or corrupted dump: re-dump, or wait for that region's support. Otherwise it is the wrong file or game. |
| 3 | UNVERIFIED | The hash list has no populated rows yet (true until the founder supplies them). Developers can continue with `--unverified-input` (planned). |
| 2 | error | The file or the hash list cannot be read. |

If the input sits inside a git work tree, the tool warns. Keep game files under `~/ngb-local/` or any folder that is
not a repository.

### 3. Extract: planned

`ngb extract <image> ` unpacks an XDVDFS image (plain or full dump) into `$NGB_LOCAL/<id>/game_files/` using the
pinned toolkit's `tools.xiso`. Archives (`.7z`, `.zip`) must be unpacked by the user first. After extraction it
runs step 2 again on the extracted `default.xbe`.

### 4. Fetch the recompiler: planned

It reads `deps/recompiler.lock` (repository URL, commit, subdirectory, expected tree hash) and clones exactly that
into `$NGB_LOCAL/deps/`, outside the repository. It then makes a Python virtualenv there with `capstone`. A lock
mismatch is an error, not a warning.

### 5. Recompile: planned

This runs the toolkit's parse, discover and lift stages. It uses our `annotations/<region>-<version>/` seeds and
manual-function list, then applies our hook split (stage 8 in the pipeline doc). The output goes to
`$NGB_LOCAL/<id>/gen/`, along with a `SOURCE.txt` that records the input hash and the toolkit commit. The output
path cannot be inside a git work tree. Expect minutes, not seconds (about 11.5k functions, 2.2M lines, as ngbrecomp
reports).

### 6. Build for Switch: planned

This step runs CMake with the devkitA64 toolchain against libnx. Our Switch platform layer and the toolkit runtime
are compiled with `gen/`. The result is linked to `.elf`, then turned into `ngb-switch.nro` by `nacptool` and
`elf2nro`. With Docker, it uses the devkitPro image pinned by digest. Compile parallelism is capped by available
memory, which can be overridden with `NGB_BUILD_JOBS`.

### 7. Package: planned

This produces `$NGB_LOCAL/<id>/dist/ngb-switch/`, laid out to be copied to the root of the SD card:

```
switch/ngb-switch/
  ngb-switch.nro
  game/            the player's own extracted files (copied from game_files/, never downloaded)
  settings.ini     created on first run (resolution, graphics, fps; see the settings docs)
  data/            saves, created on first run
```

ngbrecomp-nx documents a similar layout (`/switch/ngb-runtime/` with `disc/` and `data/`; its README). Other
Xbox-era ports say applet mode "does not provide enough memory" and launch in application (title) mode
([mkda-nx](https://github.com/FOTLabs/mkda-nx), [nfsmw-nx](https://github.com/StevensND/nfsmw-nx)). The details
belong to switch-platform-engineer. Updating means rebuilding: re-run `ngb all`, which reuses the extracted files
and regenerates only when the input hash, annotations or toolkit commit changed, and copy `ngb-switch.nro` over the
old one. `data/` stays.

## Errors and how they surface

| Situation | Detected at | Message (gist) | Exit |
|---|---|---|---|
| Path missing or not readable | 2 | "X does not exist" / OS error | 2 |
| Folder without `default.xbe` at its top | 2 | "no default.xbe directly inside X (extract the disc image first)" | 2 |
| Disc image given to `verify-input` | 2 | "not an Xbox executable … must be extracted first" | 1 |
| Truncated or corrupted XBE | 2 | "XBE header could not be parsed: …" plus UNKNOWN INPUT | 1 |
| Another region or version | 2 | "same title ID … another version or region" | 1 |
| Hash list not populated | 2 | "no populated rows yet (TODO: founder to supply)" | 3 |
| Input inside a git repository | 2 | warning: keep game files outside any repository | (verdict) |
| Toolchain missing | 1 | per-tool FAIL with an install hint | 1 |
| Low disk space | 1 | warn with free and needed GB | 0 (warn) |
| Output directory inside a git work tree | 5 | refuse (planned) | non-zero |
| Toolkit commit differs from the lock | 4 | refuse (planned) | non-zero |
| Lifting fails | 5 | last lines of `recomp_log.txt` and its path (planned) | non-zero |
| Compiler killed (out of memory) | 6 | suggests a lower `NGB_BUILD_JOBS` (planned) | non-zero |
| Stale `gen/` for a different input | 5/6 | `SOURCE.txt` mismatch, regenerates (planned) | n/a |

## Region support

| Region | Status |
|---|---|
| NTSC-U (USA retail) | primary target; the only region the upstream projects support |
| PAL | stretch: needs its own known-hashes row, annotation set and 50/60 Hz decision |
| NTSC-J | stretch: same, plus the Japanese arcade build `NinjaTomoe.xbe` |

`verify-input` already reports the certificate's region flags (NA, JP, ROW), so a PAL or JP player sees what they
have even before their region is supported.

## Privacy

The tools read the player's files only from the path the player gives. They write only under `$NGB_LOCAL` (default
`~/ngb-local`). They make no network requests, except `fetch-recompiler` cloning the pinned public toolkit and
devkitPro's own package manager. Hashes are printed locally. The player can share a hash in an issue to help add a
region, but nothing is ever sent automatically.
