# ADR 0020: Installed size: local compression and packaging

- Status: Accepted (2026-12-15, standing policy); implemented as an opt-in mode (R-01). It becomes the default only
  after the decoder is measured on the console (F3)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by switch-platform-engineer. Choices taken under the standing founder policy
  (AGENTS.md, 2026-12-15): recommended option, recorded instead of asked.

## Context
The player's SD card holds `switch/ngb-switch/game/`: the files of their own disc, copied unchanged by the `package`
stage (`tools/ngbtool/package.py`, modes `copy`, `link`, `skip`). On the founder's disc (an xiso holding the game
partition only) that is about 6.3 GB. The founder asked how to make it smaller. Every option has to run on the
player's machine, on the player's own dump, and must never redistribute game data. Performance comes first: a stable
30 fps minimum on a stock-clock Switch (AGENTS.md).

Constraints:
- **Runs locally.** Any transform belongs in `tools/ngb build` (ADR 0010) or on the console. Its outputs stay in
  `--out`, outside the repository, like every other stage output (BUILD_MODEL.md section 2).
- **Read path.** At run time the game reads files through the kernel shim: `NtReadFile` goes to
  `IVfs::read(fd, off, dst, len, got)` (`src/kshim/vfs.hpp`, `src/kshim/file_io.cpp`), with arbitrary offsets and
  lengths. A transparent layer has to support random access.
- **Card format.** The card is FAT32 or exFAT, and FAT32 cannot hold a file over 4 GiB (`package.py`). Every
  file on this disc is well under 1 GiB.
- **CPU.** The Switch has four Cortex-A57 cores at 1020 MHz in the stock profile, three of them usable by an
  application (<https://switchbrew.org/wiki/Hardware>; core availability **unverified** for homebrew in application
  mode). The recompiled game and the renderer will use most of that.

## Measurements (founder's disc, local only)
The measurements ran on the founder's machine against their local disc image under `~/ngb-local/`. Scratch output
stayed in `~/ngb-local/size-study/`. Files were read straight from the image with `tools/ngbtool/xiso.py`, so nothing was
extracted. The only things recorded here are totals by file extension and by size class. No file names, paths,
contents or per-file figures appear anywhere in the repository.

Method: every file was cut into independent **128 KiB blocks**, the unit of random access for a seekable container.
Each block was compressed on its own, and a block that did not shrink was counted at its raw size, as the container
would store it. Tools: python-zstandard 0.25 (libzstd) and python-lz4 4.4.5 on an Apple M1.

### Inventory
| | Files | Size | Share of bytes |
|---|---:|---:|---:|
| Total (249 files, 3 folders) | 249 | 6.34 GB | 100 % |
| `.sfd` (CRI Sofdec movies) | 26 | 4.53 GB | 71.5 % |
| `.afs` (CRI AFS archives: models, textures, sound banks, by public description) | 206 | 1.68 GB | 26.6 % |
| `.xbe` (executables) | 5 | 0.07 GB | 1.1 % |
| `.ttf` (fonts) | 2 | 0.05 GB | 0.7 % |
| everything else (7 extensions) | 10 | 0.005 GB | < 0.1 % |

| Size class | Files | Size |
|---|---:|---:|
| < 64 KiB | 6 | 0.0001 GB |
| 64 KiB to 1 MiB | 24 | 0.015 GB |
| 1 to 16 MiB | 184 | 0.94 GB |
| 16 to 128 MiB | 17 | 1.10 GB |
| >= 128 MiB | 18 | 4.28 GB |

The image is already trimmed: it is only 0.6 MB larger than the sum of its files.

