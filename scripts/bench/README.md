# scripts/bench: benchmark harness (design)

Status: **synthetic half (S) implemented in [`bench/`](../../bench/README.md)** (kernels K1-K8 plus a MIX kernel,
host and Switch builds, analysis, CI workflow `bench`); proxy results in
[BENCH_RESULTS.md](../../docs/architecture/BENCH_RESULTS.md). The implementation uses a C-preprocessor generator
instead of `synth/gen.py` and lives in `bench/` instead of `runner/`/`analysis/`. The game half (G) is still design.
Owner: `perf-engineer`; build integration: `build-ci-engineer`.
Background: [PERFORMANCE.md](../../docs/architecture/PERFORMANCE.md), [ADR 0004](../../docs/adr/0004-performance-strategy.md).

The harness has two halves:

1. **Synthetic microbenchmarks (S)**. They need no game data and can be written now. They test the codegen and
   runtime levers on code that has the *shape* of xboxrecomp output, and they produce gate G0.
2. **Game benchmarks (G)**. A protocol, a capture format and analysis scripts for the real game. The scripts are
   written now and tested on synthetic CSVs. Running them needs the founder's own copy, which stays outside the repo.

Nothing in this directory may contain or generate game bytes, game-derived code, saves or input recordings. Game
benchmarks read those from a path given by `NGB_LOCAL` (default `~/ngb-local/`).

## Planned layout

The leaf names are placeholders until the code lands.

| Path | Contents |
|---|---|
| `README.md` | This file |
| `synth/gen.py` | Generator: seed + kernel + variant flags → C sources. Pure Python, standard library only |
| `synth/runtime/` | A minimal "recomp runtime" stub: register struct, RAM arena, dispatch table, fibers. Our own code |
| `synth/kernels/` | Kernel templates K1-K8 (below) |
| `runner/host/` | CMake target for Linux/macOS (aarch64 and x86-64); CPU time via `clock_gettime(CLOCK_THREAD_CPUTIME_ID)` and, on Linux, `perf_event_open` for PMU counters |
| `runner/nx/` | libnx NRO target. Same sources; timing via `armGetSystemTick` and `svcGetInfo(InfoType_ThreadTickCount)`; reads clocks back via clkrst; writes CSV to `sdmc:/switch/ngb-bench/` |
| `analysis/compare.py` | Paired A/B with an 8-block bootstrap CI, a no-op control check and a stock-clock validator |
| `analysis/frames.py` | Game frame-capture CSV → speed, cadence, P50/P95/P99, share over 16.7/33.3/50 ms |
| `analysis/schema.md` | Column definitions (a copy of the tables below once they freeze) |
| `fixtures/` | **Synthetic** CSVs for testing the analysis scripts (generated, tiny, never from the game) |

## Synthetic kernels (S)

Each kernel is a generated program of N "guest functions" (default N = 2000, so it overflows the i-cache like real
recomp output) that runs a fixed workload. Variant flags switch exactly one lever at a time.

| Id | What it imitates | Variant flags (A = xboxrecomp-style baseline, B..= lever) | Lever in PERFORMANCE.md §4 |
|---|---|---|---|
| K1 | Guest memory traffic (struct walks, matrix and vertex loops) through `MEM32`-style macros | `volatile` vs plain; base in a global vs a pinned register; with or without a page-table bounds check; with or without `& 0x7fffffff` | 2, 13 |
| K2 | Register-heavy integer code over a guest register file | TLS struct vs a `__thread` pointer cached per function vs C locals vs pinned registers (`-ffixed-xN`) | 3 |
| K3 | A call graph of small functions, direct vs through weak aliases | direct / weak-alias; ±LTO; ±PGO (train on seed s, measure on seed s+1); with or without a function-order file | 4 |
| K4 | Indirect calls (vtables, callbacks) with a realistic target distribution (Zipf) | binary search / flat table / flat table + inline cache at the call site | 7 |
| K5 | Flag-producing ALU sequences followed by jcc/setcc | eager EFLAGS / liveness-elided / lazy (store operands, compute on read) | 8 |
| K6 | x87-style stack code (fld/fmul/fstp chains, fsin/fcos) and SSE1 packed ops | memory-array stack with TOP vs statically renamed SSA doubles; exact vs fast transcendentals; NEON vs scalar for SSE | 9 |
| K7 | Cooperative scheduler: function-entry checkpoints and fiber switches among 4-16 guest contexts | poll every entry vs back-edges only; round-robin vs a priority picker; poll mask 3/255 | 10 |
| K8 | Horizon threading facts (NRO only) | Latencies of: priority preemption on one core; 0x3B time slicing; `svcSetThreadActivity` pause→context-read→resume; exclusive vs preferred core mask; Horizon thread switch vs fiber switch; `ThreadTickCount` read cost | 11; TIMING_AND_THREADS options C/D |

Every kernel also has a **correctness oracle**: each variant must give the same checksum of guest RAM and registers
as variant A. A faster variant that changes the checksum is a failed variant.

### Microbenchmark output (one CSV row per measured repetition)

