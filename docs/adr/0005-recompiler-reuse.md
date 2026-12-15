# ADR 0005: Reuse xboxrecomp as a pinned external dependency (not a fork, not our own recompiler)

- Status: **Accepted** 2026-12-15 (founder, chat; RECOMP-1..8 are legal working assumptions, lawyer review still owed)
- Date: 2026-12-15
- Author: recomp-engineer
- Related: [RECOMP_PIPELINE.md](../architecture/RECOMP_PIPELINE.md), [USER_BUILD_FLOW.md](../architecture/USER_BUILD_FLOW.md),
  [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md) RECOMP-5 and RECOMP-6

## Context

We need an x86-to-C static recompiler for the original Xbox, plus an Xbox runtime (kernel, memory, threads, GPU
command stream, audio). It must run on the player's machine against their own `default.xbe`, and its output must
compile for the Switch with devkitA64.

Three bodies of work already exist. Commits are those read for this ADR; details are in RECOMP_PIPELINE.md §1:

- **[xboxrecomp](https://github.com/sp00nznet/xboxrecomp)** (MIT, xemu-derived parts LGPL-2.1-or-later),
  `e71693b`. A toolkit that ships Python tools and C libraries; it has no game code ("This repo builds libraries
  only"). More than 15 ports are listed as using it, including the Switch port
  [mkda-nx](https://github.com/FOTLabs/mkda-nx). The tools need Python 3.10+ and `capstone`.
- **[ngbrecomp](https://github.com/gamboozino/ngbrecomp)** (GPL-3.0), `7f88422`. NG Black on PC, Steam Deck and
  Android. It carries a **modified xboxrecomp copy** with NG Black lifter fixes, a POSIX host, the
  virtual-CPU scheduler, and xemu's NV2A model with a Vulkan renderer (`xboxrecomp/UPSTREAM.md`). Upstream
  xboxrecomp has ported only some of these changes back. The repository also **commits lifted game code**:
  `src/d3d/d3d_orig.c` (13,850 lines, "The recompiled Direct3D functions, moved here by tools/take_d3d.py"),
  `src/audio/dsound_orig*.c`, and the functions moved into hand-written sources by `tools/take_function.py`. It
  also ships shader seeds recorded from play (`packaging/d3d-seed.bin`).
- **[ngbrecomp-nx](https://github.com/aniikiki/ngbrecomp-nx)** (GPL-3.0), `eb138ef`. An experimental Switch fork
  of ngbrecomp, with the same tree and additions under `packaging/switch/`.

Our guardrails (AGENTS.md) forbid committing "generated C/C++ or assembly from the game" and shader caches.

## Options

| | Option | Effort (analyst estimate, unverified) | Fit with guardrails | Upstream fixes | Risk |
|---|---|---|---|---|---|
| A | **Pinned external dependency.** Fetch the toolkit at a locked commit into `$NGB_LOCAL/deps/` at build time. Our repo holds the lock file, a patch queue of our own toolkit changes, annotations, and our runtime/platform code | low: weeks to wire up | **clean**: no third-party or lifted code in our tree | pull by bumping the lock | patch-queue rebase cost; upstream churn (several releases a week) |
| B | **Fork ngbrecomp (or ngbrecomp-nx) wholesale** | lowest to first frame | **violates** our rule unless we delete `d3d_orig.c`, `dsound_orig*.c` and every hand-edited lifted function, then rebuild those hooks as local generation (stage 8). After that it is effectively A with a large vendored tree | merge from a fast-moving GPL tree | inheriting files we must audit one by one; a guard failure on day one |
| C | **Own recompiler and runtime** | 2 to 4+ person-years for one hobbyist (feasibility research) | clean | none | not finishing |
| D | Vendor (copy) xboxrecomp into our tree | low | allowed by licence (MIT/LGPL with notices), clean of game code | manual re-sync | silent divergence; the LGPL relinking duty applies to our tree |

## Decision (proposed)

Choose **A: reuse as a pinned external dependency.**

1. **Lifter and tools**: fetched at a pinned commit, outside the repository, recorded in `deps/recompiler.lock`
   (URL, commit, subdirectory, tree hash). Default source: **ngbrecomp's `xboxrecomp/` subdirectory, fetched by
   sparse checkout of that path only** (a partial clone with `--filter=blob:none`, then a sparse checkout). It is the only copy with NG Black's lifter fixes, such as switch-table
   tails, flag joins, and the "Gobdeck fire breath" fix (#91 in UPSTREAM.md). Fetching just that path means the
   repo's lifted `src/` files never land on the user's disk. Alternative source: upstream `sp00nznet/xboxrecomp`,
   switchable in the lock file, for comparison and once upstream absorbs the fixes. Which one is the default is
   RECOMP-5.
2. **Runtime libraries**: the same pinned checkout, built as libraries with our Switch platform layer replacing
   their POSIX and Windows hosts. Our changes to toolkit files live as patches in `deps/patches/`. They are our
   code, under the toolkit file's licence (MIT for xboxrecomp files) and recorded in `docs/ATTRIBUTION.md`.
3. **Per-game knowledge**: our own annotation files (RECOMP_PIPELINE.md §3), addresses only.
4. **Hooks** such as D3D and DirectSound: our hook bodies are written from scratch. The lifted fallback bodies are
   produced on the user's machine by our stage-8 tool (ngbrecomp's `take_d3d.py` idea, applied locally), never
   committed.
5. **ngbrecomp and ngbrecomp-nx hand-written sources** (renderer, menus, Switch probes) may be **studied** freely.
   They may be **reused file by file only after an audit** shows the file contains no lifted code, with GPL-3.0
   attribution in `docs/ATTRIBUTION.md` (RECOMP-6). No bulk copy.
6. Our own tooling (`tools/ngb`) is **Python 3 standard library only**, to match the toolkit's Python pipeline.
   Tests use `unittest` and synthetic data. It runs on Python 3.9+; the toolkit stages need 3.10+, and `doctor`
   reports which.

## Consequences

- Positive: the repo stays free of game-derived code by construction. Upstream fixes arrive by bumping one lock
  line. Players get a reproducible toolkit, and every build records the toolkit commit it used.
- Negative: a build needs network access once, to fetch the toolkit. Our Switch changes to toolkit files are
  carried as patches that must be rebased. Debugging crosses two trees.
- Licences: our repo is GPL-3.0-or-later. xboxrecomp's MIT and LGPL-2.1-or-later parts are compatible to link,
  and the combined Switch binary must meet the LGPL relink duty, which source availability covers. Whether the
  modified files in ngbrecomp's `xboxrecomp/` are MIT (that directory's `LICENSE`) or GPL-3.0 (the enclosing
  repository) is unclear. Either is compatible with us, but attribution must say which (RECOMP-5).
- Revisit if: upstream xboxrecomp absorbs ngbrecomp's fixes (switch the default source); ngbrecomp stops committing
  lifted code (then a fork becomes cheaper); or the founder decides to contribute to ngbrecomp-nx directly instead,
  which the feasibility research recommended for "just play it".

## Founder decision

| Item | Decision |
|---|---|
| Option A as proposed | Default accepted (founder, 2026-12-15, chat) |
| Default toolkit source (ngbrecomp subtree vs upstream xboxrecomp) | Default accepted by founder as working assumption (RECOMP-5); not legal advice; a lawyer review is still owed |
