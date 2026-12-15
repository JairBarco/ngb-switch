# ADR 0009: Optimisation recipe v1 (default flags and code-generation policy for recompiled code)

- Status: **Proposed** (founder accepts; to be re-checked on a real Switch with `ngb-bench` before the first game build)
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
   lightly elided flags, memory-array x87 stack) and only tune compiler flags. Cheapest. Flags alone moved the proxy
   by at most about 1.1x on call-heavy kernels and nothing elsewhere (P), so this leaves most of the gain unused.
2. **Recipe v1: change the generated code's conventions** (below), keep conservative compiler flags, add LTO now and
   PGO later. Needs lifter work, each item guarded by the checksum/differential tests that already exist upstream
   (xboxrecomp's fpdiff vectors) and in `ngb-bench`.
3. **Aggressive flags** (`-O3`, strict aliasing, `-ffp-contract=fast`, fast trigonometry). Rejected: no measured gain
   from `-O3` or strict aliasing (P), and contraction and fast trig change guest-visible float results (checksum
   mismatches in BENCH_RESULTS.md).

## Decision

Adopt option 2 as **recipe v1**. It is a set of requirements for the recompiler and the Switch build. Items are in
priority order; each names its evidence and what must stay true.

### A. Compiler and link flags for generated game code (devkitA64 GCC)

| # | Requirement | Evidence | Confidence |
|---|---|---|---|
| A1 | `-O2` (not `-O3`) | `-O3` no faster on any kernel (P); NG saw no difference on PC (PERFORMANCE.md lever 13) | Medium |
| A2 | `-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE` (the libnx template) | Target CPU; `-mcpu` tuning cannot be judged on the proxy (P: within noise) | Medium |
| A3 | Keep `-fno-strict-aliasing -fwrapv -ffp-contract=off` | No measurable cost (P). Strict aliasing is unsafe for lifted code that type-puns guest memory; contraction changed K1 and MIX results (P: checksum differs) | High |
| A4 | Whole-program **LTO** (`-flto`, partitioned; `-flto=auto` jobs) for game code + runtime | Call-heavy kernels 1.05-1.1x faster (P); MW's LTO+PGO+direct calls ≈ +12 % fps on Switch ((M) MW) | Medium-high |
| A5 | `-ffunction-sections -fdata-sections -Wl,--gc-sections`; keep `-fno-omit-frame-pointer` in game code while the sampling profiler needs x29 chains | Frame-pointer cost measured on the gcc runner (BENCH_RESULTS.md); profiler needs it (PERFORMANCE.md §2.1) | Medium |
| A6 | **PGO is phase 2**, after the game runs: `-fprofile-generate` on device, `-fprofile-use -fprofile-correction`, MW's Horizon caveats (`-fno-profile-values`, keep `_start` first) | Small extra gain on the proxy (P); needs real game profiles to matter | Medium |
| A7 | `-fno-semantic-interposition` is **not** needed (harmless; kept in `FS_recipe_v1` only for now) | Same NRO size with and without it in CI; ignored by clang on the Mac (P) | High |
| A8 | If guest registers are pinned with GCC global register variables, compile those TUs with `-fno-lto` and enter them through an asm call boundary that clobbers the pinned registers | What `k2_pinned.c` does; `-fno-lto` is a precaution, we did not test the pinned TU under LTO (U) | Medium |

### B. Code-generation policy for the recompiler

| # | Requirement on the generated C | Proxy gain (P), within one binary, bit-exact | Confidence it transfers to the A57 |
|---|---|---|---|
| B1 | **Guest RAM access without `volatile`**, base pointer in a local (or pinned register), and **no per-access page-table lookup**. Classify MMIO at lift time (constant addresses in the NV2A/APU ranges, or pointers proven to come from them); emit `volatile` + the slow path only there. Ordering-sensitive sites (DMA, fences, spin loops) get explicit barriers | Dropping the NX-style per-access page check: ≈ 2x on the memory kernel; `volatile` → plain with a reserved window: ≈ 1.05x | High for removing the page-table check (an extra dependent load per access on an in-order-ish core, E); Medium for `volatile` removal |
| B2 | Prefer a **reserved 4 GB guest window** so a 32-bit guest offset needs no check (`ldr w, [xbase, wN, uxtw]`). Fallback if Horizon cannot reserve it: bounds check `a < 64 MB` with a cold path (cost ≈ 0 on the proxy). Not the `& mask` form (slower, P) | see B1 | Medium; the 4 GB reservation on Horizon is (U) |
| B3 | **Guest registers as C locals** inside each lifted function (MW `non_volatile_as_local`): load at entry, store at exit; across calls store all, reload only `eax/ecx/edx` | 1.08x on the register kernel | Medium-high |
| B4 | Guest CPU state in a **plain global**, not `__thread`: on Switch with `-mtp=soft` every TLS access is a call (E/U); the proxy already shows TLS slower (global 1.05x, TLS checkpoint counter 0.87x) | 1.05x | High |
| B5 | **Direct calls for every statically known target**; never route known targets through the dispatcher; **no weak definitions/aliases** on hot paths | Binary-search dispatch of known targets 2.8x slower; flat table 1.13x slower; weak definitions 1.07x slower | High |
| B6 | Indirect calls: **flat table** indexed by `(addr - text_base) >> 2` (never binary search), plus **guarded devirtualisation** at hot monomorphic sites (from PGO/feedback); a per-site inline cache is optional | Flat table 6.8x over binary search; guarded devirt 7.0x; `switch` dispatch 3.9x (worse than the table) | High |
| B7 | **Flag liveness elision into locals**: compute only flags a reader uses; publish to the context only where the far side reads them (XR #311 rule) | 1.30x on the flags kernel; lazy-in-context only 1.03x; packing eager flags into one word 1.00x | High |
| B8 | **x87: rename stack slots to locals** when TOP is statically known; with precision control at 24 bits, compute in `float` (bit-exact for + − × ÷ √) | SSA 1.11x; float 1.16x, both bit-exact | Medium-high |
| B9 | Exact `fsin/fcos` stay the default. Fast trigonometry only as a per-function opt-in proven by differential tests | Fast trig 5.4x but **not bit-exact** (checksum differs) | — (behavioural risk) |
| B10 | SSE1: emit NEON through GCC vector extensions or `arm_neon.h`, not per-lane loops over a context struct | 2.8x | High |
| B11 | Scheduler checkpoints at **loop back-edges** (and blocking calls), not at every function entry; poll counter in a global or register, never TLS. Subject to the timing rules in TIMING_AND_THREADS.md | Back-edge only 1.12x vs entry; TLS counter 0.87x | Medium (semantic risk owned by TIMING_AND_THREADS) |
| B12 | Struct layout of runtime state: keep hot guest registers on one cache line; do not expect a gain from it | No effect beyond noise (P) | Low |
| B13 | Fibers (user-mode context switch) for guest threads, not host threads per guest thread | Round trip ≈ 100x cheaper than a thread hand-off on the proxy (K8) | Medium (Horizon numbers pending) |

Combined, the policy items B1, B3, B6, B7, B8 and B10 cut the MIX kernel's time by the factor reported in
BENCH_RESULTS.md (P). ADR 0004 gate G0 asks for ≥ 30 % on the Switch or a Tegra X1 proxy; the Mac result does not
decide G0.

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