### Lossless block compression (stored size / original size, lower is better)
| Codec | All files | `.sfd` | `.afs` | `.xbe` | `.ttf` | Saved overall |
|---|---:|---:|---:|---:|---:|---:|
| LZ4 (fast) | 0.933 | 0.993 | 0.777 | 0.897 | 0.821 | 0.42 GB (6.7 %) |
| LZ4 HC 9 | 0.907 | 0.976 | 0.729 | 0.876 | 0.706 | 0.59 GB (9.3 %) |
| zstd 1 | 0.865 | 0.936 | 0.679 | 0.876 | 0.715 | 0.85 GB (13.5 %) |
| zstd 3 | 0.858 | 0.932 | 0.665 | 0.870 | 0.680 | 0.90 GB (14.2 %) |
| zstd 9 | 0.846 | 0.924 | 0.639 | 0.860 | 0.647 | 0.98 GB (15.4 %) |
| zstd 19 | 0.832 | 0.919 | 0.604 | 0.847 | 0.627 | **1.06 GB (16.8 %)** |

- Even with zstd, 11 % of all blocks (14 % of the movie blocks) do not shrink by 3 %. The raw-block fallback stores
  those blocks as they are.
- If the movies stay raw and only everything else is compressed, zstd 19 saves 0.70 GB and zstd 3 saves 0.59 GB.
- Block size matters little. On a 128 MiB strided sample, the zstd 19 ratio is 0.834 at 64 KiB, 0.829 at 128 KiB,
  0.827 at 256 KiB and 0.823 at 1 MiB.
- Byte-identical duplicate files are negligible: about 0.02 GB in total.

### Decompression throughput, single thread
Each class was sampled with 64 MiB of strided 128 KiB blocks, with raw blocks copied as stored. The table gives the
best of 5 runs, in MB/s of **output**, which is the rate the game sees.

| Codec | M1 P-core `.afs` / `.sfd` | M1 E-core `.afs` / `.sfd` | **Cortex-A57 @ 1020 MHz, estimate** `.afs` / `.sfd` |
|---|---:|---:|---:|
| LZ4 | 7369 / 14560 | 2804 / 6827 | ~850 / ~2000 |
| LZ4 HC 9 | 4584 / 3766 | 1407 / 2027 | ~420 / ~600 |
| zstd 3 | 1030 / 659 | 331 / 404 | ~100 / ~120 |
| zstd 9 | 994 / 603 | 309 / 407 | ~90 / ~120 |
| zstd 19 | 714 / 428 | 254 / 300 | ~75 / ~90 |

How the A57 column is derived. The E-core runs used `taskpolicy -c background`, which pins the work to the M1's
efficiency cores (Icestorm, at most about 2.06 GHz). That figure is scaled by 1020/2064 for the clock, then by a
further 0.6 for the A57's lower per-clock throughput, so the A57 is taken to be about 0.3 times the E-core. **This is a
proxy and has not been checked on hardware.** The real figure will come from a ngb-diag run on the console (see
follow-up F3).

The decompression rate barely depends on the compression level, because the cost of a higher level is paid at build
time. Build-time compression speed on one M1 P-core: zstd 19 runs at 4 to 5 MB/s, zstd 9 at 50 to 100 MB/s and
zstd 3 at 190 to 480 MB/s. With zstd 19 on 8 threads, the whole disc takes about 3 to 5 minutes on an M1, and
probably 10 to 20 minutes on an older 4-core PC (**estimate**).

### CPU cost on the Switch
The game was written to stream from an Xbox DVD drive, which delivers single-digit MB/s (**unverified**; the drive
was 2x to 5x CAV). The worst case is therefore the game reading continuously at the speed its original drive allowed:
- **Gameplay and cutscenes.** zstd 19 at about 75 to 90 MB/s on one A57 core means that 7 MB/s of reads takes
  **about 8 to 10 % of one core** while the stream lasts. A movie's average bitrate is far below that. This is an
  inference from total movie bytes, since durations were not measured. Movies therefore cost only a few percent of a
  core.
- **Loading screens.** Reads arrive in bursts. A UHS-I card read through Horizon delivers roughly 60 to 90 MB/s
  (**unverified**, figures reported by the homebrew community). A single core decoding at 75 to 90 MB/s therefore
  keeps up, and the SD card also has 17 % fewer bytes to read. Load time should stay about the same, and a second
  worker thread during loads restores the margin.
