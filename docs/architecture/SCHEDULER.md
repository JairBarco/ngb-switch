# Guest-thread scheduler (`src/sched`)

Owners: `perf-engineer` with `switch-platform-engineer`. Decision: [ADR 0014](../adr/0014-guest-thread-scheduler.md).
Background and the PC/NX models it replaces: [TIMING_AND_THREADS.md](TIMING_AND_THREADS.md) (option A, fixed).
Number labels **(M: src)** / **(E)** / **(U)** as in [PERFORMANCE.md](PERFORMANCE.md); **(P)** = proxy-measured on a
host CPU, relative only, as in [BENCH_RESULTS.md](BENCH_RESULTS.md).

## 1. What it is

The Xbox has one CPU and a strict-priority, preemptive NT-style scheduler. The Switch port runs the recompiled game on
a multicore ARM where we cannot interrupt an arbitrary host thread (Horizon delivers no signals, TIMING_AND_THREADS
§3). `src/sched` reproduces the Xbox behaviour with:

- **one virtual CPU**: every guest thread is a fiber; exactly one runs at a time, on one host thread of control;
- **cooperative switching with preemption points**: a switch happens inside a kernel call (synchronous readiness, exact
  as on the Xbox) or at a *checkpoint* the recompiler inserts at loop back-edges (ADR 0009 B11) and blocking calls
  (asynchronous readiness from timers, DPCs, interrupts: bounded latency);
- **a guest clock** that is either **simulated** (time advances only with guest work, so a run is a pure function of
  the program: traces replay bit for bit on any CPU, compiler or backend) or **host** (the monotonic clock; the
  production mode);
- **Xbox wait objects** with NT semantics, a **trace recorder** and a **replay checker**.

```
 recompiled game ── kernel shim (per Xbox export) ──> ngb_sched.h (C API)
        │                                                   │
        └─ NGB checkpoints at back-edges ──> ngb_sched_checkpoint() (inline: one decrement + branch)
                                                            │
                                     Scheduler (scheduler.cpp): ready queues, waits, timers, DPC/APC/ISR,
                                     guest clock, quantum/starvation, trace
                                                            │
                                     FiberBackend (fiber.cpp): Asm (aarch64/x86_64) | Threads (host only)
```

Files: `ngb_sched.h` (C interface for the shim), `scheduler.{hpp,cpp}` (core), `fiber.{hpp,cpp}` (backends),
`trace.{hpp,cpp}` (recorder, CSV/JSON, compare), `scenarios.{hpp,cpp}` (synthetic guest programs), tests and tools in
`tests/sched/`, the Switch app in `src/switch/sched/`.

## 2. Scheduling rules (what the code does, and the test that pins it)

