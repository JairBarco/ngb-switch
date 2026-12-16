# Per-frame CPU budget (gate G0, proxy)

Owner: `perf-engineer`. Gate definition: [ADR 0021](../adr/0021-gate-g0-proxy.md). Raw rows:
[BENCH_RESULTS.md §10-11](../architecture/BENCH_RESULTS.md). Budgets and counts: [bench/runtime/budgets.json](../../bench/runtime/budgets.json),
checked by `bench/scripts/check_budgets.py` in the CI job **perf g0 (proxy, arm64)**.

> **No number on this page is a Switch measurement.** "Proxy" = measured by us on the GitHub `ubuntu-24.04-arm` runner
> (gcc 13, `-O2`, pinned to one core, 7 rounds, medians; workflow `perf-g0`, run 49630683731, PR #38), label (P).
> "Projected stock" = proxy × 10, our estimate (E) for a Cortex-A57 at 1020 MHz (PERFORMANCE.md §5: NX measured an 8-9x
> host-to-Switch gap; rounded up). Per-frame counts in the tables below are planning estimates (E) for gameplay; the
> counts measured so far (section G1 below) are from the title's idle present loop and are far lower, so they do not
> replace the gameplay estimates yet.
> Not fps: nothing here says how fast the game will run, only how much of the frame the runtime around it takes.

## G1: measured on the lifted title (host, 2026-12-15)

> **Host numbers (H) and projections (E), not Switch measurements.** Measured on the founder's lift with the local
> host harness (`tools/host-boot`, ADR 0023) on an Apple M1 (8 cores, macOS, Apple clang), lifted code at `-O2`
> (ADR 0009 A1), runtime `-O2`. Only aggregate counts and timings are published; logs, binaries and the lift stay in
> `~/ngb-local` (AGENTS.md). Build hash: branch `feat/perf-g1` on `203b07f` (main with #48, #56).
>
> **What state was measured.** After GPU init the title sits in a steady 60 Hz present loop and does not advance
> (the M4 work on why is separate). So these counts describe that **idle present loop**, not gameplay: they are the
> floor of a frame, not its cost in a level. The gameplay counts stay (E) below until the title advances.

Method. Counters behind `NGB_PERF` (off by default, compiled out; `src/recomp_rt/ngb_perf.h`): level 1 counts
lifted-function entries (`RECOMP_ENTRY`), spin back edges, host-to-guest entries, and switches a two-state host timer
(lifted vs runtime) at the kernel trampoline, `ngb_rt_enter` and the spin hook; level 2 also counts every lifted
guest-memory access (through `XBOX_PTR`, 32-bit units) and every kernel-shim checked access (`GuestMemory::ptr`).
Lifted chunks get the hooks through a force-included header (`ngb_gen_prelude.h`, formerly `ngb_perf_gen.h`), so generated code is not edited.
Kernel calls, indirect calls, fiber switches, MMIO faults and push-buffer counts come from the existing runtime,
scheduler, fault-log and NV2A counters. The guest clock is simulated (ADR 0014), so runs are deterministic and host
time is pure work. **Steady state per frame = (run to 120 s guest − run to 30 s guest) / 5,400 frames**, which
removes boot; one frame = one 60 Hz vblank and one flip. Timings: medians of 5 runs per variant.

```sh
make -C tools/host-boot NGB_GEN_DIR=<lift> NGB_HOST_OUT=~/ngb-local/host-boot-perf1 NGB_RT_CFLAGS=-DNGB_PERF=1 \
  GEN_OPT="-O2 -DNGB_PERF=1"   # every lifted file gets src/recomp_rt/ngb_gen_prelude.h (since PR #67)
~/ngb-local/host-boot-perf1/ngb-host-boot --xbe <xbe> --root <root> --time-limit-ms 120000 --log /dev/null  # then 30000
```

### Per-frame counts (steady idle present loop, per 16.7 ms frame; double them for the 33.3 ms column)

| Count | Per frame (H, measured) | FRAME_BUDGET planning value per 16.7 ms (E, gameplay) |
|---|---|---|
| Lifted function calls (entries) | **88.2** (84.2 lifted-to-lifted + 4.0 host-to-guest entries) | 150,000 (B3a row: 300,000 per 33.3 ms) |
| Indirect calls (`RECOMP_ICALL*`) | **4.0**, all of them kernel thunks | — |
| Kernel calls | **4.0** | 500 |
| Guest-memory accesses, fast path (lifted code, direct window) | **174,152** (170,667 of them in one busy-wait loop; ≈ 3,485 outside it) | — |
| Guest-memory accesses, slow path (kernel-shim checked accessor, incl. the NV2A RAM view) | **309** | 75,000 (list walks + HLE reads) |
| Guest-memory accesses, fault path (MMIO through the ADR 0018 handler) | **35.2** | — |
| Fiber switches | **333.3** (2 per spin pause) | 200 |
| Spin back edges / spin pauses | **170,667 / 166.7** (pause every 1,024 iterations, 100 µs guest each) | 250,000 back-edge checkpoints |
| Interrupts / DPCs / timers | 2.0 / 3.0 / 1.0 | — |
| Push-buffer words / methods | **249 / 194** (1 flip) | 60,000 words |

### Host time per frame and projection to stock (proxy factor 10, (E))

| Build (M1, `-O2`) | Host ms/frame (H) | Lifted / runtime (H) | Projected stock ms (E, ×10) |
|---|---|---|---|
| Counters off | **0.191** | — | **1.9** |
| `NGB_PERF=1` (timer on; +15 % from the counter in the spin loop) | 0.220 | 0.202 / 0.018 (92 % / 8 %) | lifted ≈ 1.8, runtime ≈ 0.18 |
| A/B: spin pause every 64 iterations (`NGB_PERF_SPIN_MASK=63u`), same flips, kernel calls and faults | 0.117 (−0.103) | 0.100 / 0.017 | −1.0 |
| A/B: register block a plain global, not `__thread` (ADR 0009 B4) | 0.220 (−0.3 %, noise) | 0.202 / 0.018 | 0 on this host (the Switch's `-mtp=soft` TLS helper cannot be shown on the M1, (U)) |
| A/B: flat indirect-call table (`NGB_PERF_FLAT=1`, ADR 0009 B6) | 0.221 (+0.2 %, noise) | 0.203 / 0.018 | 0 here: no title-code indirect calls in this loop |

Where the lifted 0.20 ms goes (H): about 0.10 ms is the busy-wait loop (0.64 ns per back edge, from the A/B), and
about 0.08 ms is the 35 MMIO faults, at ≈ 2.2 µs per bare SIGSEGV round trip on this Mac (local microbenchmark: a
`PROT_NONE` load, handler steps the PC; decode and device work come on top). The title's own non-waiting work is
≈ 0.01-0.02 ms per frame. The runtime's 0.018 ms is 333 fiber switches, 167 timed delays and 4 kernel calls.

**Against the budgets (this state only):** projected ≈ 1.9 ms per 16.7 ms frame (3.8 ms per 33.3 ms frame) for
lifted code plus runtime, against 16.7 / 33.3 ms: **pass, for the idle present loop**. This does not pass G1: the
gameplay tick is not measured yet, and the M1 is faster than the CI runner the ×10 factor was set on, so ×10 is if
anything optimistic for M1 numbers (E).

### B3a (registers as C arguments vs the shared context)

Not runnable as a lifter A/B: the pinned toolkit's lifter (`tools/recomp/__main__.py` at `7f884229`) has no option
for it; every lifted function is `void(void)` with registers in the `g_regs` block (`recomp_types.h`, "All translated
functions are void(void)"). Estimate from the counts: 84.2 lifted-to-lifted calls per frame × 2.35 ns (F3, runner,
(P)) = 0.0002 ms proxy, **≈ 0.002 ms stock per frame (E): nothing in this state.** In gameplay the saving is
`calls per frame × 23.5 ns` at stock (E); it reaches 1 ms at ≈ 43,000 calls per 16.7 ms frame. B3a stays in recipe v1
as accepted (PERF-3) but moves behind the measured items below until a gameplay count exists.

### Top 3 optimisations by expected ms saved (this state; stock ms per 16.7 ms frame, (E))

1. **Spin waits: pause sooner, then block on the event** (owners `recomp-engineer` for `RECOMP_SPIN`, scheduler for
   the wait). Pausing every 64 iterations instead of 1,024 measured −0.103 ms host per frame with identical guest
   behaviour: **≈ −1.0 ms stock**. The macro is the toolkit's, so the game build would override it the same way
   `ngb_perf_gen.h` does. Blocking until the next timer or interrupt instead of a 100 µs timed delay also removes
   most of item 3.
2. **No MMIO faults on known register sites** (ADR 0009 B1's lift-time MMIO classification, or a direct bus call at
   sites that only ever touch NV2A/APU registers; owner `recomp-engineer`). 35 faults per frame ≈ 0.08 ms host:
   **≈ −0.8 ms stock**, more if Horizon's exception entry costs more than a macOS signal (U, MEM-1: no Horizon fault
   path exists yet).
3. **Fewer scheduler round trips per wait** (scheduler/glue): 333 fiber switches and 167 timed delays per frame are
   the runtime's whole 0.018 ms host: **≈ −0.15 ms stock** if waits block on the event (follows from item 1).

Then, for gameplay once it runs: B3a (above), B4 (TLS on Switch, U) and B6 (flat table; the generated
`recomp_dispatch_init` exists but our runtime never calls it, so title-code indirect calls use the binary search).

**Status (PR #67):** items 1 and 3 are done (section below). Item 2 stays open (`recomp-engineer`).

### Entry checkpoints and spin waits (host, 2026-12-15, PR #67)

> Host numbers (H) on the same Apple M1, projections (E) ×10 as above, **proxy, not Switch measurements**. Lift: the
> founder's local lift with the #61 fiber hook (a private copy, `~/ngb-local`); only counts and timings published.
> Build hash: branch `feat/perf-entry` (main `9e76d91` + this PR). Since #61 the title gets past the old present loop:
> it loads (≈ 260 files) during the first 30 s of guest time, then sits at its first interactive screen.

**Why.** #61 armed the function-entry checkpoint (ADR 0023, TIMING_AND_THREADS option A). With the toolkit's
`RECOMP_ENTRY` that makes **every** lifted entry an out-of-line call (`recomp_capture_entry`), which only counts down
to the every-64th checkpoint: the review estimated ≈ 3.5 ms per frame at stock for 150,000 gameplay entries (E).

**What changed.** (1) `src/recomp_rt/ngb_gen_prelude.h`, force-included into every lifted file (host-boot and the
Switch Makefile), redefines `RECOMP_ENTRY` as an inline countdown of a plain global: one load, decrement, store and
not-taken branch; only every 64th entry calls `ngb_rt_entry_slow()` (checked in the A64 object of the synthetic
fixture: `ldr/sub/str/cmp/b.le`, no call on the fast path). (2) #60's item 1: the same prelude pauses a busy-wait every
64 back edges instead of 1,024 (plain static counter, no TLS). (3) #60's items 1 and 3: the spin hook blocks in
`Scheduler::spin_wait()` until the next delivered interrupt, timer or DPC (at most 100 µs while another thread is
ready, up to the next deadline when none is) instead of a fixed 100 µs delay.

Method as above (steady state = (120 s − 30 s) / 5,400 frames; "loading" = the first 30 s / 1,800 frames, which
includes process start and XBE load), medians of 5 runs per variant, all variants in one batch on a shared machine.
Guest-visible results are unchanged in every variant: 7,187 flips / 7,200 vblanks, 264 files opened, 3,829,160 kernel
calls, 8 threads; MMIO faults 397,545 → 395,625 (a polled register is read fewer times).

| Build (M1, lifted `-O2`, counters off) | Steady host ms/frame (H) | Loading host ms/frame (H) | Steady, projected stock ms (E, proxy ×10) |
|---|---|---|---|
| Before (main `9e76d91`) | **0.309** | 1.517 | **3.1** |
| Inline entry countdown only (`-DNGB_SPIN_MASK=1023u`, `NGB_SPIN_TIMED=1`) | 0.307 | 1.478 (−0.039) | 3.1 |
| All three (this PR) | **0.202** (−0.107) | **1.389** (−0.128) | **2.0** (−1.1) |

Per-frame counts (`NGB_PERF=1`, steady / loading): lifted entries **2,253 / 36,410** (unchanged); spin back edges
168,454 → **232**; spin pauses 164.5 → **3.6**; fiber switches 338 → **13.9**; entry checkpoints = entries / 64; kernel
calls 78 / 1,894 (unchanged). With counters on: steady 0.343 → 0.204 ms, loading 1.589 → 1.439 ms (H).

Reading. The inline countdown saves **≈ 1.0 ns host per lifted entry** (loading phase: −0.039 ms over 36,410 entries
with counters off, −0.034 ms with them on), so **≈ 10 ns per entry at stock (E)**: ≈ −0.02 ms per frame in today's
steady state, ≈ −0.36 ms in the loading phase and **≈ −1.5 ms per 16.7 ms frame at the 150,000-entry gameplay planning
count (E)**, which is less than the review's 3.5 ms estimate (that used F3's 2.35 ns per call; the measured
out-of-line call costs ≈ 1 ns on the M1). The spin changes save ≈ 0.1 ms host per frame in both phases
(**≈ −1.0 ms stock, E**), matching #60's A/B. The lifted/runtime split of the `NGB_PERF` timer is not comparable across
these builds (the entry hook and the blocked spinner now run in the runtime mode); use the wall rows. Not separated:
pause-every-64 vs event blocking (#60 measured the first alone at −0.103 ms).

What is left in the steady 0.20 ms (H): mostly lifted code, of which ≈ 0.11 ms is the ≈ 50 MMIO faults per frame (≈ 2.2 µs each)
(item 2 above), and the Switch TLS helper (`__aarch64_read_tp` on every `g_regs` access under `-mtp=soft`, visible
in the same A64 object; ADR 0009 B4, U until measured on the console).

### Build profile (ADR 0026, host, 2026-12-15)

> Host (H) and proxy (P) numbers, not Switch measurements. The game NRO now links the runtime and the lifted C with
> LTO and compiles lifted references to runtime globals as hidden (no GOT loads). Loading phase on the M1 host:
> 1.400 → 1.339 ms/frame with thin LTO of everything (−4.4 %), 1.322 with full LTO (−5.6 %); `-O3`, runtime-only
> LTO and hidden references alone were inside the noise on the host.
> Hidden references: 1.15x on a lifted-shape arm64 microbenchmark (P). Steady idle loop unchanged (0.19 ms). Switch
> build: +11 % wall time, 1.6 GB link, NRO +0.1 %. Details: [ADR 0026](../adr/0026-game-build-optimisation-profile.md).

## Frames

- **30 fps (MVP, ADR 0004):** the game's 2-tick mode, one presented frame per **33.3 ms** = 2 logic ticks + 1 render.
  Counts below are per 33.3 ms frame. This column is enforced by G0.
- **60 fps (stretch):** one tick per **16.7 ms**, P99 per tick ≤ 15.5 ms (ADR 0004). The 16.7 ms column takes half of
  each per-frame count and half the allocation; it is reported, not enforced.

## Game thread (one guest CPU, one core)

| Subsystem | Per 33.3 ms frame (E) | Proxy cost per op (P) | Proxy ms/frame (P) | Projected stock ms (E) | Budget @ 33.3 ms | Budget @ 16.7 ms | Status 30 / 60 |
|---|---|---|---|---|---|---|---|
| Kernel-shim calls, implemented exports (R3 InterlockedIncrement) | 1,000 calls | 36.6 ns | 0.037 | 0.37 | 1.0 | 0.5 | pass / pass |
| Scheduler switches, fibers (B2 event ping-pong) | 400 switches | 64.2 ns | 0.026 | 0.26 | 0.5 | 0.25 | pass / pass |
| Back-edge checkpoints, poll 64, host clock (B4 minus baseline) | 500,000 back-edges | +0.54 ns | 0.272 | 2.72 | 3.0 | 1.5 | pass / pass |
| Push-buffer parse, fast accessor (R2) | 120,000 words | 1.41 ns | 0.169 | 1.69 | 2.5 | 1.25 | pass / pass |
| Guest list walks, pointer chasing, fast accessor (R1) | 50,000 accesses | 2.35 ns | 0.118 | 1.18 | 1.5 | 0.75 | pass / pass |
| HLE state reads, sequential, fast accessor (R2 shape) | 100,000 accesses | 1.41 ns | 0.141 | 1.41 | 2.0 | 1.0 | pass / pass |
| **Runtime total on the game thread** | | | **0.761** | **7.61** | **10.5** | **5.25** (proj. 3.80) | **pass / pass** |
| **Lifted game code** (both ticks, + its own render-list preparation) | needs the disc | — | — | **G1** | **≤ 22.8** (33.3 − 10.5) | **≤ 11.7** per tick (15.5 − 3.8) | G1 / G2 |

Reading: if the runtime stays inside its allocation, the lifted code has about **11.4 ms per tick** at stock for 30 fps
(22.8 / 2) and about **11.7 ms** for 60 fps (E). PERFORMANCE.md §1 projects today's fork at 26-31 ms per tick at stock
(E); ADR 0004 and BENCH_RESULTS.md §6 explain why recipe v1 alone does not close that gap and what else is needed (the
2-tick mode, the HLE draw path, native rewrites).

## Other cores

| Subsystem | Core | Per 33.3 ms frame | Proxy ms/frame (P) | Projected stock ms (E) | Budget @ 33.3 ms | Status |
|---|---|---|---|---|---|---|
| Audio mix, 32 resampled voices (R6) | audio + I/O core | 2 × 16.7 ms of 48 kHz stereo | 0.212 | 2.12 | 8.0 (24 % of a core) | pass |
| Renderer CPU: Vulkan recording, state diffing, pipeline lookups | render core | real draw stream | — | **G1** (synthetic draw stream: G0 follow-up) | 25 (E) (NX: 11.8 ms at 1785 MHz, (M) PERFORMANCE.md §1) | open |
| GPU | GPU | — | — | **G2** | 33.3 / 16.7 | open |

## Reported, not enforced (findings, ADR 0021)

| Item | Per frame (E) | Proxy ms (P) | Projected stock ms (E) | What it means |
|---|---|---|---|---|
| Push-buffer parse through the shim accessor instead of the fast one | 120,000 words | 0.234 | 2.34 | +0.65 ms per frame if the FIFO parser used `GuestMemory` (F5) |
| Calls to STUB exports (debug trace path, 600 ns each) | 50 calls | 0.030 | 0.30 | F1: fix in `Diag`, proposed to the kernel-shim owner |
| Lifted call ABI: context spill vs register arguments (+2.35 ns per call) | 300,000 calls | 0.705 | **7.05** | F3: the largest item on the page; recipe amendment B3a, lifter A/B at G1 |

## How to reproduce

```sh
make -C bench/runtime g0            # equivalence test, ngb-rt-bench, ngb-sched-bench, budget check, report in build/g0-report.md
make -C bench/runtime bench ROUNDS=7
python3 bench/scripts/check_budgets.py --budgets bench/runtime/budgets.json bench/runtime/build/*.csv
```

The absolute budgets are calibrated to the CI runner. On another host (a Mac, an emulator) read the ratio rows and the
projection; absolute rows may fail there for reasons unrelated to the change. Emulator runs, when they exist, are
labelled "emulator-verified, console unconfirmed" (EMU) and never replace a row on this page.

## Open items

**G1 (needs the disc, on PC and host):** the counters exist (`NGB_PERF`, section G1 above) and have measured the
idle present loop; gameplay per-frame counts (kernel calls, switches, back-edges, push-buffer words, guest-memory
accesses) still have to replace every (E) count once the title advances (M4); the lifted code's
tick cost and its hot functions; B3a and the other recipe items as lifter A/B builds; the renderer-CPU row from a
recorded (local, never committed) draw stream; the 2-tick mode (ADR 0004 G1).

**G2 (final build, on the console at stock clocks, once):** the proxy-to-A57 factor (10, E) measured with the same
benches as NROs (`ngb-bench-*.nro`, `ngb-sched.nro`, and an `ngb-rt-bench` NRO, still to be written); `armGetSystemTick`
cost (F4, decides poll 64 vs 256); TLS cost under `-mtp=soft` (ADR 0009 B4); the 4 GB window (BENCH-1); the old G0
criterion (levers 2, 3, 4, 7 ≥ 30 % on the A57); GPU time; then ADR 0004's MVP and stretch tables.
