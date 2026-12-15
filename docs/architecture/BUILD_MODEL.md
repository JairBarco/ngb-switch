# Build model: the user builds, the repository stays clean

Not legal advice. This describes the engineering model that keeps every game-derived artefact on the user's
machine. Legal doubts are listed in [ADR 0001](../adr/0001-base-strategy.md) §"Open questions" and belong in
`docs/OPEN_QUESTIONS.md` once it exists.

> **Names superseded (2026-12-15, review F28).** The tool and file names below predate [ADR 0010](../adr/0010-user-build-driver.md).
> What exists: `tools/identify.py` + `tools/editions.toml` = `tools/ngb verify-input` + [`docs/known-hashes.md`](../known-hashes.md);
> `tools/fetch-upstream.sh` + `third_party/upstream.lock` = `tools/ngb fetch-recompiler` + `deps/recompiler.lock`;
> `tools/lift.sh`, `tools/build.sh` (and the later stages) = `tools/ngb build`; `platform/` = `src/platform`.
> The model is unchanged; ADR 0010 and [USER_BUILD_FLOW.md](USER_BUILD_FLOW.md) are the current reference.

## 1. Principle

> **Inputs the user provides stay local, and outputs derived from them stay local. The repository publishes only
> code we wrote (or may redistribute), build recipes, pins and documentation.**