| Column | Meaning |
|---|---|
| `bench_ver` | Harness version |
| `git_commit` | Commit of this repository |
| `binary_sha256` | Hash of the binary that ran |
| `platform` | `nx` / `linux-aarch64` / `macos-arm64` / ... |
| `cpu_model` | Reported CPU model |
| `cpu_mhz_readback` | CPU clock read back during the run |
| `emc_mhz_readback` | Memory clock read back during the run |
| `mode` | `handheld` / `docked` / `na` |
| `kernel` | K1-K8 |
| `variant` | Variant flag set |
| `seed` | Generator seed |
| `rep` | Repetition number |
| `order_slot` | Position in the ABBA order |
| `thread_cpu_ns` | Thread CPU time |
| `wall_ns` | Wall time |
| `guest_insns_equiv` | Generator-reported guest instruction count (for ns per guest instruction) |
| `checksum` | Correctness oracle value |
| `pmu_cycles`, `pmu_insns`, `pmu_l1d_miss`, `pmu_br_miss` | PMU counters, Linux only; empty on NX |

### Microbenchmark protocol

1. Build the variants into one binary (so they share layout noise) and interleave them ABBA with ≥ 30 repetitions
   each. Discard the first 3 repetitions as warm-up.
2. Include an A-vs-A' no-op variant (identical code, different symbol) as the noise control.
3. On NX, refuse to report if any clock read-back is not stock (CPU 1020000000 Hz). Record the EMC clock, which
   differs between docked (1600 MHz) and handheld (1331.2 MHz).
4. Report the ratio B/A with a 95 % block-bootstrap CI. A lever "passes" only if its interval excludes 1.0 and the
   control's includes 1.0.
5. Proxy results (Jetson-class Tegra X1, Raspberry Pi 4, Apple Silicon) are labelled with their platform and never
   merged with NX numbers. G0 is judged on NX when possible, otherwise on a Tegra X1 proxy at 1020 MHz, and is flagged
   for NX confirmation.

## Game benchmarks (G): protocol

Scenes (ids from PERFORMANCE.md §2.4). The save and input file live in `$NGB_LOCAL/bench/`; only their SHA-256 goes
in reports.

| Id | Scene | Driving input | Window |
|---|---|---|---|
| B1 | Attract demo, heavy combat | none (title idle) | flips 1801-1920 (NX's window) |
| B2 | Opening | none | flips 31-120 |
| B3 | Heavy fight (e.g. Missions → Captivating Goddesses phase 1) | recorded pad stream | the live-combat window, excluding death and load |
| B4 | Chapter 1 traversal | recorded pad stream | fixed path, 120-frame windows |
| B5 | Menus and loading | scripted | reported separately, never averaged with gameplay |

Per run:

1. Read back the clocks at start and every 5 s. A non-stock read-back marks the run `boosted`.
2. Warm-up: skip the first 30 flips of each scene. Tag frames with a pipeline-cache miss and exclude them from P99
   (but count them).
3. For A/B: flip a runtime setting every 8 frames (timing) or every 2 s (image checks), in ABBA order. Log every
   change. Run a no-op control session first.
4. One measured process at a time. Same chip revision and mode within a comparison.

### Frame capture schema

One row per guest tick (`T`) and one per presented frame (`P`), in one CSV with a `kind` column.

**`T` (tick) rows**

| Column | Meaning |
|---|---|
| `tick` | Guest tick index |
| `frame` | Frame the tick belongs to |
| `t_start_tick`, `t_end_tick` | System ticks at 19.2 MHz |
| `game_cpu_ns` | ThreadTickCount delta |
| `polls` | Checkpoint polls |
| `fiber_switches` | Fiber switches |
| `irqs` | Interrupts delivered |
| `ticks_this_frame` | The game's ticks-per-frame value |

**`P` (present) rows**

| Column | Meaning |
|---|---|
| `frame` | Frame index |
| `t_guest_flip` | System tick of the game's flip |
| `t_queue` | System tick of the queue to the display |
| `t_acquire_next` | System tick of the next acquire |
| `swap_interval` | Swap interval in use |
| `render_cpu_ns` | Render-thread CPU time |
| `gpu_ns` | GPU time, already ×1.627 per MW |
| `draws` | Draws |
| `pipeline_misses` | Pipeline-cache misses |
| `mode` | Docked / handheld |
| `cpu_hz`, `gpu_hz`, `emc_hz` | Last read-back clocks |

**Header lines (`#`):** the NRO SHA-256, git commit, settings hash, scene id, the save and input hashes, firmware
version and console revision (Erista or Mariko, where it can be read).

**Derived by `analysis/frames.py`:**

| Metric | Definition |
|---|---|
| Speed | ticks / (wall seconds × 60), per 10 s window |
| Cadence | share of `t_queue` intervals ≠ nominal ± 2 ms |
| Distribution | P50/P95/P99 of game CPU per tick and per frame |
| Long frames | share of frames over 16.7 / 33.3 / 50 ms |

Never derive fps from the inverse of CPU time.

## Licence and data rules

- All harness code will be ours (GPL-3.0-or-later). Ideas from MW/NX are cited, not copied. If code is ever taken,
  record it in `docs/ATTRIBUTION.md` first.
- `scripts/check-no-game-data.sh` blocks directories named `generated/` and similar. The synthetic generator writes
  to `build/bench/` (git-ignored), never into the tree.
