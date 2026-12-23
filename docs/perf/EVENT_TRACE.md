# Event trace and stall watchdog (RC12)

RC12 spec section 3.1. The trace records events, and the watchdog names the root cause of each stall. It adds to the
periodic PIPELINES, HITCHES, SPLIT, PUSHER, IO, AUDIO, GAME_SPEED, GFRAME_VBL, UNDER30, RENDER_PHASES and clock lines
and to the sample-based [STALL_TRACE.md](STALL_TRACE.md). It records counters, ids, durations, status codes and code
offsets. It records no game data.

## Turning it on

- Console: the profiler toggle turns it on (`[general] profile = true` in settings.toml, or a `profile` file next to the
  NRO). The rings take 8 MiB, allocated once when the profiler starts, and the watchdog runs on the profiler's sampling
  thread. `STALL_*` lines go to the diag log with the `PROF` lines every 10 s and at exit, and Export logs carries them.
  `NGB_EVENT_TRACE=0` keeps the profiler on without the trace, for an A/B of the trace's own cost.
- Host harness: `--event-trace` (this also turns on `--profile 500` if `--profile` is not given) or
  `--event-trace-out <file>`. The harness prints the same lines, so a console log and a Mac run can be compared line for
  line.
- `python3 -I scripts/diag-summary <diag.txt>` prints a `stall watchdog:` summary and the longest stalls.

While it is off, each hook costs one relaxed load and a branch.

## Producer (src/platform/event_trace.hpp)

Each thread that emits gets its own ring of 16384 events of 32 bytes. There are 16 rings in a fixed pool. A thread
claims its ring on its first event. Each ring has one writer, and its words are relaxed atomics. The writer announces a
slot before it fills it, and a reader drops any slot that may have been overwritten while it copied. Writing an event
needs no heap, no lock, no formatting and no I/O. All threads share one timebase, steady_clock nanoseconds, which is also
the sampler's clock.

| Kind | Where | Fields |
|---|---|---|
| sched | `Scheduler::trace_add`: create, switch (dispatch), ready, block, wake, timer, dpc, isr, prio, exit, suspend, resume, apc | guest thread, the other thread (waker or previous), value (status, latency, object count), guest time |
| zone | every `prof::GuestScope`, on any thread: lifted/shim/flip/vblank/object/ring/io/zpack/pusher/mmio/lock | span |
| render | every `prof::RenderScope` on the decoding and record threads: parse/state/vertex/texture/record/submit/wait/texdecode/pipewait/drain | span |
| aux | `prof::AuxScope`: I/O worker read, read-ahead decode, pipeline compile, urgent compile | span |
| dev_hold | `Scheduler::device_wait_step`: guest time held while the NV2A is busy (ADR 0033) | span, plus a flag the watchdog samples |
| kernel_wait | a guest kernel wait call (KeWait\*, NtWaitFor\*, KeDelayExecution, NtYield) returned | ordinal, NTSTATUS, span |
| wait_arm | a guest thread blocks in the scheduler | object type and slot, mutant owner, requested timeout, computed deadline (guest ns) |
| audio | an audio ring underrun | missing frames, frames available |
| present, guest_flip | a frame presented, or a guest flip seen by the tap | count |
| reanchor | the real-time vblank anchor re-anchored (the guest fell behind the wall clock) | count, guest time |
| clock | the once-a-minute OC_SAMPLE read (console) | cpu, gpu and emc MHz |
| fifo, mark | the watchdog itself: pusher GET/PUT at a stall, stall start and end | |

