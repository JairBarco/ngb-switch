---
name: switch-perf-profiling
description: "Method for measuring and budgeting performance of the Switch port: frame-time and memory budgets, CPU/GPU profiling, clocks and docked/handheld modes, PGO, benchmark harness design. Use for 'fps', 'frame time', 'profile', 'slow', 'budget', 'bottleneck', 'thermal', 'PGO', 'benchmark', or when setting costs for graphics options."
---
# switch-perf-profiling

Owner: `perf-engineer` (opus). Measure first; publish numbers only with method and build.

## Reference data (cited, not measured by us)
- Switch CPU: 4x Cortex-A57 at 1020 MHz stock, 3 cores for games, boost 1785 MHz during loading. https://en.wikipedia.org/wiki/Nintendo_Switch and https://github.com/StevensND/nfsmw-nx/blob/main/docs/platform-notes.md
- The Switch NG Black fork reports about 52 fps average in one scene at CPU 1785 MHz / GPU 921.6 MHz, which is above stock; do not treat it as a target for stock clocks. https://github.com/aniikiki/ngbrecomp-nx/releases
- Game frame rate: targets 60 fps, some scenes 30 by design (https://github.com/gamboozino/ngbrecomp README, unverified for this repo).

## Method
1. Define the scene set and a repeatable capture (synthetic scenes on host; real scenes only locally by the founder).
2. Record: build hash, flags, clock profile, docked/handheld, settings values, N frames, p50/p95/p99 frame time, memory high-water.
3. Split time: guest code, shims, renderer CPU, GPU, present. Use timestamps in the engine plus sampling profilers on host builds.
4. Compare changes by A/B on the same capture; keep results in `docs/perf/` as tables (no game screenshots).
5. For each setting (`settings-system`) record its measured cost; until measured, label it estimate.
6. PGO: record on-console profile outside the repo; commit only profile tooling and docs, never game-derived data.

## Pitfalls
- Host (x86/ARM Mac) timings do not predict Switch; label host numbers as host.
- Averages hide stutter; always report percentiles.
- Shader compile and file IO spikes look like CPU problems.
- Thermal and clock changes between runs; log clocks.
- Memory budget in application mode is about 3.2 GB for everything.

Links: `nv2a-to-vulkan`, `switch-homebrew-toolchain`, `settings-system`.