- **LZ4** costs almost nothing (about 1 % of a core at 7 MB/s), but it saves only 0.42 GB.

## Options considered
1. **Per-file zstd container, written in the `package` stage, with a read-through `IVfs` layer (recommended).** Each
   game file becomes one container: a header, a block index, and 128 KiB blocks, each stored as zstd or raw. The
   runtime layer reports the original size and decompresses only the blocks a read touches, keeping a small LRU
   cache of decoded blocks (about 1 MiB).
   - Pros: lossless; saves 1.06 GB (16.8 %) at zstd 19; the path mapping is unchanged; no game-specific knowledge is
     needed; easy to undo (`--game-files copy` still works); a corrupt block is detected by a checksum.
   - Cons: a CPU cost of up to about 10 % of one core while streaming (estimate); small reads inside a block are
     amplified, which the cache absorbs; a decoder has to be vendored. libzstd is BSD-3-Clause or GPL-2.0, which is
     compatible with GPL-3.0-or-later. It has to be recorded in `docs/ATTRIBUTION.md`, and devkitPro ships it as a
     portlib (**unverified** package name).
2. **The same container with LZ4 or LZ4 HC.** The CPU cost is negligible, but it saves only 0.42 to 0.59 GB. Keep it
   as a codec the container can select, in case hardware numbers show zstd hurting frame time.
3. **One packed archive for the whole game instead of a container per file.** It gives slightly better ratios, but a
   single file of about 5.3 GB needs exFAT (it cannot live on FAT32). It also makes partial rebuilds and resumable
   copying harder, and gains nothing measurable at this block size. Rejected.
4. **Compress or transcode on the console at first run.** At zstd 19 the A57 would manage well under 1 MB/s, which
   means hours, plus SD-card wear. It would also need the full uncompressed copy on the card first. Rejected: the
   player's PC does this in minutes in the `package` stage.
5. **Video transcoding** (Sofdec MPEG-class video to H.264 or HEVC). Movies are 71.5 % of the bytes, and a modern
   codec at similar quality is typically 2 to 3 times smaller (**literature estimate, not measured**: no encoder was
   run). That could save about 2 to 3 GB. Rejected for now:
   - it is lossy;
   - the game decodes movies with the middleware statically linked in its own executable (**unverified**), so the
     port would need a high-level replacement player, which is game-specific work;
   - software H.264 decode on the A57 would cost far more CPU than zstd, and homebrew access to the hardware video
     decoder is **unverified**.

   It may be revisited in its own ADR after the game runs.
6. **Texture and audio recompression inside the archives** (for example ASTC textures, or Opus instead of ADPCM). It
   needs per-format parsers for the archive internals, which is game-specific work, and it is lossy. By public
   description, Xbox textures are mostly DXT/BC formats that the Switch GPU samples natively, and audio is Xbox ADPCM,
   which is already 4:1 (both **unverified** for this disc). Generic zstd already reaches 0.60 on the archives.
   Rejected.
7. **Dropping data.** Each part is optional, off by default, and a flag of the `package` stage:
   - Identical duplicates stored once (0.02 GB). Lossless, so it can be on by default inside the container index.
   - Xbox system-update executables that the port never runs (about 0.06 GB). Safe in principle, but whether the game
     checks for them is **unverified**.
   - Non-essential video, meaning alternate-language variants and promotional material (about 1.7 GB raw in total).
     Dropping it is only safe if the game never opens those files under the player's settings, and that is
     **unverified**. The read-through layer can log any attempt to open a dropped file. This needs a test on the
     disc before it is offered. It is only ever a user-local opt-in on the player's own dump, never a default, and
     nothing dropped or kept is redistributed (**working assumption, not legal advice, lawyer review owed**).
8. **Trimmed layout.** The image is already trimmed: the gap between image and files is 0.6 MB. Extracted files
   cost the same plus cluster slack, which is a few MB at most for 249 files. Nothing to gain.