| Xbox / NT rule | Implementation | Test (`tests/sched/`) |
|---|---|---|
| Priorities 0-31, 16+ real-time | 32 FIFO ready queues + a bitmap; pick = highest set bit | `test_sched_core` throughout |
| A thread readied above the running one runs at once | **Synchronous** (guest kernel call readies it: create, set event, release, resume, priority change): switch inside that call, reason `preempt_sync`. **Asynchronous** (timer, DPC, ISR): switch at the next checkpoint, reason `preempt_async` | `higher_priority_created_runs_at_once`, `set_event_switches_inside_the_call`, `async_readiness_waits_for_the_next_checkpoint` |
| FIFO among equals; a preempted thread keeps its turn | Preempted thread goes to the **head** of its level (NT `KiReadyThread`, U for the Xbox kernel); `preempted_to_front=false` gives the PC port's tail behaviour | `preempted_thread_resumes_before_its_peers` |
| Time slicing among equals | Quantum 10 ms of the running thread's own guest time (NG vcpu.c `VCPU_QUANTUM_MS`); at expiry it goes to the tail if an equal or higher thread is ready | `equal_priority_round_robin_by_quantum`, `quantum_measured_at_checkpoints` |
| Starvation boost | PC-port rule ([vcpu.c][vcpuc] `VCPU_STARVE_MS`, default 50 ms): a thread ready for `starve_ns` gets the CPU for one quantum, whatever its priority, at the running thread's next quantum end or block. NT's balance-set manager uses about 4 s and a priority boost instead (U); we follow the PC port because the game is known to run on it | `lower_priority_gets_one_quantum_after_starving` |
| No priority inheritance | Mutants and critical sections do not boost owners (NT has none); inversion is bounded only by the starvation rule | `priority_inversion_is_bounded_by_the_starvation_rule` |
| Wait-time priority increments (`KeSetEvent(..., Increment)`) | Honoured only with `wait_increments=true` (+increment up to 15, decays one level per quantum end). Off by default, as in the PC port | `wait_increment_boost_and_decay` |
| Yield (`NtYieldExecution`, zero delay) | Switches to an equal-or-higher ready thread (or a starved one); otherwise returns `STATUS_NO_YIELD_PERFORMED`. NT's exact yield-to-lower behaviour is not reproduced (U) | `yield_only_to_equal_or_higher` |
| Suspend / resume counts | Suspended threads leave the ready queue; a wait that completes while suspended leaves the thread suspended | `suspend_and_resume` |
| Interrupts and DPCs above all threads | ISRs (connected per vector) and DPCs run in "dispatch context" at the next service point, never on a guest thread's turn; they may signal objects, set timers and queue DPCs/APCs, not wait | `dpc_and_isr_ready_threads_asynchronously`, `error_codes` |

### Wait objects (`NtWaitForMultipleObjects` semantics)

| Object | Signalled when | Satisfying a wait | Test |
|---|---|---|---|
| Notification event | set | nothing (stays set) | `notification_event_wakes_all_sync_event_wakes_one` |
| Synchronization event | set | resets it: one waiter per set | same, `pulse_and_reset_event` |
| Semaphore | count > 0 | count − 1; `STATUS_SEMAPHORE_LIMIT_EXCEEDED` above the limit | `semaphore_counts_limit_and_multi_release` |
| Mutant | free, or owned by the waiter (recursive) | owner = waiter; abandoned on owner exit → `STATUS_ABANDONED_WAIT_0+i` once; release by a non-owner → `STATUS_MUTANT_NOT_OWNED` | `mutant_recursion_ownership_and_abandonment` |
| Timer (notification / synchronization) | due time passed; periodic re-arms at *now + period* (NT behaviour: no catch-up bursts) | sync timer resets | `timers_one_shot_periodic_sync_cancel_and_dpc`, `periodic_vblank_counts_sixty_per_second` |
| Thread | terminated | nothing (a join) | `thread_object_is_a_join` |
| Critical section | XAPI algorithm on a sync event: lock count from −1, recursion, owner; the leaver sets the event with increment 1 | `critical_section_recursion_and_handoff` |

Wait-any returns the **lowest** signalled index. Wait-all is **atomic**: nothing is taken until every object is
signalled for the waiter at the same time; duplicates give `STATUS_INVALID_PARAMETER_MIX`
(`wait_all_is_atomic`, `wait_all_with_timeout_takes_nothing`). Timeouts are NT 100 ns units: negative relative,
positive absolute (interrupt time since start), 0 = poll, NULL = infinite (`timeouts_relative_absolute_and_zero`).
`KeDelayExecutionThread` returns `STATUS_SUCCESS`, or `STATUS_USER_APC`/`STATUS_ALERTED` when alertable
(`delay_execution`, `user_apc_needs_an_alertable_wait`). Kernel APCs run the next time the thread runs
(`kernel_apc_runs_when_the_thread_runs`). `NtSignalAndWaitForSingleObject` signals and waits with no preemption
window (`signal_and_wait_has_no_preemption_window`). A run with every thread blocked and nothing pending returns
`Deadlock` with a report of who waits on what (`deadlock_is_detected_and_reported`).

## 3. Preemption points and the guest clock: the cost/accuracy trade-off

