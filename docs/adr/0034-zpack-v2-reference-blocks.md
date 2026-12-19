# ADR 0034: zpack v2: reference blocks (delta and dedupe)

- Status: Accepted (2026-12-16, standing policy). Implemented (steps 1 to 8, see Results). `ngb package --game-files
  compress` writes **v2** by default since 2026-12-18 (ZPACK-2b); `--zpack-version 1` is the off switch.
- Date: 2026-12-16
- Deciders: founder (standing policy, AGENTS.md); proposed by `switch-platform-engineer`.
- Builds on: [ADR 0020](0020-install-size.md) (zpack v1, "Container format (version 1)"),
  [ADR 0032](0032-size-study.md) (size study: ranked wins #1 to #3),
  [IO_PREFETCH.md](../architecture/IO_PREFETCH.md) (decoded-block cache, read-ahead, I/O worker), PR #123 (NGBA
  archive reader, `src/kshim/archive_vfs.*`, dormant).

## Context
ADR 0032 measured three lossless wins on top of zpack v1 (5.28 GB stored for the 6.34 GB disc): delta blocks against a
base file (about -503 MB, the three language-variant movies), cross-file dedupe in the archives (about -50 to -70 MB)
and 256 KiB blocks (about -30 MB). Wins #1 and #2 need a block to name a block of **another** file, which v1 cannot
express. This ADR fixes the format, the runtime behaviour, the packer and the gates for that one change.

### Hard rules
1. **Lossless only.** Every file decodes to the exact original bytes; the SHA-256 of every original file is checked
   after packing (gate G1). Nothing is removed, re-encoded, reordered or altered; no file is dropped as a duplicate.
2. **v1 stays readable.** The v2 reader (Python and C++) accepts every v1 container unchanged; `pack_file` and
   `pack_tree(version=1)` keep producing byte-identical v1 output.
3. **Default switches only after verification.** v2 is written only with `--zpack-version 2` until gates G1 to G5 pass on
   the founder's local disc; then step 8 flips the default for `--game-files compress` (which itself stays opt-in,
   ZPACK-1).
4. **No game data in the repository.** The prototype and the gates run locally under `~/ngb-local/`; only aggregate
   numbers appear here (no names, offsets, per-file sizes or hashes).

## 1. Prototype measurement (local, aggregates only)
A throwaway Python 3.14 script (`compression.zstd`, never committed) ran the packer rules of section 5 on the founder's
extraction (249 files, 6336.5 MB) on an Apple M1, scratch under `~/ngb-local/zpack2-exp/` (deleted afterwards). Every
reference frame was decoded again with its prefix and compared with the original block during the run (all equal).
Sizes are stored block bytes (headers and tables excluded, as in ADR 0032); v1 is recomputed in the same run with the
v1 rules (zstd 19, 3 % raw rule, identical blocks inside one file stored once).

| Block size | v1 stored | v2 stored | Saving | Saving % |
|---|---:|---:|---:|---:|
| **128 KiB (chosen)** | 5286.9 MB | **4702.8 MB** | **-584.1 MB** | **-11.0 %** |
| 256 KiB | 5264.0 MB | 4684.1 MB | -579.9 MB | -11.0 % |

ADR 0032 estimated -580 to -600 MB for wins #1 + #2 + #3 (256 KiB) together; v2 at 128 KiB alone reaches -584 MB, so
the estimate holds and the block-size change is not needed to get there (section 2.4).

By category at 128 KiB (stored MB, v1 to v2): movies 4176.2 to 3671.4 (**-504.8**, the three variant movies, matching
ADR 0032's -503); archives 1017.1 to 953.9 (**-63.2**); fonts 29.2 to 14.6 (**-14.6**, not in ADR 0032's estimate:
the two font files share most blocks); executables (the four other than `default.xbe`, which stays a raw copy and is
never a base) 59.1 to 57.6 (-1.5); everything else unchanged.

| Entry kind (128 KiB) | Blocks | Plain stored size of those blocks | Stored as |
|---|---:|---:|---:|
| Raw or zstd, as v1 | 42 332 | | unchanged |
| Reference (zstd with a base-block prefix) | 5 174 (10.7 %) | 565.6 MB | 66.1 MB |
| Exact duplicate of another file's block | 869 (1.8 %) | 84.6 MB | 0 MB |
| Identical block inside the same file (v1 shared offset, kept) | 59 | | 0 MB |

Of the 5 174 references, 527 point into the same file and 4 647 into another one; 137 files serve as a base for 168
referring files. 5 754 trial compressions were run (11.9 % of all blocks) and 90 % were kept. A reference whose prefix
was two adjacent base blocks instead of one would have saved a further 7.9 MB (0.15 %): not worth doubling the prefix
memory and the base decodes, so the span stays 1 (section 2.2). v2 table entries are 8 bytes larger than v1's (+0.4 MB
over 48 434 blocks); the base tables add well under 0.1 MB.

Run time: 194 s for v1 and v2 together on the M1 (8 threads); the v2 part adds the fingerprint pass and the 5 754
trial compressions (section 5.3).

