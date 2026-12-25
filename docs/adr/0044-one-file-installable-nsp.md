# ADR 0044: One-file installable NSP (launcher and private all-in-one)

- Status: Proposed (2026-12-19). Research only; nothing is built or published. Needs the founder's go.
- Date: 2026-12-19
- Deciders: orchestrator for the founder (low-priority NSP track)
- Related: DECISIONS_LOG FWD-1/FWD-2 (the dropped forwarder, `tools/ngbtool/forwarder.py`), ADR 0036 (console memory
  layout), `docs/LEGAL.md`. Labels as in ADR 0021: (H) host-measured, (E) estimate, (U) unverified.

## Context

The founder wants one file to install on any CFW console with signature patches (sigpatches), with the game data in it.
Today: an NRO under hbmenu plus 4.7 GB of data on the SD card. The forwarder (FWD-1) only launched the NRO and was
dropped (FWD-2), but its code already has the hard parts: a pinned hacBrewPack v3.05 built from source (never
vendored), `find_keys` (prod.keys read in place, never copied or logged), a deterministic title ID, a NACP writer and
icon checks. A forwarder is the wrong base here: it loads an NRO from `sdmc:`, so it cannot carry game data.

## Decision (proposed)

1. **Real title, not a forwarder: build the game as an NSO.** Add a devkitPro `elf2nso` + `npdm` step next to the NRO
   (same ELF, same libnx; libnx runs unchanged outside hbloader). hacBrewPack wraps `exefs/main` + `main.npdm`,
   `control/` (NACP + icon) and optional `romfs/` into fake-signed NCAs, ticketless; the install needs only
   sigpatches. Built once on the Mac with `~/ngb-local/keys/prod.keys`; the path is passed as a file, read in place by
   hacBrewPack. Keys are never copied, committed, uploaded, logged or echoed. hacBrewPack is a C build from source
   (needs a C compiler and OpenSSL-free build, it bundles mbedtls); building on macOS arm64 is (U), fallback is the
   Linux docker image already used for the Switch build.
2. **Two outputs.** (a) Public launcher NSP: NSO + icon + NACP, no game data, reads `sdmc:/switch/ngb-switch/game`.
   (b) Private all-in-one NSP: the same plus game data in RomFS; local only, never published, never in the repo or CI.
   Publishing (a) stays the founder's explicit go.
3. **RomFS reader (separate PR, game-data path, not merged without the supervisor).** The reader is the
   `ArchiveVfs(posix, root + "/game")` construction and the `root + "/game/..."` opens in `src/recomp_rt/rt_boot.cpp`
   (`read_game_file_head`, first-boot check, archive open), `src/switch/boot/boot_runtime.cpp` (`xbe_path`). Plan: one
   `game_root()` helper that returns `romfs:` when `romfsInit()` succeeds and `romfs:/default.xbe` or
   `romfs:/game.zpk.000` exists, else `<root>/game`. Saves, logs, cache, settings and `ngb-env.txt` stay on
   `sdmc:/switch/ngb-switch`. Zpack stays read-only, so RomFS fits. Default (no romfs) is unchanged.