This is the doa3-nx model: "the .nro carries the game's own executable … so each user builds it"
([toniisound/doa3-nx](https://github.com/toniisound/doa3-nx), earlier research). Most other ports distribute it
differently:

- nfsmw-nx, mkda-nx, defjam-sw, ngbrecomp and ngbrecomp-nx ship prebuilt binaries that, by their own build
  descriptions, contain the compiled game code. That inference comes from the earlier research and is
  **unverified**: no binary was inspected.
- They use a browser installer, or manual steps, to add the user's disc files next to the binary.

We do not follow that pattern.

## 2. Inputs, intermediates, outputs

| Item | Provided by | Location (default) | In git? | Published? |
|---|---|---|---|---|
| Disc image or extracted folder with `default.xbe` | User | `~/ngb-local/disc/` (any path via `NGB_DISC=`) | Never (`.gitignore`, guard) | Never |
| Edition manifest (expected SHA-256, size, title ID per supported XBE) | Us | `tools/editions.toml` | Yes | Yes. Hashes and sizes are facts *about* a file, not the file. ngbrecomp supports USA retail, title ID `5443000D` (earlier research) |
| Pinned upstream sources (ngbrecomp, optionally ngbrecomp-nx) | Fetched from GitHub at our pinned SHAs | `~/ngb-local/upstream/<name>@<sha>/` | No. Only the lockfile `third_party/upstream.lock` is | Lockfile only |
| Our patches against *clean* upstream files | Us | `third_party/patches/<name>/*.patch` | Yes | Yes (GPL-3.0-or-later) |
| Toolchain image (devkitA64, libnx, NXVK, Python + capstone) | Docker Hub base image by digest + our Dockerfile | `docker/` | Dockerfile yes | We may publish the *image recipe*. The image itself contains no game data |
| Analysis JSON, lifted C (`gen/`, ~2.2M lines) | Generated from the user's XBE | `~/ngb-local/build/gen/` | Never | Never |
| Object files, `ngb-switch.nro` | Compiled locally | `~/ngb-local/build/out/` | Never (`*.nro` is blocked by the guard) | Never |
| Shader/pipeline caches, Mesa disk cache | Created on the console at run time | SD: `/switch/ngb-switch/cache/` | Never | Never |
| Saves, settings, logs | Console at run time | SD: `/switch/ngb-switch/{data,settings.toml,logs}` | Never | Never. Logs may be attached to issues only after removing guest memory dumps |

## 3. The user-side build, step by step

The user runs one command from a checkout of this repository:

```
tools/build.sh --disc ~/ngb-local/disc/ngb.iso      # or a folder that holds default.xbe
```

1. **Identify** (`tools/identify.py`, ours). It reads `default.xbe` from the disc path and computes its SHA-256 and
   size, then matches them against `tools/editions.toml`. It refuses unknown editions with a clear message, unless the user passes `--accept-unknown` (ADR 0010), which
   continues at the user's own risk and records the choice in `state.json`. This is
   the same idea as the defjam-sw/nfsmw-nx installers' XBE hash check (earlier research), but it runs on the
   command line and downloads nothing.
2. **Fetch upstream** (`tools/fetch-upstream.sh`, ours). It reads `third_party/upstream.lock`, which has one entry
   per upstream: `url`, `commit`, `tree_sha256` (a hash of the fetched tree, excluding `.git`).
   - It shallow-fetches each upstream at that commit into `~/ngb-local/upstream/` and verifies the hash.
   - It runs ngbrecomp's `xboxrecomp/third_party/fetch.sh` for its pinned third-party sources (volk, VMA, glslang,
     SPIRV-Reflect, stb, xxHash; per `ngb:THIRD_PARTY.md`).
3. **Patch** (`tools/apply-patches.sh`). It applies `third_party/patches/<name>/*.patch` in order, and stops on the
   first failure.
   - Patches only touch files on the **clean list**, enforced by CI (§4).
   - Changes to game-derived upstream files are made from our own code at link time instead. Options:
     - `-Wl,--wrap=sub_XXXXXXXX`, the technique ngbrecomp-nx uses (`__wrap_ngb_reg_sub_*` in
       `nx:packaging/switch/runtime/direct/disc_archives.S`);
     - adding an address to `manual_functions.json` and providing our own body;
     - a local scripted transform that runs on the user's machine and whose output is never committed.
4. **Lift** (`tools/lift.sh`). It runs the xboxrecomp pipeline as `ngb:tools/pipeline.sh` does:
   - `xbe_parser`, then `disasm --seed-functions icall_targets.json`, then `func_id`, then `abi_analysis`, then
     `recomp --all --split 250 --exclude-manual … --manual-functions …`;
   - output goes to `~/ngb-local/build/gen/`.

   The lift is cached by the XBE SHA-256 plus the upstream lock, as `nx:packaging/switch/build-runtime.sh` caches
   on `input.sha256`.
5. **Compile + link** (`docker run` with the pinned image). It runs CMake with
   `-DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake`. Inputs:
   - the lifted C;
   - the patched upstream runtime and renderer;
   - our `platform/` and `settings/`;
   - NXVK/Mesa.

   The output is `ngb-switch.nro`. Memory and parallelism are capped: ngbrecomp-nx uses `--memory=6g`, `-j2`, and
   the generated code is about 2.2M lines.
6. **Stage** (`tools/stage-sd.sh`). It writes a folder the user copies to their SD card:
   `switch/ngb-switch/{ngb-switch.nro, settings.toml (defaults)}`. Optionally it adds `disc/`, which is a copy of the
   user's own extracted files, from the user's own disc to the user's own card. This step never uploads anything.
7. **Verify** (`tools/verify-build.sh`). It checks the NRO's size and symbols (e.g. that `sub_` count matches the
   lift) and prints the build manifest: upstream SHAs, our commit, XBE hash. The manifest goes in bug reports
   instead of binaries.

Nothing in steps 1-7 writes inside the repository checkout. `tools/build.sh` refuses to run if `--out` or the
upstream dir resolves inside the repo.

### Local toolchain contract (macOS, no sudo)

The Mac setup mirrors CI's `switch-nro` job (`.github/workflows/build.yml`, image `devkitpro/devkita64:20260219@sha256:1fc388c3...`).
The image is amd64 only; on Apple Silicon it runs through Rosetta.

```
brew install cmake colima docker docker-buildx shellcheck
colima start --vm-type vz --vz-rosetta --cpu 4 --memory 6 --disk 40
scripts/switch-build-local.sh            # builds ngb-switch.nro, ngb-diag.nro, ngb-sched.nro (the bench NRO)
```

Output goes to `$NGB_SWITCH_OUT_DIR` (default `~/ngb-local/build/switch-nro`, refused if inside the repo). Measured: about 40 s
with a warm image on an M-series Mac. The script streams the source in and the NROs out as tar over stdin/stdout, because colima
shares only `$HOME` with its VM, so bind-mounting a repo on `/Volumes/...` yields an empty directory.

How the M3 `switch-build` stage finds the toolchain (stable contract, in this order):

