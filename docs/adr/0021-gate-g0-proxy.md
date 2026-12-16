# ADR 0021: Gate G0 on host and arm64 proxy (pre-hardware performance gate)

- Status: Accepted (2026-12-15, standing policy); amends the G0 row of [ADR 0004](0004-performance-strategy.md) and
  the G0 paragraph of [ADR 0009](0009-optimisation-recipe-v1.md)
- Date: 2026-12-15
- Deciders: founder (accepts, standing policy); proposed by `perf-engineer`
- Related: [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md) (the budget table and current numbers),
  [BENCH_RESULTS.md](../architecture/BENCH_RESULTS.md), [PERFORMANCE.md](../architecture/PERFORMANCE.md),
  [SCHEDULER.md](../architecture/SCHEDULER.md), [bench/runtime/](../../bench/runtime/Makefile)

Labels as in PERFORMANCE.md: **(P)** proxy-measured by us, **(E)** our estimate, **(U)** unverified. A fourth label,
**(EMU)** = "emulator-verified, console unconfirmed", is reserved for numbers or answers from a local Switch emulator
(orchestrator instruction, 2026-12-15); none exists yet. No number in this ADR is a Switch measurement.

## Context

- The founder's priority: the port must run on a **stock-clock** Switch, 30 fps minimum, 60 fps stretch. Hardware
  runs happen only once, at the end, on the final build. Everything before that must stand on host and proxy evidence.
- ADR 0004 defined G0 as "on the Switch (or a Tegra X1 proxy at 1020 MHz), the codegen levers 2, 3, 4 and 7 cut cost
  per guest instruction by ≥ 30 %". That gate cannot be evaluated before the hardware run, so it blocks nothing and
  guards nothing. On the proxies those four levers give 1.09x (M1) and 1.05x (gcc runner) on MIX (BENCH_RESULTS.md §6):
  the 30 % figure was an expectation for the A57, not something a proxy can confirm or refute.
- What we can measure now: the recipe's code shapes (`bench/`, K1-K8, MIX), the scheduler (`ngb-sched-bench`), and,
  new in this ADR, the runtime hot paths that sit between lifted code and the platform (`ngb-rt-bench`).
- Nothing guarded these paths against regressions: no CI job failed when a change made them slower.

## Options considered

1. **Keep G0 as written** (hardware only). Honest but useless until the end; no regression protection.
2. **Redefine G0 as a proxy gate with budgets, and move the A57 confirmation to G2.** G0 becomes checkable on every PR;
   the hardware run checks the same binaries once.
3. **Use an absolute fps projection as the gate.** Rejected: the lifted game code is unknown (it needs the disc), so any
   fps figure now would be invented.

## Decision

Option 2. **G0 is passed by a build when all four conditions hold, measured on the host and on the CI arm64 proxy:**

| # | Condition | Measured by | Enforced |
|---|---|---|---|
| G0.1 | **Recipe evidence.** Every ADR 0009 B-item rated High or Medium is faster or equal and bit-exact within one binary on both proxies (M1 + clang, arm64 runner + gcc), and MIX recipe v1 is ≥ 1.15x on both at the M1 weights | `bench/` (workflow `bench`); BENCH_RESULTS.md §3, §5, §6 | Re-run on `bench/**` changes; the oracle fails the smoke on any checksum mismatch |
| G0.2 | **Runtime hot paths within budget.** Every row of `bench/runtime/budgets.json` `absolute` is under its median budget, and every `ratios` claim holds (fast guest accessor vs shim, fiber vs thread switch, checkpoint overhead, lifted-call ABI) | `ngb-rt-bench` + `ngb-sched-bench`, `bench/scripts/check_budgets.py` | CI job **perf g0 (proxy, arm64)** fails on any breach that survives one automatic rerun of both benches |
| G0.3 | **Per-frame budget.** Each enforced runtime subsystem's per-frame cost, projected to a stock A57 (proxy ms × 10, (E)), fits its allocation of the **33.3 ms** frame in [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md); the **16.7 ms** column is reported, not enforced | same job, `frame` section of `budgets.json` | Yes (33.3 ms), report only (16.7 ms) |
| G0.4 | **Correctness of fast paths.** Every fast path is bit-identical to the reference path (checksum oracles in both benches, `tests/perf/test_guest_mem_fast.cpp`) | ctest `perf_guest_mem_fast`, `make -C bench/runtime test`, oracles | Yes |

