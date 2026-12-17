# Recompilation pipeline

Status: design, December 2026. Owner: `recomp-engineer`. Decision record: [ADR 0005](../adr/0005-recompiler-reuse.md).
User-facing walk-through: [USER_BUILD_FLOW.md](USER_BUILD_FLOW.md). Open legal points: [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md).

This document explains how the user's own `default.xbe` becomes C that we compile for the Switch. It says which
stage runs where, what each stage reads and writes, and which files this public repository may contain. The rule
behind it all: **the repository ships tools and facts about addresses. Everything made from the game's bytes is made
on the user's machine and stays there.**

## 1. What we studied (read-only)

Repositories were shallow-cloned into a scratch directory outside the repo. Nothing was copied into this tree.

| Project | Commit read | Licence | What it is |
|---|---|---|---|
| [sp00nznet/xboxrecomp](https://github.com/sp00nznet/xboxrecomp) | `e71693bb389e604cefd2f39dc35cc18b1a8ff5c2` | MIT; the APU and NV2A register files extracted from xemu are LGPL-2.1-or-later (its `NOTICE`) | Static recompilation toolkit for original-Xbox XBEs: Python tools (parser, disassembler, lifter) and C runtime libraries (kernel, D3D8, DirectSound, APU, NV2A, input) |
| [gamboozino/ngbrecomp](https://github.com/gamboozino/ngbrecomp) | `7f884229d785780dc1ca5bd520352632ffe57b99` | GPL-3.0 (its `xboxrecomp/` subdirectory keeps xboxrecomp's MIT `LICENSE`) | Ninja Gaiden Black recompiled for PC, Steam Deck and Android. Carries a modified copy of xboxrecomp (`xboxrecomp/UPSTREAM.md`: based on upstream `1409a7d`, plus about 71 commits) |
| [aniikiki/ngbrecomp-nx](https://github.com/aniikiki/ngbrecomp-nx) (branch `nx`) | `eb138ef5b0c8c3671a969aa54be69a3836c569b5` | GPL-3.0 | Experimental Switch fork of ngbrecomp. We only looked at its `packaging/switch/` build scripts |

Background facts are taken from the prior feasibility research, with the original sources linked where they are
used. Example: `default.xbe` lifts to about 11.5k functions and 2.2M lines of C
([ngbrecomp docs/TECHNICAL.md](https://github.com/gamboozino/ngbrecomp/blob/main/docs/TECHNICAL.md)).

### 1.1 How xboxrecomp turns an XBE into C

The toolkit runs as a chain of Python modules (`tools/README.md`; Python 3.10+, the only dependency is `capstone`).

1. **XBE parsing** (`tools/xbe_parser`). Reads the image header and decodes the entry point and kernel thunk
   address. Both are XOR-obfuscated with a retail key or a debug key; the decode that lands inside the image wins.
   It also reads the certificate (title ID, region, version), the section table (56-byte headers: flags, VA,
   virtual size, raw offset, raw size, name), the library-version table (the statically linked XDK libraries and
   their build numbers, e.g. 5849), the TLS directory and the kernel thunk table. It writes
   `<stem>_analysis.json`, which later stages read the section layout from.
2. **Disassembly and function discovery** (`tools/disasm`). A linear sweep looks for prologues. Recursive descent
   then follows call and jump targets, and cross-references build a call graph. The README claims "95%+" of
   functions are found on the first pass; the rest are only reachable through indirect calls. Extra seeds
   come in with `--seed-functions <json>`. Code can also live outside `.text` (sections such as `D3D`, `DSOUND`,
   `XIPS`), and `tools/recomp/config.py` keeps lists of sections forced to code or to data.
3. **Classification and ABI recovery** (`tools/func_id`, `tools/abi_analysis`). Labels CRT, XDK, engine and game
   functions, and recovers calling conventions and parameter counts. Without this step every function falls back
   to cdecl with 0 parameters. Ghidra or IDA naming passes are optional.
4. **Lifting** (`tools/recomp`). Each x86 function becomes a `void sub_XXXXXXXX(void)` that works on a guest
   register model: thread-local globals for the integer, x87, SSE and MMX state, a simulated guest stack, and
   explicit flag computation. Jump tables become C `switch` statements. Output goes to `gen/recomp_NNNN.c` (split
   with `--split N`), plus `recomp_dispatch.c` (a VA-sorted table for binary search), `recomp_funcs.h` and
   `recomp_stubs.c`.
5. **Runtime** (C libraries, linked into the game's own executable project; `templates/new-game/`). Kernel
   services, memory layout, graphics, audio and input.

### 1.2 Kernel imports

The XBE imports kernel functions **by ordinal only**: each thunk entry is `0x80000000 | ordinal`, ending with a zero
entry (`docs/technical/kernel-replacement.md`). At start-up xboxrecomp rewrites every function slot to a
synthetic VA, `0xFE000000 + 4*slot`. Data exports get the address of an emulated data object instead. The
README says "all 371 ordinals routed: 347 bridge functions + 24 data exports". Ordinal-to-name tables come from
Microsoft's kernel symbols, so we do not reproduce one. Our parser reports ordinals only, and names come from the
pinned toolkit at run time.

### 1.3 Indirect calls and jumps (the hard part)

Source: `docs/technical/indirect-calls.md`. In the lifted code, every `call reg`, `call [mem]` or vtable dispatch
becomes `RECOMP_ICALL(va)`, which tries three tiers:

1. `recomp_lookup_manual(va)`: hand-written overrides;
2. `recomp_lookup(va)`: the generated dispatch table;
3. `recomp_lookup_kernel(va)`: the kernel bridge (synthetic VAs).

An unknown target is logged, and its stack is cleaned up (with `RECOMP_ICALL_SAFE` for exact cleanup). VAs outside
the code and thunk ranges are rejected early as garbage pointers. `RECOMP_ITAIL` handles indirect tail jumps.

**Missing targets are found with a feedback loop.** ngbrecomp's `tools/feedback.sh` builds with
`-DNGB_ICALL_FEEDBACK=ON`, runs the game, and merges every indirect target it actually reached into
`src/icall_targets.json`. It then re-runs the pipeline with that file as `--seed-functions`. The database grows
with each pass, and it is **a list of addresses, flags and a source tag**, with no code in it.

### 1.4 Self-modifying and runtime-generated code

xboxrecomp assumes static code: "Self-modifying code — not supported" (`tools/README.md`). For NG Black this
matters in three places, all **unverified until we run the pipeline on the founder's disc**:

- The **arcade Ninja Gaiden** is a separate XBE (`NinjaTrilogy.xbe`, or `NinjaTomoe.xbe` for Japanese) that the
  game reboots into with `XLaunchNewImage`. ngbrecomp lifts it as a second program with its own seeds (its
  `docs/TECHNICAL.md` describes it as "a 68000 emulator written in x86"). We plan for one pipeline run per XBE.
- **dsstdfx**, the DirectSound effects image, is DSP code that "the library decrypts as it loads it"
  (ngbrecomp `docs/TECHNICAL.md`). It is APU DSP code, not x86, so the lifter treats it as data.
- If anything else copies code into RAM and jumps to it, the ICALL tiers log it as an unknown VA. The remedy is a
  hand-written replacement, never runtime code generation. Mapping executable memory at run time on Horizon is believed to be
  restricted for homebrew (*unverified here*; switch-platform-engineer to confirm).

### 1.5 Hooks and patches (per-game knowledge)

ngbrecomp keeps game-specific knowledge in these files:

| File | Content | Kind |
|---|---|---|
| `src/icall_targets.json` | `{start, flags, seen, source}` per indirect target | addresses |
| `src/manual_functions.json` | VAs whose generated body is skipped because a hand-written one replaces it | addresses |
| `tools/d3d_symbols.txt`, `tools/dsound_symbols*.txt` | `XDKLib__FunctionName = 0xVA`, names from [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase) | names and addresses |
| `src/recomp_manual.c` | `recomp_lookup_manual()` switch: VA to host function | our code plus addresses |
| `src/d3d/d3d_hooks.c`, `src/audio/dsound_hooks.c` | generated wrappers: `sub_<VA>` calls a hook and falls back to the lifted body | code generated by `tools/take_d3d.py` |
| `src/d3d/d3d_orig.c` (13,850 lines), `src/audio/dsound_orig*.c` | **the lifted bodies of the XDK's Direct3D and DirectSound functions**, moved out of `gen/` by `take_d3d.py` / `take_dsound.py` and committed | **lifted code** |
| functions moved by `tools/take_function.py` into hand-written sources | lifted bodies, then edited by hand | **lifted code, modified** |
| `packaging/d3d-seed.bin`, `packaging/shader-seed` | shader and pipeline caches recorded while playing | **derived from the game's shaders** |

The last three rows are where ngbrecomp's practice differs from our guardrails. Our version of each row is in
section 4.

## 2. Our pipeline: stages, inputs and outputs

Everything under `$NGB_LOCAL` (default `~/ngb-local/`) is local to the user and never inside a git work tree. The
tool warns when an input is inside one. The work directory is keyed by the verified XBE's SHA-256 prefix, so two
regions never mix.

| # | Stage | Tool | Inputs | Outputs (all local) | Status |
|---|---|---|---|---|---|
| 0 | Toolchain check | `tools/ngb doctor` | PATH, `DEVKITPRO` | report, exit code | **implemented** |
| 1 | Provide input | user | own disc image or extracted folder | path argument | user action |
| 2 | Verify | `tools/ngb verify-input` | `default.xbe`, `docs/known-hashes.md` | verdict: whole-file and sections SHA-256 | **implemented** (hash rows are TODO: founder to supply) |
| 3 | Extract | `ngb extract` (pure-Python XDVDFS reader, ADR 0010) | disc image | `<out>/game_files/` | **implemented** |
| 4 | Fetch recompiler | `ngb fetch-recompiler` | `deps/recompiler.lock` (URL, commit, tarball and tree SHA-256, subdir) | `$NGB_LOCAL/cache/recompiler/<source>@<commit>/` (venv: with stage 6) | **implemented** |
| 5 | Parse | our parser now (`analysis/xbe_summary.json`); toolkit `tools.xbe_parser` with stage 6 | `default.xbe` | `analysis/` | **implemented** (ours); toolkit `xbe_parser` runs in stage 6 |
| 6 | Discover functions | toolkit `tools.disasm`, `func_id`, `abi_analysis` (after `ngb lint-annotations` on the seeds) | XBE, analysis JSON, **our seeds** (`annotations/<id>/icall_targets.json`, `functions.json`) | `analysis/` JSON | **implemented** (`tools/ngbtool/toolkit.py`; real run on the founder's disc, counts only in the M3 PR). A second disasm pass seeds every vtable start `func_id` found that disasm missed and that follows int3 padding (`toolkit.vtable_padding_seeds`), and every entry after int3 padding of a table called as `call [reg*4 + table]` (`toolkit.call_table_seeds`, an opcode handler or callback table, whether or not func_id calls it a vtable): a function reached only through such a slot otherwise has no lifted body, and each call to it is an icall miss that returns 0 |
| 7 | Lift | toolkit `tools.recomp --all --split N --manual-functions` | XBE, analysis, **our** `manual_functions.json` | `gen/recomp_*.c`, dispatch, headers | **implemented** (`--split 250`) |
| 8 | Local hook split | `ngb build` stage `apply-annotations` (`tools/ngbtool/hooksplit.py`; same idea as `take_d3d.py`) | `gen/`, **our** `hooks.json`, `manual_functions.json`, `patches.json` (`call-hook-at-entry` only) | `gen/hooks_orig.c` (lifted fallback bodies), `gen/hooks_table.c` (wrappers keeping the lifted symbol); MMIO classification (`tools/ngbtool/mmioclassify.py`, ADR 0021 PERF-11): device-register accesses rewritten to call the device bus without a fault (`NGB_MMIO_CLASSIFY`, `NGB_MMIO_SITES`) | **implemented** (real run: 11,550 functions indexed, no annotation set yet) |
| 8a | Devirtualise indirect calls | `ngb build` stage `devirtualise` (`tools/ngbtool/devirt.py`, ADR 0030 item d) | `gen/` after stage 8; optional `NGB_ICALL_SITES` (target sets from `ngb icall-sites`, local) | `gen-devirt/`: every indirect call and indirect tail jump gets the recording hook `NGB_ICALL_SITE`; sites with at most 4 recorded translated targets (`NGB_DEVIRT_MAX_ARITY`) get guarded direct arms in front of the unchanged generic dispatch, so an unseen target is slow, never wrong (`NGB_DEVIRT=on\|off`, PERF-16; `NGB_DEVIRT_POLY=top` also arms the hottest targets of a polymorphic site when they carry at least half its calls) | **implemented** |
| 8b | Register promotion | `ngb build` stage `promote-registers` (`tools/ngbtool/regpromote.py`, ADR 0030 item 5) | `gen/` after stage 8 | `gen-promoted/`: guest GPRs, XMM and MMX registers as function locals (XMM as NEON vectors; MMX helpers register-free since VERSION 4, [MOVIE_DECODE.md](../perf/MOVIE_DECODE.md)), published to and reloaded from the register block around calls and other sync points; the lift itself is not edited (`NGB_REGPROMOTE=on\|all\|gpr\|off`, PERF-15) | **implemented** (real run: 11,347 of 11,558 functions promoted) |
| 9 | Host build (bring-up) | CMake with clang | `gen/`, toolkit runtime, our `src/` | Linux/macOS binary for debugging | planned |
| 10 | Switch build | `tools/ngbtool/switchbuild.py`: the repo Makefile staged under `<out>/build/tree/`, run with native devkitPro, `NGB_SWITCH_BUILD_WRAPPER` or the pinned Docker image | same, plus the Switch platform layer | `.elf`, then `elf2nro` + `nacptool` to `.nro` | **implemented**: `make APP=ngb-switch NGB_GEN_DIR=…` compiles `gen/` (`-O2 -fno-strict-aliasing -fwrapv`) and links it with `src/recomp_rt` (our runtime for the lifted code, kernel calls bound to `src/kshim`) and the rest of `src/` ([ADR 0022](../adr/0022-m3-link-runtime.md)); exit 7 with no toolchain |
| 11 | Package | `ngb package` | `.nro`, user's `game_files/` | `<out>/dist/sd/switch/ngb-switch/` folder to copy to SD | **implemented** |
| 12 | Feedback (developers) | instrumented build | runtime ICALL dump | new addresses for `annotations/<id>/icall_targets.json`, reviewed and then committed | planned; the player-side half (per-site target sets for stage 8a, never committed) is `ngb icall-sites` |

**Devirtualisation (stage 8a) in practice (ADR 0030 item d, PERF-16).** The stage is on by default (`NGB_DEVIRT=on`) and is
safe to leave on without any recording: every indirect call and indirect tail jump then only gets the recording hook
`NGB_ICALL_SITE` (one predictable branch on the host harness, compiled out of the Switch build), so output and speed match
the plain lift. To get direct arms, record once and feed the file back, all local (the table names game addresses and is
refused inside any git work tree):

1. `tools/ngb build --input <disc> --out <work dir>` (stage 8a writes `gen-devirt/` with hooks only), then build the host
   harness from it (`tools/host-boot`, ADR 0023).
2. `tools/ngb icall-sites -- <harness command with your scripted gameplay>` writes `$NGB_LOCAL/icall/icall_sites.txt`
   (`--merge` folds in an earlier run; more coverage means more armed sites).
3. `NGB_ICALL_SITES=<that file> tools/ngb build --input <disc> --out <work dir> --from devirtualise` re-runs 8a onward
   with arms, then the Switch build as usual.

Knobs: `NGB_DEVIRT=on|off`; `NGB_DEVIRT_MAX_ARITY=1..16` (default 4: a site gets arms when it has at most that many
translated targets); `NGB_DEVIRT_POLY=off|top` (default `off`; `top` also arms the hottest `NGB_DEVIRT_MAX_ARITY` targets
of a site with more targets when they carry at least half its recorded calls, but it changed guest-visible counters in
the PERF-16 measurement, so keep it off until that is explained). An unseen target always takes the unchanged
generic dispatch, so a thin recording costs speed, never correctness. Measured effect:
[FRAME_BUDGET.md](../perf/FRAME_BUDGET.md#adr-0030-item-d-devirtualised-indirect-calls-host-2026-12-16-perf-16).

All stages are driven in order, resumably, by `tools/ngb build` ([ADR 0010](../adr/0010-user-build-driver.md)).

Stage-gate rules:

- Stages 3 to 11 refuse to run unless stage 2 returned MATCH, or MATCH (sections only). The only override is an
  explicit `--accept-unknown` flag (alias `--unverified-input`) that prints a warning and is recorded in
  `SOURCE.txt`, for developers bringing up a new region. A file that is not an XBE is never accepted.
- Every output (`ngb build --out`, the toolkit cache, the package folder) is refused inside this repository or any
  git work tree. This is a second wall beside `scripts/check-no-game-data.sh` and the `.gitignore` entries
  `generated/` and `recomp-out/`.
- The work folder gets a `SOURCE.txt` naming the input hash and the toolkit commit, and every stage records a
  fingerprint of its inputs in `state.json`, so a stale build is detected and redone (ngbrecomp-nx's `build-runtime.sh` does the same with `gen-raw/input.sha256`).

### 2.1 Switch-specific notes for stages 9 and 10 (pointers, not decisions)

- Compile scale: about 2.2M lines of generated C. Expect long devkitA64 GCC builds and high memory use. ngbrecomp-nx
  caps Ninja jobs to fit an 8 GiB Docker VM (`packaging/switch/build-nxvk-in-container.sh`). Measure before
  promising build times.
- ngbrecomp-nx pins the devkitPro image by digest (`devkitpro/devkita64@sha256:…` in `packaging/switch/build-probe.sh`).
  We should pin the same way for reproducible user builds (build-ci-engineer).
- Threading, the virtual CPU without POSIX signals, MMIO trapping on arm64, and memory mapping are owned by
  switch-platform-engineer and are out of scope here.

## 3. Annotation files: our per-game knowledge

Per verified XBE, `annotations/<region>-<version>/` (for example `annotations/ntsc-u-v1/`) holds JSON keyed to one
known-hashes row. Each file records **what is at an address**, never the bytes that are there:

| File | Schema (sketch) | Feeds |
|---|---|---|
| `target.json` | `{region, version, sha256_row}`: which `known-hashes.md` row it belongs to | all stages, refuses a mismatch |
| `functions.json` | `[{va, size?, name?, cc?, params?, source, note}]` extra function starts, names and ABI | stage 6 seeds |
| `icall_targets.json` | `[{start, flags, source}]` indirect-call targets found by feedback runs | stage 6 seeds |
| `manual_functions.json` | `[{va, replaced_by: "src/…:symbol", reason}]` | stage 7 `--manual-functions` |
| `hooks.json` | `[{va, symbol: "D3DDevice_SetRenderState_FogColor", hook: "ngb_d3d_set_fog_color", fallback: true}]` | stage 8 |
| `patches.json` | address-level edits: `{va, op: "call-hook-at-entry" \| "replace-call", target, hook}` | stage 8 |
| `data.json` | `[{va, type, name, note}]` addresses of game variables our code reads (e.g. a frame-rate flag) | stage 8 writes them into `gen/hooks_table.c` as `ngb_data_table`; our `src/` looks a name up with `ngb_rt_data_va` (ADR 0037) |

Our hand-written C references the game only through these names and VAs, using the guest-memory accessors.
Schema validation is `tools/ngb lint-annotations` (`tools/ngbtool/annotations.py`; closed schemas, addresses as
`"0x…"` strings, no byte-like text, no per-instruction density; ADR 0010), and every field above is plain metadata.

## 4. What this repository may publish

*This section describes the project's policy and the reasons for it. It is not legal advice; every grey item is
also listed in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md) for the founder (and, if he chooses, a lawyer) to decide.*

The working test is: **could the file, alone or with others in the repo, be used to reconstruct any part of the
game's code, data, art, audio or text without the user's own disc?** If yes, it does not belong here. If it only
helps someone who already has the disc, and it records our own observations or our own code, it may.

| Category | Examples | Policy |
|---|---|---|
| Our tool code | `tools/ngbtool`, build scripts, CMake, the planned annotation applier | **Publish** (GPL-3.0-or-later) |
| Our runtime and platform code | Switch layer, renderer, settings, hooks written from scratch | **Publish** |
| Third-party code under a compatible licence | xboxrecomp (MIT/LGPL), libnx (ISC) | **Fetch at a pinned commit** (ADR 0005). Copy only with an `ATTRIBUTION.md` entry |
| Facts about addresses | VAs, sizes, calling conventions, parameter counts, our own names for functions and variables, flags, which functions we hook | **Publish**, reviewed (Q RECOMP-1) |
| Public library symbol names tied to addresses | `D3DDevice_SetRenderState_FogColor = 0x…` from XbSymbolDatabase | **Publish the name and address**; the database itself is fetched, not vendored (Q RECOMP-2) |
| Hashes of the user's input | SHA-256, sizes, title IDs in `docs/known-hashes.md` | **Publish** (hashes only) |
| Behaviour notes | "this function advances the camera once a frame", written in our own words | **Publish** |
| Synthetic test fixtures | the XBE we build in `tools/tests/synthetic_xbe.py` | **Publish** (authored by us, built in memory) |
| Byte signatures copied from the game or its libraries | instruction patterns used to find functions | **Do not publish** by default (Q RECOMP-2) |
| Generated code | anything under `gen/`, lifted bodies moved out of it (ngbrecomp's `d3d_orig.c` pattern), generated hook wrappers | **Never publish**; produced at stage 7 or 8 on the user's machine |
| Hand-edited lifted code | a lifted function changed by hand (ngbrecomp's `take_function.py` pattern) | **Never publish**. Write a from-scratch replacement from behaviour notes, or express the change as an address-level `patches.json` op (Q RECOMP-3) |
| Disassembly listings, decompiler output, patch diffs against generated code | `.asm`, `.c` from Ghidra, `.diff` of `gen/` | **Never publish** (a diff carries the lifted lines as context) |
| Caches and seeds recorded from play | shader/pipeline seeds, texture dumps, captures, saves | **Never publish** (Q RECOMP-4) |
| Prebuilt binaries containing lifted code | `.nro`, `.elf`, `.so`, release zips | **Never publish** (Q RECOMP-8). ngbrecomp-nx's README tells users to get a prebuilt `ngb-startup.nro`, and its `build-runtime.sh` says the startup build "includes code/data generated from the user's XBE". Whether its published release contains lifted code is *unverified*; either way, we do not follow that model |
| Logs and traces | ICALL dumps, crash logs | **Publish only the addresses** distilled from them (into `icall_targets.json`), after review. Raw dumps, memory and register snapshots: never (Q RECOMP-7) |

Why addresses are on the "publish" side: an address, a size or a calling convention is an observation *about* the
executable, the same kind of fact that XbSymbolDatabase and every recomp project above publish. It cannot run, it
cannot be turned back into code without the disc, and it is our own work. The risk grows with density: a file that
lists every instruction's address and opcode is a disassembly, whatever its format. That is why annotations hold
function-level and variable-level facts only, and reviewers (legal-steward, code-reviewer) reject per-instruction
detail.

Suggested hardening for `scripts/check-no-game-data.sh` (owned by build-ci-engineer and legal-steward; not changed
in this PR): fail on committed files containing lifted-code markers such as `RECOMP_ENTRY(0x`, `loc_[0-9A-F]{8}:` or
`MEM32(` inside a `sub_[0-9A-F]{8}` body, outside `tools/tests/`.

## 5. Region support

ngbrecomp and its Switch fork support only the NTSC-U retail release. Its README says it "checks for it". Every
address in an annotation set belongs to one executable, so each region is its own annotation set, plus a
known-hashes row. PAL and NTSC-J are stretch goals. PAL also raises a 50/60 Hz question, and Japanese text pulls in
`NinjaTomoe.xbe` for the arcade game. Both are listed in OPEN_QUESTIONS (RECOMP-9).

## 6. What can be built before the disc arrives

Done: the parser, `verify-input` (with header version facts and `--accept-unknown`), `doctor` (disk, memory,
devkitPro or Docker), a pure-Python XDVDFS reader and `extract`, `deps/recompiler.lock` and `fetch-recompiler`, the
annotation schemas and `lint-annotations`, `package`, and the resumable `ngb build` driver (ADR 0010), all tested on
synthetic data. Next, still without game data: the stage-8 applier, tested on a synthetic `gen/` that we write by
hand, and a CI job that runs the `tools/ngb` tests and `lint-annotations`. Stages 6 and 7 are wired to the toolkit's real command lines (M3) and tested on a fake toolkit authored in
`tools/tests/synthetic_toolkit.py`; stage 10, the feedback loop and every annotation value still wait for the disc.
