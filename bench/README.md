# bench/: synthetic recompiled-code benchmark harness

Owner: `perf-engineer`. Design: [scripts/bench/README.md](../scripts/bench/README.md) and
[PERFORMANCE.md](../docs/architecture/PERFORMANCE.md). Results and the recipe they lead to:
[BENCH_RESULTS.md](../docs/architecture/BENCH_RESULTS.md), [ADR 0009](../docs/adr/0009-optimisation-recipe-v1.md).

Everything here is our own code (GPL-3.0-or-later). The kernels imitate the *shape* of x86 → C recompiler output;
they contain no game code, no game data and nothing derived from either. Results are **relative** (variant A against
variant B on the same machine); numbers from a Mac or a Linux runner are proxy numbers, never Switch numbers.

## Kernels

| Id | Imitates | Variants (first = baseline; `_ctl` = A' noise control) | PERFORMANCE.md lever |
|---|---|---|---|
| K1 | Render-list walk + vertex transform through `MEM32`-style guest loads/stores | `xr_volatile` (xboxrecomp), `nx_checked` (NX mask + page-table check), `plain_global`, `plain_checked`, `plain_mask`, `plain_window` (4 GB reserved window, no check) | 2, 13 |
| K2 | Register-heavy lifted integer code over a guest register file | `tls_struct` (NG), `global_struct`, `tls_cached_ptr`, `tls_scattered_layout` (struct layout), `locals` (MW non_volatile_as_local), `pinned_x19_x25` (GCC only: Switch and Linux) | 3 |
| K3 | 2048-function call graph split over 4 TUs, known targets | `direct`, `weak_defs`, `flat_table`, `xr_bsearch`; LTO/PGO are flag sets | 4, 7 |
| K4 | Data-dependent indirect calls (vtables), 4 monomorphic + 4 Zipf sites | `xr_bsearch` (22.5k entries), `flat_table`, `flat_table_ic`, `switch`, `devirt_guarded` | 7 |
| K5 | Flag producers (add/adc/cmp/test/xor/shl/dec) and jcc/setcc/adc readers | `eager_ctx`, `eager_packed`, `lazy_ctx`, `live_locals` (liveness-elided) | 8 |
| K6 | x87 stack code with precision control 24-bit, fsin/fcos, fistp | `memstack_pc`, `ssa_pc`, `ssa_float` (bit-exact), `ssa_float_fasttrig` (not exact) | 9 |
| K6S | SSE1 packed ops | `lanes_ctx`, `vector_ext` (GCC/clang vector extension → NEON) | 9 |
| K7 | Cooperative-scheduler checkpoints on the K3 graph | `poll_entry_global` (NX style), `poll_entry_tls`, `poll_backedge_only`, `no_poll_bound` | 10 |
| K8 | Latency probes (ns/op): timer read, thread CPU-time read, yield, thread ping-pong, fiber ping-pong | probes, no A/B | 11 |
| MIX | Game-thread-like mix of K1-K6S in fixed proportions, levers applied cumulatively | `xr_style` → `+mem_window` → `+regs_locals` → `+icall_flat_ic` → `+flags_live` → `+x87_ssa_float=recipe_v1` | 2, 3, 7, 8, 9 |

Every variant must reproduce its kernel baseline's checksum (return value + hash of its guest output region) in every
repetition; the only declared exception is `ssa_float_fasttrig`. The CSV records `checksum_ok` and `exact_required`.

## Protocol (fixed)

All variants of a kernel live in one binary and run interleaved, forward order on even repetitions and reverse on odd
ones (ABBA); the first repetitions are written as `warmup=1` and ignored; A' controls give the noise floor; a lever
"passes" only if its 95 % block-bootstrap interval lies entirely outside the noise band, which is the A' control's
largest deviation from 1 (its whole interval) and never less than 1 % (`scripts/analyze.py`, `MIN_EFFECT`). A control
whose interval excludes 1 widens the band; it does not void the run. Cross-build intervals over 3-6 rounds are
percentile ranges, not confidence intervals (with n = 3 they are just min..max).
Across flag sets, separate binaries run in interleaved rounds (forward, then reverse), paired by round.
Thread placement: Linux pins to the current core; macOS cannot pin, so the thread runs at
`QOS_CLASS_USER_INTERACTIVE` (performance cores); Switch pins to its start core.

## Run on a Mac or Linux (arm64 or x86-64)

```sh
make -C bench smoke                          # build ref_nx, quick run, verify checksums
bench/scripts/run_host.sh                    # full campaign: 14 flag sets + 2 PGO builds, 5 rounds (~10 min on an M1)
bench/scripts/run_host.sh --rounds 3 --flagsets "ref_nx lto" --pgo-bases ref_nx
python3 bench/scripts/analyze.py --ref ref_nx build/bench/results/*.csv
```

Outputs go to `build/bench/` (git-ignored). Close other heavy programs first; record `uptime` with the results.
`CC=gcc` selects the GCC PGO flow (`-fprofile-generate/-use`), otherwise clang's (`-fprofile-instr-*` +
`llvm-profdata`, found via `xcrun` on macOS).