**Status on 2026-12-15 (PR #38, CI arm64 runner, workflow `perf-g0` run 49630683731):** G0.1 pass (BENCH_RESULTS.md; 1.21x M1, ≈ 1.25x gcc at
M1 weights), G0.2 pass, G0.3 pass for every enforced row, G0.4 pass. **G0 (proxy) is passed.** The numbers are in
FRAME_BUDGET.md. This says the runtime around the game is cheap enough and the codegen recipe points the right way; it
says nothing about the game's own tick cost.

**What moves out of G0:**

- **G1 (needs the disc, on PC and host):** the real per-frame counts (kernel calls, switches, back-edges, push-buffer
  words) from the runtime's own counters, replacing every (E) count in the table; the lifted code's tick cost and hot
  functions; the 2-tick mode (ADR 0004 G1); the lifter A/B builds of recipe items B1-B11 and of finding F3 below.
  **G1 status (2026-12-15, PR #60, host only):** open. Done: the runtime's counters (`NGB_PERF`, off by default;
  `src/recomp_rt/ngb_perf.h`) measured the lifted title's steady **idle present loop** on the M1 host: per 16.7 ms
  frame 88 lifted calls, 4 kernel calls, 174k fast-path guest accesses (171k of them one busy-wait loop), 309
  shim (slow-path) accesses, 35 MMIO faults, 333 fiber switches, 194 push-buffer methods; 0.19 ms host per frame,
  ≈ 1.9 ms projected stock (×10, E) against 16.7 / 33.3 ms. Two host A/Bs (B4 global registers, B6 flat table) were
  within noise in that state; B3a has no lifter option in the pinned toolkit, so it is estimated (≈ 0.002 ms stock
  per frame here). Still open: the same counts in gameplay (needs the title to advance, M4), the lifted tick cost and
  hot functions, the 2-tick mode, the lifter A/B builds. Details and the top three optimisations:
  [FRAME_BUDGET.md, section G1](../perf/FRAME_BUDGET.md#g1-measured-on-the-lifted-title-host-2026-12-15).
  **Update (PR #67, host only):** the #61 entry checkpoint made every lifted entry an out-of-line call; it is now an
  inline countdown in a prelude force-included into every lifted file (`src/recomp_rt/ngb_gen_prelude.h`), and #60's
  items 1 and 3 are in (spin pause every 64 back edges; spin waits block until the next interrupt, timer or DPC).
  Steady state after the title's loading: 0.309 → 0.202 ms host per frame, ≈ 3.1 → 2.0 ms projected stock (×10, E,
  proxy); loading phase 1.517 → 1.389 ms host. The inline countdown measured ≈ 1 ns host per entry, ≈ 1.5 ms stock
  per frame at the 150,000-entry gameplay planning count (E). Guest-visible results unchanged. Details:
  [FRAME_BUDGET.md, "Entry checkpoints and spin waits"](../perf/FRAME_BUDGET.md#entry-checkpoints-and-spin-waits-host-2026-12-15-pr-67).
  **Update (PR #87, host only): G1 is now measured in gameplay**, and it is **not passed**. Chapter 1, in the level,
  scripted input, 4,800 frames (the title presents every vblank there): per 16.7 ms frame 36,367 lifted calls, 1,028
  indirect calls, 311 kernel calls, 1.77 M fast-path guest accesses, 5,110 slow-path accesses, 198 MMIO faults,
  45 fiber switches, 70,972 push-buffer words (65,615 methods), 234 draws. Guest thread 2.72 ms host per frame after
  this PR's runtime changes (−8.8 % instructions), **≈ 27 ms projected stock per tick (×10, E)** against 16.7 ms (60 fps)
  and, in the 2-tick mode, 27-54 ms against 33.3 ms (≤ 26.7 ms for 20 % headroom). The renderer thread is larger still: ≈ 18 ms
  host CPU per frame (≈ 180 ms stock, E) and 305 ms of wall time, mostly waiting in the draw path (FRAME_BUDGET.md). The idle-loop numbers above remain as the floor. Gameplay replaces them as the G1
  reference; what closes the gap (push-buffer parse off the guest thread, MMIO at lift time, the lifter items) is in
  [FRAME_BUDGET.md, "G1 from gameplay"](../perf/FRAME_BUDGET.md#g1-from-gameplay-host-2026-12-16-pr-87). Runs are
  deterministic since RDTSC and the PM timer read the guest clock (PERF-7).
- **G2 (final build, on the console at stock clocks, once):** the ADR 0004 hardware criterion (levers 2, 3, 4, 7 on the
  A57, the old G0 text) becomes part of G2, run with the same NROs (`ngb-bench-*.nro`, `ngb-sched.nro`, and an
  `ngb-rt-bench` NRO to be added); the proxy-to-A57 factor (10, E) is replaced by the measured ratio; then ADR 0004's
  MVP and stretch tables decide.
- **Emulator runs (EMU), when ADR 0019's emulator exists:** the same NROs may run there for functional answers
  (BENCH-1: can a 4 GB window be reserved; does the harness run end to end) and for relative A/B ratios. Emulator
  timing is not Switch timing: EMU numbers never count toward G0.3 or G2 thresholds and are labelled (EMU) separately.

### Findings from the new benches (proxy (P), arm64 runner + gcc, run 49630117601)

| # | Finding | Evidence | Action (owner) |
|---|---|---|---|
| F1 | A call to a **STUB** export costs 560 ns against 32 ns for an implemented one: `Diag::report` builds the debug string and shifts the 256-entry `recent_` vector (`erase(begin())`) even below `min_sev` | R3 `stub_std0` vs `irql_std0` | Proposed patch to `kernel-shim` owner: ring buffer for `recent_`, skip formatting below `min_sev` unless kept. Not edited here (feature code) |
| F2 | 23 of the 32 ns of every kernel call is `Kernel::tick()` (seven checked, byte-composed guest writes per call) | R3 `tick_only` | Proposed: write the KSYSTEM_TIME words through `perf::GuestMemFast`, and only when the interrupt time changed |
| F3 | Spilling eax/ecx/edx/esp through the context on every lifted-to-lifted call (ADR 0009 B3's "store all across calls") costs **2.1x** a call that passes them as C arguments and returns eax:edx in one register (+2.35 ns per call on the runner; same on the M1 up to noise) | R4 `ctx_global` vs `args` | **Recipe v1 amendment B3a (recommended, accepted under standing policy):** lifted-to-lifted calls pass live guest registers as arguments and return eax:edx in `x0`; spill to `ngb_guest_cur` only at kernel calls and preemption points (the ADR 0017 contract is unchanged). Lifter A/B at G1 decides (`recomp-engineer`) |
| F4 | At poll 64 the checkpoint cost is the clock read: +0.54 ns per back-edge with the host clock against +0.10 ns with the simulated clock on the runner | `ngb-sched-bench` B4 | Keep poll 64 (ADR 0014). At G2 measure `armGetSystemTick` on the A57; if it costs more than ≈ 20 cycles, re-check poll 256 |
| F5 | The fast guest accessor (`src/perf/guest_mem_fast.hpp`) is 1.41x faster than the shim's on a push-buffer-shaped parse and 1.13x on a pointer walk, bit-identical; the unchecked 4 GB window adds 1.29x more on the parse | R1, R2 | Adopt for runtime paths that walk guest memory (HLE draw path, FIFO parser, shim list walks); owners `gpu-renderer-engineer`, `kernel-shim` |

### PERF-11: MMIO classified after the lift (host, 2026-12-16, PR #92; standing policy)

**Problem.** In Chapter 1 gameplay (the PR #87 scene: 240-320 s of guest time, 4,800 frames, deterministic guest
clock) lifted code takes **198.1 MMIO faults per frame** (APU 58.9, NV2A 131.9, USB 7.0); the ADR 0018 fault path was
15.5 % of the guest thread, ≈ 4 ms per frame projected stock (E). The lifter emits plain loads and stores for them.

**Options measured** (same lift copy, `-O2`, M1 host, 3 interleaved runs each, medians; guest-visible counts identical
in every run: flips, kernel calls, push-buffer words and methods):

| Variant | Faults / frame | Direct bus calls / frame | Instructions / frame (H) | Cycles / frame (H) | Guest-thread CPU ms (H) |
|---|---|---|---|---|---|
| Base (plain lift) | 198.1 | 0 | 29.52 M | 8.61 M | 2.90 |
| A, constant addresses only (370 direct + 24 guarded sites) | 176.7 | 21.4 | 29.02 M (−1.7 %) | 8.43 M | 2.84 |
| **A, constant addresses + fault-site list** (86 functions, ≈ 2,420 guarded sites) | **0** | **198.1** | **25.08 M (−15.0 %)** | **6.94 M (−19 %)** | **2.33 (−20 %)** |
| B, every non-stack access checked, range compare (238k sites) | 0 | 198.1 | 28.12 M (−4.8 %) | 6.93 M (−20 %) | 2.31 |
| B, every non-stack access checked, page-class table | 0 | 198.1 | 27.94 M (−5.4 %) | 7.43 M (−14 %) | 2.49 |

Reading. Constant addresses alone catch few faults: most device accesses go through a base pointer the title loads
from memory, so the static pass cannot see them. The fault-site list (the harness's fault pcs mapped to lifted
functions, ADR 0018's feedback loop) catches all of them in this scene. B also removes every fault, but its check on
each of the 1.77 M accesses per frame costs ≈ 3.0 M instructions per frame more than A; the M1 hides that in cycles
(wide core), an A57 at an IPC near 1 will not (E), so instructions decide. The table check is no better than the range
compare (every device window lies in 0xFD000000-0xFEFFFFFF). Projected stock (×10, E): ≈ 29 → 23 ms per tick.

**Decision (PERF-11, standing policy).** `ngb build` stage apply-annotations classifies MMIO
(`tools/ngbtool/mmioclassify.py`), `NGB_MMIO_CLASSIFY=auto` by default:
- with a fault-site list (`NGB_MMIO_SITES`: the file a harness run wrote through `NGB_MMIO_SITES_OUT`, with
  `NGB_MMIO_SITES_BINARY` naming that run's binary, profiling build `GEN_OPT="-O2 -fno-inline"`; or a JSON list of
  lifted-function VAs): **option A**, constant device addresses direct, every access in the listed functions
  range-guarded. The stage maps the file to lifted functions itself (`tools/ngbtool/mmiosites.py`, a library with no
  command line, MMIO-CLI) and refuses both paths inside the repository or any git work tree; a list naming a function
  this lift lacks, or a generated header whose access macros have another shape, stops the stage;
- without one: **option B with the range compare** (`all`), which still beats the fault path (−4.8 % instructions).
- `const`, `all` and `off` stay selectable; `-DNGB_MMIO_GUARD_TABLE=1` selects the table check (measurement only).
Correctness does not depend on the classification: a rewritten site that is not MMIO at run time performs the
original access, and an unclassified one keeps the fault path (ADR 0018), which now also counts faults per pc
(`FaultLog::sites`). The site list names game code locations and stays local, like the lift.

**Follow-ups.** The site list covers the scenes that were profiled; a new scene's first faults show in
`mmio_faults` and the per-pc table, and a re-run of the stage with a refreshed list removes them. Measure the
Horizon fault cost (MEM-1) and both options on the A57 at G2.

## Consequences

- Good: every PR that touches the kernel shim, scheduler, audio mixer or perf primitives runs the G0 job and cannot
  silently make the runtime slower. The founder's hardware session at the end checks one set of binaries against
  numbers that already exist.
- Good: the frame budget makes the lifted-code target explicit: with the enforced runtime allocations (10.5 ms of
  33.3 ms on the game thread), the lifted code gets ≈ 22.8 ms per 2-tick frame, ≈ 11.4 ms per tick at stock (E).
- Bad: the projection factor (10) and the per-frame counts are estimates; G0.3 can pass while the game later misses
  its frame. That is why G1 and G2 stay go/no-go gates in ADR 0004.
- Bad: absolute budgets are calibrated to the GitHub arm64 runner (≈ 2.5x its medians); local runs on other hosts
  should read the ratios and the projection, not the absolute rows.
- Follow-ups: an `ngb-rt-bench` NRO (same sources, libnx timing) so the G2 and emulator runs use the same code; the
  F1/F2 patches; F3 in the lifter. Open questions PERF-1..PERF-3 in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md).
