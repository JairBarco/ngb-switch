# ADR 0032: Installed size study, round 2 (measurements; no format change)

- Status: Proposed (2026-12-16). Research only: this ADR changes no code and no format. The design choice and the
  implementation come after review.
- Date: 2026-12-16
- Deciders: founder (reviews); measured by switch-platform-engineer under the standing founder policy (AGENTS.md).

## Context
The console package stores the 6.34 GB disc (249 files) as zpack v1 containers (ADR 0020: per file, 128 KiB blocks,
zstd 19, raw if it saves less than 3 %), 5.29 GB in total. Question: how much smaller can it get **without changing
content or behaviour**, and what would the lossy options buy? Everything below was measured on the founder's local
extraction, on an Apple M1, with scratch under `~/ngb-local/size-study/` (deleted afterwards). Only aggregates are
recorded here: no names, paths, offsets or per-file hashes (`scripts/check-no-game-data.sh` stays green).

## 1. Where the bytes are (stored = zpack v1 equivalent: independent 128 KiB blocks, zstd 19, 3 % raw rule)
| Category | Files | Original MB | Stored MB | Ratio | Share of stored |
|---|---:|---:|---:|---:|---:|
| Movies, MPEG-1 video 720x480 at 10.8 to 16.6 Mbit/s plus 1 to 3 CRI ADX audio streams (Sofdec PS) | 26 | 4530 | 4174 | 0.921 | 79.0 % |
| Archives (AFS) | 206 | 1683 | 1017 | 0.604 | 19.2 % |
| Executables | 5 | 72 | 61 | 0.849 | 1.2 % |
| Fonts | 2 | 47 | 29 | 0.627 | 0.6 % |
| Movie-class audio file, resource packs, wave bank, other | 10 | 5 | 3 | 0.5 | < 0.1 % |
| **Total** | **249** | **6337** | **5284** | **0.834** | |

By folder: `movie/` 4533 MB to 4176; game root 1755 to 1078; `Media/` 49 to 30.

Contents of the AFS archives, classified by the first bytes of each entry (aggregate by type):
| Entry type (by header) | Entries | Original MB | Stored MB | Ratio |
|---|---:|---:|---:|---:|
| Model/animation data (`KMD` magic) | 724 | 788 | 399 | 0.51 |
| ADX audio (CRI ADPCM, 4-bit, 44.1 kHz, header `80 00`) | 419 | 504 | 448 | **0.89** |
| Xbox resource packs (`XPR0`: textures and vertex data) | 681 | 168 | 86 | 0.51 |
| Character data (`chr_`) | 400 | 124 | 38 | 0.31 |
| Story/script data (`stry`) | 326 | 37 | 5 | 0.14 |
| Other | 1205 | 58 | 40 | 0.70 |

**Poor compressors (already compressed media):** movies (MPEG-1 entropy-coded video plus ADX, 0.92) and ADX audio
(0.89). Together 4.6 GB of the 5.28 GB stored. 3254 blocks (426 MB, 8.8 %) fall back to raw. The texture format mix
(DXT or not) inside `XPR0` was **not** measured (no parser written; the 0.51 ratio says a large part is not
DXT-dense). Zero bytes total 430 MB (6.8 %), almost all inside blocks zstd already collapses; only 5 blocks (0.65 MB)
are entirely zero, so padding is not a win. Container overhead (96 B header, 16 B per block) is about 0.8 MB.

## 2. Duplicates
| Test | Result |
|---|---|
| Whole-file duplicates | 1 pair, 23 MB (already in ADR 0020) |
| Identical 128 KiB blocks across files, block-aligned | 960 blocks, 126 MB raw (88 MB stored), mostly the movie pairs below |
| Identical 4 KiB chunks across files, any alignment (non-zero) | 680 MB raw: movies 530, archives 121, fonts 24, executables 5 |
| Identical AFS entries across archives | 28.7 MB (model data 22, rest small) |
| Movies at 2 KiB granularity | **3 files are 97 to 98 % identical to another movie** (556 MB), the others 0 % |

The 3 movie pairs are language variants: the video stream is bit-identical (checked by stream hash on one pair; chunk
match on all three) and only the audio differs. Audio packs sit between video packs, so no 128 KiB block is
identical: block-level dedupe finds only 11 to 15 % of them, but a **per-block delta against the same-index block of
the base movie** (zstd with the base block as a raw-content dictionary) shrinks the three files from 515.7 MB
(zstd 19 alone) to **12.5 MB** (measured on the full files; every block falls back to plain zstd if the delta is not
smaller).

