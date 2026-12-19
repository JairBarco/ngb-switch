# Timing and threads: the Xbox model on Horizon

Implementation of option A: [SCHEDULER.md](SCHEDULER.md) and [ADR 0014](../adr/0014-guest-thread-scheduler.md).

Owners: `perf-engineer` with `switch-platform-engineer`. Related: [PERFORMANCE.md](PERFORMANCE.md) (number labels
**(M: src)** / **(E)** / **(U)** and the source list are defined there), [ADR 0004](../adr/0004-performance-strategy.md).

## 1. What the game expects from the Xbox

| Property | What the guest relies on | Source |
|---|---|---|
| **One CPU** | Only one guest thread runs at a time. Code written for that single CPU races if threads truly run in parallel | [NG vcpu.h][vcpuh]; [NG TECHNICAL.md][ngtech] |
| **Strict priority, immediate preemption** | "A thread made ready above the running one runs at once." Example: CRI middleware resumes its server thread and reads the result straight back | [vcpuh] |
| **Time slicing among equals** | A spin-wait on a peer of equal priority must still let the peer run. The PC port uses a 10 ms quantum | [NG vcpu.c][vcpuc] (`VCPU_QUANTUM_MS 10`) |
| **Starvation boost** | NT-family schedulers boost a ready thread that has been starved. The PC port gives it one quantum after a starvation timeout | [vcpuc] (`VCPU_STARVE_MS`) |
| **Priority range** | XAPI base-priority increments from −15 to 15 (`THREAD_PRIORITY_*`); interrupts and DPCs above all of them. NT-style levels 0-31 (U) | [vcpuh] |
| **Interrupts / DPCs** | GPU (vblank, fences), APU, AC97 and USB deliver interrupts that run guest callbacks and ready threads | [NX runtime.c][nxrt] (`poll_callbacks`, `usb_interrupt`, `gpu_interrupt`...) |
| **Clocks** | `rdtsc` and `QueryPerformanceFrequency` = 733,333,333 Hz (a constant the title compiles in); the ACPI PM timer at 3.579545 MHz; the 1 ms kernel tick | [NG xboxrecomp kernel_hal.c][hal] |
| **Frame clock** | The 60 Hz vblank from the emulated NV2A. The logic runs `MEM32(0xD21E70)` ticks of 1/60 s per frame, normally 1. Some scenes use 2 ticks with presentation interval 2 (0x97767C = 5) | (M: [ngtech], "Keep 60 FPS" and "Presentation") |
| **Fibers** | XAPI fibers (`SwitchToFiber`); the fiber record is stored at the top of the kernel stack | [NX workers.inc][nxw] |

## 2. How the PC port reproduces it (NG / xboxrecomp `vcpu`)

- Every guest thread is a real host thread. They share **one token** (the virtual CPU). A thread holds the token
  while it runs guest code and gives it up when it blocks. The token goes to the highest-priority ready thread, first
  come first served among equals ([vcpuh]).
