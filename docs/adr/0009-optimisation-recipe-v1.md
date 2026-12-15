# ADR 0009: Optimisation recipe v1 (default flags and code-generation policy for recompiled code)

- Status: Accepted (2026-12-15, standing policy); caveat: the ranked levers are proxy evidence (ARM proxies), to be re-checked with `ngb-bench` on a real Switch before the first game build
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by `perf-engineer`
- Related: [BENCH_RESULTS.md](../architecture/BENCH_RESULTS.md) (the evidence),
  [PERFORMANCE.md](../architecture/PERFORMANCE.md) §4 (levers), [ADR 0004](0004-performance-strategy.md) (gate G0),
  [ADR 0005](0005-recompiler-reuse.md) and [RECOMP_PIPELINE.md](../architecture/RECOMP_PIPELINE.md) (who implements it),
  [bench/](../../bench/README.md) (the harness)

Number labels as in PERFORMANCE.md: **(P)** = proxy-measured by `ngb-bench` in this repository (Apple M1 with clang,
and the GitHub ARM64 runner with gcc), relative only; **(E)** = our estimate; **(U)** = unverified. No number in this
ADR is a Switch measurement.

## Context

- The game thread is CPU-bound; at stock 1020 MHz the existing fork projects to 26-31 ms per tick against a
  16.7 ms (60 fps) or 33.3 ms (30 fps, 2-tick mode) budget (PERFORMANCE.md §1, (E)).
- The lifted code's overhead comes from guest-memory translation, guest registers in memory, indirect-call
  dispatch, eager flags, x87 emulation and scheduler polls (PERFORMANCE.md §3). Each has a code-generation choice.
- `ngb-bench` measures those choices on synthetic code with the same shapes, with a checksum oracle so a variant is
  only counted if it gives bit-identical guest results (BENCH_RESULTS.md §2-§4).
- The recompiler step (owner `recomp-engineer`) has not fixed its output conventions yet, so this is the moment to
  set them.

## Options considered

1. **Keep xboxrecomp's output as is** (volatile `MEM32`, TLS register struct, binary-search `RECOMP_ICALL`, eager or
   lightly elided flags, memory-array x87 stack) and only tune compiler flags. Cheapest. LTO moved the proxies by
   1.07-1.18x on call-heavy kernels and other flags by nothing that the code changes do not do better (P), so this
   leaves most of the gain unused.