**Fast path** (inlined at every checkpoint): `if (--ngb_sched_poll_budget <= 0) ngb_sched_checkpoint_slow();` on a
plain global (never TLS: K7 measured a TLS counter 13 % slower, BENCH_RESULTS §3). **Slow path**, every
`poll_interval` checkpoints: charge the elapsed guest time, run expired timers, pending interrupts and DPCs, end the
quantum if due, and switch if something readied a higher-priority thread.

**Accuracy.** Synchronous readiness is exact (zero latency, same point as on the Xbox). Asynchronous readiness waits at
most `poll_interval` back-edges. The simulated clock charges `ns_per_checkpoint` per back-edge (default 100 ns), so a
test can state the bound exactly: `async_readiness_waits_for_the_next_checkpoint` checks
latency ≤ `poll_interval × ns_per_checkpoint` for 1, 16, 64 and 256. `consume(ns)` (synthetic work) is preemptible at
the exact deadline: latency 0 (`consume_is_preemptible_exactly_at_deadlines`).

**Cost.** Measured with `make -C src/sched bench` (`tests/sched/bench_sched.cpp`), **(P)**: Apple M1 + clang 21, 7
interleaved rounds, medians; GitHub `ubuntu-24.04-arm` + gcc, 5 rounds. Raw files:
[`bench/results/macos-arm64-m1/sched-bench.txt`](../../bench/results/macos-arm64-m1/sched-bench.txt),
[`bench/results/linux-aarch64-neoverse-n2-gcc/sched-bench.txt`](../../bench/results/linux-aarch64-neoverse-n2-gcc/sched-bench.txt).

| Measure (P) | M1 + clang | arm64 runner + gcc |
|---|---|---|
| B1 raw fiber round trip, asm backend (2 switches) | 30.9 ns | 17.5 ns |
| B2 scheduler switch via event ping-pong (incl. `set_event` + `wait`) | 60.2 ns/switch | 64.8 ns/switch |
| B3 scheduler switch via `yield` | 23.5 ns/switch | 33.0 ns/switch |
| B2 with the trace recorder on | 86 ns/switch | 206 ns/switch |
| Threads backend, B2 / B3 | 2.67 / 2.44 µs per switch | 7.8 / 7.5 µs per switch |
| B4 back-edge body alone (8 dependent multiply-adds) | 8.12 ns/iteration | 4.72 ns/iteration |

Checkpoint cost per back-edge (B4, overhead over the body alone) and asynchronous wake latency with the **host clock**
(B5: an interrupt raised from another host thread readies a priority-12 thread while a priority-4 thread runs the B4
loop; 300 samples each):

| poll interval | M1 sim clock | M1 host clock | runner sim | runner host | B5 M1 median / p99 | B5 runner median / p99 |
|---|---|---|---|---|---|---|
| 1 | +0.92 ns | +14.1 ns | +7.07 ns | +37.9 ns | — | — |
| 4 | ≈ 0 | +0.12 ns | +0.82 ns | +8.56 ns | — | — |
| 16 | ≈ 0 | +1.05 ns | +0.22 ns | +2.15 ns | 0.46 / 10.5 µs | 0.38 / 2.0 µs |
| **64 (default)** | ≈ 0 | **+0.25 ns** | +0.10 ns | **+0.56 ns** | **0.62 / 1.33 µs** | **0.50 / 0.81 µs** |
| 256 | ≈ 0 | ≈ 0 | +0.03 ns | +0.15 ns | 1.42 / 4.88 µs | 0.98 / 1.55 µs |
| 1024 | ≈ 0 | ≈ 0 | ≈ 0 | +0.04 ns | 5.04 / 9.67 µs | 2.73 / 5.06 µs |
| 4096 | ≈ 0 | ≈ 0 | ≈ 0 | ≈ 0 | 16.9 / 32.8 µs | 10.5 / 19.9 µs |

What it says (P):

