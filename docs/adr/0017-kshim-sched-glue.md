# ADR 0017: Kernel shim on the real scheduler, and where the guest register state lives

- Status: Accepted (2026-12-15)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by recomp-engineer. Choices taken under the standing founder policy
  (AGENTS.md, 2026-12-15): recommended option, recorded instead of asked.

## Context
The kernel shim (`src/kshim`, [ADR 0015](0015-kernel-shim.md)) forwards 22 exports (threads, waits, timers, DPCs,
priorities, delay/stall/yield) through its own contract, `src/kshim/sched_iface.h`, and was tested only against a
single-threaded stub. The guest-thread scheduler (`src/sched`, [ADR 0014](0014-guest-thread-scheduler.md)) owns
fibers, the guest clock and NT-style wait objects behind `ngb_sched.h` and `Scheduler`. The two disagree on one
fundamental point: the shim keeps every dispatcher object's state **in guest memory** (`DISPATCHER_HEADER`, so
guest code that reads a `KEVENT` sees the truth) and asks for waits through `IWaitTarget` callbacks, while the
scheduler keeps its **own** objects behind handles. Something has to implement `ISched` on the scheduler with NT wait
semantics, give each guest thread a guest stack and a register context, run guest DPCs, and decide open question
S1 of [SCHEDULER.md](../architecture/SCHEDULER.md) section 9: where the recompiled code's register state lives when
fibers switch.

Facts used: one guest CPU at a time (SCHEDULER.md section 1); plain globals beat TLS for hot state on the proxies
(ADR 0009 B4, [BENCH_RESULTS.md](../architecture/BENCH_RESULTS.md) K7: a TLS counter 0.87x); a fiber switch saves
the callee-saved host registers and the host stack (SCHEDULER.md section 4), so C locals survive a switch for free.
NT wait semantics (FIFO wait lists, the signaller satisfies waiters, pulse releases current waiters) are the
documented Windows NT behaviour; that the Xbox kernel does the same is **unverified** but it is an NT derivative.

## Options considered

### S1: guest register state
1. **C locals only.** Zero switch cost. Not enough on its own: the shim's thunk ABI reads `esp`/`ecx`/`edx` from a
   register struct (`CpuRegs`), fs-relative accesses (SEH chain, TLS) need a per-thread base, and state that crosses
   recompiled functions (x87 stack in memory, eflags) needs a home.
2. **One global CPU struct, copied out and in on every switch.** Simple for generated code (`cpu.eax`), but every
   switch copies the whole struct (x87/SSE area included, over 550 bytes) and a forgotten copy corrupts another
   thread silently.
3. **Locals for hot registers + a per-thread struct reached through a plain global pointer that the scheduler swaps
   on every switch** (SCHEDULER.md S1 default). Cost: one indirect call and one store per switch; nothing on the hot
   path; the struct never moves while its thread lives.
4. **Context pointer passed as an explicit argument to every recompiled function** (no global). No switch hook at
   all, but every generated signature and every call carries an extra argument, kernel callbacks and DPCs need it
   threaded through, and it fights the reuse of the upstream recompiler's calling convention ([ADR 0005](0005-recompiler-reuse.md)).

### Waits on guest-memory objects
1. **Doorbell and re-poll**: one scheduler event per key, pulsed on `signalled(key)`; waiters wake and re-test.
   Simple, but a sync event goes to whichever woken waiter runs first (highest priority) instead of the longest
   waiter, and a pulse that lower-priority waiters only see after the reset is lost.
2. **Mirror every guest object as a scheduler object** and keep the two states in sync. Duplicated state; the shim's
   "guest memory is the truth" model breaks whenever guest code touches a header directly.
3. **The signaller satisfies waiters (NT KiWaitTest)**: the glue keeps a FIFO wait list per key; `signalled(key)`
   walks it, consumes the object on each waiter's behalf through `IWaitTarget` (in the waiter's identity), and wakes
   the satisfied threads through a private per-thread scheduler event.

### Where the adapter lives
`sched_iface.h` says "an adapter in src/sched/". Putting it there makes `src/sched` depend on `src/kshim`; a separate
`src/glue/` keeps both halves independent and testable alone.

## Decision
- **S1: option 3.** `ngb_guest_ctx` (`src/glue/guest_context.h`) per guest thread: spilled general registers, eflags,
  `fs_base` (a TIB block at the top of the thread's guest stack), stack and TLS bounds, thread object and id, a
  512-byte FXSAVE-layout area. `ngb_guest_cur` is a plain global; the scheduler calls `Config::on_switch_in` with
  the incoming thread's `set_thread_user` pointer on every switch-in, and the glue stores it. DPCs run with their own
  context and guest stack, set and restored around the call. Rules for generated code are in `guest_context.h`.
- **Waits: option 3** (exact NT semantics, no spurious wake-ups, pulse and FIFO hand-over correct).
- **Adapter in `src/glue/`** (`SchedAdapter`), built with both halves by `src/glue/Makefile` and CMake.
- **SEH**: `src/glue/guest_seh.h` fixes the contract (`ngb_seh_raise`, `ngb_seh_unwind` for `RtlUnwind`,
  `ngb_seh_capture_context`, and the recompiler's `resume`/`capture` hooks); the implementation is a loud stub until
  the recompiler provides `resume`.
- Small, additive changes to the two halves, each with a test: `Config::on_switch_in` and
  `set_thread_user`/`thread_user` in the scheduler; in the shim, `ISched::set_base_priority`/`base_priority`
  (increments, NT style), `ISched::yield_execution` (returns `STATUS_NO_YIELD_PERFORMED`), conversion of absolute
  NT system times to interrupt time (`Kernel::to_interrupt_time`), thread creation always suspended then resumed
  once the handle exists, `PsCreateSystemThread` start convention fixed, `KeInsertQueueDpc` fills the `KDPC` before
  queueing. The stub keeps its old behaviour through default implementations.

## Consequences
- Good: all 22 forwarded exports run on the real scheduler with NT status codes; the synthetic game replays bit for
  bit on both fiber backends; every table (handles, objects, pool, guest stacks, glue records) returns to its
  starting state; TSan is clean on the threads backend.
- Good: register-state cost is one store per switch; generated code keeps its locals and needs no extra argument.
- Bad: the scheduler's own wait objects are not used for guest objects (a second wait path to maintain); one extra
  scheduler event per thread; a wake goes through `set_event` (about one scheduler switch's cost, BENCH_RESULTS).
- Bad: mutant abandonment and KeSetEvent priority increments are not modelled for guest objects (the shim does not
  pass them through yet); see KSHIM_SCHED_GLUE.md section 9.
- Follow-ups: `recomp-engineer` emits code against `guest_context.h` and implements `ngb_seh_hooks.resume`;
  `switch-platform-engineer` adds `src/glue` to the game NRO once there is a title to run; questions G1-G4 in
  [KSHIM_SCHED_GLUE.md](../architecture/KSHIM_SCHED_GLUE.md) section 11.