2. **Recipe v1: change the generated code's conventions** (below), keep conservative compiler flags, add LTO now and
   PGO later. Needs lifter work, each item guarded by the checksum/differential tests that already exist upstream
   (xboxrecomp's fpdiff vectors) and in `ngb-bench`.
3. **Aggressive flags** (`-O3`, strict aliasing, `-ffp-contract=fast`, fast trigonometry). Rejected: strict aliasing gave
   nothing; `-O3` gained only where gcc auto-vectorised per-lane SSE loops (B10 does that explicitly) and slowed the
   register kernel (P); contraction and fast trig change guest-visible float results (checksum mismatches in
   BENCH_RESULTS.md).

## Decision

Adopt option 2 as **recipe v1**. It is a set of requirements for the recompiler and the Switch build. Items are in
priority order; each names its evidence and what must stay true.

### A. Compiler and link flags for generated game code (devkitA64 GCC)

Proxy numbers are given as "M1 + clang / N2 + gcc" (BENCH_RESULTS.md §4-5).

| # | Requirement | Evidence | Confidence |
|---|---|---|---|
| A1 | `-O2` (not `-O3`) | `-O3`: no gain on M1; on gcc it only helped by vectorising per-lane SSE loops that B10 removes anyway; the register kernel was 5-6 % slower at `-O3` on both (P). NG saw no difference on PC (PERFORMANCE.md lever 13) | Medium |
| A2 | `-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE` (the libnx template) | Target CPU; `-mcpu`/`-march` tuning cannot be judged on the proxies (P: within noise) | Medium |
| A3 | Keep `-fno-strict-aliasing -fwrapv -ffp-contract=off` | No measurable cost on either proxy (P). Strict aliasing is unsafe for lifted code that type-puns guest memory; `-ffp-contract=fast` changed K1 and MIX results and made variants disagree inside one binary (P: checksums differ) | High |
| A4 | Whole-program **LTO** (`-flto`, partitioned, `-flto=auto` jobs) for game code + runtime | Call-heavy kernels: K3 1.07x / 1.12x, K7 1.08x / 1.18x (P); MW's LTO+PGO+direct calls ≈ +12 % fps on Switch ((M) MW) | Medium-high |
| A5 | `-ffunction-sections -fdata-sections -Wl,--gc-sections`; keep `-fno-omit-frame-pointer` in game code (the sampling profiler walks x29 chains, PERFORMANCE.md §2.1) | Frame pointers: no measurable cost on the gcc runner (P) | Medium |
| A6 | **PGO is phase 2**, trained on the real game on the device: `-fprofile-generate`, then `-fprofile-use -fprofile-correction`, with MW's Horizon caveats (`-fno-profile-values`, keep `_start` first); accept a PGO build only after an A/B per hot unit | No gain on M1; with synthetic training data gcc PGO made one kernel 2.1x **slower** (P) | Medium |
| A7 | `-fno-semantic-interposition` is **not** needed (harmless; kept in `FS_recipe_v1` only for now) | Same NRO size with and without it in CI; ignored by clang on the Mac (P) | High |
| A8 | If guest registers are pinned with GCC global register variables, compile those TUs with `-fno-lto` and enter them through an asm call boundary that clobbers the pinned registers | What `k2_pinned.c` does; `-fno-lto` is a precaution, we did not test the pinned TU under LTO (U) | Medium |

### B. Code-generation policy for the recompiler

| # | Requirement on the generated C | Proxy gain (P), within one binary, bit-exact, M1 / gcc runner | Confidence it transfers to the A57 |
|---|---|---|---|
| B1 | **Guest RAM access without `volatile`**, base pointer in a local (or pinned register), and **no per-access page-table lookup**. Classify MMIO at lift time (constant addresses in the NV2A/APU ranges, or pointers proven to come from them); emit `volatile` + the slow path only there. Ordering-sensitive sites (DMA, fences, spin loops) get explicit barriers | Removing the NX-style per-access page check: 2.0x / 1.4x on the memory kernel. `volatile` → plain with a reserved window: 1.05x / no change | High for removing the page-table check (an extra dependent load per access, E); Medium for `volatile` removal |
| B2 | Prefer a **reserved 4 GB guest window** so a 32-bit guest offset needs no check (`ldr w, [xbase, wN, uxtw]`). Fallback if Horizon cannot reserve it: bounds check `a < 64 MB` with a cold path (no measurable cost). Not the `& mask` form | Mask form 0.94x / 0.90x (slower) | Medium; the 4 GB reservation on Horizon is (U) |
| B3 | **Guest registers as C locals** inside each lifted function (MW `non_volatile_as_local`): load at entry, store at exit; across calls store all, reload only `eax/ecx/edx` | 1.09x / no change | Medium (one proxy) |
| B4 | Guest CPU state in a **plain global**, not `__thread`: on Switch with `-mtp=soft` a TLS access goes through a helper call (U) | 1.06x / no change; a TLS poll counter 0.87x / 0.97x | Medium-high |
| B5 | **Direct calls for every statically known target**; never route known targets through the dispatcher or a table; **no weak definitions/aliases** on hot paths | Dispatcher 2.8x / 4.2x slower; flat table 1.13x / 1.06x slower; weak definitions 1.08x / 1.02x slower | High |
| B6 | Indirect calls: **flat table** indexed by `(addr - text_base) >> 2` (never binary search), plus **guarded devirtualisation** at hot monomorphic sites (from feedback runs or PGO); a per-site inline cache is optional | Flat table 6.8x / 5.6x over binary search; guarded devirt 7.0x / 6.0x; `switch` 3.9x / 2.8x (worse than the table) | High |
| B7 | **Flag liveness elision into locals**: compute only flags a reader uses; publish to the context only where the far side reads them (XR #311 rule). Never pack eager flags into one EFLAGS word | 1.30x / 1.41x; lazy-in-context 1.03x / 1.19x; packed word 1.00x / **0.40x** | High |
| B8 | **x87: rename stack slots to locals** when TOP is statically known; with precision control at 24 bits, compute in `float` (bit-exact for + − × ÷ √) | Renamed 1.11x / 1.24x; `float` 1.16x / 1.26x | Medium-high |
| B9 | Exact `fsin/fcos` stay the default. Fast trigonometry only as a per-function opt-in proven by differential tests | 5.4x / 2.7x but **not bit-exact** | — (behavioural risk) |
| B10 | SSE1: emit NEON through GCC vector extensions or `arm_neon.h`, not per-lane loops over a context struct | 2.8x / 13x | High |
| B11 | Scheduler checkpoints at **loop back-edges** (and blocking calls), not at every function entry; poll counter in a global or register, never TLS. Subject to the timing rules in TIMING_AND_THREADS.md | 1.11x / 1.23x | Medium (semantic risk owned by TIMING_AND_THREADS) |
| B12 | Struct layout of runtime state: keep hot guest registers on one cache line; do not expect a gain from it | ≤ 2 % either way (P) | Low |
| B13 | Fibers (user-mode context switch) for guest threads, not one host thread per guest thread | Round trip 27 ns vs 2.96 µs / 18 ns vs 4.46 µs (K8) | Medium (Horizon numbers pending) |
| B14 | Pinned host registers for guest registers (GCC only) are optional | 1.05x on the gcc runner, just outside the control band | Low |

Combined, B1-B3, B6-B8 and B10 cut the MIX kernel's time by **1.21x on the M1 and about 1.25x on the gcc runner** at
the M1 MIX weights (P). The gcc run measured 1.44x, but that figure is a weighting artefact: the MIX was calibrated on
the M1, and on gcc the unvectorised K6S kernel is about 31 % of the baseline time instead of 5.6 %.

**What this does and does not prove (amended 2026-12-15, review F8/F9).** It shows that every recipe item is faster or
equal on two proxies, within one binary and bit-exact. It does **not** clear ADR 0004 gate G0: G0 is defined over the
codegen levers 2, 3, 4 and 7 on the Switch or a Tegra X1 proxy, and on MIX those levers give only about 1.09x (M1) and
1.05x (gcc), below G0's ≥ 30 % target and its 15 % fallback line. Most of the recipe's gain comes from levers 8 and 9.
G0 stays open until the A57 runs of BENCH_RESULTS.md §7 (superseded 2026-12-15: [ADR 0021](0021-gate-g0-proxy.md) redefines G0 as a proxy gate, which is passed, moves the A57 criterion to G2, and adds amendment B3a, lifted-to-lifted calls pass live guest registers as C arguments, from finding F3); the earlier wording ("the gcc result is above that line") is
withdrawn.

### C. Process requirements

1. Every item lands behind a lifter option so A/B builds of the game are possible.
2. Every item keeps the checksum/differential tests green (xboxrecomp fpdiff vectors; `ngb-bench` oracle).
3. Before the first game build, the founder runs `ngb-bench-nxref.nro` and `ngb-bench-recipe_v1.nro` on the Switch at
   stock clocks (BENCH_RESULTS.md §7). Any B item whose within-binary ratio on the console does not exclude 1 is
   downgraded to optional in recipe v2.

## Consequences

- Good: the largest proxy gains are code-generation conventions, which are cheap to adopt before any game code is
  generated and costly to change afterwards.
- Bad: B1/B2 need an MMIO classification pass in the lifter and an explicit memory-ordering model; B3/B4 need care at
  callbacks and interrupts (register sync); B11 interacts with guest thread timing.
- The flags in A are already in `bench/Makefile` (`FS_recipe_v1`) and `bench/switch/Makefile`; the game's build
  (ADR 0006) should copy them when it gains a game-code target.
- Open questions (also in BENCH_RESULTS.md §9): can a Horizon homebrew process reserve a 4 GB window (B2)? Does the
  A57 confirm B1's `volatile` result, which is small on the M1? What does `__thread` cost under `-mtp=soft` (B4)?