- **Preemption is asynchronous.** When a higher-priority thread becomes ready, the holder is interrupted:
  - Linux/Android: `pthread_kill(holder, SIGRTMIN+4)`; on macOS `SIGVTALRM`. The handler yields inside guest code
    ([vcpuc]).
  - Windows: `SuspendThread`, then redirect the context into a yield trampoline (`vcpu_win_trampoline`)
    ([ngtech]).
  - A preemption that lands outside the executable's text (libc, vDSO, a driver) is deferred to the next tick, so a
    thread interrupted while holding a library lock does not strand the CPU (NG #275 in [vcpuc]).
- A quantum thread time-slices equals every 10 ms and enforces the starvation boost ([vcpuc]).
- On Android, because the guest threads take turns on one virtual CPU, no core looks busy, so the governor kept the
  clocks at 0.7-1.1 GHz and frames took 50 ms. Reporting frame times to Android's performance hints fixed it: 60 fps
  (M: [ngtech]).

## 3. What Horizon/libnx gives and what it lacks

| Need | Horizon/libnx | Consequence |
|---|---|---|
| Asynchronous signal into a running thread | **Not available.** "Horizon does not deliver signals" ([MW threading_switch.h][mwthr]) | The Linux preemption path cannot be ported as it is |
| Suspend another thread | `svcSetThreadActivity(h, ThreadActivity_Paused/Runnable)`. It stops the thread wherever it is, not at a safe point ([MW threading_switch.cpp][mwthrc]) | A preemption can **stop** the holder, but a paused thread may hold a host lock (malloc, stdio) |
| Read another thread's context | `svcGetThreadContext3` on a paused thread (used by MW's sampler, [mwperf]) | We can check whether the paused thread's pc is in generated code |
| Write another thread's context (redirect) | No user-mode SVC that we know of. Setting thread context appears to be debug-only (U) | The Windows-style "suspend and redirect into a yield" cannot be done (U) |
| Priority scheduler | Per-core strict priority. **Only priority 0x3B time-slices (about 10 ms)**; at any other priority a busy thread keeps its core, and equals or lower wait **even while other cores are idle** (M: [MW platform-notes.md][mwplat]) | Mapping Xbox priorities straight onto Horizon priorities would lose time slicing among equals unless they sit at 0x3B |
| Affinity | Core mask 0x7 (3 cores) for the application. A preferred core does **not** pin (0.24 moves per loop); an exclusive mask does (M: [mwplat]) | |
| Thread lifecycle | `std::thread::detach()` can throw and terminate the process (M: [mwplat]) | Use persistent workers |
| Lost wake-ups | Decide to sleep or wake only under the lock; seq-cst atomics alone were not enough on ARM (M: [mwplat]) | Every wait gets a timeout and a log line |

## 4. What the existing Switch fork does (NX), and what it lacks

As read in [NX workers.inc][nxw], [NX runtime.c][nxrt], [NX checkpoint.S][nxcp] and [NX main.c][nxmain]:

- **All guest threads are fibers on one host thread** (`guest_worker`, created at Horizon priority 0x2D on a core
  other than the UI thread's). There are up to 16 workers. Each has its own host stack (1 MiB) and saved
  `RecompRegs`, switched by `ngb_ctx_switch`.
- **Cooperative switching at checkpoints.** Generated code calls `ngb_checkpoint` / `ngb_reg_checkpoint` at function
  entries and spin points. Every 4th poll (`ngb_poll_mask = 3`) checks pending interrupts. Every 256th poll runs
  audio, D3D native work, timers and `yield_worker()`. Kernel waits, sleeps and suspension also yield.
- **The ready picker is round-robin and ignores priority.** `next_worker()` takes the next worker in index order that
  is not suspended, exited, delayed or still waiting on an unsignalled event. The kernel's priority calls (ordinal 124
  and its neighbours in the same handler) store and return `w->priority`, but nothing reads it for scheduling. This is our reading of the code (U for runtime behaviour). Replacing "rotate"
  with "skip unready waiters" saved 0.39-0.46 ms of about 6 ms host game-thread time and cut switches from 329,145 to
  12,423 per 120 frames (M: [NX switch-0.47.md][s047]).
- **Host sleeps only when every guest context is blocked** (`idle_if_all_waiting`, 250 µs naps).

What it lacks compared with the PC model:
1. **Priority order**: a higher-priority ready thread does not run first. It runs in turn.
2. **Immediate preemption** on an asynchronous readiness (timer expiry, interrupt, I/O completion). The latency is
   bounded by the distance to the next 256-poll boundary, not by an event (E).
3. **Equal-priority quantum and starvation boost** as explicit policies. Round-robin approximates them.
4. **A deterministic switch point.** Where a switch happens depends on how many function entries a path executes, so
   any change to code layout or inlining can move it (E).

The fork plays (U: per its README and logs), so the game tolerates this, at least in the scenes it tested. Hangs or
timing bugs that only appear under certain interleavings would look like the PC port's "random hangs" ([vcpuh]).

## 5. Design options for ngb-switch

