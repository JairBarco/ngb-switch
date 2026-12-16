# Kernel shim on the real scheduler (`src/glue`)

Owner: `recomp-engineer`. Decision: [ADR 0017](../adr/0017-kshim-sched-glue.md). The two halves:
[KERNEL_SHIM.md](KERNEL_SHIM.md) (`src/kshim`, ADR 0015) and [SCHEDULER.md](SCHEDULER.md) (`src/sched`, ADR 0014).
Everything here is host-tested with synthetic guest programs; no game code or data is involved.

## 1. What it is

`SchedAdapter` implements the shim's scheduler contract (`src/kshim/sched_iface.h`, `ISched`) on top of
`ngb::sched::Scheduler`. The shim's unit tests keep using `SchedStub`; the integration tests in `tests/glue/` and,
later, the game use the adapter.

```
 recompiled code ── thunk ABI ──> Kernel (src/kshim): objects in guest memory, handles, file I/O, IWaitTarget
                                     │ ISched (sched_iface.h)
                                     ▼
                     SchedAdapter (src/glue): wait lists, guest threads (stack, TIB, TLS, ngb_guest_ctx),
                                     │        KTIMER/KDPC, priority increments
                                     ▼ Scheduler (src/sched): fibers, guest clock, events, timers, DPCs, trace
 ngb_guest_cur <── Config::on_switch_in (one store per switch) ──┘
```

| File | Role |
|---|---|
| `src/glue/sched_adapter.{hpp,cpp}` | `SchedAdapter` (ISched), `IGuestCalls` (how the runtime enters guest code), `GlueConfig`, stats |
| `src/glue/guest_context.h` | `ngb_guest_ctx` and `ngb_guest_cur`: the guest register-state placement (S1) and the rules for generated code |
| `src/glue/guest_seh.{h,cpp}` | SEH interface stub: the contract `RtlUnwind`/`RtlRaiseException` need from the recompiler |
| `src/glue/vblank.{hpp,cpp}` | `VblankSource`: the 60 Hz vblank as a scheduler device timer that raises the NV2A PCRTC interrupt (section 5b) |
| `src/glue/Makefile` | host build of sched + kshim + devices (NV2A) + glue, tests under ASan/UBSan (both backends) and TSan (threads) |
| `tests/glue/` | `test_glue_exports` (the 22 forwarded exports), `test_glue_game` (synthetic game), `test_glue_interrupts` (device line to ISR to DPC, vblank), `glue_test.hpp` (fixture) |

Set-up order: `Scheduler s(SchedAdapter::configure(cfg))`, `SchedAdapter a(s, guest_calls)`,
`Kernel k(kcfg, vfs, a)`, `a.attach(k)`, `a.start_thread(entry, 0, h)` (the title's entry point, through
`PsCreateSystemThreadEx`), `s.run()`; at the end `a.detach()` (shuts the scheduler down first) before `k` goes.

## 2. The 22 forwarded exports

Status codes are NT's (`src/kshim/status.hpp`, `ngb_sched.h`). Every row has a test in
`tests/glue/test_glue_exports.cpp`; `all_22_forwarded_exports_are_covered` fails if one is dropped.

