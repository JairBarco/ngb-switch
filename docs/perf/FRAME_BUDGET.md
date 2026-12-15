# Per-frame CPU budget (gate G0, proxy)

Owner: `perf-engineer`. Gate definition: [ADR 0021](../adr/0021-gate-g0-proxy.md). Raw rows:
[BENCH_RESULTS.md §10-11](../architecture/BENCH_RESULTS.md). Budgets and counts: [bench/runtime/budgets.json](../../bench/runtime/budgets.json),
checked by `bench/scripts/check_budgets.py` in the CI job **perf g0 (proxy, arm64)**.

> **No number on this page is a Switch measurement.** "Proxy" = measured by us on the GitHub `ubuntu-24.04-arm` runner
> (gcc 13, `-O2`, pinned to one core, 7 rounds, medians; workflow `perf-g0`, run 49630683731, PR #38), label (P).
> "Projected stock" = proxy × 10, our estimate (E) for a Cortex-A57 at 1020 MHz (PERFORMANCE.md §5: NX measured an 8-9x
> host-to-Switch gap; rounded up). Per-frame counts are planning estimates (E) until G1 counts them in the real game.
> Not fps: nothing here says how fast the game will run, only how much of the frame the runtime around it takes.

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

**G1 (needs the disc, on PC and host):** real per-frame counts from the runtime's counters (kernel calls, switches,
back-edges, push-buffer words, guest-memory accesses by the HLE path) replace every (E) count above; the lifted code's
tick cost and its hot functions; B3a and the other recipe items as lifter A/B builds; the renderer-CPU row from a
recorded (local, never committed) draw stream; the 2-tick mode (ADR 0004 G1).

**G2 (final build, on the console at stock clocks, once):** the proxy-to-A57 factor (10, E) measured with the same
benches as NROs (`ngb-bench-*.nro`, `ngb-sched.nro`, and an `ngb-rt-bench` NRO, still to be written); `armGetSystemTick`
cost (F4, decides poll 64 vs 256); TLS cost under `-mtp=soft` (ADR 0009 B4); the 4 GB window (BENCH-1); the old G0
criterion (levers 2, 3, 4, 7 ≥ 30 % on the A57); GPU time; then ADR 0004's MVP and stretch tables.