## Run on a Switch

CI builds `ngb-bench-<flagset>.nro` for `nxref`, `o3`, `lto` and `recipe_v1` (artifact **ngb-bench**, workflow
`bench`). Local build: `make -C bench/switch` in the devkitA64 image or with devkitPro (repo path without spaces).

1. Copy the NROs to `/switch/` on the SD card. Optional `sdmc:/switch/ngb-bench/config.txt` (`reps=20`, `warmup=3`,
   `scale=0.5`, `seed=1`, `kernel=K1`, `autostart=1` to start without pressing A and exit when done).
2. Launch from the Homebrew Menu (full application mode preferred), press A, wait a few minutes, press + to exit.
3. CSVs land in `sdmc:/switch/ngb-bench/<flagset>-<time>.csv`. Run the NROs in A B B A order, handheld and docked.
4. Copy the CSVs under the repository (e.g. `build/bench/nx/`; the scripts only read files under the current
   directory or the repository), then `python3 bench/scripts/analyze.py --ref nxref build/bench/nx/*.csv`. For one
   NRO the within-binary table is what matters.

The app **never changes clocks**: it only reads them back (clkrst on 8.0.0+, pcv before) and marks every row with
`clock_ok`; rows at non-stock clocks (CPU ≠ 1020 MHz, GPU > 768 MHz or EMC > 1600 MHz) are rejected by the analysis.
On the Switch the analysis uses wall time (the thread is pinned); `thread_cpu_ns` comes from `svcGetInfo`
`ThreadTickCount`, whose granularity we have not verified.

## Files

| Path | What |
|---|---|
| `src/bench.h`, `src/harness.c` | Variant registry, protocol, CSV, SHA-256 of the binary |
| `src/gmem_select.inc` | The six guest-memory access strategies |
| `src/cg_gen.h`, `src/cg_body.h`, `src/cg_instance.inc` | Preprocessor generator for the 2048-function call graphs (no Python at build time) |
| `src/k*.c`, `src/*_body.inc`, `src/mix.c` | Kernels |
| `src/fiber_a64.S` | Minimal AArch64 context switch for the fiber probe |
| `src/platform_host.c`, `src/main_host.c` | macOS/Linux platform layer |
| `switch/` | libnx platform layer, NRO main, devkitA64 Makefile |
| `scripts/run_host.sh`, `scripts/analyze.py`, `scripts/check_csv.py` | Campaign, analysis (stdlib only), smoke check |
| `results/` | Committed proxy CSVs and summaries behind BENCH_RESULTS.md |
| `runtime/` | `ngb-rt-bench` (runtime hot paths: guest-memory accessors, kernel-shim calls, lifted-call ABI, audio mix), `budgets.json` and `make -C bench/runtime g0`, the gate G0 check ([ADR 0021](../docs/adr/0021-gate-g0-proxy.md), [FRAME_BUDGET.md](../docs/perf/FRAME_BUDGET.md)) |
| `scripts/check_budgets.py` | Budget check for G0 (absolute, ratio, per-frame); CI job `perf g0 (proxy, arm64)` |