## Decision
Adopt option 1. In the `package` stage, add an opt-in mode (working name `--game-files compress`) that writes each
game file as a per-file block container:
- **zstd level 19** at build time, 128 KiB blocks;
- a block that does not shrink by at least 3 % is stored raw;
- a checksum per block (xxHash64 or CRC32);
- byte-identical files deduplicated in the index.

On the console, a read-through `IVfs` decorator under the kernel shim's file layer serves those containers
transparently, with a small LRU block cache. LZ4 stays a selectable codec. Make the mode the default only after the
A57 throughput has been measured on hardware and shown to keep frame time within budget. Until then the default
stays `copy`.

Expected result on the founder's disc: **6.34 GB to about 5.26 GB** (-1.08 GB, -17 %), lossless. If the player also
opts into dropping non-essential video, about 3.6 GB (an estimate: the movie compression ratio is applied to the
dropped bytes). Options 5 and 6 are rejected for now. Option 7's video part waits for verification on the disc.

## Consequences
- The player saves about 1.1 GB of SD space with no loss of quality. Loads should be about as fast, and gameplay
  costs up to about 10 % of one A57 core while streaming. Both figures are estimates until measured on hardware.
- A seekable read path gets a cache. Read amplification for small random reads is bounded by the block size (128
  KiB), or 64 KiB if hardware numbers argue for it, since the ratio difference is under 0.5 %.