1. A scheduler switch costs **about 25-65 ns** on both proxies with the asm backend, **40-120x less** than handing a
   token between host threads (the PC port's model, option B). The fiber switch itself is 9-15 ns; the rest is the
   kernel-call work (wait blocks, ready queues).
2. The fast path is nearly free on wide out-of-order cores (it overlaps the body); on the runner it is visible only
   below a poll interval of 16. The **host clock read** is the real slow-path cost (about 14 ns on the M1, 38 ns on
   the runner per read), so the poll interval mainly amortises the clock.
3. Latency scales linearly with the interval (about 4 ns × interval on the M1 at this body size, plus a fixed
   0.3-0.5 µs to wake the dispatcher path). At 64, the median asynchronous wake is about 0.5-0.6 µs, i.e. a vblank or
   audio interrupt reaches its thread well inside 0.1 % of a 16.7 ms frame.
4. The trace recorder costs 25-140 ns per switch with gcc; it is off by default and meant for diagnosis runs.

**Default: `poll_interval = 64`.** It keeps the slow path under 1 ns per back-edge on both proxies and the async
latency near 1 µs. On the A57 at 1020 MHz we expect each number to be 3-6x larger (E: narrower in-order-ish core at a
third of the clock); 64 still gives a few µs. The Switch values come from the `ngb-sched` NRO (§6).

### 4a. IRQL (one virtual CPU, KINT-3)

The scheduler owns the CPU's IRQL (`Scheduler::irql()` / `set_irql()`); the kernel shim's `KfRaiseIrql`,
`KfLowerIrql`, `KeRaiseIrqlTo*` and `KeGetCurrentIrql` go through `ISched::irql()` / `set_irql()`. Rules, as NT on
one processor:

- **Per thread.** A switch saves the outgoing thread's IRQL and restores the incoming one's; the dispatcher's idle
  context runs at PASSIVE_LEVEL. A switch to a thread at a lower IRQL delivers what that unmasks as it resumes.
- **Interrupts.** Each vector has an IRQL (`set_interrupt_irql`, default 255 = never masked). At a service point a
  pending vector is delivered only if its IRQL is above the current one; a masked vector stays pending.
- **DPCs and timer callbacks** run only below DISPATCH_LEVEL (2). Timer expiry itself (the clock interrupt: wait
  timeouts, signalling the timer object) is never masked. `set_device_timer_ns` is for hardware timers (the vblank):
  their callback runs whatever the IRQL, in the service pass, and must not run guest code.
- **No thread switch at DISPATCH_LEVEL or above**: preemption, quantum end and `yield()` (which returns
  `STATUS_NO_YIELD_PERFORMED`) are held back. Two exceptions: a host stop or time limit, and a blocking wait at raised
  IRQL (a bug check on NT), which blocks anyway and is counted (`Stats::raised_blocks`); the thread resumes at its IRQL.
- **Lowering is a service point**: `set_irql` to a lower value delivers the interrupts it unmasked and, below
  DISPATCH_LEVEL, the held-back DPCs and then the held-back switch, all inside the call.
- **Spin waits** (`spin_wait`, the #67 busy-wait hook) at DISPATCH_LEVEL or above do not block: the thread spins in
  place, the guest clock moves to the next timer deadline or by `max_ns`, interrupts above the IRQL and device timers
  are delivered, and the call returns. A guest spinning at raised IRQL for a DPC or another thread spins on, as it
  would on the console, but the host never blocks.
- Everything is a function of guest actions and the simulated clock, so traces still replay bit for bit
  (`test_sched_core`: `irql_*`; `test_glue_interrupts`: `irql_*`, `synchronize_execution_*`, `raised_spin_waits_*`,
  every backend, same trace hash).

## 4. Fiber backends

| Backend | Where | How | Switch cost (P) | Notes |
|---|---|---|---|---|
| **Asm** | aarch64 (macOS, Linux, **Horizon**), x86_64 (Linux, macOS) | Own context switch (`ngb_fiber_swap` in `fiber.cpp`): pushes the callee-saved set (AArch64: x19-x30, d8-d15; x86_64: rbx, rbp, r12-r15, MXCSR, x87 CW), stores sp, loads the other sp, pops, returns. A new fiber's first "return" lands in `ngb_fiber_start`, which calls the scheduler trampoline. Stacks: `mmap` + guard page on hosts, `memalign` on the Switch | 9-15 ns per switch | ASan (`__sanitizer_{start,finish}_switch_fiber`) and TSan (`__tsan_switch_to_fiber`) annotations; BTI landing pads (`hint #34`) |
| **Threads** | Host only (POSIX) | One host thread per guest thread; a baton (mutex + condition variable per fiber) wakes exactly one. Same scheduler, same traces | 2.4-7.8 µs per switch | The TSan-checkable model; also the "no assembly" fallback. `ucontext` was rejected: deprecated on macOS, absent from libnx |

The scheduler never depends on the backend: `make -C src/sched test` runs every test on both, and the replay check
compares their traces byte for byte (`replay-check` target; `every_scenario_replays_bit_for_bit`).

**On the Switch** the asm backend is the one we ship. Notes for `switch-platform-engineer`:

- Horizon uses the standard AAPCS64 for user code, so the callee-saved set above is complete (U: x18 is treated as a
  normal temporary by devkitA64 code; we never rely on it).
- All fibers share one libnx host thread, so they share its TLS (`tpidrro_el0`, libnx `getThreadVars`). Guest-visible
  per-thread state must live in the scheduler's thread records or on the fiber stack, never in host TLS (ADR 0009 B4
  already forbids TLS for the CPU state).
- libnx's `ThreadContext` (`nx/include/switch/arm/thread_context.h`, read by `svcGetThreadContext3` on a thread paused
  with `svcSetThreadActivity`) is a **read-only debug view** of another host thread, not a switching primitive
  ([libnx svc.h](https://github.com/switchbrew/libnx/blob/846b36ed45ee65afaafc683edc77cb115b58c689/nx/include/switch/kernel/svc.h)).
  It belongs to option D (pause-based preemption) and to the sampling profiler, not to the fiber switch.
- `make APP=ngb-sched` (also part of `make`, so the CI `switch-nro` job compiles it with devkitA64) builds
  `ngb-sched.nro`: it runs every scenario, compares its trace hash with the host's golden hash, runs B1-B4 with
  `armGetSystemTick`, and writes `sched.csv` plus the traces to `sdmc:/switch/ngb-sched/`. It reads no game data and
  changes no clocks. **Not yet run on a console.**
- The Switch build has no exceptions (`-fno-exceptions`): `exit_thread` switches away directly, and threads still
  blocked at shutdown are dropped without unwinding their stacks (fine for the game, which never tears the scheduler
  down). Host builds unwind them (destructors run; `time_limit_stops_and_shutdown_unwinds`).

## 5. Traces and the replay checker

Turn on with `Config::trace`. Each record is `seq,t_ns,kind,thread,other,prio,prio_other,reason,value` (kinds: create,
switch, ready, block, wake, timer, dpc, isr, prio, exit, suspend, resume, apc; reasons as in §2). Thread ids are
creation order, names come from the shim. There is no guest memory in a trace, only ids, priorities, times and status
codes, so traces from the real game are shareable diagnostics (not game data; legal-steward to confirm, open question
S3 below).

```
make -C src/sched tools
src/sched/build/ngb-sched-trace run mixed --backend asm --seed 7 -o a.csv --json a.json   # a.json: open in ui.perfetto.dev
src/sched/build/ngb-sched-trace run mixed --backend threads --seed 7 -o b.csv
src/sched/build/ngb-sched-trace diff a.csv b.csv --mode exact      # exit 0 = identical, 1 = first divergence printed
src/sched/build/ngb-sched-trace stats a.csv
```

Compare modes: `exact` (every field), `order` (ignore times and latencies: for host-clock runs), `switches` (only the
sequence of who ran after whom). `scenario_golden_hash()` holds the trace hashes recorded on macOS arm64 + clang;
`golden_hashes_hold_on_this_platform` checks them on every CI platform (Linux x86_64 and arm64 + gcc), and the NRO
checks them on the Switch.

The JSON is the Chrome trace-event format: one track per guest thread with its running intervals, instants for
wakes, timers, DPCs and ISRs.

## 6. Interface for the kernel shim

`ngb_sched.h` is the whole surface. Proposed mapping (the exact import list of the title is for `recomp-engineer` to
confirm from the founder's dump; the export names below are the Xbox kernel's, U until checked against it):

| Xbox kernel / XAPI | `ngb_sched_*` |
|---|---|
| `PsCreateSystemThreadEx` (and XAPI `CreateThread`) | `create_thread(entry, arg, priority, stack, flags)`; `NGB_THREAD_CREATE_SUSPENDED` |
| `PsTerminateSystemThread` | `exit_thread(status)` |
| `KeGetCurrentThread`, `NtCurrentThread` | `current_thread()` |
| `KeSetBasePriorityThread`, `KeSetPriorityThread`, `KeQueryBasePriorityThread` | `set_base_priority`, `set_priority`, `get_priority`; XAPI increments via `priority_from_xapi` (base 8, U) |
| `NtSuspendThread`, `NtResumeThread`, `KeAlertThread`/`NtAlertThread` | `suspend_thread`, `resume_thread`, `alert_thread` |
| `KeInitializeEvent`/`NtCreateEvent`, `KeSetEvent`/`NtSetEvent`, `KeResetEvent`/`NtClearEvent`, `KePulseEvent`/`NtPulseEvent` | `create_event`, `set_event(increment)`, `reset_event`, `pulse_event` |
| `KeInitializeSemaphore`/`NtCreateSemaphore`, `KeReleaseSemaphore`/`NtReleaseSemaphore` | `create_semaphore`, `release_semaphore` |
| `KeInitializeMutant`/`NtCreateMutant`, `KeReleaseMutant`/`NtReleaseMutant` | `create_mutant`, `release_mutant` |
| `KeInitializeTimerEx`/`NtCreateTimer`, `KeSetTimer(Ex)`/`NtSetTimerEx`, `KeCancelTimer`/`NtCancelTimer` | `create_timer`, `set_timer(due, period_ms, dpc)`, `cancel_timer` |
| `KeWaitForSingleObject`, `NtWaitForSingleObject(Ex)` | `wait` |
| `KeWaitForMultipleObjects`, `NtWaitForMultipleObjectsEx` | `wait_multiple(handles, n, wait_all, alertable, timeout)` |
| `NtSignalAndWaitForSingleObjectEx`, `KeSetEvent(..., Wait=TRUE)` + wait | `signal_and_wait` |
| `KeDelayExecutionThread`, XAPI `Sleep` | `delay(alertable, interval)` |
| `NtYieldExecution`, XAPI `SwitchToThread` | `yield` |
| `RtlInitializeCriticalSection`, `RtlEnterCriticalSection`, `RtlTryEnterCriticalSection`, `RtlLeaveCriticalSection` | `cs_init`, `cs_enter`, `cs_try_enter`, `cs_leave` |
| `KeInitializeDpc`/`KeInsertQueueDpc` | `queue_dpc` |
| `KeInitializeApc`/`KeInsertQueueApc`, `NtQueueApcThread` | `queue_apc(user_mode)` |
| `KeConnectInterrupt` (+ the runtime's GPU/APU/USB interrupt sources) | `connect_interrupt`; device emulation calls `raise_interrupt` from any host thread, or `post_interrupt` (one atomic OR, async-signal-safe, no idle wake) from the guest-CPU thread, as `SchedAdapter` does ([KSHIM_SCHED_GLUE.md](KSHIM_SCHED_GLUE.md) section 5a) |
| `KeQueryInterruptTime`, `KeTickCount`, `KeQueryPerformanceCounter`/`rdtsc`, ACPI PM timer | `interrupt_time`, `tick_count`, `rdtsc` (733.333 MHz), `acpi_timer` (3.579545 MHz) |
| any blocking handle close | `close` |

Pointer-based Ke objects (the guest owns the `KEVENT` memory) map to handles through a table in the shim keyed by guest
address; that table is the shim's job, not the scheduler's.

## 7. Integration steps (in order)

1. Recompiler (`recomp-engineer`): emit `ngb_sched_checkpoint()` at loop back-edges and before kernel calls (ADR 0009
   B11), nothing at function entries.
2. Guest register file: if the CPU state is a global struct (ADR 0009 B4) rather than C locals, it must be saved and
   restored per guest thread. Add a switch hook (`Config` callback with from/to ids) or keep a pointer per thread;
   decide with the recompiler's register model (open question S1).
3. Kernel shim: one wrapper per export in §6; handle tables for pointer-based objects.
4. Device emulation (GPU vblank and fences, APU, USB): `raise_interrupt` from their host threads.
5. Production config: host clock, `poll_interval` 64, trace off; a `--sched-trace` debug option that turns the trace on
   and writes CSV next to the logs.
6. Run the founder's B1-B4 scenes with the trace on, on PC (NG `vcpu`) and on Switch, and answer T3 of
   TIMING_AND_THREADS (does deferring asynchronous readiness ever matter?).

### 7a. A device on its own host thread (ADR 0033, PERF-10)

`Config::device_busy / device_wait / device_progress / device_user / device_wait_budget_ns` (all null / 2 s by default
= the scheduler as before, bit for bit) let a device that runs on its own host thread, the async NV2A pusher, hold the
simulated clock still while it works. Where the dispatcher would jump the clock (idle with nothing deliverable, also
when no timer exists, instead of reporting a deadlock) and in `spin_raised`'s simulated branch, it first calls
`device_wait(user, 1 ms)` while `device_busy(user)` is true, counts `Stats::device_waits`, and services again without
advancing guest time. A `spin_wait()` blocked meanwhile completes (like a delivery) when the device progressed or went
idle, so a guest polling GET waits for the device in host time instead of sleeping to the next vblank. After
`device_wait_budget_ns` of wall time without progress (`device_progress`, an optional counter; without it a change of the
delivery counters) it counts `device_wait_timeouts` and proceeds as if the device were idle until it progresses again,
so a hung render thread cannot hang the guest. `wake_idle()` is the notify half of `raise_interrupt` for a device thread
that changed state after it unlocked. Pinned by `tests/sched/test_sched_device_wait.cpp` (both backends, TSan).
`rt_boot` installs the hooks only with `NGB_PUSHER=async`; deterministic runs and replays never have them.

## 8. Limits (what is not done or not exact)

- Kernel queue objects (`KQUEUE`, I/O completion) are not implemented (U whether the title uses them).
- A kernel APC to a waiting thread runs when the thread next runs, not by briefly unwaiting it as NT does.
- Termination of *another* thread (`NtTerminateThread` on a handle) is not supported; only self-exit.
- Wait-all that includes an abandoned mutant returns `STATUS_ABANDONED_WAIT_0` (NT detail U).
- Positive (absolute) timeouts are measured from scheduler start, not from 1601 system time; the shim converts.
- Host-clock mode is not reproducible (by nature); compare host runs with `--mode order` or `switches`, or replay
  with the simulated clock.
- The Switch numbers in §3 are estimates until the `ngb-sched` NRO runs on hardware.

## 9. Open questions (for the founder / other roles; not in docs/OPEN_QUESTIONS.md, which a docs agent owns)

| # | Question | Default if no answer | Owner |
|---|---|---|---|
| S1 | Guest registers: C locals (switch costs nothing extra) or a global CPU struct (needs a save/restore hook per switch)? | Locals for hot registers, a per-thread struct pointer swapped on switch | `recomp-engineer` |
| S2 | Starvation rule: keep the PC port's 50 ms / one quantum, or NT's ~4 s balance-set boost? | PC port's rule (the game is known to run with it) | `perf-engineer`, after a game trace |
| S3 | May scheduler traces recorded from the real game (ids, priorities, times only) be attached to issues and PRs? | Yes, they hold no game bytes | `legal-steward` |
| S4 | Will the founder run `ngb-sched.nro` once (handheld, stock clocks) and send `sched.csv`? | Yes | founder |

S1 is decided (default option, standing policy): [ADR 0017](../adr/0017-kshim-sched-glue.md), [KSHIM_SCHED_GLUE.md](KSHIM_SCHED_GLUE.md).

[vcpuc]: https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/xboxrecomp/src/platform/vcpu.c