## 3. zstd tuning
Sample: 48 MiB per class (48 runs of 1 MiB from different files), five classes. Ratio = stored/original with the
3 % raw rule; "All" is the sample-weighted mean. Compression is independent per block unless "solid".

| Setting | movies | ADX | model | XPR0 | chr | All | vs 128K L19 |
|---|---:|---:|---:|---:|---:|---:|---:|
| L3, 128K | 0.896 | 0.889 | 0.571 | 0.635 | 0.432 | 0.685 | +11 % |
| L9, 128K | 0.882 | 0.886 | 0.529 | 0.594 | 0.420 | 0.662 | +7 % |
| **L19, 128K (today)** | 0.875 | 0.882 | 0.495 | 0.526 | 0.310 | 0.617 | 0 |
| L22 ultra, 128K | 0.875 | 0.882 | 0.495 | 0.525 | 0.310 | 0.617 | 0 |
| L19, 16K / 32K / 64K | 0.894 / 0.886 / 0.880 | 0.887 / 0.885 / 0.884 | 0.538 / 0.523 / 0.510 | 0.546 / 0.547 / 0.548 | 0.327 / 0.322 / 0.317 | 0.639 / 0.633 / 0.628 | +4 / +3 / +2 % |
| L19, 256K | 0.871 | 0.881 | 0.486 | 0.524 | 0.304 | 0.613 | -0.6 % |
| L19 or L22, 1 MiB | 0.865 | 0.880 | 0.473 | 0.506 | 0.297 | 0.604 | -2.1 % |
| Trained dictionary 64K / 256K / 1 MiB (held-out blocks) | 0.855 / 0.852 / 0.845 (base 0.860) | 0.885 / 0.886 / 0.886 (base 0.884) | 0.494 / 0.492 / 0.491 (base 0.488) | 0.516 / 0.514 (base 0.517) | 0.305 / 0.303 (base 0.308) | n/a | within +-1 %, movies -1.7 % (confounded, see below) |
| Byte shuffle 2 / 4 / 8 / 16 before zstd | 0.901 to 0.914 | 0.886 to 0.893 | 0.550 to 0.632 | 0.559 to 0.639 | 0.299 / 0.261 / 0.282 / 0.300 | 0.639 to 0.675 | worse, except `chr_` -16 % (6 MB) |
| Solid, `--long` window 27 or 31, L19 or L22 | 0.73 (confounded) | 0.882 | 0.430 | 0.434 | 0.270 | 0.549 | upper bound only |

Reading: level 22 and `--long` windows buy nothing for independent blocks (a 128 KiB frame never sees farther than
128 KiB, and 27 and 31 gave identical output). Block size gives 2 % at 1 MiB. Dictionaries and shuffles do nothing
useful. The solid column is the cross-run redundancy ceiling; it is inflated by the duplicates of section 2 (the movie
sample contains the pair files), so it is not a block-size result. The movie dictionary gain is likely the same
effect and is **not trusted**.

### Decode speed (single thread, MB/s of output; raw blocks included as stored)
Method as ADR 0020 and `docs/perf`: P-core is the M1 performance core; "E-core" is `taskpolicy -c background`
(Icestorm, 2.06 GHz max), and the Cortex-A57 at 1020 MHz is estimated as 0.3 x E-core (**a proxy, not hardware**; the
CI job "perf g0 (proxy, arm64)" measures different code and is not used for zstd). Best of 3.

| Setting | P-core (movies / model / ADX) | E-core | **A57 estimate** | Worst block, E-core | Worst block, A57 est. |
|---|---|---:|---:|---:|---:|
| L3, 128K | 1158 / 1145 / 1129 | 526 / 553 / 540 | 158 / 166 / 162 | 0.7 ms | 2.3 ms |
| L9, 128K | 1031 / 1036 / 1081 | 487 / 459 / 529 | 146 / 138 / 159 | 0.5 ms | 1.7 ms |
| **L19 or L22, 128K** | 809 / 770 / 931 | 363 / 363 / 436 | **109 / 109 / 131** | 0.6 to 1.5 ms (one 3.3 ms outlier) | 2 to 5 ms (11 ms) |
| L19, 64K | 887 / 822 / 946 | 419 / 393 / 465 | 126 / 118 / 139 | 0.5 ms | 1.5 ms |
| L19, 256K | 784 / 773 / 934 | 377 / 365 / 455 | 113 / 110 / 137 | 1.5 ms | 5 ms |
| L19, 1 MiB | 759 / 784 / 923 | 337 / 379 / 458 | 101 / 114 / 137 | 3.7 to 4.3 ms | 12 to 14 ms |
| Dictionary (any size) | same as L19 | same | same | | |
| Delta block (base as dictionary) | about 15 000 | n/a | n/a | | |