4. **Size and FAT32.** The data is about 4.7 GB, over the 4 GiB FAT32 file limit. Options: (i) exFAT SD (single NSP, no
   split); (ii) split NSP: a folder `ngb-switch.nsp/` with parts `00`, `01` (archive bit set on the folder; produced by
   splitting the finished NSP at 4 GiB minus one byte, e.g. with the NSP split tool of the user's choice). Installer
   notes (U, test on the console): DBI reads split folders and exFAT; Tinfoil reads both; Awoo Installer reads both
   via USB or SD. No NSZ/XCZ: RomFS of zpack data is already compressed, NSZ gains nothing and needs more installer
   support. Ship the split form with INSTALL.txt text saying "use exFAT, or the folder".
5. **Throughput and memory.** RomFS reads go through the FS service to an NCA on the SD (or NAND): same bus as
   sdmc, plus AES-CTR decrypt on the CPU/SE and hash-tree checks (E: 10-30 % slower than raw sdmc reads, a few
   tens of MB/s lower at worst); a zpack random-read pattern with `ArchiveVfs` caching should hide it (U, measure with
   `diag` read timings on the console). Memory: a title launched from the home menu is an Application, with the full
   application pool, the same as hbmenu opened through a game (title-override). rc7 assumes that (USER_GUIDE says
   "application mode, not Album"). The `diag_report` `launch_mode` field already reports `application`.
   Relaunch (#218, `src/switch/boot/relaunch.hpp`): as a title there is no hbloader next-load, so
   `envHasNextLoad()` is false and the existing fallback applies (the same path used by a forwarder or emulator). The
   first-boot notice must say "close and start again" in that case; check it in the reader PR.
6. **Title ID and NACP.** `0x01` + 11 hex digits of sha256("ngb-switch-title:v1") + `000`, in the homebrew application
   range 0x0100.. - 0x01ff..; the forwarder used 0x05... A collision check against the known homebrew list (hbmenu
   and common forwarders use 0x0100000000...0 to 0x01ff...; checked by script against a pinned list) is part of the
   verify step. NACP: name, author, `0.9.0-rcN` from `VERSION`, all 16 languages filled identically; icon from
   `~/ngb-local/art/user/icon.jpg` as a 256x256 JPEG (reuse `check_icon`/`pick_icon`).
7. **Interface.** `ngb package --nsp [--with-game-data]` (reusing `forwarder.py` pack/keys helpers) writes
   `ngb-switch-launcher.nsp` or `ngb-switch-all-in-one.nsp` into the package dir; `--verify` lists the structure with
   `nstool`/`hactool` (PFS0 files, NCA types, title ID) without echoing keys. INSTALL.txt gets a section "Install as
   a title" (sigpatches, exFAT or split folder, stay offline or use emuMMC, a title can be flagged online).
8. **Guards (done with this ADR).** `.gitignore` gains `keys/` (`*.keys`, `*.nsp`, `*.nca` were already there) and the
   no-game-data guard blocks a `keys/` directory (`*.nsp`, `*.nca`, `*.keys` were already blocked).

## CI testing

Without keys: the NSO build (needs devkitPro image), npdm/NACP/icon bytes, the title ID and range, the romfs file
list and the split math, the argument handling and the "never echo keys" tests with a dummy path, a fake hacBrewPack
that records its argv. With a dummy random `prod.keys`: hacBrewPack may run up to key-check and fail, so only that
the failure is reported cleanly. Cannot be tested without the founder's real keys: that NCAs are valid, install on a
console, boot, and the RomFS read speed. Those need one console run by the founder.

## Consequences

Feasible, medium effort. Blockers: the founder's `prod.keys` at `~/ngb-local/keys/prod.keys` (absent), hacBrewPack
on macOS arm64, FAT32 split, one console test. The reader change is a game-data path and goes to its own PR.

## Amendment (RC13, 2026-12-25): cache files and test inputs in the RomFS

A test build installs as one NSP, with nothing copied to the SD card.
- **Cache files.** `make-title-nsp --game-dir` puts the package's `cache/` files beside the game folder into
  `romfs:/ngb/`: `shader-recipes.bin`, `pipeline-seed.bin` and, new, the deko3d `combiner-pack-dk.bin` (only with at
  least one program). The game reads each from `sdmc:/switch/ngb-switch/cache` first, then from `romfs:/ngb/`
  (src/switch/boot).
- **Test inputs.** `--test-dir <local folder>` (needs `--game-dir`) places test inputs in `romfs:/ngb/test/`, in a fixed
  layout (`titlensp.TEST_LAYOUT`):
  - `route.txt` (required): the self-test route;
  - `captures/<name>.ngbcap`, each with its `<name>.ngbcap.ref.pam` (optional);
  - `defaults.txt` (optional): ngb-env.txt lines the test build starts with.
  Anything else, a symlink, or a capture without its reference is an error.
- These inputs are game-derived. The folder is local; it is never in the repository or in CI. Reading `romfs:/ngb/test/`
  at run time is the game side's job (the self-test session and the in-game Lab actions).