- New dependency: libzstd for the decoder on the console and for the encoder on the PC. On the PC, the
  Python 3.14 standard library has `compression.zstd`
  ([PEP 784](https://peps.python.org/pep-0784/)), and the `zstandard` package (BSD-3-Clause) is the fallback for
  older Pythons. `tools/ngb doctor` has to report which one is present.
- **Legal (working assumption, not legal advice, lawyer review owed).** Compressing, deduplicating or omitting files
  of the player's own dump, on the player's own machine, for the player's own console, is the same act as the
  existing `copy` mode with a different storage format. Nothing is distributed, and no game bytes, names or per-file
  data enter the repository. Only the aggregate figures above do, and they are facts about sizes, in line with the
  Q2 working assumption in `docs/OPEN_QUESTIONS.md`.
- `tools/ngbtool/build.py` is owned by the M3 work at the time of writing. Wiring the new mode into the stage is
  therefore a follow-up, not part of this ADR.

### Follow-up implementation tasks
- **F1, packer.** `tools/ngbtool/ngbz.py`, a standalone module that defines the container format (magic, version,
  codec, block size, original size, block index with per-block flags and checksum) and has a writer and a reader. It
  comes with synthetic-data tests: random, zero and incompressible blocks, sizes 0, 1, exactly one block, one block
  plus 1, and duplicates. Then wire `--game-files compress` and `--compress-codec zstd|lz4` into `package.py` and
  `build.py` with the build-driver owner, and add a doctor check for the zstd encoder.
- **F2, runtime.** `CompressedVfs`, an `IVfs` decorator (`src/kshim/` or `src/platform/`):
  - `stat` and `size` report the original size;
  - `read` decodes the blocks it touches into an LRU cache;
  - the game tree stays read-only;
  - a checksum failure returns `VfsError::Io` and is logged.

  Host tests run against `MemVfs` with containers built by the test, including reads that span blocks, end at EOF or
  cover the whole file. The libzstd decoder is vendored or taken from the portlib and recorded in ATTRIBUTION.md.
- **F3, measurement.** Add a decompression benchmark to ngb-diag that uses synthetic data generated on the device
  (zstd 19 and LZ4, 128 KiB blocks, 1 and 2 threads). It replaces the A57 estimate above, and the default mode is
  decided from it.
- **F4, optional drops, on the disc.** Verify which files the game opens under each language setting before
  offering the non-essential video drop. Record the result as aggregates only.

## Console package (2026-12-16)

Founder request, recorded as PKG-1 (DECISIONS_LOG.md): the console package written by `ngb install` and
`ngb package --package-dir` (tools/ngbtool/install.py, `package.assemble_console`) packs `game/` with zpack **by
default**; `--no-compress` copies. The build's own `dist/` keeps `copy` as its default (ZPACK-1 is unchanged there).
Two guards: the packer compresses only when the `.nro` carries the marker `NGB-ZPACK-READER v1` (the game build links
ZpackVfs and switch-libzstd, PR #111), and falls back to plain copies with a warning otherwise; and `default.xbe` is
always stored as it is, because the boot loader and the save-path setup read it outside the VFS. The console decode
cost (F3) is still unmeasured; the package states it uses zpack in `INSTALL.txt` and `MANIFEST.json`, so a console
report can tell the two cases apart.

## Container format (version 1)
Implemented in R-01. The writer is `tools/ngbtool/zpack.py`. The runtime reader is `ZpackVfs`
(`src/kshim/zpack_vfs.{hpp,cpp}`). A test-only writer lives in `tests/kshim/zpack_writer.hpp`. Each game file becomes
one container under **the same name**, so the path mapping does not change. All integers are little-endian.

| Offset | Size | Field | Value |
|---:|---:|---|---|
| 0 | 4 | magic | `NGBZ` |
| 4 | 2 | version | 1 |
| 6 | 2 | header size | 96 |
| 8 | 1 | codec | 1 = zstd (0 and 2 are reserved for "none" and LZ4) |
| 9 | 1 | block shift | 17 (128 KiB); 12..24 accepted |
| 10 | 2 | flags | 0 |
| 12 | 4 | block count | ceil(original size / block size) |
| 16 | 8 | original size | bytes |
| 24 | 8 | data offset | at least 96 + 16 x block count |
| 32 | 32 | SHA-256 | of the whole original file (checked by `zpack verify`; the runtime relies on the per-block CRCs) |
| 64 | 4 | table CRC-32 | of the block table |
| 68 | 24 | reserved | zero |
| 92 | 4 | header CRC-32 | of bytes 0..91 |

The block table follows at offset 96, with 16 bytes per block: u64 offset of the stored block in the container, u32
stored length (bit 31 set means stored raw), and u32 CRC-32 (IEEE, as in zlib) of the decoded block. A zstd block is
one complete zstd frame (no frame checksum) that decodes on its own. A block is stored as zstd only if that saves at
least 3 %; otherwise it is stored raw. Identical blocks within one file share one stored copy, because two table
entries may hold the same offset.

The reader refuses a container, with `VfsError::Io` and a Diag error naming the file, if any of these hold:
- the magic, version, codec, flags or reserved bytes are wrong, or either CRC fails;
- the block count does not match the size;
- an entry lies outside the file;
- a raw block's length differs from the block size, or a zstd block is not shorter than it.

Reads also fail if:
- the stored bytes come back short (for example, the file shrank after open);
- the frame does not decode to exactly the block size into a buffer of exactly that size;
- the CRC differs.

It never reads past the end of the container and never writes past the caller's buffer. A file under the game prefix
that does not start with the magic is passed through unchanged, so a mixed tree works. A file that starts with the
magic but fails validation is never served raw.

Choices taken under the standing policy (ZPACK-1, `docs/DECISIONS_LOG.md`):
- **CRC-32 instead of xxHash64.** It is in the Python standard library (`zlib.crc32`), and it is a single A64
  instruction per 8 bytes (`CRC32X`, the zlib polynomial) on the A57 and the M1. Being per block, it catches corruption
  and decoder faults. It is not a defence against a deliberately crafted file, which the player's own SD card does not
  need.
- **Module name** `zpack.py` (the task name) rather than `ngbz.py`. The magic stays `NGBZ`.
- **No standalone command line.** `zpack.py` is a library. Packing is reached only through `ngb build` or
  `ngb package --game-files compress`, whose input and output folders are already validated (outside the
  repository). In the virtualenv fallback, the child process imports the module and receives no arguments.
- **No cross-file deduplication.** The ADR measured about 0.02 GB of duplicate files. Deduplicating them would need
  links, which FAT32 lacks, or an index file. It is left for later.
- **Encoder dependency.** The encoders are tried in this order: `compression.zstd` (Python 3.14+), then `zstandard`,
  then the `zstd` command line tool. If none is present, a virtualenv is made at `<cache>/venv/zpack-<digest>/` from
  `deps/zpack-requirements.txt` (zstandard 0.25.0, all 98 wheel SHA-256s, `--require-hashes --only-binary=:all:`).
  This is the same pattern as `deps/toolkit-requirements.txt`, but kept as a separate file and virtualenv: the
  package stage runs in `ngb`'s own Python, not in the toolkit's, and the toolkit virtualenv is keyed to a toolkit
  commit.

### Runtime layer
`ZpackVfs` is an `IVfs` decorator. On the console it sits between the kernel file layer and `PosixVfs`, and only
files under the configured prefixes (the read-only game tree) are inspected:
- `stat`, `list_dir` and `size` report the original size;
- containers are read-only (`ReadOnly` for write, truncate and open-for-write);
- reads decode only the blocks they touch;
- a read that covers a whole block decodes straight into the caller's buffer;
- other reads go through an LRU cache shared by all handles (8 blocks, 1 MiB, by default), keyed per path, so the
  cache survives a close and reopen;
- one mutex serialises the decorator, and one `ZSTD_DCtx` is reused.

The decoder is libzstd:
- on the console, devkitPro's portlib **switch-libzstd 1.5.7-1**. It is present in the pinned image
  `devkitpro/devkita64:20260219` (digest `sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282`),
  with `include/zstd.h`, `lib/libzstd.a` and `licenses/switch-libzstd/{LICENSE,COPYING}`;
- on the host, the system libzstd.

Host build: `make -C src/kshim test` and CMake build `test_zpack_vfs` only when `zstd.h` is found. Otherwise the
suite prints SKIPPED, so CI images without libzstd-dev stay green.

### Measured (R-01, host proxy)
- **Decode microbench**, `tests/kshim/bench_zpack.cpp`. It uses 64 MiB of synthetic mixed data at zstd 19, a ratio
  of 0.490, single-threaded, best of 5, in MB/s of output:

  | Read pattern | M1 P-core | M1 E-core (`taskpolicy -c background`) | **A57 @ 1020 MHz proxy** (0.3 x E-core, as above) |
  |---|---:|---:|---:|
  | Sequential 128 KiB reads (direct decode) | 1000 | 342 | ~100 |
  | Sequential 4 KiB reads (block cache) | 975 | 262 | ~80 |
  | Random 4 KiB reads (cache mostly misses) | 32 | 8 | ~2.5 |

  Sequential rates agree with the earlier estimate. Random small reads pay the full 128 KiB decode each time (32x
  amplification). Random 4 KiB reads therefore decode a full 128 KiB block each, about 2.5 MB/s on the proxy, so a
  smaller block size or a larger decoded-block cache is a follow-up that waits for the console measurement (F3).
  **This is a proxy. Hardware numbers come from F3.**
- **Link check.** `zpack_vfs.cpp` was compiled with the Makefile's `ARCH` flags in the pinned image, and a test
  program was linked against `-lzstd -lnx` (`ZSTD_decompressDCtx` resolved from the portlib).
- **Founder's disc.** The local pack, run with Python 3.14 `compression.zstd`, level 19, 128 KiB blocks, on an M1 with
  8 threads, produced the totals below (local only, no per-file data):
  - 249 files, **6.34 GB to 5.28 GB** (6,336,512,060 to 5,284,913,942 bytes; -1.05 GB, -16.6 %), as predicted;
  - **170 s** wall time;
  - round trip spot check: 14 files (12 sampled with a fixed seed plus the 2 largest) decoded with SHA-256 equal to
    the originals, and 280 random-offset reads equal.