| Export | Shim side | Adapter / scheduler | Notes and statuses |
|---|---|---|---|
| `PsCreateSystemThreadEx` | thread object + handle, `ThreadStart` | guest stack + TIB + TLS, `ngb_guest_ctx`, `Scheduler::create_thread` (suspended), wake event, reference on the thread object; resumed after the handle exists | start: `SystemRoutine(StartRoutine, StartContext)` if a system routine is given, else `StartRoutine(StartContext)`; `STATUS_NO_MEMORY` if the guest stack cannot be allocated |
| `PsCreateSystemThread` | `StartRoutine(StartContext)`, 0x3000 stack | as above | the shim's argument order was fixed in this change (it passed the routine as the system routine) |
| `PsTerminateSystemThread` | thread object signalled, joiners woken | guest stack freed, `ngb_guest_cur` cleared, thread-object reference dropped, `Scheduler::exit_thread` | returning from the start routine does the same with `STATUS_SUCCESS` |
| `KeGetCurrentThread` | | the context's `thread_object` | in a DPC: the interrupted thread (NT behaviour) |
| `KeSetBasePriorityThread` | | increment → level `clamp(8 + inc, 1, 15)` (±16 saturate), `Scheduler::set_base_priority` | returns the previous increment; process base 8 is **unverified** for the Xbox |
| `KeQueryBasePriorityThread` | | the current increment | |
| `KeSetPriorityThread` | | absolute level 0-31, `Scheduler::set_priority` | returns the previous priority; a raise above the running thread switches inside the call |
| `NtSuspendThread` / `NtResumeThread` | handle → thread id | `Scheduler::suspend_thread`/`resume_thread` | previous count; `STATUS_THREAD_IS_TERMINATING` on an exited thread, `STATUS_INVALID_HANDLE`, `STATUS_OBJECT_TYPE_MISMATCH` |
| `KeWaitForSingleObject`, `KeWaitForMultipleObjects`, `NtWaitForSingleObject(Ex)`, `NtWaitForMultipleObjectsEx` | handle/pointer → dispatcher key, timeout converted | section 3 | `STATUS_WAIT_0 + i`, `STATUS_TIMEOUT`, `STATUS_ALERTED`/`STATUS_USER_APC` (alertable), `STATUS_INVALID_PARAMETER_MIX` (duplicate in wait-all), `STATUS_INVALID_PARAMETER`, `STATUS_INVALID_HANDLE`; 0xC0000184 for a blocking wait in a DPC |
| `KeDelayExecutionThread` | interval converted | `Scheduler::delay` | relative or absolute (system time), exact on the simulated clock |
| `KeStallExecutionProcessor` | | `Scheduler::consume(us × 1000)` | preemptible busy wait, advances the clock |
| `NtYieldExecution` | | `Scheduler::yield` | `STATUS_SUCCESS` or `STATUS_NO_YIELD_PERFORMED` (0x40000024) |
| `KeSetTimer`, `KeSetTimerEx` | `KTIMER` reset, due/period/DPC written | one scheduler timer per armed `KTIMER` | returns whether it was set; due relative or absolute; period in ms |
| `KeCancelTimer` | | cancel + close the scheduler timer | returns whether it was set |
| `KeInsertQueueDpc` | `KDPC` filled first, then queued | scheduler DPC running the guest routine | 0 if already queued (the `KDPC` is left untouched) |
| `KeRemoveQueueDpc` | | the queued run is skipped | 0 if not queued |

## 3. Waits: NT semantics on guest-memory objects

The shim keeps signal state in guest memory and exposes `IWaitTarget::is_signalled`/`try_satisfy`. The adapter adds
what the shim cannot do alone (ADR 0017, option 3):

1. **Fast path.** Wait-any takes the lowest satisfiable index; wait-all tests everything first and then consumes all,
   so nothing is taken unless everything is. A zero timeout ends here with `STATUS_TIMEOUT`.
2. **Block.** The thread is appended to a FIFO wait list per distinct key (`lists_`), then blocks on its own
   scheduler synchronization event with the caller's timeout and alertability.
3. **Signal.** The shim calls `signalled(key)` after every state change (`KeSetEvent`, semaphore/mutant release,
   critical-section hand-over, thread exit, timer expiry). The adapter walks that key's list in FIFO order and,
   **in the waiter's identity** (so a mutant's `OwnerThread` is the waiter's object), satisfies every waiter the
   object can satisfy, as NT's `KiWaitTest` does: a synchronization event goes to the longest waiter even if a
   higher-priority thread waits behind it; a notification event or a pulse releases every current waiter even if
   they only run after the reset; a semaphore with count n releases n waiters. Wakes are issued after the walk.