Decode speed depends on the stream, not on the level (L19 and L22 decode alike), so tuning the build side is free for
the console. Hitch analysis against `docs/architecture/IO_PREFETCH.md`: decoding runs on the I/O worker (core 2,
priority below the presenter), never on the guest thread, except when a demand read beats the read-ahead. One
128 KiB block costs about 1.2 ms on an A57 (estimate); the read-ahead window of 4 to 16 blocks is 5 to 19 ms of
worker time, so a full 16-block window can span one 16.7 ms frame of an otherwise busy core, but it is not on the
guest's critical path. A 1 MiB block (up to 14 ms for one decode) would stall a demand read for nearly a frame and
multiplies read amplification by 8 for the model data, which is read at random: reject. Movie streaming needs about
2 MB/s (16.5 Mbit/s), 2 % of a core at 109 MB/s. A delta block costs one extra base-block decode (the base is
usually already in the 16 MiB cache, since the base movie is never played at the same time), so about 2.5 ms per block
at 2 MB/s: negligible.

## 4. Ranked lossless wins (stored size now 5284 MB)
| # | Win | Saves | Decode impact | Risk | Verification |
|---|---|---:|---|---|---|
| 1 | **Delta blocks against a base file** (zpack v2: a block may be a zstd frame whose dictionary is the same-index block of another file; fingerprint of 2 KiB chunks picks the base; fall back to plain per block) | **503 MB (9.5 %)** on the 3 variant movies; 12.5 MB left | one extra block decode on those 3 files only; about 2.5 ms per block, 2 MB/s | Low. Format v2 and a cross-file read path (base must stay readable: package-level, not per-file) | Round trip sha256 of every file; fuzz the base/variant selection; the read-ahead trace must show hit rate unchanged on the movie test |
| 2 | **Cross-file chunk or entry dedupe in the archives** (generalise #1: the base may be any earlier (file, block) found by a 4 KiB fingerprint) | about 50 to 70 MB (1 %; 121 MB raw is repeated, 29 MB as whole entries) | one extra decode per referenced block | Medium: more index complexity for 1 % | As #1 plus dependency-cycle check |
| 3 | Block size 256 KiB for archives and movies, or 1 MiB for movies only | 30 MB (256K) to 70 MB (1 MiB, all files) | 256K: neutral (113 MB/s); 1 MiB: 14 ms worst block | 256K low, 1 MiB high (stalls) | Read-ahead run as for #1 |
| 4 | Raw threshold 3 % to 1 % (426 MB of blocks stay raw) | at most 13 MB | Slower on those blocks | Low | Round trip |
| 5 | Trained dictionaries per class | 0 to 1 % measured, movie gain unproven | none | Low | not recommended |

Not wins: zstd 22 (0 MB), `--long` (0 MB at block level), byte shuffle (6 MB for `chr_` only), higher zstd levels.
Ceiling of #1 + #2 + #3(256K): about 580 to 600 MB, so **5.28 GB to about 4.7 GB (-11 %)**, with the decoder, the
read path and the expected frame time unchanged. Beyond that, the only large remaining block is the MPEG-1 and ADX
payload (4.6 GB stored): a bit-exact lossless recompressor for MPEG-1 video (re-coding the entropy-coded
macroblocks, as JPEG and MP3 recompressors do) might gain 10 to 20 % (**literature-style estimate, unverified, not
measured**), costs a custom decoder in the movie path, and is a research item, not a plan.

### Verification each win needs
1. **Static:** decode every container and compare its sha256 with the original (zpack already stores a SHA-256 of
   each file and a CRC-32 per block); the check runs inside `ngb build` after packing, on the player's machine.
2. **Dynamic (host harness, local only):** run `ngb-host-boot` twice from the same disc, once on the `copy` tree and
   once on the compacted layout, with the same `--input-script` (the scripts under `~/ngb-local/input*`: menu, New
   Game, skip to gameplay, walk), a fixed `--time-limit-ms`, `--frames-dir` with `--frames <every N>`, and
   `--audio-wav`. Compare the SHA-256 of every dumped frame and of the WAV between the two runs; they must be equal
   because the game is deterministic under a scripted input and a lossless layout does not change the read order or
   the data. Do the same run once per movie variant that win #1 touches (select the language through
   `--xbox-language`). The recorded I/O trace (`NGB_IO_TRACE`) is compared for the read pattern.
