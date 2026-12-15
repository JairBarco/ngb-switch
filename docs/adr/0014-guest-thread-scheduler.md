# ADR 0014: Guest-thread scheduler: deterministic fibers with preemption points

- Status: Accepted (2026-12-15, standing policy); S2 and S4 blocked on a game trace and a hardware run
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by `perf-engineer` with `switch-platform-engineer`
- Related: [ADR 0004](0004-performance-strategy.md) (strategy step 2: "scheduler model A"),
  [ADR 0009](0009-optimisation-recipe-v1.md) B11/B13, [TIMING_AND_THREADS.md](../architecture/TIMING_AND_THREADS.md),
  [SCHEDULER.md](../architecture/SCHEDULER.md) (design, tests, numbers), [BENCH_RESULTS.md](../architecture/BENCH_RESULTS.md) §10

Labels (M)/(E)/(U)/(P) as in PERFORMANCE.md and BENCH_RESULTS.md.

## Context

- The game was written for one CPU with a strict-priority, preemptive NT-style scheduler: a thread readied above the
  running one runs at once; equals share 10 ms slices; long-starved threads get a turn (TIMING_AND_THREADS §1, from the
  PC port's `vcpu`, [vcpu.c](https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/xboxrecomp/src/platform/vcpu.c)).
- Horizon cannot signal or redirect a running thread, only pause it (TIMING_AND_THREADS §3). The PC port's
  asynchronous preemption cannot be ported as it is.
- The existing Switch fork runs all guest threads as fibers on one host thread but picks round-robin and ignores
  priority (TIMING_AND_THREADS §4, our reading of NX `workers.inc`, U for runtime behaviour). It switched 329,145 →
  12,423 times per 120 frames after one fix (M: NX switch-0.47.md), i.e. about 100 switches per frame.
- We need the Xbox rules, reproducible test runs before we have the game, and a measured cost.

## Options considered

1. **A. Fibers + preemption points, priority-aware, deterministic** (this ADR). Guest threads are fibers; switches
   happen inside kernel calls (synchronous readiness, exact) or at recompiler-inserted back-edge checkpoints
   (asynchronous readiness, bounded latency). Simulated or host guest clock. Pro: exact for synchronous hand-offs,
   tens of ns per switch (P), deterministic, testable on any host. Con: asynchronous readiness is late by up to one
   poll interval; needs checkpoints in generated code.
2. **B. Host thread per guest thread + a token**, preemption requested by a flag polled at checkpoints. Same fidelity
   as A, but every switch is a host thread hand-off: 2.4-7.8 µs per switch on the proxies, 40-120x A (P, our threads
   backend is exactly this model). Not reproducible run to run. Kept only as a test backend.
3. **C. Native Horizon priorities on one core.** Exact asynchronous preemption by the kernel, but time slicing among
   equals exists only at priority 0x3B (M: MW platform-notes.md), host locks invert priorities, behaviour differs by
   firmware (U). Rejected as the default; may be revisited with a game trace.
4. **D. Pause-based preemption** (`svcSetThreadActivity` + `svcGetThreadContext3`, libnx `ThreadContext`). Exact
   asynchronous preemption only if guest state is consistent at any instruction. Rejected for now: two SVCs per
   preemption (E: µs), needs register spills everywhere, and T3 (does late asynchronous readiness matter?) is
   unanswered.
5. **ucontext** for fibers: rejected (deprecated on macOS, absent from libnx); our own 20-instruction switch instead.

## Decision

Adopt option A as implemented in `src/sched`:

- One virtual CPU, NT rules: 32 levels, FIFO among equals, preempted thread to the head of its level, 10 ms quantum on
  guest time, the PC port's starvation rule (50 ms, one quantum), no priority inheritance, wait increments off by
  default. Wait objects with `NtWaitForMultipleObjects` semantics (events, semaphores, mutants, timers, threads,
  critical sections; any/all; timeouts; alertable waits; APCs, DPCs, ISRs). Full table in SCHEDULER.md §2.
- **Synchronous readiness switches inside the kernel call; asynchronous readiness switches at the next checkpoint.**
  Checkpoints at loop back-edges and blocking calls only (ADR 0009 B11), as an inlined decrement of a global counter
  (never TLS), slow path every **64** checkpoints.
- **Two clocks**: simulated (tests, replay, CI: a run is a pure function of program and config, verified bit for bit
  across backends, compilers and CPUs by golden trace hashes) and host (production).
- **Fiber backends**: our own context switch for aarch64 (Switch, macOS, Linux) and x86_64; a threads backend for
  ThreadSanitizer and hosts without the assembly. The Switch builds `ngb-sched.nro` (replay check and bench) in CI.
- **Kernel-shim interface** = `src/sched/ngb_sched.h`, names `ngb_sched_create_thread`, `ngb_sched_exit_thread`,
  `ngb_sched_wait`, `ngb_sched_wait_multiple`, `ngb_sched_signal_and_wait`, `ngb_sched_delay`, `ngb_sched_yield`,
  `ngb_sched_set_event`/`reset_event`/`pulse_event`, `ngb_sched_release_semaphore`, `ngb_sched_release_mutant`,
  `ngb_sched_set_timer`/`cancel_timer`, `ngb_sched_cs_enter`/`cs_leave`, `ngb_sched_queue_dpc`,
  `ngb_sched_queue_apc`, `ngb_sched_connect_interrupt`/`raise_interrupt`, `ngb_sched_checkpoint`, clocks
  (`interrupt_time`, `tick_count`, `rdtsc`, `acpi_timer`). Export-by-export mapping: SCHEDULER.md §6.
- **Trace recorder and replay checker** (CSV, Chrome JSON, `ngb-sched-trace diff`), off by default.

### Budget

Proxy measurements (P; M1 + clang / GitHub arm64 runner + gcc; SCHEDULER.md §3):

| Item | Measured (P) | Budget on the Switch at stock clocks (E, to verify with `ngb-sched.nro`) |
|---|---|---|
| Scheduler switch (kernel call + fiber switch) | 23-65 ns | **≤ 1 µs per switch** |
| Switches per frame | NX: ~100 (M) | ≤ 300 |
| Switching per frame | — | **≤ 0.3 ms ≈ 1.8 % of 16.7 ms** (≤ 0.9 % of a 33.3 ms MVP frame) |
| Checkpoint fast path | ≤ 0.1 ns over the body at poll 64 (overlapped by out-of-order cores) | ≤ 1 ns per back-edge |
| Checkpoint slow path (host clock read, timers) | +0.25 / +0.56 ns per back-edge at poll 64 | ≤ 1 ns per back-edge amortised |
| Asynchronous readiness latency | median 0.5-0.6 µs, p99 0.8-1.3 µs at poll 64 | ≤ 20 µs p99 |
| Synchronous readiness latency | 0 (switch inside the call) | 0 |

The Switch estimate assumes the A57 at 1020 MHz is 3-6x slower per operation than the proxies (E) and uses margin
for cache misses that the proxies' small working sets hide. If the NRO shows a switch above 1 µs, the first lever is the
wait path (wait-block linking, trace off), then the poll interval.

## Consequences

- Good: Xbox priority semantics that NX lacks (priority order, immediate synchronous preemption, quantum and starvation
  as explicit policies), at a cost well under 2 % of a frame (E). Reproducible scheduler bugs: a failing run can be
  replayed and diffed; CI checks the same golden traces on three platforms and the NRO on the Switch.
- Bad: asynchronous readiness (timers, vblank, audio, I/O completion) is late by up to 64 back-edges (≈ 1-2 µs, E).
  Whether the game cares is TIMING_AND_THREADS T3, answerable only with the game trace.
- Bad: generated code must carry checkpoints in every loop, and a loop without one (e.g. a spin the recompiler did not
  see) would hold the CPU; the shim must hook spin-waits on host events into real waits (TIMING_AND_THREADS §7.5).
- The threads backend stays for TSan and for hosts without the assembly; it must keep producing identical traces.
- Follow-ups: the switch hook for a global register file (SCHEDULER.md S1), the kernel shim (`recomp-engineer`),
  device interrupt sources, a `--sched-trace` debug option, the first hardware run of `ngb-sched.nro`.
- Open questions S1-S4 are listed in SCHEDULER.md §9 (not added to docs/OPEN_QUESTIONS.md, which a docs agent owns).