4. **Return.** A satisfied waiter returns the status recorded for it, even if its timeout or an alert raced (the
   object was consumed for it). Otherwise it returns the scheduler's status (`STATUS_TIMEOUT`, `STATUS_ALERTED`,
   `STATUS_USER_APC`). Unregistration is RAII, so threads unwound at scheduler shutdown leave no list behind.

Timeouts: negative = relative 100 ns, positive = absolute NT **system** time, converted by the shim
(`Kernel::to_interrupt_time`: minus boot time and `NtSetSystemTime` offset; a past time becomes a poll).

## 4. Guest threads, stacks and the register context (S1)

Each guest thread gets one `MmCreateKernelStack` allocation (guard page below), laid out from the top:

| Region | Size | Content |
|---|---|---|
| TIB block (`fs_base`) | 0x40 | `ExceptionList` = 0xFFFFFFFF at +0, `StackBase` +4, `StackLimit` +8, `Self` +0x18, `CurrentThread` +0x28 (KPCR offsets per [nxdk xboxkrnl.h](https://github.com/XboxDev/nxdk/blob/848bc0e9b4cf/lib/xboxkrnl/xboxkrnl.h), CC0, layout facts only; **unverified** that the title reads them) |
| TLS (`tls_base`) | `TlsDataSize` rounded to 16, zeroed | XAPI TLS data |
| stack (`esp` starts at `tls_base`, 16-aligned) | `KernelStackSize` (0 → 64 KiB, unverified default) | |

`ngb_guest_ctx` (`guest_context.h`) holds the spilled registers, `eflags`, `fs_base`, bounds, thread object/id and a
512-byte FXSAVE area. **Decision S1 (ADR 0017): C locals for hot registers + one context per thread reached through
the plain global `ngb_guest_cur`, swapped by the scheduler's switch hook.** The hook is `Config::on_switch_in`, called
on the incoming fiber with the pointer given to `Scheduler::set_thread_user`; cost is one indirect call and one
store per switch (no copy), nothing per back-edge. DPCs and timer callbacks get their own context and a 16 KiB guest
stack, installed and restored around the call. The test `guest_context_follows_every_switch_and_has_its_own_stack`
checks the pointer after every checkpoint, quantum end, wait and wake on both backends, plus the layout above.

Lifetime: the thread holds a reference on its thread object while it lives (NT does the same); the guest stack is
freed at exit; the adapter's record and the scheduler handles go when the thread object is deleted (thread exited and
its last handle closed). `detach()` frees whatever threads that never exited still hold.

## 5. Timers and DPCs

An armed `KTIMER` is a scheduler timer whose callback (dispatch context) writes `SignalState = 1` into guest memory,
calls `signalled(timer)` (synchronization timers are then reset by the waiter they satisfy) and queues the timer's
`KDPC` with the interrupt time as SystemArgument1/2 (**unverified** NT detail). Periodic timers re-arm at
*now + period* (no catch-up, as the scheduler does); a fired one-shot or cancelled timer releases its scheduler timer,
so the table only holds armed timers. A record released inside a service pass is only marked dead and freed at the
next call outside dispatch context, because its expiry callback may already be queued behind the DPC that cancelled
it (`cancelling_a_timer_whose_expiry_is_already_queued_is_safe`). `KeInsertQueueDpc` queues a scheduler DPC that clears `KDPC.Inserted` and calls
`DeferredRoutine(Dpc, DeferredContext, SystemArgument1, SystemArgument2)` at IRQL 2 on the DPC context; queued from a
guest thread it runs inside the call (DPCs outrank every thread); `KeRemoveQueueDpc` makes the queued run a no-op.

## 5a. Device interrupts: line, ISR, DPC

The guest-visible half (KINTERRUPT objects, connect/disconnect, the enable mask, vectors) is the shim's
([KERNEL_SHIM.md](KERNEL_SHIM.md) section 9a). The adapter adds the delivery:

```
 device model (src/devices, e.g. Nv2a::update_irq)      any context on the guest-CPU thread, incl. the MMIO fault handler
   └─ IrqSink::set_level(src, level) = SchedAdapter::irq_sink()
        └─ set_line(bus_level(src), level): one atomic OR/AND on lines_; rising edge -> Scheduler::post_interrupt(level)
 next scheduler service point (kernel entry/exit, checkpoint slow path, dispatcher loop)    dispatch context
   └─ Scheduler::service(): ISR phase -> SchedAdapter::run_isr(level)
        ├─ line dropped meanwhile -> nothing (irqs_spurious); no connected+enabled KINTERRUPT -> nothing (irqs_masked)
        ├─ IRQL raised to KINTERRUPT.Irql, ngb_guest_cur = the dispatch context (DPC stack, kind 1)
        ├─ ServiceRoutine(Interrupt, ServiceContext): acknowledges the device by MMIO, KeInsertQueueDpc(...)
        └─ IRQL restored; level-sensitive and line still asserted -> posted again (same pass), at most kStormLimit
      DPC phase of the same pass -> the KDPC the ISR queued (IRQL 2, KeIsExecutingDpc TRUE) -> may ready a thread
```

- **Never from host signal context.** `set_line` only touches atomics and calls `Scheduler::post_interrupt`, which
  is one atomic OR (no lock, no allocation, no wake of an idle host-clock dispatcher), so a store from the fault
  handler that changes an enable bit is safe. The guest ISR runs later, on the scheduler's terms, so its trace
  position is deterministic on the simulated clock.
- **Level semantics.** A line asserted while no ISR is connected or enabled stays recorded; `KeConnectInterrupt` and
  `HalEnableSystemInterrupt` call `ISched::interrupt_changed`, which posts it again, so a held line is delivered once
  an ISR can take it. A line that drops before the service point delivers nothing. A **level-sensitive** ISR that
  returns with its line still asserted is called again in the same pass, as the hardware would re-interrupt; after
  `kStormLimit` (16) calls in a row the adapter reports `interrupt storm on bus level N` and stops until the line
  rises again (the console would hang instead). A **latched** ISR runs once per rising edge.
- **Order.** ISRs run before DPCs in a service pass, and a DPC queued by an ISR runs in the same pass, after the ISR
  returned (`isr_runs_at_a_service_point_then_its_dpc_in_order`). ISRs and DPCs share the dispatch context's guest
  stack: they never nest, because a service pass is not re-entered (a kernel call from guest ISR code does not
  service).
- One scheduler vector per bus level (0..27), connected at `attach()` and cleared at `detach()`. The return value of
  the ISR (BOOLEAN) only feeds `isrs_unclaimed`; shared vectors are not modelled.
- Stats: `isrs_run`, `isrs_unclaimed`, `irqs_spurious`, `irqs_masked`, `irq_storms` in `GlueStats`.

Wiring: `XboxDevices::set_irq_sink(&adapter.irq_sink())` (or `Nv2a::set_irq_sink`) after `attach()`.

## 5b. Vblank

`VblankSource` (`src/glue/vblank.hpp`) is a scheduler timer owned by the glue: each expiry, in dispatch context,
calls `Nv2a::raise_vblank()`; the NV2A model sets `PCRTC_INTR_0` bit 0, and if the guest enabled `PCRTC_INTR_EN_0`
and `PMC_INTR_EN_0` its line rises, which section 5a delivers to the connected ISR in the same service pass. Vblank
k is due at `t0 + floor(k * 1e9 * den / num)` ns (default 60/1 Hz: 16666666 or 16666667 ns, exactly 60 per
second, no drift); the timer is re-armed one-shot at the next due time, and due times the clock already passed are
counted in `skipped()` instead of raised in a burst (host clock). Because it is part of the scheduler's clock, a
simulated-clock run replays bit for bit: `vblank_cadence_holds_under_replay` runs 120 frames (ISR, DPC, render
thread woken, 2 ms of work per frame) twice on each fiber backend and checks every ISR at its exact due time, every
wake at the same instant, 60 vblanks = 1 s, and identical trace hashes and guest logs across all runs.

## 6. Guest SEH: interface stub only

`RtlUnwind` is the one CORE export the shim leaves TRACE (KERNEL_SHIM.md section 3). Its implementation needs the one
thing C cannot do, resuming recompiled code at a guest address, so `src/glue/guest_seh.h` fixes the contract
instead: the chain at `fs:[0]` of each thread's TIB, `ngb_seh_raise` (RtlRaiseException/ExRaiseException),
`ngb_seh_unwind` (RtlUnwind: handlers called with `EXCEPTION_UNWINDING`, registrations unlinked, then return with
`eax = ReturnValue` when `TargetIp` is 0 or `resume()` otherwise; `STATUS_INVALID_UNWIND_TARGET`/`STATUS_BAD_STACK`),
`ngb_seh_capture_context` (RtlCaptureContext), and the hooks the recompiler installs (`resume`, `capture`). Today
every entry point returns `STATUS_NOT_IMPLEMENTED` and names itself (`seh_interface_stub_contract`). The exports stay
TRACE (fail loudly) until `recomp-engineer` implements `resume`.

## 7. What changed in the two halves (small, each with a test)

| Where | Change | Why |
|---|---|---|
| `src/sched/scheduler.{hpp,cpp}` | `Config::on_switch_in`, `set_thread_user`/`thread_user` | S1 switch hook (`switch_hook_sees_every_incoming_thread`); traces and golden hashes unchanged |
| `src/kshim/sched_iface.h` | `set_base_priority`/`base_priority` (increments), `yield_execution` (status); defaults keep the stub's behaviour | NT semantics of `KeSetBasePriorityThread` and `NtYieldExecution` |
| `src/kshim/ke.cpp`, `kernel.hpp` | `to_interrupt_time` for wait/delay/timer due times | absolute times are NT system time, the contract wants interrupt time |
| `src/kshim/ke.cpp` | `PsCreateSystemThreadEx` creates suspended and resumes after the handle exists; `PsCreateSystemThread` start convention; `KeInsertQueueDpc` fills the `KDPC` before queueing | a higher-priority thread or a DPC may run inside the call on the real scheduler |
| `tests/kshim/test_time_sync.cpp` | one check updated for the `PsCreateSystemThread` convention | |

## 8. Tests, CI and how to run

```
make -C src/glue test        # ASan + UBSan, asm and threads backends
make -C src/glue tsan        # TSan, threads backend
cmake -S . -B build && cmake --build build --target glue_exports_test glue_game_test && ctest --test-dir build -R glue_
```

`test_glue_game` runs a synthetic game written as C++ state machines (no game code): `main` (60 Hz logic, two level
loads with a loading screen that keeps rendering and polls with zero timeouts, a pause menu that suspends audio,
loader boost while streaming, a save, quit, WaitAll join, every handle closed), `render` (waits "frame ready" and the
vblank event set by a 60 Hz device timer's DPC), `audio` (priority 15, periodic 5 ms synchronization `KTIMER` with a
guest `KDPC`, critical section shared with `main`), `loader` (`NtCreateFile`/`NtReadFile` with an I/O event through
the path mapper and `MemVfs`, case-resolved file names, a mutant, `KeStallExecutionProcessor`, producer side of a
two-slot semaphore ring), `decoder` (consumer, checksums), `saver` (writes `saves/TDATA/<title>/save.dat`, exits with
`PsTerminateSystemThread`). It asserts frame pacing (every frame on the next vblank, at most 1 ms of audio
preemption), checksums equal to the VFS contents, audio cadence and silence while suspended, the save contents, no
open host files, identical scheduler traces and guest logs on repeat and across the asm and threads backends, and
identical handle/object/pool/guest-stack/glue tables before and after.

Counts on macOS arm64 + Apple clang (this PR), both backends per test:

| Binary | ASan + UBSan | TSan (threads) |
|---|---|---|
| `test_glue_exports` | 16 tests, 633 checks | 16 tests, 332 checks |
| `test_glue_game` | 2 tests, 4548 checks | 2 tests, 2273 checks |
| `test_glue_interrupts` (this change) | 4 tests, 2231 checks | 4 tests, 1116 checks |
| `test_sched_core` (new hook test) | 15 tests, 196 checks | (sched.yml) |

CI: `.github/workflows/glue.yml`, jobs `glue x86_64 gcc asan+ubsan`, `glue arm64 gcc asan+ubsan`,
`glue x86_64 clang tsan (threads backend)`, `glue cmake (ctest)`. The existing `sched` and `kshim` workflows also run
because both halves changed. No existing check was renamed.

## 9. Limits (what is not done or not exact)

- **Mutant abandonment** on owner exit and `STATUS_ABANDONED_WAIT_0` are not produced for guest mutants: the shim
  does not track owned mutants per thread and `IWaitTarget` returns a bool.
- **Wait increments** (`KeSetEvent(..., Increment)`) are not passed through `signalled(key)`, so guest objects never
  boost waiters; the scheduler's own boost (off by default) is unused here.
- `KeSetBasePriorityThread` sets the base and the current priority to the same level (NT moves the current priority
  by the same delta). Real-time levels are reachable only through `KeSetPriorityThread`.
- IRQL is enforced at service points (KINT-3, [SCHEDULER.md](SCHEDULER.md) section 4a): an ISR is delivered only
  above the current IRQL (each bus vector masks at its connected KINTERRUPT's IRQL, the one `KeSynchronizeExecution`
  raises to, else `27 - level`), DPCs and thread switches only below DISPATCH_LEVEL, and what was held back runs
  inside `KfLowerIrql`. The IRQL is per thread; the adapter mirrors it into the thread's KPCR.Irql (fs:[0x24]). A
  blocking wait at IRQL >= 2 (a bug check on NT) is logged once, counted (`GlueStats::raised_waits`) and blocks.
  An ISR still cannot preempt a running DPC (one service pass at a time).
- Interrupt delivery is late by up to one poll interval (64 checkpoints) when the guest is running, like any
  asynchronous readiness (ADR 0014); when the guest CPU is idle it is exact.
- Guest threads are not added to the Switch NRO yet (no title to run); `src/glue` builds on the host only today.
- The Xbox base priority (8), default stack size (64 KiB) and TIB offsets are **unverified** for this title.

## 10. Sources

- nxdk `lib/xboxkrnl/xboxkrnl.h` (CC0-1.0), layouts and prototypes only, no code copied:
  <https://github.com/XboxDev/nxdk/blob/848bc0e9b4cf/lib/xboxkrnl/xboxkrnl.h>.
- NT wait semantics: Windows NT documented behaviour (KeWaitForMultipleObjects, KePulseEvent); Xbox kernel
  equivalence **unverified**.

## 11. Open questions (for the owners named; not in docs/OPEN_QUESTIONS.md, which a docs agent owns)

| # | Question | Default if no answer | Owner |
|---|---|---|---|
| G1 | Does the title read KPCR/TIB fields other than `ExceptionList` and `CurrentThread` through `fs:`? | Only those two; extend the TIB block when the import scan or a trace says otherwise | `recomp-engineer`, with the disc dump |
| G2 | Abandoned guest mutants: worth extending `IWaitTarget` (status instead of bool) and tracking owned mutants per thread? | Yes, when a title is seen to rely on it | `recomp-engineer` |
| G3 | Honour `KeSetEvent` increments for guest objects (pass the increment through `signalled`)? | No, as the scheduler (PC port behaviour) | `perf-engineer`, after a game trace |
| G4 | `ngb_seh_hooks.resume` on the Switch (no exceptions): setjmp/longjmp per guest frame with a try level, or lifted landing pads only? | Landing pads with setjmp at each `__try` entry the lifter sees | `recomp-engineer` |
