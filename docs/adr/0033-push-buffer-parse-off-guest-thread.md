# ADR 0033: Push-buffer parsing off the guest thread

- Status: Accepted (2026-12-16, standing policy). Design only: the implementation is board item Q-01 and lands behind
  the flag below, default off.
- Date: 2026-12-16
- Deciders: founder (standing policy, AGENTS.md); proposed by `perf-engineer` with the `gpu-renderer-engineer` and
  device-model perspectives
- Implements: [ADR 0030](0030-performance-strategy-v2.md) queue item 3 and (h) (PERF-10 in
  [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md)). Related: [ADR 0014](0014-guest-thread-scheduler.md) (scheduler, simulated
  clock), [ADR 0018](0018-mmio-fault-path.md) (MMIO path), [ADR 0025](0025-pgraph-method-renderer.md) (method tap and
  render thread), [ADR 0031](0031-frame-pacing-and-input-latency.md) (real-time vblank anchor),
  [RENDERER.md §18.3](../architecture/RENDERER.md), [TIMING_AND_THREADS.md §6-7](../architecture/TIMING_AND_THREADS.md),
  [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md).

Labels as in ADR 0021: (H) measured on the macOS host harness (Apple M1), (E) estimate, (U) unverified. No number here
is a Switch measurement.

## Context

### What the parse costs today

| Source | Figure |
|---|---|
| FRAME_BUDGET.md, PR #87 (gameplay, `sample` profile) | `Nv2a::run_pusher`, `pull`, `pgraph_method`, `MethodRecorder`: **27 %** of the guest thread's busy time, ≈ 7 ms per tick at stock (E, ×10) |
| ADR 0030 M2 (main `0e4bf69`) | **22.6 %** of the guest thread, ≈ 6 ms stock (E) |
| This ADR, `make -C src/devices bench` (`tests/devices/bench_nv2a_pusher.cpp`; synthetic stream shaped like the gameplay frame: 70,752 words, 0.92 methods per word, 16 kicks; `MethodRecorder` sink, no render tap; M1, load average 2-3, 4 runs) | **0.59-0.71 ms per frame on the thread that writes DMA_PUT (H), 8.4-10.0 ns per word**, ≈ 6-7 ms stock (E) |