3. **Console:** `ngb-diag` decode MB/s and the frame-time histogram of a load screen and a movie, as F3 of ADR 0020
   requires. No hardware numbers exist yet.

## 5. Lossy options (NOT default; at most an opt-in install option, never silent)
Video, 15 s excerpts of two movies decoded from MPEG-1 to lossless and re-encoded (ffmpeg 7.1, libx264 slow, libx265
slow, SVT-AV1 preset 6); PSNR and SSIM are against the decoded MPEG-1 frames, so they measure the loss of the
re-encode only, not the original's own artefacts. Ratio = new size / MPEG-1 video size.
| Codec | Easy clip: ratio, PSNR Y, SSIM | Hard clip: ratio, PSNR Y, SSIM | 1-thread decode, 15 s clip (M1, mixed cores) |
|---|---|---|---|
| H.264 CRF 20 | 0.095, 41.7 dB, 0.987 | 0.240, 39.7 dB, 0.976 | 0.45 s / 0.82 s |
| H.264 CRF 24 | 0.059, 39.1 dB, 0.981 | 0.159, 36.8 dB, 0.965 | 0.34 s / 0.63 s |
| HEVC CRF 22 | 0.079, 43.2 dB, 0.987 | 0.190, 40.4 dB, 0.974 | 0.52 s / 0.95 s |
| HEVC CRF 26 | 0.048, 40.8 dB, 0.981 | 0.126, 37.6 dB, 0.962 | 0.39 s / 0.76 s |
| AV1 CRF 32 | 0.061, 42.7 dB, 0.982 | 0.197, 41.2 dB, 0.968 | 4.1 s / 7.1 s (software, too slow) |

Movies are 4174 MB stored (the 3 variants drop to 12 MB with win #1). Re-encoding the other 23 movies at H.264
CRF 20 (about 0.10 to 0.24, mean 0.17) would store about 0.55 to 0.7 GB instead of 3.6 GB: **-2.9 to -3.1 GB
(-55 %)**, SSIM 0.97 to 0.99. H.264 decodes 15 s in 0.45 to 0.82 s on one M1 core (about 20 to 35 times real time);
on an A57 that is roughly 6 to 10 times real time, 10 to 15 % of a core (proxy), plus a movie player that replaces
the game's statically linked Sofdec decoder (unverified), so it is game-specific work and changes the picture. AV1 is
out (software decode 4 to 7 s per 15 s on the M1).

Audio: ADX (4-bit ADPCM, 396 to 432 kbit/s) decoded and re-encoded with Opus on a 4 MB sample: 64 / 96 / 128 /
160 kbit/s give 0.16 / 0.24 / 0.32 / 0.40 of the ADX size. Waveform SNR is 10 / 13 / 16 / 17 dB, which is not a
quality measure for a perceptual codec; a listening test is required and was not done. ADX and the movie audio
streams are about 650 MB stored, so Opus 96 kbit/s would save about **0.4 to 0.5 GB** (estimate). It changes the
sample counts that loop points and stream positions rely on, so it needs engine work: opt-in at most.

Textures: not measured. `XPR0` is 168 MB original, 86 MB stored; even halving it is under 45 MB (0.8 %), so it
does not repay a per-format parser. Model data (399 MB stored) has no public format description here; a lossy
quantisation of it is game-specific and out of scope.

## 6. Decision requested and next step (Proposed)
1. Review the numbers; nothing here changes behaviour.
2. Recommended next step: an ADR 0033 and a prototype for **zpack v2 delta blocks (win #1)**, with the generalised
   reference of #2 designed in from the start (a block table entry that names a base (file, block)), measured on the
   full set, and verified by section 4. Expected 5.28 GB to about 4.7 GB.
3. Keep every lossy option out of the default. If the founder wants one, the order is video re-encode (-3 GB), then
   Opus (-0.4 GB), each as a named opt-in install option that records on the device that the install is not
   bit-exact.
4. Keep block size at 128 KiB (ADR 0020), level 19.

## Caveats
Measured on an M1, not on hardware; A57 numbers are the ADR 0020 proxy. Samples are 48 MiB per class (class results)
and the whole disc (inventory, duplicates, stored sizes). The raw-block rule, the block table and the checksums are
those of zpack v1; the stored sizes here ignore zpack's intra-file block dedupe (a few MB at most). Not legal advice:
all of this runs on the player's own dump on the player's own machine, as in ADR 0020 (lawyer review owed).