1. `NGB_DEVKIT_DOCKER_IMAGE`: the image reference to `docker run` (default is the CI-pinned tag plus digest; the script and the
   stage must use the same default). Run with `--platform linux/amd64` (`NGB_DOCKER_PLATFORM` overrides) and `DEVKITPRO=/opt/devkitpro`
   inside, where `Switch.cmake` lives at `/opt/devkitpro/cmake/Switch.cmake`.
2. A native `DEVKITPRO` install (`doctor --stage switch` already checks it) takes precedence if present.
3. `doctor` should report docker-missing, daemon-down (`colima start`) and image-missing (`docker pull --platform linux/amd64 $NGB_DEVKIT_DOCKER_IMAGE`) separately.
4. Mount only paths under `$HOME` (colima limit), or stream via tar as `scripts/switch-build-local.sh` does.

## 4. What the repository contains, and the guards

```
ngb-switch/
├── platform/        our Horizon layer (sched, mem, fs, audio, input, display, perf)       GPL-3.0-or-later
├── settings/        schema, store, overlay menu (ADR 0002)                                 GPL-3.0-or-later
├── tools/           identify, fetch-upstream, apply-patches, lift, build, stage, verify    GPL-3.0-or-later
├── third_party/
│   ├── upstream.lock               pinned URLs + commits + tree hashes
│   └── patches/<upstream>/*.patch  diffs against clean upstream files only
├── docker/          toolchain Dockerfile (pinned devkitA64 digest, NXVK commit)
├── tests/           synthetic fixtures only (fake XBE headers built by the test, never real bytes)
├── docs/            architecture, ADRs, roadmap, attribution
└── scripts/check-no-game-data.sh   existing guard (extensions, dirs, size, XBEH magic)
```

Extra guards this model needs (owner build-ci-engineer, reviewed by legal-steward):

- **Patch lint** (`scripts/check-patches.sh`). It rejects a patch whose target file:
  - is on the upstream game-derived list: the files in OVERVIEW §3.6, `src/manual_functions.json`-listed bodies,
    any file containing `#define RECOMP_GENERATED_CODE` or a `sub_XXXXXXXX` function *definition*; or
  - would put more than N lines of context from such a file into the diff.
- **No-lifted-code lint.** It fails on any tracked file that defines `void sub_[0-9A-F]{8}(void)` bodies, or that
  contains the generator's doc-comment pattern ` * Original: 0x… - 0x… (… bytes, … insn`, which is the header
  `tools.recomp` writes (seen in `ngb:src/d3d/d3d_orig.c`).
- **Lockfile check.** Each lockfile entry must name a full 40-hex commit and a licence recorded in
  `docs/ATTRIBUTION.md`.

## 5. Why not ship a binary

- Any NRO that runs the game statically links the lifted game code and the recompiled XDK bodies. Shipping one
  redistributes a derivative of the publisher's (and Microsoft's) code.
- Other publishers removed fan recomp ports in late 2026 (Bandai Namco's DMCA notices against Tekken 6 and
  Ace Combat 6 PC ports: [Automaton](https://automaton-media.com/en/news/tekken-6-unofficial-pc-port-taken-down-following-request-from-bandai-namco-entertainment-creators-not-taking-any-chances/),
  [Outsider Gaming](https://outsidergaming.com/ace-combat-6-pc-port-dmca/)).
- A "runtime-only" NRO with the game code loaded at run time would need a Horizon dynamic loader for ~2.2M lines of
  compiled C. That is out of scope and does not change what ends up on the user's card. It is recorded as a rejected
  option.

## 6. GPL obligations in this model (not legal advice)

- Our repository is GPL-3.0-or-later. Code we port from MIT, BSD-3, ISC or LGPL-2.1-or-later sources keeps its
  notices (ATTRIBUTION.md, file headers).
- When a user builds an NRO for their own use and does not distribute it, GPL distribution duties do not apply to
  that private build. Whether this is the correct reading is open question Q1.
- If anyone distributes a build anyway, the GPL and LGPL require corresponding source and, for LGPL parts, the
  ability to relink. mkda-nx ships "object files and a relink script" for that reason (`mk:docs/legal.md`). That is
  one more reason not to distribute builds.