A span is kept only if it lasts at least 0.1 ms, so per-draw scopes do not fill the rings. Two new profiler zones make
time that used to count as "lifted" visible. `mmio` is a guest MMIO access (the device's register handler), and `lock` is
a wait on a contended device spin lock (the `SpinLock` slow path).

## Watchdog (src/platform/stall_watch.hpp)

The watchdog runs once per sampler tick, every 2 ms at 500 Hz. It watches four progress signals:

- **guest**: no guest flip for more than 100 ms;
- **pusher**: the pusher has work queued and its progress counter has not moved for more than 100 ms;
- **present**: no frame presented for more than 100 ms;
- **audio**: an audio ring underrun.

Detection is armed after the first 60 guest flips, so boot does not count, and it is suspended while the game is paused
(`ngb_boot_pause`). A stall opens when one of these signals trips and closes after 300 ms without any of them. A present
interval over two refreshes but under 100 ms counts as a frame miss in `STALL_SUM`, broken down by class, and does not
open a stall.

Every tick in a stall gets a class, and the classes are tried in this order:

| Condition | Class |
|---|---|
| inside a scheduler device hold | device_sync |
| a ready guest thread waited more than 20 ms of guest time to run | scheduler_starvation |
| guest zone is a running zone (lifted, shim, pusher, isr, dpc, zpack, mmio) but the guest thread had under 25 % of a core over the last 20 ms | scheduler_starvation (host preemption) |
| zone io | storage |
| zone zpack | decode |
| zone lifted, shim, pusher, isr or dpc | execution |
| zone mmio or lock | device_sync |
| zone flip or ring (the guest waits for the renderer), by the record thread's phase (or the decoding thread's when the record thread is idle): pipewait / texture or texdecode / wait or drain / parse, state, vertex, record or submit / idle | pipeline_creation / upload / present_wait / execution / device_sync |
| zone vblank (the runtime's real-time pacer sleep) | present_wait |
| zone object, idle, gamespeed or sched (all guest threads blocked) | guest_wait |
| anything else | unknown |

Two notes on the table. The `vblank` zone is the runtime's real-time pacer sleep (glue/vblank.cpp), not a guest kernel
wait, so it counts as present_wait. A stall made mostly of it is the pacer holding the guest to the wall clock, and
`reanchors` / `ends_in_reanchor` say whether the anchor then gave up. On the host, time the `--cpu-slow` model kept the guest stopped is the model's own and is
left out of the on-CPU share, so the model does not read as host starvation.

The stall's cause is the class with the most ticks. If no class reaches 40 % of the ticks, the cause is `unknown`.
`unknown` counts as a failure to investigate. It is never an accepted result. The `mix=` field gives the share of every
class, so a split stall shows both sides. The classification is driven by the data alone. No class is assumed for any
scene.

Two seconds after a stall starts, the watchdog copies every ring once over the window from 3 s before the trigger to
2 s after it. From that copy it computes the STALL_EVENT fields: the longest kernel wait (ordinal, status and duration),
who woke the guest thread, the device-hold time, interrupts, and the I/O, decode and upload spans. It also reads FIFO
GET/PUT. The first 8 stalls also get `STALL_SPANS` (span totals per thread role, kind and sub-kind) and `STALL_TOP` (the
12 longest single spans) lines. `coverage_ms` says how far back the rings still reached.

The guest pc comes from the profiler's sample of the guest host thread. It is an offset in the executable, so
diag-summary's symbol map resolves it to a lifted function or a runtime symbol. The trace does no per-instruction
logging. The guest thread's CPU time is read every tick: svcGetInfo ThreadTickCount on the console, Mach thread_info on
the host. From it the watchdog derives `guest_oncpu_pct` and, for the off-CPU ticks, the zone the thread was in
(`offcpu_zone`). `reanchors` and `ends_in_reanchor` tie each stall to the pacer's real-time re-anchor.

Output limits: 200 STALL_EVENT lines, 8 snapshots and 64 KiB per run. `STALL_SUM` is always written.

```text
STALL_CFG v=1 stall_ms=100 refresh_ms=16.67 merge_ms=300 before_ms=3000 after_ms=2000 rings=16x16384 min_span_us=100
STALL_EVENT n=.. host_monotonic_ns=.. t_s=.. dur_ms=.. trigger=guest+present cause=device_sync share=0.71 mix=device_sync:71,guest_wait:29
  state=.. zone=.. render=.. record=.. guest_thread_id=.. guest_pc_or_runtime_symbol=0x.. pc_samples=..
  wait_object_type=event|semaphore|mutant|timer|thread|delay|none wait_object_id=<slot> wait_owner_or_signaler=<thread>
  requested_timeout=<guest ns|inf> computed_deadline=<guest ns|inf> kernel_ordinal=.. actual_wait_ns=.. completion_status=0x.. fifo_get=0x.. fifo_put=0x.. pusher_busy=.. pending_interrupts=..
  io_queue_depth=.. decompression_queue_depth=.. upload_queue_depth=.. gpu_wait_reason=.. renderer_queue_depth=..
  audio_ring_fill_frames=.. audio_hardware_queue_depth=na scheduler_wake_latency_ns=.. dev_hold_ms=.. flips=.. presents=..
  underruns=.. guest_oncpu_pct=.. offcpu_zone=.. reanchors=.. ends_in_reanchor=0|1 coverage_ms=..
STALL_SPANS n=.. role=guest kind=zone sub=vblank count=.. total_ms=.. max_ms=..
STALL_TOP n=.. r=1 role=pusher kind=render sub=wait at_ms=.. dur_ms=.. a=.. b=0x..
STALL_SUM stalls=.. emitted=.. suppressed=.. by_cause=.. ms_by_cause=.. present_misses=.. miss_by_cause=.. underruns=..
  snapshots=.. dropped_events=.. ticks=.. reanchors=.. capped=0
```

(Each STALL_EVENT is a single line in the log. It is wrapped here for reading.)

The io/decompression/upload `queue_depth` fields count spans in the stall, not instantaneous depths.
`renderer_queue_depth` is the largest render-split queue depth (commands, sampled at flips) seen during the stall; it is 0
when the split is off. The wait fields describe the guest thread's last scheduler wait in the stall. Timeouts and
deadlines are in guest ns. The owner is the mutant's owner if there is one, otherwise the thread that woke it.
`audio_hardware_queue_depth` is not instrumented yet (`na`).

## Tests

`tests/platform/test_event_trace.cpp` covers these cases:

- Nothing is recorded while the trace is off.
- Spans land on the emitting thread's ring.
- Four writers wrap their rings while a reader copies, and no torn event survives. The test also runs under TSan.
- The classification table.
- Synthetic stalls through the watchdog:
  - a device hold;
  - a pacer (vblank) sleep, which is present_wait and not device_sync;
  - storage, with the pc;
  - a mixed stall, which stays unknown;
  - short frame misses, which are counted but open no stall;
  - an audio underrun;
  - no detection before the watchdog is armed or while the game is paused;
  - a ring snapshot with a kernel wait and a device hold;
  - an off-CPU episode that ends in a reanchor;
  - output bounds.

`tests/platform/test_diag_summary.py` covers the summary section.
