# ADR 0045: Few-files SD layout (one pack, or two parts, instead of 217 game files)

- Status: Proposed (2026-12-19). Design only; no code, no package, nothing published.
- Date: 2026-12-19
- Deciders: orchestrator for the founder (low-priority rc8 design track)
- Related: ADR 0020 (installed size, FAT32 4 GiB note), ADR 0034 (zpack v2, per-block CRC-32), DECISIONS_LOG PKG-5/PKG-7
  (the dormant NGBA reader, PR #123), ADR 0044 (one-file NSP, separate track). Labels as in ADR 0021: (H) host-measured,
  (E) estimate, (U) unverified.

## Context

The founder copies the install to the SD card over MTP. The tree layout is 217 game files, about 4.7 GB (zpack v2). MTP
costs a fixed round trip per file (create object, send, close), so many files copy far slower than their bytes suggest
(E: the per-file overhead dominates for the small files, the big ones run at the MTP bandwidth). Goal: copy
`ngb-switch.nro`, the settings file and the game data as 3 to 4 files.

PKG-7 declined an "FTP 7 files" package in rc4 for a different reason (FTP was the transport, the tree stayed the
shipped layout). The reader from PR #123 is still in main: `ArchiveVfs` (`src/kshim/archive_vfs.{hpp,cpp}`), format NGBA v1,
64-byte header (CRC-32), 4096-aligned entries, trailing index (CRC-32), parts named `game.zpk.001..N`, activated in
`rt_boot.cpp` only when `game/` is absent and `game.zpk.001` exists. It is the stack `PosixVfs -> ArchiveVfs ->
ZpackVfs -> Kernel`, so zpack containers inside the archive decode as they do from a tree. It checks part existence and
exact part sizes at boot and gives a line such as "game.zpk.002 is 1,000 bytes, expected 2,147,483,648: upload it
again". No packager exists, `--verify` does not know it, and it has no per-entry hash (only the zpack per-block CRCs).

## Options

### (a) Pack read in place: `game.pack` or `game.pack.001/.002`

One NGBA archive built on the Mac by `ngb install`, containing the same zpack v2 files the tree holds. The console reads
it directly through `ArchiveVfs`; nothing is extracted, nothing is copied on the console.

- Load speed. Today every game `open()` is an FS open on FAT (path walk through the cluster chain, case-insensitive
  directory scan) and an fd held by the guest. With a pack, the guest "open" is a map lookup (the index is in memory, a
  few tens of KB for 217 entries) and reads are `pread` on 1 or 2 already-open fds. Gain: open cost goes to about zero
  (E). The reads themselves are unchanged: the block reads inside a zpack are already random access with arbitrary
  offsets. Seek cost on SD is flat (no mechanical seek); what matters is read size and alignment, so entries are 4096
  aligned (same as #123) and the zpack block table already groups into 128 KiB reads. FAT32 cluster chains for a
  multi-GB file are long (32 KiB clusters on a 64 GB+ card formatted by the Switch: about 75k clusters per part); the
  FS caches the FAT, and sequential-ish reads are contiguous when the copy was written in order (E). A big file written
  over MTP can fragment on a nearly full card, the same as many files would. libnx/FS: the open file count limit (the FS
  sysmodule allows a small number of simultaneously open files, order of 100 per process, (U)) stops mattering because
  only 1 or 2 fds stay open for the whole run. Today's tree needs the guest's open set only, so it works, but a pack
  removes the risk. Not measured on the Mac host: macOS APFS open cost is not representative of FAT on Switch SD; a
  host A/B would only show "no difference" (E). The real measure is the console: the first-launch log line `GAME_LAYOUT
  ... open_ms=` (new, below) on tree vs pack.
- Integrity.
  - Container: header CRC-32, index CRC-32 (exists). Part sizes checked at boot (exists), with the clear lines above.
  - New (NGBA v2, version field 2, reader accepts v1 and v2): index entry gains the 32-byte SHA-256 of the stored
    entry (the zpack file bytes), the header gains `pack_sha256` (SHA-256 of the index) and each part gets a footer record
    in the index (part number, size, SHA-256 of the part). Verified at the first launch with a progress line
    ("Checking game files 37%  1.7 / 4.7 GB"), at the SD read speed (E: 4.7 GB at about 60 to 90 MB/s is 55 to 80 s, one
    time), result cached in `cache/pack.ok` (pack size + index SHA-256 + mtime of each part). Later launches only stat the
    parts and compare size and mtime (milliseconds). A touched, truncated or replaced part invalidates the cache and
    re-verifies.
  - Truncated or partial copy (the usual MTP failure: the transfer was cancelled, the card was pulled): size mismatch is
    caught at boot by the stat check, before any hash: "game.pack.002 is 1,204,224,000 bytes, expected 2,684,354,560:
    copy it again". A part with the right size but wrong content (rare) is caught by the part SHA, naming the part
    and offset of the first bad 1 MiB window if the part records window hashes (not planned; the part SHA names the
    part, the per-entry SHA names the entry; that is enough to say "copy game.pack.002 again").
  - Never partial boot: any failure shows the error screen with the one line and exits; the 217-file fallback is only taken
    when the pack is absent.
- Index and alignment. Entries 4096 aligned, sorted by path (case-folded), zpack file bytes stored verbatim, so
  `verify --deep` can compare each entry's SHA to the `original`/`stored` hash already in the MANIFEST. Part size: 2,147,483,648
  bytes? No: FAT32 max file is 4 GiB minus 1 byte; the part size is chosen at pack time, default 2 GiB (2 parts for 4.7
  GB, 3 for 5+ GB) so that a failed part re-copies in half a minute, and the part count stays tiny. `--pack-part-size
  4095MiB` gives the minimum count (2 files: .001 holds 4095 MiB, .002 the rest). exFAT users get `--pack-parts 1` ->
  single `game.pack`. Entries may span parts (reader already splits reads at part boundaries).
- Producing it. `ngb install` writes the tree under `<package-dir>/game` as today, then a new `package.pack_game()` writes
  `switch-sd/switch/ngb-switch/game.pack.NNN` instead of the tree when `--layout pack` (default stays `tree` for rc8, flips
  to `pack` once the console passes the checklist below). MANIFEST fields: `layout` ("tree"|"pack"), `pack.version`,
  `pack.part_size`, `pack.parts[]` {name, bytes, sha256}, `pack.index_sha256`, `pack.entries` count; the per-file `files[]`
  rows stay (path, bytes, sha256, original_sha256) and gain `pack_offset`. `deliver-package.sh`: allowlist adds
  `game.pack*`; the manifest check reads either layout. `ngb package --verify` (+ `--deep`) for pack layout: part sizes and
  SHAs, header/index CRC and SHA, every entry's SHA against `files[]`, and `--deep` also runs the zpack decode check on each
  entry read through the pack reader (same code path as the console). The smoke run uses the pack so the shipped bytes
  are the tested bytes.
- Names. #123 uses `game.zpk.001`. Recommend renaming to `game.pack` / `game.pack.001..` in v2 (reader keeps the old
  name for v1). The founder's `.000/.001` is equally easy; `.001` first matches 7-zip and every split tool, so a user can
  also reassemble with `cat`. Decision: `.001`.
- FAT32 vs exFAT. Pack needs parts only on FAT32. Switch formats cards >32 GB as exFAT only if the exFAT driver is
  installed (CFW has it; OFW prompts for a system update); many users have FAT32 (E). So default is two parts; both
  fit FAT32 and exFAT alike.
- MTP. The Switch MTP in DBI streams big files fine; one big file avoids the per-object overhead (the point of the change).
  Risk (U): some MTP hosts (Windows Explorer, macOS Android File Transfer) time out or stall past 2 GiB or fail
  silently on > 4 GiB; 2 GiB parts stay under every known limit, and a cancelled copy leaves a short file which the size check
  catches. DBI shows the file as copied only on close, so a short file is reported by the console boot line, not by DBI.
  Not tested on this hardware: first console test must copy via MTP and via a card reader.
- INSTALL.txt (pack layout):
  ```
  Copy these files to the SD card, folder switch/ngb-switch/ (any copy method, MTP is fine):
    ngb-switch.nro      -> sd:/switch/ngb-switch.nro   (or the folder, as before)
    settings.toml       -> optional, defaults are used without it
    game.pack.001
    game.pack.002
  Keep both game.pack files together, same folder. Copy all of them; if the copy was cancelled, copy the file again.
  First launch checks the game files once (about 1 minute, with a progress bar). Later launches skip the check.
  If the screen says "game.pack.002 is N bytes, expected M", that file did not finish copying: copy it again.
  Old layout (a game/ folder with many files) still works: if you have it, do not add the pack files.
  ```
- Fallback. The tree stays supported: reader selects Tree when `game/` exists, Archive when only the pack exists; if both
  exist, Tree wins (documented), the pack ignored with a log line.
- Estimate (a): reader v2 (per-entry SHA, part SHA, verify with progress, cache, error lines, `game.pack` single-part detect):
  1 PR, about 1 day; packager + MANIFEST + `--verify/--deep` + deliver allowlist: 1 PR, about 1 day; tests (synthetic pack,
  truncate, flip a byte, missing part, cross-part reads, cache invalidation) plus host-boot smoke on pack: 0.5 day; console test
  by the founder: 1 session. About 2.5 to 3 engineering days, risk low (reader already merged and unit-tested).

### (b) One-time "install from archive" at first launch

The NRO unpacks one zip into `game/` with progress; resumes if interrupted; size + SHA check.

- Load speed: after install it is the tree layout, so it is exactly today's speed (no gain at run time); first launch is
  long: write 4.7 GB to SD at about 20 to 40 MB/s sustained write plus a zip decode (zip is stored, deflate gives nothing on
  zpack data) is 2 to 4 minutes (E), plus FAT writes of 217 files, plus SD wear.
- Space: needs the zip (4.7 GB) and the tree (4.7 GB) at once: 9.4 GB free, then delete the zip. A user can lose half the
  gain on a small card. Zip64 is required (> 4 GiB) so the zip itself is split or exFAT again, the same FAT32 problem as (a).
- Integrity/resume: a journal file listing finished entries, each entry written to `.part` then renamed; resume after power
  loss or sleep. Size+SHA per entry. More states to get wrong than (a): half-installed trees, a user who copies the zip, a
  `game/` left from an older install, stale files after an update.
- Code: new writer path on the console (the NRO today is read-only on game data), a zip64 reader, resume journal, free-space
  checks, UI. Packager is simple (a zip). Estimate (b): 4 to 5 engineering days, risk medium (writes on the user's SD, long
  first launch, and the sleep/battery cases).
- Rejected as first step: no run-time gain, double space, more code, more ways to leave a broken card.

## Decision (proposed)

1. Go with (a) first. It reuses the merged reader, gives the founder the 3 to 4 file copy, adds speed at run time (no per-file
   opens) and keeps the data lossless (verbatim zpack bytes, hashes checked once and cached).
2. Layout stays opt-in (`--layout pack`) for rc8; the default flips to pack only after the console checklist passes (MTP copy of
   both parts, first-launch check time, a truncated copy gives the clear line, a launch with the cache present skips the check,
   frame pacing no worse than the tree).
3. (b) is parked; revisit only if (a) fails on real MTP hosts and a zip is easier to copy.
4. Never default-changing without the supervisor: the packager lands as a flag (off by default), per the standing rule.

## Consequences

- One more format version (NGBA v2) to keep; v1 stays readable.
- The first launch of a pack install spends about a minute hashing; the cache file lives in `cache/`, so deleting `cache/`
  re-verifies.
- `verify --deep` cost goes up by the pack hash pass (about the same as the existing `--deep` zpack decode).
- Open: PKG-7 said no packager is built; this ADR supersedes it only if accepted.