| Option | Mechanism | Fidelity | Cost (E) | Risk |
|---|---|---|---|---|
| **A. Fibers + checkpoints, priority-aware** (NX's model, fixed) | As NX, but the picker follows vcpu semantics: strict priority, FIFO among equals, a 10 ms quantum measured on the system tick, and a starvation boost. **Synchronous** readying (SetEvent, ResumeThread, ReleaseSemaphore, a wait completing because another guest thread acted) switches *inside that kernel call*, exactly as on the Xbox. **Asynchronous** readying (timers, interrupts, DPCs, I/O) switches at the next checkpoint | Exact for synchronous handoffs; bounded latency for asynchronous ones | Fiber switch is about 0.1-0.3 µs (E); polling is a few instructions per function entry (NX: ≈ 11 % runtime share including all support, M: [alma]) | Low: proven in the field by NX |
| **B. Host thread per guest thread + token, preemption at checkpoints** (the PC vcpu without signals) | Same as PC, but a preemption request is a flag polled at checkpoints | Same as A | A Horizon context switch per guest switch, est. a few µs (E); real threads use more memory and handles | Medium: more moving parts than A for the same fidelity |
| **C. Native Horizon priorities on one core** | Each guest thread is a Horizon thread with an exclusive mask on core *k*. Xbox priorities map onto a band of Horizon priorities; interrupt delivery is a higher-priority thread on the same core. Horizon's own preemptive scheduler gives "higher-ready runs at once", even asynchronously | Asynchronous preemption is exact | Kernel switches; no polling needed for preemption (polling stays for interrupts that the runtime emulates) | **High**: no time slicing among equals except at 0x3B ([mwplat]); band size and app-allowed range not checked (U); host-lock priority inversion; differs per firmware (U) |
| **D. Pause-based preemption** | When a higher-priority thread becomes ready asynchronously, pause the holder (`svcSetThreadActivity`), read its pc (`svcGetThreadContext3`). If it is in generated code, hand the token over and resume the holder later. Otherwise resume it and retry at the next checkpoint | Exact for asynchronous readiness, like the Windows path | Two SVCs per preemption, est. a few µs (E) | Medium: the holder's guest-visible state must be consistent at any instruction (registers pinned in host registers must be spilled), so it only works with register-in-memory code or a precise map of safe points |

**Recommendation (for ADR 0004):** start with **A**. It is the fastest, proven in the field and deterministic for
synchronous handoffs, which are most of the priority-sensitive cases (U: to confirm with the scheduler trace below).
Prototype **C** and **D** only as microbenchmarks (K8 in [scripts/bench](../../scripts/bench/README.md)), and switch
only if a game-data trace shows asynchronous-readiness latency causing visible bugs.

**Required instrumentation (any option).** A scheduler trace, compiled in and off by default:

| Field | Meaning |
|---|---|
| `t` | system tick |
| `from`, `to` | guest thread ids |
| `prio_from`, `prio_to` | their Xbox priorities |
| `reason` | block, yield, sync-ready, async-ready, quantum, starve |
| latency | from readiness to running |

With it we can measure how often a higher-priority thread waited behind a lower one, and for how long. The fiber
switches and polls per frame go into the frame capture (PERFORMANCE.md §2.2).

## 6. Host threads and the three cores

| Core | Proposed occupant | Horizon priority (lower number = higher priority) |
|---|---|---|
| 0 or 1 (whichever the main thread is not on, as NX chooses) | Guest CPU: all fibers plus interrupt/DPC emulation | 0x2D-0x2E band (E), above bulk work, below audio |
| another | Renderer: Vulkan recording, NV2A FIFO parse | 0x2D, after MW, which put its ring thread there (M: [mwplat]) |
| same as the renderer | NV2A pusher thread (ADR 0033, opt-in `NGB_PUSHER=async`; sleeps when the push buffer is drained) | 0x2C, one above the renderer's 0x2D, so the renderer cannot preempt it while it holds the device lock (`platform::kPusherThreadPriority`) |
| remaining | Audio mixer and output, input sampler, disc/SD I/O, log writer, profiler | Audio 0x2B, input 0x2B (NX), profiler 0x2A, I/O and logs 0x3B (time-sliced bulk) |
| the presenter's (remaining) | Render split record thread (rc8, on by default; `NGB_RENDER_SPLIT=0` keeps recording on the render thread): Vulkan recording, submits and the flip's snapshot, fed by the render thread through an ordered queue (`src/pgraph/render_split.hpp`) | 0x2D (`platform::kRecordThreadPriority`), below the presenter and audio; `platform::record_core` never picks the guest's core; with fewer than 3 cores (`platform::split_has_own_core` false) the split stays off |
| core 3 | OS (not available) | (M: [mwplat]; MW issue #23) |

With the render split on, the render core keeps the Kelvin decode (method dispatch, state, vertex gather, texture
decode) beside the pusher, and the record thread replays the renderer calls on the presenter's core, which is mostly
idle (the presenter waits on vsync). The record thread shares 0x2D there with the I/O worker; both block often.

The pusher row is only used in `async` mode (default `sync`: the parse stays on the guest thread). It keeps the rule
below: it is the only 0x2C thread on that core, and it takes the device lock only for chunks of about 5 us.

Rules taken from MW: if a thread starves, lower the hog rather than raising the starving thread. Do not use an
exclusive core mask for the renderer without a K8 measurement. Never put two busy threads at the same non-0x3B
priority on one core.

## 7. Timing coupling: what must stay true

1. **The guest's notion of time** comes from the host monotonic tick, scaled to 733.333 MHz TSC, 3.579545 MHz ACPI and
   the 1 ms KeTickCount ([hal]). Do not let the guest observe host-clock jumps (sleep, docking).
2. **Vblank cadence** is 60 Hz from the host tick, never from the display. When the game is slower than real time it
   must run slower (one tick per frame, as on the Xbox), never skip ticks, because skipping would desynchronise the
   logic (E, from [ngtech]).
3. **The 2-tick mode** (lever 1 in PERFORMANCE.md) is the only frame-rate mode we plan that changes the tick
   multiplier, and it uses the game's own variable, with presentation interval 2 → Vulkan swap interval 2 on Horizon
   FIFO (M: [mwplat] presentation limits: FIFO/IMMEDIATE only, 3 images).
4. **Real time (ADR 0031).** The scheduler's clock is simulated (idle jumps to the next deadline), so the game NRO anchors
   each guest vblank to the wall clock (`glue::VblankHooks::realtime`): a guest ahead of real time waits before the
   vblank, one behind runs late and is re-anchored, never in a catch-up burst. The host harness keeps the pure
   simulated clock. The pad is sampled in the same hook, right before the vblank is raised.
5. **Frame pacing on the Switch compositor**: shown frames are quantised to 16.67 ms. A 30 fps mode needs about 90 %
   of frames within about 31 ms *and* swap interval 2 to remove judder (M: [MW measuring.md][mwmeas]).
6. **Busy-waits in the guest** spin on the single virtual CPU. Any spin that waits on a host-side event (GPU fence,
   audio buffer) must be hooked into a real wait (MW precedent, [mwplat]).

## 8. Open questions (also listed in ADR 0004)

- T1: The app-allowed Horizon priority range and its time-slicing rules on the current firmware (U). Measured by K8.
- T2: Is there any non-debug way to set another thread's context? (U.) It decides whether option D can redirect.
- T3: How often does NG Black ready a higher-priority thread asynchronously, and does deferring that to a checkpoint
  ever change behaviour? This needs the game, through the scheduler trace on PC (NG's vcpu) and on Switch.

[vcpuh]: https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/xboxrecomp/src/platform/vcpu.h
[vcpuc]: https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/xboxrecomp/src/platform/vcpu.c
[hal]: https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/xboxrecomp/src/kernel/kernel_hal.c
[ngtech]: https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/docs/TECHNICAL.md
[nxw]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/packaging/switch/runtime/workers.inc
[nxrt]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/packaging/switch/runtime/runtime.c
[nxcp]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/packaging/switch/arm-registers/checkpoint.S
[nxmain]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/packaging/switch/runtime/main.c
[s047]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-0.47.md
[alma]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-alma-cpu.md
[mwthr]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/sdk/src/core/threading_switch.h
[mwthrc]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/sdk/src/core/threading_switch.cpp
[mwperf]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/sdk/src/ui/switch_perf.cpp
[mwplat]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/docs/platform-notes.md
[mwmeas]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/docs/measuring.md