The bench agrees with the profile (22.6 % of the 2.72 ms tick is 0.61 ms). Since PERF-14/15 cut the lifted code, the
guest tick is 1.63-2.09 ms (H, FRAME_BUDGET.md "items 4 + 5"), so the same parse is now **≈ 30-37 % of the tick (E)**:
the largest single item left on the guest thread. With the renderer on, the guest thread also waits inside the same
MMIO write for the render thread: ring-full back-pressure and the flip wait of `PgraphTap::method` (ADR 0030 M7: 86 ms
per frame waiting for ring space before #94). Projected gain: ≈ −6 ms per tick on core 0 at stock (E), moved to core 1.

### How it works now (paths in `src/`)

- `devices/nv2a.cpp`: a guest store to `USER_DMA_PUT` / `PFIFO_CACHE1_DMA_PUT` reaches `Nv2a::write32` (lift-time
  direct call since #92, or the ADR 0018 fault handler) and runs `run_pusher()` to completion inside it: fetch words,
  decode headers, jumps (old and new), call/return (one level), then `pull()` (RAMHT, puller built-ins REF_CNT and the
  PFIFO semaphores) and the stub `pgraph_method()` (binds, software-method NOP, flip counters, FLIP_STALL, Kelvin
  semaphore release, clear values). `run_pusher()` is re-run after every PFIFO write and after the PGRAPH writes that
  can unblock it (INTR clear, INCREMENT, FIFO, CTX_CONTROL, CTX_USER). A run stops at `get == put`, a stall, an error,
  or `kMaxWordsPerRun` (4 Mi words, a jump-cycle guard).
- Every executed method goes to `MethodSink` (`MethodRecorder` in `rt_boot`) and to the process-wide `MethodTap`
  (`pgraph/pgraph_tap.cpp`: an SPSC ring to the render thread, back-pressure on a full ring, and a wait of up to 50 ms
  after `FLIP_INCREMENT_WRITE` until the render thread has consumed the flip).
- Guest-visible results: PFIFO registers (GET, REF, DMA_STATE, DCOUNT, shadows, SUBROUTINE, CACHE1_STATUS, ENGINE),
  PGRAPH registers (SURFACE, TRAPPED_ADDR/DATA, NSOURCE, CTX_CACHE/SWITCH, clear values, SEMAPHOREOFFSET), interrupt
  bits (PFIFO, PGRAPH) and the line to the guest ISR, and stores to guest RAM (PFIFO and Kelvin semaphore releases).
- Interrupts: `update_irq()` calls `IrqSink::set_level` (production: `glue::SchedAdapter::set_line`, an atomic OR plus
  `Scheduler::post_interrupt`); the ISR runs at the next service point. The vblank is a scheduler device timer
  (`glue/vblank.cpp`) on the guest thread; the game NRO anchors it to wall time (ADR 0031).
- The header comment of `nv2a.hpp` states the invariant this ADR changes: "the pusher runs synchronously inside [the
  MMIO callbacks] ... so the IRQ level reported to the sink is never reordered".

## Options considered

1. **Keep it synchronous, make it cheaper.** Done once (#87: one RAM-view lookup per page, −6.9 %). What is left is
   decode and dispatch per word; there is no further order-of-magnitude change on one thread.
2. **Parse on the render thread** (the tap ships raw words, the render thread runs the pusher). Rejected: the render
   thread blocks on fences for tens of ms (ADR 0030 M7), so GET, REF and semaphores would lag by a frame or more and
   software-method interrupts would wait on GPU work; and the render core is already over budget.
3. **A dedicated pusher thread sharing the model under one device lock, with the synchronous path kept as the
   deterministic mode (chosen).** The model code stays one code path (the same `run_pusher` under a lock); the guest
   thread only stores PUT and rings a doorbell.
4. **Lock-free split: the pusher owns PFIFO/PGRAPH; the guest posts register writes to a mailbox and reads a seqlock
   snapshot.** No lock on the MMIO path, but every unblocking write (W1C clears, INCREMENT, FIFO access, RAMIN/RAMHT
   writes, byte read-modify-writes) becomes a message with a round trip, and the 590-line model would be rewritten.
   Rejected for now; it is the follow-up if a profile ever shows device-lock contention.
5. **Asynchronous but deterministic (drain the pusher at every guest observation point).** Not bit-exact: lifted code
   reads semaphore words in guest RAM with plain loads that no hook sees, so when a semaphore lands depends on host
   timing. Rejected as the deterministic mode; option 3 keeps the synchronous parse for that.

## Decision

### 1. Two modes and the flag

| | `sync` (deterministic, default) | `async` |
|---|---|---|
| Where the parse runs | inside the guest's NV2A register write, as today | the pusher thread |
| Replay / simulated clock | bit-exact, identical to the code before this ADR | not deterministic (host timing decides when GET moves) |
| Scheduler hooks (section 5) | not installed | installed |

- Selection: `PusherOptions::mode`, set through `BootOptions::pusher`; the boot reads `NGB_PUSHER` (exactly `sync` or
  `async`; unset, empty or anything else is `sync`, with one log line for an unknown value); `tools/host-boot --pusher
  sync|async` overrides it.
- **Default `sync` everywhere** in the implementation PR: the host harness, every test and replay, CI, and the game NRO.
  The game NRO's default moves to `async` in a separate one-line PR only after every acceptance test below passes, the
  host A/B is recorded in FRAME_BUDGET.md, and a console run is on CONSOLE_TEST_CHECKLIST. `async` is never chosen
  implicitly: deterministic tooling (perf A/Bs with identical counts, the sched replay check, golden tests) always runs
  `sync`.

### 2. Threading model and ownership

- **One device lock** `Nv2a::mu_` (a spin lock: `std::atomic<bool>` exchange with acquire, store with release; a bounded
  spin with the CPU's yield hint, then `nanosleep` of a few µs, which is async-signal-safe) guards **all** model state:
  `pmc/pcrtc`, `pfb_`, `pfifo_`, `pgraph_`, `ramin_`, the puller's waiting flags and semaphore state, `unknown_`. It is
  taken, in both modes, by `mmio_read`/`mmio_write` (for the whole access), `raise_vblank/raise_pfifo/raise_pgraph`,
  `reg`, `idle`, `dma_get`, `dma_put`, `dma_map` (the render thread's guest-memory reads now see RAMIN consistently;
  before this ADR that read was unsynchronised) and by the pusher thread around each chunk. Counters stay atomics read
  without the lock. In `sync` mode the lock is uncontended (two atomics per access, ≈ 200 accesses per frame).
- **PUT producer/consumer.** The guest is the only writer of PUT (the legacy `USER_DMA_GET` position write stays a guest
  write too); the pusher is the only writer of GET during parsing. Both happen under the lock. In `async` mode
  `write32` does not call `run_pusher()`; every write that calls it today instead **rings the doorbell**: a
  `std::atomic<uint64_t>` sequence incremented with release, plus a wake of the pusher thread when not in fault-handler
  context (a condition-variable notify is not async-signal-safe; from the fault handler the bump alone is enough,
  because the pusher's idle wait is bounded, `idle_sleep_us`). Kicks coalesce.
- **The pusher thread** (`Nv2a::pusher_main`): wait for the doorbell → `tap->reserve(chunk_words, cancel)` outside the
  lock → lock → `run_pusher(chunk_words)` → unlock → after a flip, `tap->after_flip(cancel)` outside the lock → bump
  `progress_` (release) and wake waiters → loop until quiescent (section 5) → sleep (`idle_spins` yields, then
  `idle_sleep_us` sleeps, then the condition variable). `run_pusher` keeps its body; it gains a word budget and ends a
  chunk right after a `FLIP_INCREMENT_WRITE`. Its 4 KiB page view (`seg`) is per call, so per chunk.
- **Sinks.** `MethodSink` and `MethodTap::method` are called on the pusher thread with the lock held, as today inside
  the MMIO write; they must not block and must not call back into the model (a debug build asserts on the lock owner).
  The tap therefore never blocks inside `method()` in `async` mode: `reserve()` made room before the chunk, and
  `set_deferred_flip(true)` moves the flip wait to `after_flip()`, outside the lock.
- **Interrupts.** `update_irq()` stays inside the lock on whichever thread changed the state (guest: vblank, W1C
  clears, enables; pusher: software method, context switch, cache error, pusher error, semaphore error), so
  `IrqSink::set_level` calls are serialised and never reordered. `IrqSink::set_level` may now run on the pusher thread:
  `SchedAdapter::set_line` already uses only atomics; after it unlocks, the pusher calls a new
  `Scheduler::wake_idle()` (the notify half of `raise_interrupt`) so a host-clock dispatcher notices. The ISR still runs
  on the guest thread at the next service point.
- **Vblank** stays a device timer on the guest thread (it takes the device lock for the PCRTC bits). FLIP_STALL still
  waits for the guest's vblank ISR to write PGRAPH_INCREMENT.

### 3. What the guest observes

- **G1, GET implies effects.** When the guest reads GET (lock acquire), every effect of every word before that GET is
  visible: register values, interrupt bits and the line, sink calls, and semaphore stores in guest RAM, including to
  any guest load that follows the read in program order.
- **G2, stream order.** GET, REF and semaphore values change in stream order (GET modulo jumps, calls and returns). Two
  values read through MMIO are never seen out of order (the lock). See M3 for two RAM-only reads.
- **G3, granularity.** GET and the registers become visible at chunk boundaries (`chunk_words`, default 512 words),
  at every stall and at `get == put`. GET may point at a data word of a multi-word method (the hardware does too).
- **G4, busy and idle registers.** `DMA_PUSH.STATE_BUSY` keeps its formula (`get != put` and not suspended).
  `PGRAPH_STATUS` reads 1 in `async` mode while the pusher has runnable work (not quiescent, section 5) and 0
  otherwise; in `sync` mode a guest read can never see runnable work, so it reads 0 as today. `CACHE1_STATUS` low mark
  as today.
- **What the guest may poll:** GET, PUT, REF, DMA_PUSH, CACHE1_STATUS, PGRAPH_STATUS, the PMC/PFIFO/PGRAPH interrupt
  registers, and semaphore words in RAM. Progress is observable through any of them. A poll loop in lifted code has a
  `RECOMP_SPIN` back edge, so `spin_wait` waits for the device in host time instead of skipping to the next vblank
  (section 5); a loop without one spins on core 0 while the pusher runs on core 1 (correct, wasteful, as on hardware).

### 4. Memory ordering (acquire and release points)

- **R1, guest to pusher:** the guest's NV2A register write (DMA_PUT in particular) ends with the device-lock release.
  Every guest RAM store before it (push-buffer words, values a SEMAPHORE_ACQUIRE waits for) happens-before the
  pusher's next chunk, which starts with the lock acquire. This is ADR 0030 (g)'s "release at the DMA_PUT write".
- **R2, pusher to guest:** the chunk ends with the lock release (registers, GET). Device stores to guest RAM
  (semaphore releases) use `__atomic_store_n(p, v, __ATOMIC_RELEASE)` (A64 `stlr`; the address is 4-byte aligned by
  `dma_word`), so they become visible in stream order. The SEMAPHORE_ACQUIRE comparison reads with
  `__atomic_load_n(p, __ATOMIC_ACQUIRE)`. Both are the same instructions' cost as today in `sync` mode.
- **A, guest acquire points:** every NV2A MMIO access (lock acquire) and every scheduler service point.
- **Push-buffer words** are plain loads after the chunk's lock acquire (R1 covers them). `RamView::map` must be
  callable from the pusher thread: `GuestMemory::phys_ptr` is arithmetic on fixed members (`host()` for the first
  64 KiB: verify (U)).
- **M3, residual risk (accepted):** lifted code reads guest RAM with plain loads (x86 TSO assumed); A64 may reorder two
  loads. Two device-written RAM words read back to back with no NV2A access or service point between them may be seen
  out of order. Only semaphore words are device-written today, and a wait reads one. If a title shows it, the
  follow-up is lift-time classification of semaphore-poll sites as acquire loads (`recomp-engineer`). Logged as PUSH-1.

### 5. Scheduler interaction: quiescence, idle and spin waits

- `Nv2a::quiescent()`: true when the pusher has no runnable work, i.e. `get == put`, or it is stopped on something only
  the guest or the vblank can change: a software-method or context-switch interrupt pending, FLIP_STALL, a
  SEMAPHORE_ACQUIRE not yet satisfied, PGRAPH FIFO access or the PUSH0/DMA_PUSH access bits off, suspended by an error,
  or parked after a runaway (below). `wait_quiescent(max_wall_ns)` returns true once quiescent, with acquire ordering
  (every sink call and RAM store of the work done happens-before the return). `progress()` is the chunk epoch.
- New `sched::Config` fields `device_busy(user)`, `device_wait(user, max_wall_ns)`, `device_user`,
  `device_wait_budget_ns` (default 2 s) and `Stats::device_waits`, `device_wait_timeouts`. Where the dispatcher would
  jump the simulated clock (idle with nothing deliverable) and in `spin_raised`'s simulated branch, it first calls
  `device_wait` (≤ 1 ms each) while `device_busy` is true, **without advancing guest time**, then services again;
  device progress completes a pending spin waiter like a delivery. After `device_wait_budget_ns` of wall time without a
  change of `progress()` it counts a timeout and proceeds (a hung render thread must not hang the guest).
- `rt_boot` installs the hooks (`!quiescent()`, `wait_quiescent`) only in `async` mode; with null hooks the scheduler is
  unchanged, so `sync` replays stay bit-exact.
- Why: without it, a guest polling GET in a spin loop would let `spin_wait` skip to the next vblank (16.7 ms of guest
  time), and on the game NRO the real-time anchor (ADR 0031) turns that into 16.7 ms of wall time per poll.
- A semaphore-acquire stall is quiescent for the scheduler, but the pusher re-reads the word every `acquire_poll_us`
  (default 200 µs): the guest may satisfy it with a plain RAM store and no register write.
- **Runaway:** a run that reaches `kMaxWordsPerRun` without a stall (a jump cycle) parks the pusher, counts
  `Nv2aStats::runaways`, and reports quiescent until the next guest NV2A register write (today's "the next register
  write resumes it").

### 6. Back-pressure

- **Guest → pusher:** none beyond the hardware's. PUT is a register; the guest's push-buffer allocator waits on GET
  before reusing memory, as the XDK does on the console.
- **Pusher → render thread:** the tap ring. The pusher reserves `chunk_words` slots before taking the lock;
  `PgraphTap`'s existing stall rule (wait while the render thread makes progress, drop after `stall_ms` without any)
  moves to `reserve()`. The flip wait (`flip_wait_ms`) moves to `after_flip()`, so it blocks the pusher, not the guest.
  The "data read from guest RAM is at most one frame old" bound of ADR 0025 holds: no method after a flip, and so no
  fence the guest would use to recycle memory, executes before the render thread has consumed that flip.
- **Pusher → guest:** a guest MMIO access waits at most one chunk: ≈ 512 × 9 ns ≈ 5 µs (H), ≈ 50 µs stock (E).

### 7. Threads, cores, priorities

The pusher is a host thread owned by the model (`std::thread`; started by `set_pusher`, joined by `stop_pusher`).
`PusherOptions::on_thread_start` lets the game NRO place it: **core 1 with the render thread, Horizon priority 0x2C**,
one above the renderer's 0x2D (TIMING_AND_THREADS.md §6 forbids two busy threads at one non-0x3B priority on a core;
the pusher sleeps when quiescent and must not be preempted by the renderer while it holds the device lock). Core 0
keeps the guest alone (ADR 0030 (h)).

### 8. Shutdown, teardown and crash safety

- `stop_pusher()`: sets `stop_` (release), sets the cancel flag that `reserve()`/`after_flip()` watch, rings the
  doorbell, joins; idempotent; leaves the model in `sync` mode with any unparsed words still pending (a later register
  write parses them synchronously). `~Nv2a` calls it.
- Order in `rt_boot` and the game NRO (run end, relaunch, exit): scheduler run returns → `VblankSource::stop` →
  `nv2a.stop_pusher()` → tap/render stop and `set_method_tap(nullptr)` → report (`nv2a_summary` reads the
  pusher-written `MethodRecorder`) → guest memory teardown. The pusher writes guest RAM: it is always joined before
  that memory goes away.
- The pusher never allocates after start and never throws. A fault on the pusher thread is a host bug, not MMIO: the
  ADR 0018 handler decodes faults only from the guest thread (thread check) and otherwise chains to the previous
  handler, so the process dies with the original signal. `live_summary()` and the crash log add one pusher line (mode,
  GET/PUT, waiting flags, ms since the last progress), racy reads as today.

### 9. Failure modes

| Case | Behaviour |
|---|---|
| Guest spins on GET | `spin_wait` waits for device progress in host time (section 5); MMIO-only loops spin on core 0 while the pusher works |
| CPU writes to push-buffer memory | Words outside [GET, PUT): always safe (R1). Words inside [GET, PUT): a guest bug on hardware too; `sync` hid it (the window is empty at every guest instruction). Optional diagnostic `NGB_PUSHER_CHECK=1`: hash [GET, PUT) at the PUT write, compare when parsed, log a mismatch |
| Jumps, calls, returns | Pusher-side state (DMA_STATE, SUBROUTINE, JMP_SHADOW) lives under the lock; chunk boundaries may fall anywhere, including between a header and its data and inside a subroutine |
| Jump cycle | Runaway park (section 5); no core burnt |
| Subchannel state | CACHE1_ENGINE, CTX_CACHE/SWITCH and binds under the lock; a guest rewrite of RAMIN objects takes effect at the next chunk (before: the next kick) |
| Software method, context switch | Interrupt raised from the pusher thread, quiescent until the guest's ISR clears it |
| Semaphore acquire satisfied by a RAM store only | Pusher polls every `acquire_poll_us` |
| Render thread hung | `reserve()`/`after_flip()` follow the tap's stall and timeout rules (drops counted); the scheduler gives up waiting after `device_wait_budget_ns` |
| Pusher error (protection, reserved command, call nesting) | DMA_PUSHER interrupt from the pusher thread; suspended = quiescent |
| Guest MMIO while the pusher holds the lock | Bounded spin (one chunk); never a self-deadlock, because the guest thread holds the lock only inside device code |

## Acceptance (the implementer must make these pass)

Device tests, `tests/devices/test_devices_pusher_async.cpp` (skeletons in this PR: compiled, pending until `nv2a.hpp`
defines `NGB_HAVE_ASYNC_PUSHER`; names fixed, checks may be tightened, never weakened):

| Test | Proves |
|---|---|
| `sync_trace_hash_matches_golden` (**active now**) | `sync` mode reproduces today's method trace hash and final-state hash for stream S1 (golden constants from main `7933e3b`) |
| `pusher_mode_from_env_defaults_to_sync` | flag parsing; a new model is `sync` |
| `async_trace_hash_equals_sync` | `async` gives the same trace and state hash as `sync` for S1 with PUT moved mid-parse |
| `async_trace_hash_equals_sync_for_every_chunk_size` | jumps, call/return and headers across chunk boundaries (chunk 1, 2, 3, 5, 7, 64) |
| `async_ref_before_semaphore_as_the_guest_reads_them` | REF/semaphore ordering against guest reads (G1, G2), 120,000 words while the guest samples |
| `async_get_progresses_monotonically_under_polling` | GET progression under polling, never past PUT, effects before GET visible |
| `async_put_moves_while_parsing_and_ring_wrap` | PUT producer/consumer, ring wrap with a jump, CPU rewrite of consumed words; equals `sync` |
| `async_software_method_interrupt_round_trip` | IRQ from the pusher thread, quiescent until the guest clears it |
| `async_semaphore_acquire_sees_a_guest_ram_write` | acquire satisfied by a RAM store only |
| `async_flip_stall_is_quiescent_until_increment` | FLIP_STALL and the vblank ISR's INCREMENT |
| `async_context_switch_waits_for_the_guest` | CONTEXT_SWITCH round trip |
| `async_runaway_jump_loop_parks` | runaway park, no spinning, resume on a register write |
| `async_irq_levels_never_reorder_with_vblank` | `set_level` strictly alternates with vblanks and pusher interrupts racing |
| `async_teardown_under_load` | `stop_pusher` mid-stream: prompt, no RAM write after it, back to `sync`, idempotent |
| `async_teardown_with_a_blocked_tap` | hung render side: the device lock stays free, `stop_pusher` cancels and joins |
| `async_destructor_joins_the_pusher` | destroying a busy model is safe (ASan, TSan) |

Scheduler tests, `tests/sched/test_sched_device_wait.cpp` (pending until `scheduler.hpp` defines
`NGB_SCHED_HAS_DEVICE_WAIT`): `spin_wait_does_not_jump_the_clock_while_a_device_is_busy`,
`idle_dispatcher_waits_for_a_busy_device`, `idle_device_hook_changes_nothing` (determinism with the hook installed but
never busy), `device_that_never_progresses_is_given_up`, `raised_irql_spin_waits_for_the_device`. Both fiber backends.

Also required:
- **TSan:** `make -C src/devices tsan` (new; CI job `devices x86_64 clang tsan (nv2a pusher)`, added here) and
  `make -C src/sched tsan` clean, no suppressions for the model or the pusher.
- Every existing test unchanged and green, in particular `test_devices_pfifo`, `test_glue_interrupts` and
  `make -C src/sched replay-check`, all in `sync` mode.
- **Host A/B, recorded in FRAME_BUDGET.md:** `make -C src/devices bench` gains an `async` row: guest-side time per
  frame (inside the PUT writes) ≤ 0.05 ms (H) against ≈ 0.6 ms for `sync`, plus the pusher thread's CPU per frame. One
  `tools/host-boot --pusher async` gameplay run (local, `~/ngb-local`) reaches the 240-320 s window with the vblank and
  flip counts of the `sync` run within 1 % and reports the guest-thread CPU per frame for both modes (non-deterministic:
  labelled, medians of 3).

## Implementation plan (for the implementer)

Feature flag: `NGB_PUSHER` = `sync` (default) | `async`; `BootOptions::pusher`; `tools/host-boot --pusher`.

1. **`src/devices/nv2a.hpp/.cpp`.** Add `PusherMode`, `PusherOptions {mode, chunk_words = 512, acquire_poll_us = 200,
   idle_spins = 256, idle_sleep_us = 100, on_thread_start, user}`, `parse_pusher_mode(const char*)`, and on `Nv2a`:
   `set_pusher()`, `stop_pusher()`, `pusher_mode()`, `quiescent()`, `wait_quiescent(int64_t)`, `progress()`;
   `Nv2aStats::runaways`; `#define NGB_HAVE_ASYNC_PUSHER 1`. Add the spin lock (a small class in
   `src/devices/spin_lock.hpp`) and take it in every public entry point listed in section 2; keep private helpers
   lock-free (they assume the caller holds it). Replace the `run_pusher()` calls in `write32` with `kick()`
   (`sync`: `run_pusher(kMaxWordsPerRun)`; `async`: the doorbell). Give `run_pusher` a word budget and the flip cut,
   park on runaway, make the two semaphore stores release stores and the acquire comparison an acquire load, and the
   `PGRAPH_STATUS` rule of G4. Write `pusher_main()`. Update the header's threading comment.
2. **`src/devices/nv2a.hpp` `MethodTap`, `src/pgraph/pgraph_tap.*`.** Add `virtual bool reserve(size_t, const
   std::atomic<bool>& cancel)`, `virtual void after_flip(const std::atomic<bool>& cancel)`, `virtual void
   set_deferred_flip(bool)` with no-op defaults; implement them in `PgraphTap` by moving the existing full-ring and
   flip-wait loops (cancel-aware), keeping `method()`'s inline waits when deferral is off (the `sync` path).
3. **`src/sched/scheduler.hpp/.cpp`.** Config hooks, `Stats` fields, `wake_idle()`, the two call sites (dispatcher idle
   before the simulated jump; `spin_raised` simulated branch), spin-waiter completion on progress, the give-up budget;
   `#define NGB_SCHED_HAS_DEVICE_WAIT 1`. Update SCHEDULER.md.
4. **`src/glue/sched_adapter.*`.** Document `set_line` as any-thread; the pusher calls the wake after unlocking (via an
   `Nv2a` callback set by the boot, so `src/devices` does not depend on the scheduler).
5. **`src/recomp_rt/rt_boot.*`, `tools/host-boot/main.cpp`, `src/switch/boot/*`.** `BootOptions::pusher` (from
   `NGB_PUSHER`), `--pusher`; in `async`: `set_pusher`, scheduler hooks, `tap->set_deferred_flip(true)`; teardown order
   of section 8; `pusher=` in the report's NV2A line and in `live_summary()`; the game NRO passes `on_thread_start`
   (core 1, priority 0x2C) and keeps `sync` as its default.
6. **ADR 0018 handler** (`src/platform/mem/posix_fault_host.cpp` and the Horizon entry): decode only on the guest
   thread.
7. **Tests:** remove the `PENDING` branches, make every test above pass (ASan+UBSan, TSan, both backends); add the bench
   `async` row.
8. **Docs:** FRAME_BUDGET.md (bench and host-boot A/B), RENDERER.md §18.3 (threading), TIMING_AND_THREADS.md §6 (the
   pusher row), CONSOLE_TEST_CHECKLIST (an `NGB_PUSHER=async` run), PERF-10 status.

## Consequences

- Good: ≈ 6 ms per tick at stock (E) leaves core 0, and the flip and ring-full waits stop blocking the guest; the
  device model keeps one code path, and the deterministic harness is untouched.
- Bad: `async` runs are not reproducible; every model entry point takes a lock (cheap, uncontended in `sync`); the
  scheduler gains a host-time wait in its idle path; the render core carries the parse (ADR 0030 (h): (i)/(k) render
  work first).
- Follow-ups: flip the game NRO default after acceptance (one-line PR); option 4 if lock contention shows; PUSH-1
  (residual load ordering) only on evidence.

## Amendment (rc7): device-lock contention

rc6 console run (async default, 835 s): `PUSHER lock_contended=1091894 lock_sleeps=5031998 lock_wait_ms=26148`. The
host gameplay run reproduces the shape (930 k contended takes in 610 s of guest time); a per-register count showed a
quarter of them on PFB (the title's write-back-cache flush: a `PFB_WBC` write, then a read poll, around its kicks),
then `USER_DMA_PUT` writes, `USER_DMA_GET` polls and the software-method ISR's PGRAPH reads, each waiting for the rest of
a 512-word chunk. Changes, none of them guest-visible (the sync capture is bit-identical):

- **PFB skips the lock.** It is a register file only the guest writes, with no pusher state behind it (atomics).
- **Chunks end early for a waiter.** Every 8 words the pusher checks whether another thread holds a ticket and, if so,
  ends the chunk at that word boundary (G3 allows any boundary); the ticket order serves the waiter next. A guest access
  now waits a few words. Counted as `lock_yields` in the `PUSHER` line.
- **Waiters park.** After the bounded spin the lock parks on its ticket word (`addr_wait.hpp`: `svcWaitForAddress`,
  futex, `__ulock_wait`; async-signal-safe) and `unlock()` wakes parked waiters, instead of 3 µs `nanosleep`s in a loop.
  The flip and ring-full waits (`PgraphTap`) park on a tail sequence the render thread bumps, and `wait_quiescent`
  waits on `prog_cv_` with a predicate, instead of 100 µs sleep polling.

Host A/B (mission window 540-700 s of `gameplay-long.txt`, async, Auto game speed, M1): lock_contended 924 k → 460 k,
lock_sleeps (now parks) 1.16 M → 71 k, lock_wait_ms 9,183 → 273, lock_max_us 5,288 → 82; 41,972 flips in both, no hang.

## Amendment (rc11c, default in RC12): a cap on the clock hold (`NGB_SCHED_DEVICE_HOLD_MS`, 5 ms)

**Problem.** Section 5 holds guest time while the pusher is busy and gives up only after `device_wait_budget_ns` of wall
time *without progress*. A pusher that keeps progressing (frame after frame behind a slow GPU) never trips that budget.
When the guest is idle between frames (waiting for its vblank or a timer), guest time then moves only in the short
quiescent gaps. Suspected (not yet confirmed) cause of the console stall below; the flag exists for the console A/B.
Console logs, rc11 (64204385) and rc11b (ca5b25a6), chapter-1 card: guest time ran at 12 % of wall time
for about 40 s (`[speed]` lines, guest_s +1.2 per 10 s wall). The game was at its normal 2 vblanks per frame in guest
time, with GPU 11-21 ms per card frame, no compiles (draw_waits 0), and IO under 0.5 s in the window. The HUD read
"game 5 fps, 40 % speed" with CPU and GPU near idle. Audio pitch is unaffected (the voice processor runs on wall time);
the guest-fed voices see a stalled guest.

**Change.** `sched::Config::device_hold_ns` (-1 = no cap: bit for bit as before; the scheduler's own default). With a cap, the dispatcher
holds guest time behind a busy device for at most that much wall time *at one guest time*. After that it moves on to
the next deadline, as it would with an idle device, and the hold starts over at the new guest time. With no timer
pending it keeps waiting, because the guest then waits for the device itself. `spin_raised` is bounded by its span as
before. Counted as `device_hold_releases` in the harness `nv2a` line. `rt_boot` reads `NGB_SCHED_DEVICE_HOLD_MS`
(0-1000) in async mode only; sync and deterministic runs never install the hooks, so their frames and WAV are unchanged.

**What the guest may now observe.** A vblank or timer can fire while the pusher is still behind, after at most the cap
of wall time. That is what real hardware does: the GPU runs in parallel with time. The original reason for the hold
(a GET-polling spin skipping 16.7 ms per poll) is kept for any device work that ends within the cap.

**Mac model so far.** `--load render:30:40` from guest 140 s on `gameplay-long.txt`: guest time at 0.31-0.40 of wall
with the cap off and 0.34-0.72 with a 5 ms cap (3,467 releases), so under that model most of the stall is the guest
blocked in its flip wait (host time, guest time standing), not the idle hold. `--load gpu:11:21` (with or without
`--cpu-slow 6`) gives 0.88-1.0 at the same loading screen. The console's 0.12 is not reproduced on the Mac yet.

**Default (RC12, supervisor 2026-12-23): 5 ms.** `rt_boot` sets `device_hold_ns` to `kDeviceHoldDefaultMs` (5 ms) in
async mode. `NGB_SCHED_DEVICE_HOLD_MS` overrides it:
- `-1` or `off` restores the rc11 behaviour: no cap, the kill switch.
- `0..1000` sets that many ms. `0` releases at once, which is not the old behaviour.
- Anything else logs a line and keeps the default.

Deterministic captures (`--deterministic-capture`, #397) and sync mode never apply a hold.

Evidence [Mac model, lane T console settings: `--apu-pace wall-hold --cpu-slow 12 --load gpu-scale:12:0`, quality
1.0, slow IO, compile delay; fight route, real time from guest 300 s, 3 runs per arm, mean ± half-range]:

| | no cap | 5 ms cap |
|---|---|---|
| game speed | 0.969 ± 0.025 | 0.994 ± 0.008 |
| reanchors | 81 ± 62 | 24 ± 32 |
| new-frame intervals > 100 ms | 10 ± 8 | 2 ± 4 |
| longest interval | 413 ± 290 ms | 168 ± 178 ms |
| M1j (intervals <= 34 ms) | 69.1 ± 14.0 % | 60.4 ± 5.0 % |

M1j comes out lower with the cap, but one no-cap run (86.7 %) is an outlier: the medians are 61.9 and 58.4 %. With the
cap the long stalls go and game speed holds; the cadence below 34 ms is about the same or slightly worse. A 2 ms cap (one
run) cut long stalls further but doubled the reanchors.
