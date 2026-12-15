# ADR 0001: Base strategy: pinned upstream fetched at build time, our Switch layer in-tree

- Status: **Accepted** 2026-12-15 (founder, chat; questions ADR1-Q1..Q5 accepted as working assumptions only: not legal advice, lawyer review still owed)
- Date: 2026-12-15
- Deciders: founder. Recorded by ngb-orchestrator's architecture task.
- Consulted: legal-steward (to review), recomp-engineer, switch-platform-engineer, build-ci-engineer
- Not legal advice. GPL notes below are an engineering reading, not a legal opinion.

## Context

There are three facts that drive this decision.

1. **The hard game-specific work exists, under GPL.**
   - [gamboozino/ngbrecomp](https://github.com/gamboozino/ngbrecomp) (GPL-3.0-or-later; `7f88422`, 2026-12-14)
     recompiles NG Black with xboxrecomp and draws it with its own D3D8-on-Vulkan renderer. It runs on Linux,
     Windows and Android arm64.
   - [aniikiki/ngbrecomp-nx](https://github.com/aniikiki/ngbrecomp-nx) (GPL-3.0-or-later; `eb138ef`, 2026-12-03)
     is an experimental Switch fork with its own Horizon runtime (`packaging/switch/runtime/`) on NXVK.
2. **Both trees contain game-derived code and data.** ngbrecomp says so itself:
   - "The repository does include C translations of some of the game's functions, taken from that generated code
     and modified for this port … and the Direct3D functions of the Xbox SDK the game was built with
     (`src/d3d/d3d_orig.c`)" (`THIRD_PARTY.md`).
   - It also ships shader seeds recorded from the game (`packaging/d3d-seed.bin`, `packaging/shader-seed/`).
   - ngbrecomp-nx adds transliterated game routines (e.g. `packaging/switch/runtime/direct/native_model.inc`).

   The full list is in [OVERVIEW §3.6](../architecture/OVERVIEW.md#36-what-in-ngbrecomp-is-game-derived-why-it-cannot-be-vendored-here).
   Our AGENTS.md forbids committing "generated C/C++ or assembly from the game" and shader caches.
3. **Upstream moves fast.** ngbrecomp had multiple releases a week in December 2026. The fork already lags it.

## Options

### A. Vendor ngbrecomp (or ngbrecomp-nx) as a git subtree

- How: copy the tree into ours, with history (`git subtree add --squash` or not).
- Pros:
  - one checkout builds everything;
  - easy to patch anywhere;
  - offline builds.
- Cons:
  - **puts `d3d_orig.c`, the modified lifted functions and the shader seeds into our public tree**, which our
    guardrails forbid;
  - the 9.2 MB `pipelines.bin` trips the guard's 2 MB limit;
  - every upstream release is a large merge.
- GPL: compatible (same licence), but that does not cure the game-derived content.
- **Rejected.**

### B. Git submodule pointing at ngbrecomp

- How: `.gitmodules` + a gitlink at a pinned SHA.
- Pros:
  - no upstream files in our tree;
  - the pin is explicit;
  - standard tooling.
- Cons:
  - `git clone --recursive` of *our* repository pulls the game-derived files by default;
  - GitHub renders the submodule as part of our repo;
  - the submodule lives inside the working tree, so the guard and `.gitignore` must special-case it;
  - patching needs a fork or a patch queue anyway.
- GPL: fine.
- **Acceptable fallback, not preferred.**

### C. Maintain our own fork (fork history of ngbrecomp or ngbrecomp-nx)

- How: our repo *is* a fork; we rebase on upstream.
- Pros:
  - maximum leverage;
  - the full Switch bring-up from ngbrecomp-nx on day one;
  - PRs upstream are natural.
- Cons:
  - same content problem as A, in full;
  - our repo would host lifted code under our name.
- **Rejected** for this repository. Contributing upstream from a *separate* personal fork remains open to
  contributors (see Consequences).

### D. Clean-room reimplementation

- How: our own recompiler integration, runtime and renderer, written without copying.
- Pros: no inherited content; a free choice of licence.
- Cons: the earlier research estimates 24-48+ person-months (feasibility study §3 "Approach C"); it redoes solved
  problems (lifter fixes, D3D hook points, scheduler semantics, renderer correctness across 16 chapters).
- **Rejected** as the base. Parts are clean-room anyway (§Decision).

### E. Pinned upstream fetched at build time + our layer in-tree + a clean patch queue (**recommended**)

- How:
  - `third_party/upstream.lock` pins ngbrecomp, and optionally ngbrecomp-nx, by full commit and tree hash.
  - `tools/fetch-upstream.sh` fetches them on the user's machine into `~/ngb-local/upstream/`, outside the
    repository.
  - Our Horizon platform layer, settings, tools and docs live in our tree.
  - Changes to *clean* upstream files are `.patch` files in `third_party/patches/`.
  - Changes to game-derived upstream files are made by link-time wrapping from our own code, never by patch.
  - The full model is in [BUILD_MODEL.md](../architecture/BUILD_MODEL.md).
- Pros:
  - our tree holds only our code, pins and clean patches;
  - upstream improvements arrive by bumping one SHA;
  - the guard stays simple;
  - this matches upstream's own policy of never committing generated code, and goes one step further.
- Cons:
  - builds need network access once, to fetch;
  - patches can rot on each bump, so the patch set must stay small and CI must re-apply it against each candidate
    pin;
  - some changes are awkward without touching game-derived files (wrapping instead of editing);
  - if upstream is deleted or taken down, users with no cached copy cannot build. Mitigation: users keep their own
    local copy; we do not mirror upstream (mirroring would re-host its game-derived files).
- GPL: our code is GPL-3.0-or-later, which is compatible with ngbrecomp's GPL-3.0-or-later. Our ported pieces keep
  their MIT, BSD-3 or LGPL notices. Private, non-distributed builds by a user are outside the distribution
  conditions (open question Q1).

## Decision

> Amended 2026-12-15 (review F28): the tool names in this ADR (`tools/fetch-upstream.sh`, `third_party/upstream.lock`,
> `tools/apply-patches.sh`, `tools/editions.toml`) are superseded by [ADR 0010](0010-user-build-driver.md):
> `tools/ngb fetch-recompiler`, `deps/recompiler.lock`, `tools/ngb build`, `docs/known-hashes.md`. The decision is unchanged.

Adopt **E**.

- **Base for the game layer:** `gamboozino/ngbrecomp`, pinned. It is the most active and complete upstream and
  already builds for arm64. It brings the D3D renderer, the DSound mixer, the menus and fixes, and its patched
  xboxrecomp copy.
- **Switch reference:** `aniikiki/ngbrecomp-nx`.
  - It is read and **ported selectively** into our `platform/`, with attribution: files that hold no game-derived
    code (e.g. the generic parts of `runtime/timers.c`, `vm.c`, `files.c`, `audio_output.inc`, the
    `settings_catalog.h` schema; see REUSE_MAP).
  - It is also pinned as an optional second upstream, so that the M3 spike can compare its native XDK boundary
    (`src/d3d/native_device.inc`) against upstream's hook path.
- **Clean-room only where we must:** the Horizon scheduler/preemption, the presenter, the settings overlay and the
  tools.
- **Checkpoint at M3** ([ROADMAP](../ROADMAP.md)). If ngbrecomp-nx's standalone runtime turns out to be the only
  practical path to boot, we may switch the pinned base to ngbrecomp-nx. That would be a new ADR superseding this
  one. The fetch/patch model stays the same.

## Consequences

- The repository never contains `src/recomp/gen`, `d3d_orig.c`, `dsound_orig*.c`, the modified lifted functions,
  or shader seeds. Owner of the guards: build-ci-engineer, with legal-steward reviewing.
- We need three tools: `tools/fetch-upstream.sh`, `tools/apply-patches.sh`, and the patch lint
  (BUILD_MODEL §4).
- Upstream bumps are deliberate:
  - one PR per bump, which changes the lockfile and adjusts patches;
  - CI re-applies the patches and builds the clean parts with synthetic tests;
  - a full build is only possible on a machine with the user's disc.
- Contributing back: send platform-neutral fixes to ngbrecomp and Switch fixes to ngbrecomp-nx through their own
  GitHub fork workflows, outside this repository. Our attribution lists both.
- A fork-and-rebase of ngbrecomp-nx could reach "boots on Switch" sooner than E does. We accept that cost to keep the
  public tree clean.

## Open questions (for the founder / legal-steward; not decided here)

- **Q1.** Does building an NRO locally from GPL sources plus the user's own lifted code, without distributing it,
  raise any obligation or risk for the project that publishes the build scripts? Default assumption: no
  distribution, so no GPL distribution duty. The scripts are our own work.
- **Q2.** Are ngbrecomp's "stripped" shader seeds (game GPU state records, with vertex programs replaced by offsets
  into the user's XBE) game data for our purposes? Default: treat them as game data; never commit or ship them;
  build caches on the console.
- **Q3.** Are lists of game addresses (`icall_targets.json`, `manual_functions.json`, edition hashes) acceptable in
  our tree? Default: edition hashes yes (`tools/editions.toml`). Address lists stay upstream and are fetched, not
  committed, until legal-steward says otherwise.
- **Q4.** xemu's `psh.c` and `vsh-prog.c` are described as "GPL-2.0 or GPL-3.0" in `ngb:THIRD_PARTY.md`. Confirm
  the exact licence grant in the file headers is compatible with GPL-3.0-or-later. Expected yes; **unverified**.
- **Q5.** Our patches will reference upstream identifiers such as `sub_XXXXXXXX` names and game addresses in
  `--wrap` lists. Is a symbol *name* acceptable when the body is ours? Default: yes, names and addresses only, no
  lifted bodies.
