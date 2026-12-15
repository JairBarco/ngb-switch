# ADR 0020: Installed size: local compression and packaging

- Status: Proposed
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
