# ADR 0026: Compile and link profile of the game NRO (LTO, hidden lifted references; PGO and ordering plumbing)

- Status: Accepted (2026-12-15, standing policy)
- Date: 2026-12-15
- Deciders: founder (accepts, standing policy); proposed by `perf-engineer`
- Related: [ADR 0009](0009-optimisation-recipe-v1.md) part A (flags for generated code; this ADR measures A1, A2, A4,
  A5 on the real lift and implements A6's plumbing), [ADR 0021](0021-gate-g0-proxy.md) (labels, gates),
  [ADR 0022](0022-m3-link-runtime.md) (the game build rules), [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md),
  [ROADMAP M7](../ROADMAP.md) ("LTO, PGO and function ordering from a console profile")

Labels as in ADR 0021: **(H)** measured by us on the local macOS host harness, **(P)** measured by us on a proxy,
**(E)** our estimate, **(U)** unverified. **No number in this ADR is a Switch measurement.** Build numbers (wall time,
NRO size, link memory) are from the pinned devkitA64 image and are real for that toolchain, but they were taken under
x86 emulation on an Apple M1 (colima, 4 vCPUs, 6 GiB), so only their ratios carry over to another machine.

## Context

The game NRO compiles ≈ 90 MB of lifted C (54 files, ≈ 11.5k functions; aggregate figures from the founder's local
lift, which stays in `~/ngb-local`) with `-O2 -fno-strict-aliasing -fwrapv` and links it with our runtime. ADR 0009
part A chose flags from synthetic kernels (`bench/`); nobody had measured them on the real lift, LTO was not on, and
PGO and function ordering had no hook in the build. M7 asks for the best configuration, measured where possible.

## Method

- **Host (H):** `tools/host-boot` (Apple M1, macOS, Apple clang) on a private copy of the lift
  (`~/ngb-local/build/gen-lto`), one build per configuration, all run interleaved (round-robin) on the same machine.
  Every run starts from a fresh copy of one root snapshot (saves and cache partition), because the title writes its
  cache and saves and later runs otherwise take another path. Metric: host ms per frame over the first 30 s of guest
  time (1,800 frames: loading ≈ 265 files, ≈ 36k lifted entries per frame, the busiest phase the title reaches
  today); 15 runs per configuration, median. The steady idle loop after loading (FRAME_BUDGET.md G1) was also
  measured (7 runs): every configuration is 0.19 ms/frame within noise there, as expected for a loop that mostly
  waits. Guest-visible results are identical in every configuration and run (1,787 flips per 30 s, 265 files,
  3,408,678 kernel calls, 122,660 MMIO faults at 30 s; 3,829,166 and 395,625 at 120 s).
- **Switch build:** the repository Makefile in a staged tree outside the repo, the same `docker run` as
  `tools/ngbtool/switchbuild.py` with the pinned image, `make -j4`, the same lift; wall time of the full build, NRO
  size, and the peak memory of a link-only rerun (cgroup `memory.peak`).
- **Codegen check:** relocations of the lifted objects (synthetic fixture in CI; aggregate counts on the real lift).
- **Proxy (P):** ADR 0009's `bench/` campaign (BENCH_RESULTS.md §4-5) for `-O3`, LTO and `-mcpu`; a local
  lifted-shape microbenchmark for hidden references on arm64 Linux (`tools/perf/lifted_shape/`, generated
  synthetic C). CI's arm64 runner already runs the `bench/` campaign; the microbenchmark is not in CI (it measures one codegen difference the CI
  fixture check already guards).

## Results

