# ADR 0004: Performance strategy and the go/no-go gate

- Status: **Accepted** 2026-12-15 (founder, chat; gate values are blocked on hardware measurement and the founder's disc dump)
- Date: 2026-12-15
- Author: `perf-engineer`
- Related: [PERFORMANCE.md](../architecture/PERFORMANCE.md), [TIMING_AND_THREADS.md](../architecture/TIMING_AND_THREADS.md),
  [scripts/bench/README.md](../../scripts/bench/README.md)

The number labels **(M: src)** measured by a source, **(E)** our estimate and **(U)** unverified, and the pinned
sources (NX = ngbrecomp-nx, NG = ngbrecomp, MW = nfsmw-nx), are defined in PERFORMANCE.md.

## Context

- NG Black on Switch is **CPU-bound on one guest game thread**. The existing fork measured 18.9 ms per frame at
  **1785 MHz** (M: NX switch-alma-cpu.md), and later 16.9-17.7 ms mean and 20.7-22.0 ms P99 (M: NX
  switch-native-xdk.md). The 60 fps budget is 16.7 ms.
- Stock is **1020 MHz**. The same build ran 1.52x slower at 1020 than at 1785 MHz (M: NX 0.52.3). Projected to stock:
  26-31 ms mean and 31-38 ms P99 (E).
- The game's logic runs fixed 1/60 s ticks, one per frame by default (M: NG TECHNICAL.md). A slow frame is therefore
  **slow motion**, not a lower fps (U: our reading, to verify). At stock, the fork would run at roughly 54-64 % of
  real speed (E).
- The game has its **own** "2 ticks per frame, presentation interval 2" mode, which it uses in a few scenes
  (M: NG TECHNICAL.md, Keep 60 FPS).
- Comparable port: NFS Most Wanted (360) reaches 32-35 fps at stock, still CPU-bound, after GPU work, LTO, PGO,
  direct calls and native rewrites of hot functions (M: MW performance-history.md).
- We do not have the game yet. The levers we can prove without it are codegen and runtime levers measured on
  synthetic code (PERFORMANCE.md §5).

## Decision

### 1. Targets are defined on game speed first, presented fps second, and always at stock clocks

The metrics, measured by the protocol in PERFORMANCE.md §2.4 on scenes B1-B4:

| Metric | Definition |
|---|---|
| **Speed** | logic ticks per wall second / 60, per 10 s window |
| **Cadence** | share of presented intervals that differ from the mode's nominal interval (16.7 or 33.3 ms) |
| **Tail** | P99 game-thread CPU per tick, and per frame |

Clocks must be **stock**, checked by read-back: CPU 1020, GPU 460.8 (handheld, official apm config `0x92220008`) or
768 (docked). Boosted clocks are reported separately and never count toward a gate.

### 2. Gate values (proposed, founder to confirm)

| Tier | Mode | Pass condition at stock, both handheld and docked, every B1-B4 window |
|---|---|---|
| **MVP** | "30 fps full speed": the game's own 2-tick mode forced globally, swap interval 2 | Speed ≥ 0.98 in every 10 s window; ≤ 1 % of presented intervals off cadence; P99 of (2 ticks + 1 render) ≤ 33.3 ms |
| **Target (v1)** | 60 fps mode in light scenes, 30 fps full-speed fallback chosen by the user (no automatic switching while playing; see Q3) | MVP, plus B2/B4 at 60 fps with Speed ≥ 0.98 and ≤ 2 % off cadence |
| **Stretch** | "60 fps full speed" everywhere | Speed ≥ 0.98 and ≤ 1 % off cadence in B1-B4, i.e. P99 per tick ≤ 15.5 ms (16.7 ms minus about 1.2 ms of pacing margin, E) |

**What each tier asks of the game thread (E, from PERFORMANCE.md §4):**

| Tier | Cut needed from today's projected stock P99 (about 32 ms per tick) | Our judgement |
|---|---|---|
| MVP | ≈ 33 % | Within reach of levers 2-8 if they deliver near the middle of their estimates |
| Stretch | ≈ 48-52 % | Research-grade, as our earlier research concluded |

### 3. Go/no-go checkpoints

| Gate | When | Go | No-go → action |
|---|---|---|---|
| **G0: synthetic proof** | Before hardware; checked on every PR (amended 2026-12-15 by [ADR 0021](0021-gate-g0-proxy.md)) | ADR 0021 G0.1-G0.4 on host and the CI arm64 proxy: recipe evidence on both proxies, runtime hot-path budgets, the 33.3 ms per-frame budget table ([FRAME_BUDGET.md](../perf/FRAME_BUDGET.md)) and bit-exact fast paths. The former criterion (levers 2, 3, 4 and 7 cut cost per guest instruction by ≥ 30 % on the A57) moved to G2 | CI job "perf g0 (proxy, arm64)" fails: fix or re-budget with evidence before merging. If G2 later shows < 15 % from levers 2, 3, 4, 7 on the A57, the founder decides whether to fall back to contributing to NX |
| **G1: timing model** | First game-data week, on PC (NG build from the founder's dump) | Q1 answered: forcing 2 ticks per frame globally keeps the game correct in B1-B4 (same positions and RNG as a 1-tick run sampled every 2 ticks, no visual faults) | The MVP must be redefined around boosted clocks or a lower-quality mode (founder decides) |
| **G2: first stock measurement** | First Switch build that reaches B1 (the final build; hardware runs happen once, at the end) | Projected cut to MVP ≤ 50 %, using the 1.52x stock factor if only boosted numbers exist; plus the former G0 A57 criterion and the proxy-to-A57 factor of ADR 0021, measured with the same bench NROs | Over 50 %: stop feature work, spend the next phase only on levers 2-6, and re-check |
| **G3: MVP** | Before calling a release "playable" | MVP table passes | Ship as "experimental: full speed needs higher clocks", with no overclocking code or instructions from us |

### 4. Strategy order

The order follows the ranking in PERFORMANCE.md §4:

1. Build the measurement first (frame capture, clocks read-back, sampler).
2. Scheduler model A from TIMING_AND_THREADS.md.
3. Codegen levers 2-4 and 7-8, proven on synthetic code (G0).
4. The 2-tick mode (G1).
5. HLE draw path (lever 6).
6. Guarded native rewrites, guided by the sampler (lever 5).

Thread placement (lever 11) is tuned last, and only for pacing.

## Consequences

- We never quote fps without the speed and the clocks. We publish stock handheld and docked numbers from the first
  playable build (the open item in our earlier research on the existing fork).
- Overclocking is out of scope: no code and no instructions. Boosted numbers appear only as references.
- The 2-tick mode costs smoothness against 60 fps, but it keeps the speed right, and it is the game's own mechanism.
- Accepting changes needs paired A/B evidence. This makes progress slower, but NX's history shows most micro-changes
  are noise (M: NX switch-opening-120.md).

## Alternatives considered

- **A present-only 30 fps cap**: rejected, because it saves no game-thread CPU.
- **A 30 Hz logic step**: rejected, because it changes physics and input timing.
- **Lowering the emulated vblank**: rejected, because it slows the game.
- **Relying on user overclocking for the MVP**: rejected as the definition of MVP. If G3 fails, the founder may decide
  to accept boosted clocks as a fallback target; even then this project ships no overclocking code or instructions
  (amended 2026-12-15, review F28, to match "Overclocking is out of scope" above).
- **Moving game tasks to other cores**: deferred. NX measured shared writes and an 88.6 % critical path
  (M: NX switch-critical-path.md).

## Open questions (founder; mirror into docs/OPEN_QUESTIONS.md once it exists)

| # | Question | Default if no answer | Founder decision |
|---|---|---|---|
| Q1 | Is "30 fps full speed via the game's 2-tick mode at stock" an acceptable MVP? | Yes | |
| Q2 | Gate numbers: speed ≥ 0.98, ≤ 1 % off cadence, P99 thresholds as above | As proposed | |
| Q3 | Allow an automatic 60↔30 mode switch based on load (risk: visible cadence changes) | No: user-chosen only | |
| Q4 | May benchmarks use saves and input recordings made from the founder's own copy, kept outside the repo (only hashes in the repo)? | Yes, kept local | |