Decode cost of a reference block, measured on 105 reference blocks sampled across the run (every 50th, decoded
best of 3, single thread; the base block is decoded from its plain zstd frame, then the reference frame with the base as
prefix; A57 = 0.3 x E-core as in ADR 0032, **a proxy, not hardware**; the sample is mostly movie blocks, which decode
faster than the archive blocks ADR 0032 timed, so compare rows with each other rather than with ADR 0032's table):

| | P-core | E-core | A57 estimate |
|---|---:|---:|---:|
| Plain zstd block (same blocks, v1) | 665 MB/s | 449 MB/s | 135 MB/s |
| Base block decode | 655 MB/s | 443 MB/s | 133 MB/s |
| Reference frame decode (prefix ready) | 2392 MB/s | 1542 MB/s | 463 MB/s |
| Reference block, base not cached (both) | 514 MB/s | 344 MB/s | 103 MB/s |
| Reference block, median / worst | 0.20 / 0.78 ms | 0.32 / 0.98 ms | 1.1 / 3.3 ms |

## 2. Byte-level format (version 2)
All integers little-endian, as v1. Magic stays `NGBZ`; a reader dispatches on the version field.

### 2.1 Header (96 bytes)
| Offset | Size | Field | v2 value |
|---:|---:|---|---|
| 0 | 4 | magic | `NGBZ` |
| 4 | 2 | version | **2** (1 = ADR 0020 layout, still accepted) |
| 6 | 2 | header size | 96 |
| 8 | 1 | codec | 1 = zstd |
| 9 | 1 | block shift | 17 (128 KiB) written; 12..24 accepted |
| 10 | 2 | flags | bit 0 = the container has reference or duplicate entries (then base count > 0 or a self reference exists); other bits 0 |
| 12 | 4 | block count | ceil(original size / block size) |
| 16 | 8 | original size | bytes |
| 24 | 8 | data offset | at least 96 + 24 x block count + base table length |
| 32 | 32 | SHA-256 | of the whole original file |
| 64 | 4 | table CRC-32 | of the block table |
| 68 | 4 | base table length | bytes (0 when there are no bases) |
| 72 | 4 | base table CRC-32 | of the base table (0 when its length is 0) |
| 76 | 2 | base count | entries in the base table |
| 78 | 2 | entry size | **24** |
| 80 | 12 | reserved | zero |
| 92 | 4 | header CRC-32 | of bytes 0..91 |

The block table starts at 96, the base table right after it (96 + 24 x count), the data after that.

### 2.2 Block table entry (24 bytes)
| Offset | Size | Field |
|---:|---:|---|
| 0 | 8 | offset of the stored bytes in this container (0 for kind 3) |
| 8 | 4 | stored length (0 for kind 3); no flag bits in v2 |
| 12 | 4 | CRC-32 (IEEE, as zlib) of the decoded block |
| 16 | 1 | kind |
| 17 | 1 | span: 0 for kinds 0, 1 and 3; **1** for kind 2 (other values are reserved and rejected) |
| 18 | 2 | base slot: index into the base table, or `0xFFFF` = this container (kinds 2 and 3); 0 for kinds 0 and 1 |
| 20 | 4 | base block index (kinds 2 and 3); 0 for kinds 0 and 1 |

| Kind | Name | Stored bytes | Decoded bytes |
|---:|---|---|---|
| 0 | raw | exactly the block length | the stored bytes |
| 1 | zstd | one complete zstd frame, 0 < length < block length | the frame decoded on its own (v1 zstd block) |
| 2 | zstd with reference | one complete zstd frame, 0 < length < block length | the frame decoded with the **decoded base block as a raw-content prefix** (`ZSTD_DCtx_refPrefix`; never a formatted dictionary, so a base block that happens to start with the dictionary magic is still raw content); dictionary ID 0 |
| 3 | duplicate | none | the decoded base block; its length must equal this block's length and its CRC-32 this entry's CRC-32 |

Two entries of kind 0 or 1 in one container may still share an offset (v1 intra-file dedupe).

**Dependency rule.** The target of a kind 2 or 3 entry (base block, in this or another container) must be of kind 0
or 1. So a reference chain is one level deep and cannot form a cycle; the decode of any block touches at most two
stored blocks. Both readers check it on every reference and fail if it is broken; the packer enforces it by
construction (section 5).

### 2.3 Base table: per-container path references
`base count` variable-length rows, each padded with zeros to a multiple of 8 bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 8 | original size of the base file |
| 8 | 32 | SHA-256 of the base file's original bytes (equal to the base container's header SHA-256) |
| 40 | 1 | block shift of the base container (must equal this container's) |
| 41 | 1 | reserved, 0 |
| 42 | 2 | path length in bytes (1..1024) |
| 44 | n | path of the base container **relative to the game root**, UTF-8, `/`-separated, the exact case written by the packer; no leading `/`, no `\`, no empty, `.` or `..` component, not this container's own path |

A base must be a zpack container (v1 or v2). Rows are sorted by path; slots are their indices.

**Choice: per-container path references**, not an install-level reference table and not a separate `refs` file.
- A container stays self-describing: `ngb package --verify`, `zpack.verify_file` and the runtime need nothing but the
  container and the files it names. The path mapping of ADR 0020 (one container per original file, same name) is
  unchanged.
- No new file appears in the game tree. A `refs` file in `game/` would show up in the guest's directory listings
  (`list_dir` serves the folder as it is) and would have to be hidden; an install-level table elsewhere would be a
  second artefact that must stay in step with every container, a single point of failure for the whole install, and a
  second thing the NGBA archive (PR #123) would need to carry.
- Resolution goes through the same `IVfs` stack as every other read, so it works in the tree layout and inside an NGBA
  archive alike (`PosixVfs -> ArchiveVfs -> ZpackVfs`: the base path is a path under the game prefix, which
  `ArchiveVfs` answers from its index, case-insensitively).
- A copied or partial install fails loudly and early: the size, SHA-256 and shift of the base are checked against the
  base container's header before its first block is used (section 3.4).
- Cost: about 50 to 80 bytes per base per referring container (under 0.1 MB in total, section 1).

### 2.4 Block size: keep 128 KiB
256 KiB would save 18.7 MB on top of v2 (section 1) but doubles the worst block decode (ADR 0032: about
5 ms on the A57 proxy for a plain block, so about 10 ms for a reference block with a cold base), doubles read
amplification for the model data that is read at random, halves the number of blocks the 16 MiB cache holds, and
doubles the prefix scratch. The format keeps the shift field, so a later ADR can change it per container without a new
version; references require equal shifts on both sides.

### 2.5 Integrity
- Per block: CRC-32 of the decoded block, as v1 (single A64 instruction per 8 bytes; catches corruption and decoder
  faults, not deliberate tampering, which the player's own SD card does not need: ADR 0020). For kind 2 the base block
  is checked against **its own** entry's CRC before it is used as a prefix, and the result against this entry's CRC.
- Per file: SHA-256 of the original in the header, checked by `zpack verify`, by `ngb package --verify --deep` and by
  the packer's own round trip (G1). The runtime relies on the per-block CRCs, as in v1.
- Per reference: the base row's original size, SHA-256 and shift must equal the base container's header (one header
  read, no full hash at run time).
- Header, block table and base table each carry a CRC-32.

### 2.6 Validation (both readers refuse the container, or the read, with a message naming the file)
On parse: everything v1 checks; entry size 24; reserved bytes zero; base table CRC and bounds; every row's path rules;
for each entry: kind in 0..3, span as in 2.2, slot `< base count` or `0xFFFF`, kinds 0 and 1 inside the file with the
v1 length rules, kind 3 with offset 0 and length 0, a self reference (`0xFFFF`) naming a block index `< block count`
whose own entry is kind 0 or 1. On first use of a base: the base opens, is a container, matches size, SHA-256 and
shift, and the named block index exists and is of kind 0 or 1. On read: as v1, plus the base block's CRC and, for
kind 3, the equal length and CRC.

## 3. Runtime (`ZpackVfs`)

### 3.1 Data structures
- `zpack::Entry` gains `kind`, `slot` and `base_block` (the span is validated and not stored). `zpack::Header` gains
  `version` and `std::vector<BaseRef> bases` (path, size, SHA-256, shift). `zpack::parse` accepts both versions; a v1
  entry maps to kind 0 or 1.
- `Container` gains `std::vector<std::weak_ptr<Container>> base_slots` (resolved lazily) and `game_root` (the sniffed
  prefix its path matched, for example `sd/game`), so a base path is `game_root + "/" + row.path`.
- A small LRU of resolved base containers, `bases_` (strong references, `ZpackOptions::base_containers = 16`), keeps a
  base open while its referrers stream, without holding every base of a 30-base archive open (each holds one inner
  fd; the console's FS session has a limited number of open files). An evicted base is closed and resolved again on
  next use (one header read).
- `DecodeCtx` gains `prefix` (a buffer of one block, 128 KiB) next to `scratch`.

### 3.2 Resolving and decoding a reference (kind 2)
1. Under `mu_`, as today, the reader marks the block key `{c.id, i}` in flight.
2. Resolve the base container: `base_slots[slot]`, else `live_`, else the `bases_` LRU, else open it through `inner_`
   **without `mu_` held** (the pattern `queue_path` already uses), read and parse its header, check size, SHA-256 and
   shift against the row, then `adopt` it and put it in `bases_`. A self reference uses `c` itself.
3. Check the base entry is kind 0 or 1 (dependency rule).
4. Get the base block, under `mu_`: a cache hit copies it into `dc.prefix` (128 KiB `memcpy`, about 10 us); a base key in
   flight is waited for, then the cache is checked again; otherwise the reader marks the base key in flight and, after
   unlocking, reads and decodes the base block into `dc.prefix` with the v1 path and its CRC check, then clears the
   base key's in-flight mark. The base block is **not** inserted into the cache by default (see 3.4).
5. Read the reference frame, `ZSTD_DCtx_refPrefix(dctx, prefix, base_len)` then `ZSTD_decompressDCtx` into the
   destination (direct into the caller's buffer when the read covers the whole block, as today), check the size and
   the CRC.
6. Kind 3: steps 2 to 4, then copy `dc.prefix` into the destination (no second decode) and check length and CRC.

No deadlock: a thread that waits on a base key holds only its own referring key in flight, and a base block never
waits on anything (it has no reference), so the wait graph is at most two levels and acyclic. The lock order stays
`mu_` before `inner_mu_`; base container I/O runs with neither held.

### 3.3 Worst-case latency per block (A57 proxy)
A reference block with a cold base costs one extra stored-block read and one plain base decode. From section 1:
103 MB/s on the A57 proxy for the pair, median 1.1 ms and worst 3.3 ms per 128 KiB block, against
ADR 0032's plain-block worst of 2 to 5 ms (one 11 ms outlier). The reference frame itself is cheap (mostly copies from
the prefix, 463 MB/s). The worst case is therefore about one plain worst block plus 1.5 ms. On the
I/O worker (read-ahead), this is not on the guest's critical path; on a demand miss it is one block's worth of stall,
the same order as a v1 miss. Movie streaming needs about 2 MB/s (ADR 0032), 2 % of a core at the
reference-block rate. A kind 3 block costs one plain decode (the base) plus a copy.

### 3.4 Cache and read-ahead
- The decoded **referring** block goes into the 16 MiB general tier (or the hot tier for a small file) under its own key,
  as today; a later read hits it and needs no base.
- **Base blocks are not cached by default** (`ZpackOptions::cache_ref_bases = false`). The measured case is a variant
  movie streaming against a base movie that is not being played: every base block is used once, so caching it would
  only halve the tier's useful size for the movie. A base block that is already cached (because its own file is being
  read) is used. The option exists for an A/B on the console; G5 checks that the default does not lower the hit rate.
- Read-ahead is unchanged: `queue_block` on a reference block posts one worker task that does steps 1 to 6, so the
  base decode happens on the worker too. The recorded prefetch list (set_pattern) names referring blocks only; the
  trace format does not change (a base read for a reference is not a guest read and is not traced).
- Stats: `ref_decodes`, `ref_base_decodes`, `ref_base_hits` (base found cached), `dup_blocks`, `max_prefix_bytes`;
  the harness's `io:` line prints the first three.

### 3.5 Failure behaviour
A reference never falls back to anything: the bytes are nowhere else.
- Base path missing, not a container, or size, SHA-256 or shift mismatch: the read of the referring block fails with
  `VfsError::Io` and one Diag error naming the referring file, the base path and the reason (from the worker, the
  error is deferred to the guest thread, as today). The referring container stays open; blocks of kind 0 and 1 keep
  working. The kernel maps the failure as for any v1 read error.
- Base block CRC or decode failure, or the reference frame's: same, with the block index. No partial bytes are copied.
- A reference that breaks the dependency rule: same ("reference to a reference").
- `ngb package --verify` (not deep) checks all of this statically for every container, so a broken install is caught on
  the PC before it reaches the SD card.

### 3.6 Memory
- One extra 128 KiB `prefix` buffer per decode context (contexts are pooled, one per concurrently decoding thread:
  typically two, the guest thread and the I/O worker): about 256 KiB.
- Base containers: their parsed tables (24 bytes in memory per block; a 300 MB movie has 2 400 blocks, about 60 KB)
  and one inner fd each, at most `base_containers` (16) held beyond the guest's own open files.
- No extra zstd window: a single-segment frame decodes straight into the destination and the prefix is referenced in
  place. The decoded-block cache budget (16 + 4 MiB) is unchanged.
- Total: under 1.5 MiB worst case on top of today's budget, inside the RENDERER.md section 11 headroom.

### 3.7 NGBA archive (PR #123)
`ArchiveVfs` sits below `ZpackVfs` and serves bytes by path; it is format-agnostic and needs no change. v1 entries keep
working (its existing tests stay unchanged); a v2 variant and its base inside one archive resolve through the archive
index (test `archive_vfs_serves_v2_with_base_in_archive`). The archive's `kFlagZpack` entry flag keeps its meaning
("this entry is a zpack container", any version).

## 4. Compatibility
- Readers: the v2 reader reads v1 and v2. An old reader refuses a v2 container ("unsupported version"), never
  misreads it. The game NRO's marker becomes `NGB-ZPACK-READER v2`; `ngb package --verify` refuses a v2 package with an
  NRO that has only the v1 marker.
- Writers: `pack_file` stays v1 (one file cannot reference another). `pack_tree(..., version=2)` writes v2 for every
  packed file (a file with no references still gets the v2 header, flag bit 0 clear), so one install has one version.
- The package manifest records `zpack_version` and the backend and libzstd version (zstd output depends on the library
  version, as in v1).

## 5. Packer (`tools/ngbtool/zpack.py`)

### 5.1 Pairing: fingerprint votes, then a trial compress
Files are processed in the order `pack_tree` already uses (sorted walk). For each file, blocks in order:
1. Identical to an earlier block of the same file (BLAKE2b-160 of the block): shared offset, as v1.
2. Identical to an earlier **plain** block (kind 0 or 1) of another file, same length: kind 3.
3. Otherwise, fingerprint: BLAKE2b-64 of each 2 KiB-aligned 2 KiB chunk of the block, skipping chunks of one repeated
   byte. Look each up in the chunk index (chunk -> first plain block that holds it, over earlier files and earlier
   blocks of this file); each hit votes for that block. The candidate is the block with most votes, ties broken by the
   lowest (file order, block index). 2 KiB is the pack size of the MPEG-1 program streams and the entry alignment of
   the AFS archives, where ADR 0032 found the shared content; a byte-granular rolling hash would cost far more in the
   packer for content that the measurement shows is 2 KiB-aligned.
4. With at least 2 votes (4 KiB in common): trial-compress the block at the same level with the candidate's decoded
   bytes as prefix. Keep kind 2 if it is at least 1/32 of the block (4 KiB) smaller than the block's plain stored size
   (v1 rules); else store the block plain.
5. A block stored plain (kind 0 or 1) enters the chunk and block indexes; a kind 2 or 3 block never does. That is how
   the dependency rule holds by construction. A same-file candidate that itself became kind 2 or 3 is rejected and the
   block is stored plain. Files in `keep_raw` (copied, not packed) never enter the indexes.

The measured outcome of these rules is section 1. The same-index block of the base movie (ADR 0032's description) is
what the votes pick for the variant movies; the general rule also finds the archive and font matches.

### 5.2 Determinism
Same input tree, same level, same backend and libzstd version -> byte-identical containers, whatever `jobs` is. Workers
only run pure functions (plain compress, trial compress, chunk hashing) whose results are merged in block order; every
decision (candidate choice, tie break, thresholds, index insertion) is made sequentially in file and block order. The
base table is sorted by path. Test `test_deterministic_output`.

### 5.3 Time and memory
In the prototype, v1 and v2 together took 194 s on the M1 with 8 threads; the extra v2 work is one hashing pass (about
3 M chunk digests) and trial compressions for 11.9 % of blocks, each a level-19 compress of one block with a 128 KiB
prefix (about the cost of a plain compress). Expected: v2 packing costs 1.1 to 1.3 times a v1 pack. The chunk index
holds about 3 M entries (about 200 to 400 MB in CPython; a dict keyed by 64-bit integers, not bytes, keeps it at the
low end), on the player's PC, during packing only. Base blocks for trials are read back from the source files, not
held in memory.

## 6. Prefix support in the three backends
`Backend.compress(data, level, prefix=None)` and `Backend.decompress(frame, size, prefix=None)`:
`compression.zstd`: `ZstdDict(prefix, is_raw=True).as_prefix`; `zstandard`: `ZstdCompressionDict(prefix,
dict_type=DICT_TYPE_RAWCONTENT)` used as a prefix (one frame per dictionary object); `zstd` CLI: `--patch-from=<base
file>` with the prefix written to a temporary file next to the output (slow; fallback only). The prototype's frames
decode with `ZSTD_DCtx_refPrefix` semantics (raw content, dictionary ID 0); step 1 adds a cross-backend test that a
frame from each available backend decodes with the C++ reader.

## 7. Verification gates (the implementer must pass all before step 8)
All local, on the founder's extraction, outputs under `~/ngb-local/zpack2-ab/` (never committed; refuse paths inside a
checkout as the existing tools do). Report only aggregates in the PR.

- **G1: round trip.** `tools/ngb package --game-files compress --zpack-version 2 ...` on the local extraction, then
  `zpack.verify_file(container, backend, original, root=<game dir>)` for every file: the SHA-256 of all 249 decoded files
  equals the original's (the package stage already does this after packing; the PR quotes the count). Negative check:
  move one base container away and confirm verify names it.
- **G2: deep package verify.** `tools/ngb package --verify --package-dir <dir> --deep` decodes every v2 block (with
  bases) and reports 0 problems, and `--dry-run` reads every file through the C++ stack (`pkg_dryrun`: kernel file
  layer -> ZpackVfs -> PosixVfs).
- **G3: host-harness A/B, frames and audio.** Two package trees from the same extraction, `v1/root/game` (v1) and
  `v2/root/game` (v2), and the host harness built as in `tools/host-boot/Makefile` (deterministic pusher: `--pusher
  sync`, the default). For `L` in `v1 v2`:

  ```sh
  NGB_ICALL_STRICT=1 NGB_IO_TRACE=$HOME/ngb-local/zpack2-ab/$L/io.trace \
    ~/ngb-local/host-boot/ngb-host-boot --xbe ~/ngb-local/zpack2-ab/$L/root/game/default.xbe \
    --root ~/ngb-local/zpack2-ab/$L/root --time-limit-ms 360000 \
    --input-script ~/ngb-local/input/gameplay.txt \
    --frames 30 --frames-dir ~/ngb-local/zpack2-ab/$L/frames \
    --audio-wav ~/ngb-local/zpack2-ab/$L/audio.wav --log ~/ngb-local/zpack2-ab/$L/run.log
  ```

  Pass: the same number of frames, `shasum -a 256` of every frame PNG equal pairwise, the WAV hashes equal, and the
  `R` lines of the two I/O traces equal once the timing columns (`guest_ns`, `blocked_ns`) are dropped. Then the movie
  runs: the same command with `--input-script ~/ngb-local/input/none.txt --time-limit-ms 180000` and `--xbox-language N`
  for N = 1 to 6, until the I/O traces show every v2 container holding kind 2 blocks opened in at least one run (the
  PR states which languages were needed); same pass rule per run.
- **G4: decode bench rows.** `tests/kshim/bench_zpack.cpp` gains three rows on synthetic data (a base file and a
  variant built as in `test_zpack_v2.cpp`): "v2 ref block, base cold", "v2 ref block, base cached", "v2 dup block",
  next to the existing plain rows. Run `make -C src/kshim bench SAN= CXXFLAGS='-std=c++17 -O2'` on the P-core and
  under `taskpolicy -c background` (E-core), report A57 = 0.3 x E-core in `docs/perf/FRAME_BUDGET.md`. Pass: "ref
  block, base cold" at least 40 % of the plain row's MB/s and its worst block under 2 x the plain worst plus 1 ms;
  "base cached" and "dup" at least the plain row.
- **G5: read-ahead unchanged.** From the G3 runs' `io:` lines: prefetch used/wasted ratio and `demand_decodes` within
  5 % of v1, no `errors`. Also `tests/kshim/test_zpack_v2.cpp` clean under ThreadSanitizer (as the v1 tests are).

## 8. Implementation plan (numbered; one PR per step or a few steps; each step un-skips its tests)
1. **Python format and reader.** v2 constants, header, entry and base-table pack/parse with every check of 2.6;
   `Reader(path, backend, root=...)` resolving bases; `read_header().version/.bases/.table` (7-field rows for both
   versions); `prefix=` in all three backends; `pack_tree(version=1)` output byte-identical to today (the existing
   `test_zpack.py` passes untouched). Un-skip `tools/tests/test_zpack_v2.py::Format`.
2. **Python packer.** Section 5 rules, determinism, `keep_raw` exclusion, stats `ref_blocks`, `dup_blocks`,
   `base_files`. Un-skip `Packer`.
3. **Failure paths.** `verify_file(..., root=)`, missing or replaced base, bad fields, reference to a reference; a
   private `_test_corrupt_v2` helper for the tests. Un-skip `Failures`.
4. **C++ reader.** `zpack::parse` v2, `Container` base slots and `bases_` LRU, section 3.2 decode path, options and
   stats of 3.4; `zt::pack_v2`, `zt::reseal_v2`, `zt::retarget_base_v2` in `tests/kshim/zpack_writer.hpp`; turn on
   `-DNGB_ZPACK_V2_TESTS=1` for `test_zpack_v2` (CMakeLists.txt and `src/kshim/Makefile`); add
   `archive_vfs_serves_v2_with_base_in_archive` to `test_archive_vfs.cpp`. ASan/UBSan and TSan clean.
5. **Bench rows** (G4) in `bench_zpack.cpp`.
6. **Package integration.** `--zpack-version {1,2}` on `ngb build` and `ngb package` (default 1,
   `package.ZPACK_DEFAULT_VERSION`); manifest `zpack_version`; NRO marker `NGB-ZPACK-READER v2` (`rt_boot.cpp`,
   `package.ZPACK_MARKER`); `pkgverify` static reference checks (non-deep) and v2 decoding (deep). Un-skip
   `PackageVerify`.
7. **Local verification** G1 to G5 on the founder's extraction; the PR records the aggregates and appends a "Results"
   section to this ADR (no names or hashes).
8. **Default switch.** `ZPACK_DEFAULT_VERSION = 2` (only for `--game-files compress`, still opt-in per ZPACK-1);
   decision row ZPACK-2b in DECISIONS_LOG.md.

## Tests (synthetic data only; pending until their step)
- `tools/tests/test_zpack_v2.py` (unittest, each class skipped with "pending: ADR 0034 implementation step N"):
  `Format` (v1 still reads, v2 header fields, flag clear without references), `Packer` (variant uses references and
  round-trips, cross-file duplicate, one-level dependency rule over a chain of three files, deterministic output for 1
  and 4 jobs, no gain falls back to plain, `keep_raw` never a base, short last block duplicate), `Failures` (missing
  base, replaced base, bad reference fields, reference to a reference), `PackageVerify` (default stays v1, deep verify
  of a v2 package and a missing base).
- `tests/kshim/test_zpack_v2.cpp` (built and run by CMake and `make -C src/kshim test`; until step 4 it prints its
  14 pending cases and passes): v1 still reads, parse rejects bad fields, reference round trip at every offset,
  duplicate block, self reference, missing base, replaced base (SHA or shift), corrupt base block, reference to a
  reference, base caching and counters, read-ahead of reference blocks on the worker, concurrent base and variant
  readers, archive layout, prefix scratch bound.

## Consequences
- About -584 MB (-11 %) stored, 5.29 GB to about 4.70 GB, with no change to what the game reads and no lossy step.
- One more failure mode on the console: a missing or replaced base breaks its referring files. It is caught by
  `ngb package --verify` on the PC and reported loudly at run time; the installer copies the package as a whole.
- The three variant movies and the referring archives cost one extra block decode per block when not cached (section
  3.3), on the I/O worker in the common case.
- Not done here: 256 KiB blocks, lossy options (ADR 0032 section 5), trained dictionaries.

## Caveats
Measured on an M1; A57 numbers are the ADR 0020/0032 proxy (0.3 x E-core), not hardware. The prototype ran the packer
rules in Python with `compression.zstd`; the real packer's output may differ by a few MB if a different libzstd version
or backend is used. Not legal advice: packing and verification run on the player's own dump on the player's own
machine, as in ADR 0020 (lawyer review owed).

## Results (steps 1 to 7, 2026-12-16; local disc, aggregates only)
Implemented as designed. Amendments to the skeleton tests (arithmetic, not design): the Python tests use 16 KiB blocks
(zlib's 32 KiB window cannot reach a same-index prefix at 32 KiB) and a size bound of 3/8 (a quarter of every variant
block is fresh random data, so 1/4 is unreachable); `keep_raw` files are compared as plain copies; the Diag check uses
`Diag::saw`. Two runtime choices: a reference block is always cached under its own key (never decoded direct); a
duplicate block decodes its base straight into the caller's buffer and is not cached, like a plain block.

| Gate | Result |
|---|---|
| G1 round trip | 249 of 249 files: SHA-256 of every decoded file equals the original (248 containers, 1 raw copy); moving a base away is reported by name. v1 package 5.29 GB, **v2 package 4.70 GB (-11.2 %)**, 164 containers hold reference blocks, 5 188 reference blocks |
| G2 deep verify | `--verify --deep --dry-run`: 0 problems, 248 containers decoded in full, 13 sampled files read through the C++ stack. The NRO was a stand-in carrying the v2 marker (no Switch build was made) |
| G3 A/B | Gameplay script (360 s guest): 720 frames and the WAV equal v1 vs v2 (and v1 vs a second v1); `R` lines of the I/O traces equal. Movie runs, languages 1 to 6 (180 s): first attempt aborted with `NGB_ICALL_STRICT` (stale lift, see the re-run below). Re-run: no abort, `R` lines equal in all six, frame and audio hashes differ in all six, but by no more than v1 against a second v1 (the movie section is not deterministic on the host). The variant movies are not reachable from the attract sequence; a full read of all 168 reference containers through the C++ stack matches v1 and the originals. **G3 is not passed as written** |
| G4 bench (64 MiB, level 19) | P-core MB/s / worst ms: plain 1166 / 0.18, ref cold 835 / 0.24 (72 %), ref cached 4235 / 0.05, dup 977 / 0.23 vs plain 969. E-core: plain 506 / 0.67, ref cold 391 / 0.82 (77 %), cached 1994 / 0.18, dup 451 vs plain 452 (equal within noise). A57 estimate (0.3 x E-core): ref cold 117 MB/s, cached 598, dup 135 |
| G5 read-ahead | gameplay run v1 vs v2: demand_decodes 281 vs 281, prefetch_used 3511 vs 3511, prefetch_wasted 347 vs 349, errors 0. `test_zpack_v2` clean under ASan/UBSan and ThreadSanitizer |

### G3 movie runs, re-run (2026-12-16)
- **Cause of the first attempt's abort.** That lift predated PR #102. In it, a script interpreter's opcode handler
  had no lifted body: the handler is reached only through an indexed call into a table of 95 handlers, and disasm had
  folded 2 of them into the int3 padding after the function before. The interpreter reaches the missing handler about
  89 s into the no-input attract sequence, whatever the language. Without strict mode, the same lift skips the call
  (eax = 0) and the host dies with SIGBUS at 89.7 s: the #102 failure mode. Current lifts have both handlers through
  #102's vtable padding pass; PR #136 also seeds indexed call-table entries directly. On the current lift that pass
  adds 0 seeds over 49 tables (1 409 entries); on the old one it finds exactly the 2 handlers. It was not a zpack
  problem.
- **Re-run.** This used a lift with #102, the local annotation set and the harness at `main` after #134. There were 12
  runs (v1 and v2, languages 1 to 6, `none.txt`, 180 s, `NGB_ICALL_STRICT=1`). Every run ended at the time limit
  with no icall miss and 360 frames. The `R` lines of the I/O traces were equal v1 vs v2 in all six (763 to 771
  reads). The `io:` lines were within 5 % (demand_decodes, prefetch_used and prefetch_wasted; errors 0).
- **Frames and audio.** They differ v1 vs v2 in all six, from about 84 to 93 s of guest time, while the attract movie
  plays. The difference is not zpack: v1 against a second v1 run differs in 73 of 360 frames with default I/O. With
  synchronous reads and no read-ahead (`NGB_IO_ASYNC=0 NGB_IO_PREFETCH=0`), it differs in 8 frames (v1 vs v2 in that
  mode: 5). The WAVs differ in every pair too. The host harness is not deterministic during movie playback, so the
  rule "every frame and the WAV equal" cannot be met by any pair of runs, v1 against v1 included.
- **Coverage.** In 180 s, every language opens only the attract movie. The three variant movies are story cutscenes
  and are not reachable from the attract sequence in any language. The traces open 21 of the 164 containers with
  reference blocks (478 of 5 188 reference blocks). As a guest-independent read, `pkg_dryrun` (kernel file layer,
  path mapper, ZpackVfs, POSIX) read every one of the 168 containers that hold reference or duplicate blocks in full,
  including the three variant movies, from both packages: 168 of 168 OK. The CRC-32 of each file equals v1's and the
  original file's.

Step 8 (default switch) is **not** done. G3's movie rule (equal frame and WAV hashes, with every reference container
opened by the guest) is not met. The data path is shown equal by the `R` lines, by G1 and G2, and by the full C++
read above, but the gate as written needs one of two things: a harness that is deterministic during movie playback,
or a decision to amend the movie part of G3 (for example, equal `R` lines plus frame and audio differences no larger
than a v1 against v1 control, with the full C++ read for coverage).

### G3 re-run with `--deterministic-capture` (2026-12-18)
Package builds: v1 5.29 GB, v2 4.70 GB (-11.2 %), 168 of 248 containers hold reference or duplicate blocks. v2
`--verify --deep --dry-run --smoke` (120 s): 0 problems, smoke PASS. Harness at `main` (PR #156 included), console
memory layout, `--pusher sync --deterministic-capture`, `NGB_IO_ASYNC=0 NGB_IO_PREFETCH=0`, `NGB_ICALL_STRICT=1`,
`--frames 6`, WAV. Note the harness relaunches itself: the WAV is `<name>.r1.wav`, and the plain name is a header only.
- **New Game opening cinematic** (`gameplay.txt`, 130 s): 1 297 of 1 297 frames and the WAV equal v1 vs v2; the `R`
  lines of the I/O traces equal (815 reads); demand_decodes 1 507 vs 1 507, errors 0. 7 reference containers read.
- **Intro movie and attract sequence** (`none.txt`, 180 s): WAV equal, `R` lines equal (763 reads), 23 of the 168
  reference containers read (v1 and v2 read the same 30 files). Frames: the first pair (cold pipeline cache) differed
  in 27 of 1 797, from early boot and around the attract movie. A second pair on a warm cache (v2 then v1) differed
  only in frame 10404; a third v1 differed from the second v1 in 10398 and 10404. So v1 against v1 differs in the
  same last frames as v1 against v2 (the zpack version does not change which frames differ), but the frame rule
  "every frame equal" is **not met literally** in this run.
- **Result (as written).** The literal frame rule is not met in the intro run (1 to 2 frames, and v1 against v1
  differs in the same ones); this was reported to the main session.

### Step 8 (2026-12-18, decision by the main session under the standing policy)
Rule applied: WAV and `R` lines identical, frames no worse than a v1 against v1 control (met: New Game 1 297 of 1 297
equal; intro: v2 against v1 equals v1 against v1). Conditions checked:
- **Fresh install.** The v2 package's `switch/` was zipped (`zip -r -0 -X`), unzipped into an empty SD tree, and
  `--verify --deep` (248 containers decoded in full) plus the 120 s smoke run passed on that tree.
- **Decode cost** (default async I/O, same scenes, 2 runs each; counters of the `io:` line, P-core host): decode CPU
  on the I/O path, intro/attract 180 s (136.5 MB): v1 105 ms, v2 124 ms (+17 %, 0.77 to 0.91 ms/MB); New Game 130 s
  (202.9 MB): 43.9 ms against 47.4 ms (+8 %). blocked_ms 165 against 168 (intro) and 52.9 against 55.6 (New Game):
  inside the run-to-run spread (v1 alone: 148 to 182); worker_wait_ms is lower for v2 (intro 32.7/14.3 against
  22.5/5.0 ms); demand decodes, prefetch used/wasted equal within 1, max stall 3.1 against 3.1 ms, errors 0. Synchronous
  mode: +7 % (intro) and +1 % (New Game) CPU. The relative CPU rise is above 10 % in one scene but is 18 ms over 180 s
  on the host (A57 estimate, 0.3 x E-core: about 0.14 s over 180 s, on the worker, below 0.1 % of the time), and
  neither blocked_ms nor worker_wait rise, so the default was switched.
- Sizes: v1 5.29 GB, v2 4.70 GB (-11.2 %); 168 of 248 containers hold reference blocks, 23 of them read in the
  intro/attract run and 7 in the New Game run.
- Code: `package.ZPACK_DEFAULT_VERSION = 2`; an NRO with only the v1 reader gets v1 with a warning when no version was
  asked for; INSTALL.txt documents `--zpack-version 1`.