Base: `main` at `9f52401` plus this branch (before #66 added the renderer to the game NRO). Configurations named
by what differs from the old profile (lifted `-O2 -fno-strict-aliasing -fwrapv`, runtime `-O2`, no LTO).

**Host ms per frame (H)**, Apple M1, Apple clang, loading phase (first 30 s of guest time), median of 15 interleaved
runs; the earlier 7-run batch in brackets. Host build: wall time on 8 jobs, same machine (shared, so ±20 %).

| # | Configuration (host clang equivalent) | Host ms/frame (H) | vs old | Host build (H) |
|---|---|---|---|---|
| h0 | old profile | **1.400** [1.372] | — | 85 s (while a Switch build ran; ≈ h2's 35 s alone, E) |
| h1 | lifted `-O3` | 1.389 [1.406] | −0.8 % [+2.5 %]: noise | 45 s |
| h2 | hidden lifted references (`NGB_GEN_HIDDEN=1`) | 1.417 [1.361] | +1.2 % [−0.8 %]: noise (likely because Apple's linker relaxes GOT loads, U) | 35 s |
| h3 | LTO, runtime only (`-flto=thin`) | 1.372 [1.383] | −2.0 % [+0.8 %]: noise | 48 s |
| h6 | h3 + hidden | 1.389 [1.317] | −0.8 % [−4.0 %]: noise | 34 s |
| h4 | LTO, runtime + lifted C (`-flto=thin`) | **1.339** [1.306] | **−4.4 %** [−4.8 %] | 54 s |
| h5 | LTO, runtime + lifted C (full `-flto`) | **1.322** [1.267] | **−5.6 %** [−7.7 %] | 157 s, 2.9 GB RSS |

Steady idle loop after loading (7 runs): 0.187-0.196 ms/frame for every configuration, inside the noise.

**Switch build** (devkitA64 GCC 15.2 in the pinned image, `make -j4`, x86 emulation on the M1; real lift):

| # | Configuration | Build wall | Link-only rerun | Link peak memory | NRO bytes | `.text` |
|---|---|---|---|---|---|---|
| s0 | old profile (`NGB_LTO=0 NGB_GEN_HIDDEN=0`) | 313 s | 5 s | 0.29 GB | 25,057,477 | 23.91 MB |
| s2 | LTO runtime only + hidden (`NGB_LTO=rt`) | 325 s | 14 s | 0.80 GB | 24,840,389 (−0.9 %) | 23.75 MB |
| s3 | **LTO runtime + lifted C + hidden (new default)** | **348 s (+11 %)** | 257 s | **1.61 GB** (2.51 GB whole build) | **25,086,149 (+0.1 %)** | 24.00 MB |

Re-checked after merging `main` with #66 (renderer, presenter and input in the game NRO): the default profile
builds the real lift in 389 s with a 1.62 GB link peak; NRO 25,172,165 bytes.

GCC partitions the LTO link (`-flto=<CPUs>`, balanced partitions, 4 LTRANS jobs here), so the 2.2M-line lift links in
about four minutes in a 6 GiB VM; the fear in PERFORMANCE.md lever 4 (LTO memory on a generated codebase) does not
materialise at this size.

**Codegen (real lift, aggregate counts):** with `NGB_GEN_HIDDEN=1` the lifted objects lose all **30,941** GOT address
loads (`g_xbox_mem_offset`, the entry countdown, other runtime globals) and all **11,864** initial-exec TLS GOT loads
of the register block (now local-exec adds); `.text` shrinks by 158 KB. GNU ld does not relax these GOT loads for
AArch64 (checked: `adrp`+`ldr` stays after the link); Apple's linker probably does (U), which would explain why the
host shows nothing.

**Proxy (P):**

| Item | Result | Source |
|---|---|---|
| Hidden lifted references | **1.15x** faster (median of 9 runs, two sessions: 43.8 → 38.2 and 44.3 → 38.6 ms; same checksum) on a lifted-shape microbenchmark: 4,000 functions with the inline entry countdown, a TLS register block and guest accesses through a global offset; `-O2 -fPIE`, linked `-pie`, gcc 13, arm64 Linux in the colima VM on M1 cores (not an A57) | [`tools/perf/lifted_shape/`](../../tools/perf/lifted_shape/run.sh), synthetic (no game data) |
| LTO | K3 1.07x / 1.12x, K7 1.08x / 1.18x (call-heavy kernels), no loss elsewhere; M1 clang / arm64 runner gcc | [BENCH_RESULTS.md](../architecture/BENCH_RESULTS.md) §4-5 |
| `-O3` | No gain except gcc vectorising per-lane SSE loops; K2 0.94-0.95x on both | same |
| `-mcpu=cortex-a57` | Within noise; and `gcc -Q --help=target` shows it equals today's `-march=armv8-a+crc+crypto -mtune=cortex-a57` minus `+crypto` | same; local `gcc -Q` in the image |

The A57 is narrower than the M1 and pays more for each dependent load, so the hidden-reference gain should be at
least as large there (E, U until G2).

**Flags examined and not adopted:**

- `-O3`: no gain on host (h1) or proxy; ADR 0009 A1 stands.
- `-fvisibility=hidden`: changes definitions only; in a probe the lifted code's `extern` reads still went through the
  GOT. The prelude's `#pragma GCC visibility push(hidden)` (after the C library headers, so a host libc keeps default
  visibility) is what removes them, hence `NGB_GEN_HIDDEN`.
- `-fno-plt`: in a static PIE it turns every direct `bl` into `adrp`/`ldr`/`blr` through the GOT (probe). Rejected.
- `-ffunction-sections` + `--gc-sections`: already on (the Makefile, and `--gc-sections` in libnx's `switch.specs`).
  `-fdata-sections` not measured on the lift: `.data` + `.rodata` are ≈ 100 KB of a 25 MB NRO.
- `-mcpu=cortex-a57`: same tuning as today's flags, minus crypto; nothing to gain.
- `-fno-strict-aliasing -fwrapv`: kept, required for lifted code (ADR 0009 A3).

**Two build bugs found and fixed on the way:** devkitA64 GCC 15.2's `lto1` hits an internal compiler error
(`return_token`, `opts-common.cc:2188`) when the LTO link inherits make's jobserver, so the game link runs as
`env -u MAKEFLAGS -u MFLAGS $(CXX)` with an explicit `-flto=<CPUs>`; and `ngb_fiber_entry_c`, called only from the
fiber trampolines' inline asm, is marked `used` so LTO keeps it.

## Decision

Default profile of the game NRO (Makefile, game build only; the hello, diag and sched NROs are unchanged):

| Variable | Default | Meaning |
|---|---|---|
| `NGB_GEN_OPT` | `-O2` | optimisation level of the lifted C |
| `NGB_GEN_HIDDEN` | `1` | lifted files see external declarations as hidden (prelude pragma) |
| `NGB_LTO` | `all` | LTO of runtime + lifted C; `rt` = runtime only; `0` = none |
| `NGB_LTO_FLAGS` | `-flto=<online CPUs>` | the `-flto` flags; the link runs without make's jobserver |
| `NGB_PGO_GEN` | `0` | `1` instruments the lifted C (`-fprofile-generate -fno-profile-values -fprofile-update=single`) |
| `NGB_PGO_USE` | empty | `.gcda` directory: `-fprofile-use=<dir> -fprofile-correction` on the lifted C |
| `NGB_FUNC_ORDER` | empty | GNU ld `--section-ordering-file` (binutils 2.45.1 in the image), hot lifted functions first |

Override on the make command line, e.g. `make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_LTO=0`; `tools/ngb build` uses
the defaults. `-fno-strict-aliasing -fwrapv` stay on. Why LTO of everything: it is the only candidate that moved the
host measurement outside the noise (−4.4 % thin, −5.6 % full, loading phase), it matches the proxy kernels (ADR 0009
A4), and it costs +11 % build time, +0.1 % NRO size and a 1.6 GB link, which every supported build path has. Why
hidden references: −31k dependent loads in lifted code for free, 1.15x on the proxy microbenchmark, and it also covers
`NGB_LTO=rt`/`0` builds.

**PGO and function ordering: plumbing only, awaiting the console.** Both need a profile of the real game on the
device (ADR 0009 A6; nfsmw-nx's method, PERFORMANCE.md lever 4). What exists: the three variables above, built in CI
on the synthetic fixture (`NGB_PGO_GEN=1` links; `NGB_FUNC_ORDER=tests/fixtures/func_order.ld` links, puts the listed
function ahead of `main`, and keeps `_start` at the start of `.text`). That last check found a real trap: GNU ld places
the sections of a `--section-ordering-file` *before* libnx's crt0 (the NRO header and `_start`, MW's "keep `_start`
first"), so the Makefile links a copy of the file with `KEEP (*(.crt0))` pinned first. What is still needed, recorded as follow-ups: writing the `.gcda`
files to the SD card from the NRO (U: libgcov's file output on Horizon is untested), the sampling profiler that
produces the ordering file (PERFORMANCE.md §2.1), and the A/B per hot unit before a PGO build is accepted.

## Consequences

- Good: ≈ 4-6 % less host time in the busiest phase measured so far, 31k fewer dependent loads in lifted code, no
  size cost; PGO and ordering can be switched on by a variable once a console profile exists.
- Bad: +35 s per full game build here (+11 %), and every change to the runtime or the lift relinks for about four
  minutes; developers iterating on the runtime can build with `NGB_LTO=rt` (14 s link) or `0`.
- Bad: LTO inlines runtime functions into lifted code and drops their symbols, so the CI symbol check now runs on an
  `NGB_LTO=0` build, and symbolising a console crash needs the `.map` of the exact build.
- Risk: LTO across the lift can expose undefined behaviour the per-file build hid (MW hit strict-aliasing bugs under
  LTO). `-fno-strict-aliasing -fwrapv` stay on, and guest-visible results were identical in every host run; the
  Switch NRO itself is unverified until the console run (G2).
- Not measured: anything on an A57. G2 should A/B `NGB_LTO=all` vs `0` and `NGB_GEN_HIDDEN=1` vs `0` with the same
  NRO pair.
