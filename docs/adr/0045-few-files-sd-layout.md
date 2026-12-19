# ADR 0045: Few-files SD layout (one game.pack instead of 217 game files)

- Status: Accepted (2026-12-19, supervisor confirmed option (a) for rc8). Implementation follows in a separate PR.
- Date: 2026-12-19 (revised the same day: the founder's SD is 512 GB exFAT, so the design is ONE `game.pack`)
- Deciders: orchestrator for the founder (low-priority rc8 design track)
- Related: ADR 0020 (installed size), ADR 0034 (zpack v2, per-block CRC-32), DECISIONS_LOG PKG-5/PKG-7 (the dormant NGBA
  reader, PR #123), ADR 0044 (one-file NSP, separate track). Labels as in ADR 0021: (H) host-measured, (E) estimate,
  (U) unverified.

## Context

The founder copies the install to the SD card over MTP. The tree layout is 217 game files, about 4.7 GB (zpack v2). MTP
costs a fixed round trip per file (create object, send, close), so many files copy far slower than their bytes suggest
(E). Goal: copy `ngb-switch.nro`, the settings file and `game.pack`: 3 files.

The founder's card is exFAT, so the FAT32 4 GiB file limit (ADR 0020) does not apply and no split is needed. Other users
on FAT32 keep the tree layout (or the optional split fallback below).

PKG-7 declined an "FTP 7 files" package in rc4 (FTP was the transport; the tree stayed the shipped layout). The reader
from PR #123 is still in main: `ArchiveVfs` (`src/kshim/archive_vfs.{hpp,cpp}`), format NGBA v1, 64-byte header
(CRC-32), 4096-aligned entries, trailing index (CRC-32), activated in `rt_boot.cpp` only when `game/` is absent and the
first part exists. Stack: `PosixVfs -> ArchiveVfs -> ZpackVfs -> Kernel`, so zpack containers inside the archive decode as
they do from a tree. It already checks part existence and exact size at boot with a clear line ("... is N bytes,
expected M: upload it again"). Gaps: no packager, `--verify` does not know it, no per-entry hash (only zpack per-block
CRCs), reader looks for `game.zpk.001` (1-based parts).

## Options

### (a) One `game.pack`, read in place

One NGBA archive built on the Mac by `ngb install`, holding the same zpack v2 files the tree holds, verbatim. The console
reads it directly through `ArchiveVfs`; nothing is extracted, nothing is written.

- Load speed. Today each game `open()` is an FS open on exFAT (path walk, directory scan) with an fd held by the guest. With
  a pack, the guest "open" is an in-memory map lookup (index of 217 entries, tens of KB) and reads are `pread` on one fd
  held for the whole run. Open cost goes to about zero (E); the reads are the same random-access block reads as today
  (zpack blocks are 128 KiB). SD has no mechanical seek, so cost depends on read size and alignment: entries stay 4096
  aligned. One big file on exFAT is usually contiguous when written in order (exFAT allocation bitmap, no FAT chain walk if
  the "no fat chain" flag is set), which if anything helps (E). libnx/FS fd limits (a small per-process open-file budget,
  (U)) stop mattering with one fd. Host measurement was not done: macOS APFS open cost says nothing about exFAT on the
  Switch; a host A/B would only show "no difference" (E). The real measure is a console log line, `GAME_LAYOUT pack
  open_ms=... first_read_ms=...` (new), tree vs pack.
- Integrity.
  - Existing: header CRC-32, index CRC-32, file size check at boot.
  - New (NGBA v2; reader accepts v1 and v2): each index entry gains the SHA-256 of its stored bytes; the header gains
    `pack_bytes` and `index_sha256`. First launch verifies the whole pack with a progress line ("Checking game files 37%
    1.7 / 4.7 GB"), at SD read speed: about 55 to 80 s once (E). Result cached in `cache/pack.ok` (pack size, mtime, index
    SHA-256, entry count). Later launches stat the file and compare size and mtime (milliseconds). Any change invalidates
    the cache and re-verifies. Deleting `cache/` also re-verifies.
  - Truncated or partial copy (the usual MTP failure, cancelled copy, card pulled): size mismatch is caught at boot before any
    hash: "game.pack is 3,204,224,000 bytes, expected 4,712,345,600: copy it again". Right size but wrong content (rare) is
    caught by the hash pass, which names the entry and says "copy game.pack again". A file shorter than the header, a wrong
    magic or a bad CRC each have their own line (exist in the reader).
  - No partial boot: any failure shows an error screen with that one line and exits. The tree fallback is only taken when
    `game.pack` is absent.
- Index and alignment. Entries sorted by case-folded path, 4096 aligned, stored verbatim, so `verify --deep` can compare
  each entry's SHA to the manifest row. Case-insensitive lookup exists in the reader.
- Producing it. `ngb install` builds the tree as today, then a new `package.pack_game()` writes
  `switch-sd/switch/ngb-switch/game.pack` instead of the `game/` folder when `--layout pack` (default `tree` until the
  console checklist passes, then it flips with supervisor approval). MANIFEST fields: `layout` ("tree" or "pack"),
  `pack.version`, `pack.bytes`, `pack.sha256` (whole file), `pack.index_sha256`, `pack.entries`; the per-file `files[]` rows
  stay (path, bytes, sha256, original_sha256) and gain `pack_offset`. `deliver-package.sh` allowlist adds `game.pack`; the
  manifest check reads either layout. `ngb package --verify` for pack layout: file size and SHA, header and index CRC and
  SHA, every entry's SHA against `files[]`; `--deep` also runs the zpack decode check on each entry read through the pack
  reader (same code path as the console). The smoke run uses the pack, so the shipped bytes are the tested bytes.
- Name: `game.pack` (reader keeps accepting `game.zpk.001..N` for v1 archives).
- exFAT vs FAT32. Single file needs exFAT (or any filesystem allowing more than 4 GiB). `ngb package --verify` warns on a
  FAT32 target as it does today. Optional fallback, costs almost nothing since the reader already splits reads across parts:
  `--pack-part-size N` writes `game.pack.001..` (1-based, same as the existing part naming). Not designed further, not
  tested, not in the INSTALL.txt unless asked.
- MTP. One big file avoids the per-object overhead, which is the point. DBI streams large files over MTP; other MTP hosts
  (Windows Explorer, macOS file-transfer tools) may stall or time out on a single 4.7 GB object (U). A cancelled copy leaves
  a short file, which the size check catches. Needs one console test: MTP copy and card-reader copy of the same pack.
- INSTALL.txt (pack layout):
  ```
  Copy these to the SD card (any method, MTP is fine):
    ngb-switch.nro   -> sd:/switch/ngb-switch.nro
    settings.toml    -> sd:/switch/ngb-switch/settings.toml   (optional, defaults are used without it)
    game.pack        -> sd:/switch/ngb-switch/game.pack
  The SD card must be exFAT (a single file over 4 GB). If the copy was cancelled, copy game.pack again.
  First launch checks the game files once (about 1 minute, with a progress bar). Later launches skip the check.
  If the screen says "game.pack is N bytes, expected M", the file did not finish copying: copy it again.
  The old layout (a game/ folder with many files) still works: use it instead of game.pack, not together.
  ```
- Fallback. Tree layout stays fully supported: reader picks Tree when `game/` exists, Archive when only the pack exists; if
  both exist, Tree wins and a log line says the pack is ignored.
- Estimate (a): reader v2 (per-entry SHA, verify with progress, cache, error lines, `game.pack` detect): about 1 day, one
  PR. Packager + MANIFEST + `--verify/--deep` + deliver allowlist + INSTALL.txt: about 1 day, one PR. Tests (synthetic pack,
  truncate, flip a byte, wrong magic, cache invalidation, tree/pack precedence) and a host-boot smoke on the pack: 0.5 day.
  Console test by the founder: one session. About 2.5 engineering days, risk low (reader merged and unit-tested).

### (b) One-time "install from archive" at first launch

The NRO unpacks one zip into `game/` with progress; resumes if interrupted; size + SHA check.

- Load speed: after install it is the tree, so run-time speed is today's (no gain). First launch is long: writing 4.7 GB to
  SD at about 20 to 40 MB/s is 2 to 4 minutes (E), plus 217 file creations on exFAT and SD wear.
- Space: zip (4.7 GB) and tree (4.7 GB) at once, 9.4 GB free, then delete the zip. Zip64 required.
- Integrity and resume: journal of finished entries, write to `.part` then rename, size + SHA per entry. More states to get
  wrong: half-installed trees, an old `game/` left over, stale files after an update.
- Code: the console side is read-only on game data today; this adds a writer path, a zip64 reader, a resume journal, space
  checks and UI. Packager is trivial. Estimate: 4 to 5 engineering days, risk medium (writes on the user's SD, long first
  launch, sleep and battery cases).
- Rejected as first step: no run-time gain, double space, more code, more ways to leave a broken card.

## Decision (proposed)

1. Go with (a) first, as a single `game.pack` (founder's SD is exFAT). It reuses the merged reader, gives a 3-file copy,
   removes per-file opens at run time, and stays lossless (verbatim zpack bytes, hashes checked once and cached).
2. Layout is opt-in (`--layout pack`) for rc8; the default flips only after the console checklist passes: MTP copy,
   first-launch check time, truncated copy gives the clear line, second launch skips the check, frame pacing no worse than
   the tree. Default-changing needs the supervisor.
3. (b) is parked; revisit only if single-file MTP copies prove unreliable.
4. Split parts: optional flag only, no further work.

## Consequences

- One more format version (NGBA v2); v1 stays readable.
- First launch of a pack install spends about a minute hashing; the cache lives in `cache/`.
- `verify --deep` gains a pack hash pass of similar cost to the existing zpack decode.
- Supersedes PKG-7 ("no packager") only if accepted.
