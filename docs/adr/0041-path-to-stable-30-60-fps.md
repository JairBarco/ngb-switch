# ADR 0041: Path to stable 30/60 fps

- Status: Accepted (2026-12-18, standing policy)
- Progress (recomp items, host only): R1 #187, R2 #190, R3b #192 (opt-in), R4 #194 (turns R3b on), R6 #198 on by
  default; R5 lands opt-in (`NGB_CS_TRIM`, a verify run found an ABI-breaking callee). R1-R6 as shipped: 10.18 →
  9.72 M A64 instructions per gameplay frame (−4.5 %), far below the estimates; numbers in
  [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md#adr-0041-recomp-items-r1-r6-host-2026-12-18). Console A/B owed.
  Items 8 and 11 (host, rc6): the float-to-integer helper hooked and uncontended critical sections on a fast path, both
  bit-exact and on by default, −3.8 % instructions / −5.4 % M1 guest time per frame; the rest of the hot set is flat
  ([FRAME_BUDGET.md](../perf/FRAME_BUDGET.md#hot-function-hooks-kernel-fast-path-and-the-60-fps-assessment-host-2026-12-18)).
- Date: 2026-12-18
- Deciders: founder ("whatever it takes" for a stable 30-60 fps on a stock-clock console; accepts under the standing
  policy); proposed by the orchestrator from three reviews (`perf-engineer`, `recomp-engineer`, `gpu-renderer-engineer`)
- Amends: [ADR 0030](0030-performance-strategy-v2.md) (the queue is re-ranked from the rc4 console run).
  Related: [ADR 0033](0033-push-buffer-parse-off-guest-thread.md) (async pusher),
  [ADR 0036](0036-console-memory-layout.md) (checked guest accesses), ADR 0040 (game speed follows real time, PR #177),
  [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md), [FRAME_PACING.md §5](../perf/FRAME_PACING.md)

Labels as in ADR 0021: **(C)** read from the founder's console logs (rc4, 835 s, Chapter 1, handheld, stock clocks),
**(H)** measured on the macOS host harness, **(E)** estimate, **(U)** unverified. "Stock ms" is wall time on core 0 of
a stock-clock console per game frame. Percentages from the recompiler review are shares of lifted-code time; the ms
columns convert them at 21 ms of lifted code per frame (the middle of 19-23 ms).

## Context

rc4 on the console (FRAME_PACING.md §5): the presenter held 60 Hz while the game flipped about 31 times a second and ran
at **0.52 of real speed** (C). Three reviews of where core 0's time goes agree on the shape and differ on the split:

| Review | Reading |
|---|---|
| Perf | 12-20 ms per **display** interval; a **game** frame is ≈ 32 ms on core 0. Split (E from C): lifted code **19-23 ms** (of which checks 1.5-2.5 and I-cache misses 2-5), sync pusher parse and tap **3-5**, flip and ring waits **2-4** on average (581 flips hit the 50 ms timeout), kernel shim **1-2** (270 critical-section calls per frame), dispatch, fibers and I/O small. |
| Recomp | Shares of lifted time (E, H for the static parts): volatile guest memory **20-25 %**, checks 6-10 %, sync/call/entry 12-15 %, x87 5-8 %, flags 2-4 %, SSE/MXCSR ≈ 3 %, dispatch < 1 %, I-cache and iTLB **10-15 %** (`.text` 24 MB; the hot set is 474 KB once ordered, ADR 0030 (c)). |
| GPU | The console reports **no BC textures** (`tex_bc=0`: every DXT texture decoded on the CPU). The guest was blocked by flip waits for ≈ 29 s of 835 s (C) and 12 % of game frames were never presented. Render thread ≈ 6-10 ms per flip (E). 30 is reachable once the flip wait stops serialising the guest and the render thread; 60 is gated by the guest. |

Reconciled: the reviews describe the same 32 ms. Lifted code is two thirds of it, so no 30 fps plan works without the
recompiler items; the pusher and the flip wait are the cheapest milliseconds and come first; the GPU side is not the
30 fps limit once it stops blocking the guest. Where two reviews estimate one item, the table takes the overlap or the
lower bound and says so.

## Decision

### 1. Ranked plan

Ranked by expected stock ms saved on core 0 per game frame against risk. Overlapping items do not add: (R2) and (R1)
share the "drop volatile" gain, (R3b) and (R4) share the checks, PGO and layout share the I-cache share.

| # | Item | Owner | Expected stock ms saved (E) | Risk | Effort | Gate |
|---|---|---|---|---|---|---|
| 1 | Async pusher default-on with safeguards (ADR 0033): the parse and the flip wait leave core 0 | GPU agent | **−3 to −6** (parse) plus most of the flip wait | M (render core load; a hung render thread must not hang the guest) | S (flip) + safeguards | console A/B below; `device_wait_timeouts=0`, `runaways=0` |
| 2 | Flip path off the critical path: one submit per flip, housekeeping off the flip path, persistent descriptors and VBs, Kelvin dirty bits, BC textures on NXVK | GPU agent | **−2 to −4** mean flip/ring wait on core 0 (to 0 mean, ≤ 2 p99); render thread −2 to −5 (E) | M | M (several PRs) | `RENDERER_STATS flip_wait_us`, `tex_bc>0`, frame hashes |
| 3 | **(R2)** Non-volatile window RAM and stack; volatile kept for MMIO accessors, the 47 spin sites, `RECOMP_ATOMIC_*` and memory another host thread reads | recomp agent | **−2.1 to −3.8** (10-18 % of lifted; perf's "base + volatile" −1.5 to −3 is the lower bound) | M-H (a missed shared site is a silent stale read) | M | deterministic-clock A/B (below), console-layout smoke, `NGB_GUEST_VOLATILE=1` off switch |
| 4 | PGO and function order on the LTO link (ADR 0026, ADR 0030 (c)) | perf agent + build | **−1.7 to −3.2** (8-15 % of lifted; perf −2 to −4) | L (no semantic change) | M: needs an arm64 Linux harness with devkitA64's GCC major for profile matching, or a console-collected profile | console A/B; same guest counters |
| 5 | **(R5)** Callee-saved reload trimming at call sync points, checked by `RECOMP_ABI_CHECK` | recomp agent | −0.8 to −1.7 (4-8 %) | M-H (an ABI assumption the guest breaks) | M | A/B + `RECOMP_ABI_CHECK` run with 0 violations; off switch |
| 6 | **(R3b)** Range check on the base register: the window check against a mapped 64 KiB guard slack, CSE'd per block, with `NGB_ELIDE_VERIFY=1` checking every elided access | recomp agent | −0.6 to −1.3 (3-6 %; perf "cheaper checks" −0.8 to −1.5) | M | S-M | A/B, smoke `console_stray=0`, verify build, off switch |
| 7 | 2-tick mode (ADR 0040): game speed follows real time | perf agent | 0 ms; turns 0.52x into full speed down to 15 fps | M (tick counts the title never asks for) | done (#177) | CONSOLE_TEST_CHECKLIST §12 |
| 8 | NEON hooks for the 10 hottest functions, after the self-profiler names them (ADR 0030 (f) step 3, RECOMP-3 notes) | recomp agent | −1 to −3 | M | M-L | differential tests bit-exact; hook off switch |
| 9 | **(R6)** x87 promotion with the precision-control test hoisted out of the block | recomp agent | −0.3 to −1.1 (perf −0.3 to −0.7; recomp 3-5 %) | M | M | A/B, x87 differential vectors |
| 10 | **(R1)** Guest base in a local (or fixed `x28` with `-ffixed-x28` on every object) | recomp agent | −0.4 to −0.8 (2-4 %) | L-M | S | A/B, off switch |
| 11 | Kernel fast paths: uncontended critical sections inline | recomp + kshim | −0.3 to −0.8 | L-M (must match the shim on contention) | S | A/B on kernel counters |
| 12 | **(R4)** `a & 0x7FFFFFFF` fold of the 0x80000000 alias with a cold path for its first 0x60000 | recomp agent | −0.2 to −0.4 (1-2 %) | L-M | S | A/B, smoke `console_stray=0`, off switch |

Recomp items land in the order (R1), (R2), (R3b), (R4), (R6), (R5), one PR each: cheapest and best-understood first,
so each later A/B starts from a smaller, already-gated base. Not adopted: a 512 MiB pure mask of guest addresses.
0x8001xxxx would alias the XBE header in the window, the ADR 0036 abort case. `mmioclassify`'s `_STACK_RE` matches
`esp` only; extending the unchecked stack path to `ebp` needs a dataflow proof (MSVC `/Oy` frees `ebp` as a general
register), so it is not assumed.

Every recomp item is gated by:
1. the **deterministic-clock A/B** on the scripted gameplay window (host harness, 240-320 s of guest time): every
   guest-visible counter identical, frame and WAV hashes identical, movie output byte-equal;
2. the **console-layout smoke run** (`NGB_CONSOLE_MEM=1`, `--console-memory`) with `console_stray=0`;
3. an `NGB_*` **off switch** that restores the previous code, so a console regression is one rebuild away.

### 2. Budgets (core 0, stock, per game frame)

| Mode | Item | Budget |
|---|---|---|
| **30 fps at full speed** (2-tick mode, ADR 0040) | two ticks of game logic | ≤ 14 ms |
| | one render list | ≤ 6 ms |
| | kernel shim | ≤ 1 ms |
| | pusher on core 0 (async: only the DMA_PUT handoff) | ≤ 0.2 ms |
| | flip wait | 0 mean, ≤ 2 ms p99 |
| | **total** | **≤ 23 ms mean** (30 % under 33.3 ms for p99 headroom) |
| **60 fps** | one tick + render list + the rest | ≤ 13.3 ms mean (P99 ≤ 15.5, ADR 0004) |

Today one tick plus its render list is 19-23 ms of lifted code alone (E from C). The tick/render-list split is not
measured yet; the self-profiler's PROF lines give it on the next run. If the split is 2:1, 30 at full speed needs
lifted code at about 0.6x of today, which is inside the sum of items 3-12 taken at their lower bounds only if they
overlap little: hence the strict gating and the per-item console numbers.

### 3. Measurement plan (the founder's next console run)

rc5 with the self-profiler (profiler agent) and the async pusher available, stock clocks, handheld, frame rate "60"
(Auto game speed):

1. **Async pusher A/B at one save point.** Load the same save, play **5 minutes** with `NGB_PUSHER=sync`, then 5 minutes
   with `async`, in **(a) the river scene** and **(b) the scene of rc4's t = 550-700 s** (the 5 flips/s windows). Four
   logs in all.
2. **Lines to read in each diag log:**
   - `PROF` (per-subsystem core-0 ms per game frame: lifted, pusher, kshim, waits), `HOT` (hottest lifted functions,
     counts only, local), `WORST` (worst frames and what they waited on): the self-profiler.
   - `GAME_SPEED` (10 s windows of ticks per second; `speed_pct`, `ticks_per_frame` in `GUEST_STATS`): ADR 0040.
   - `RENDERER_STATS`: `flip_wait_us` (and `flip_wait_ms`, `full_wait_ms`, `render_busy_ms`), `tex_bc`.
   - `FRAMES` p95/p99 per preset, `GUEST_FPS` worst windows, NV2A `pusher=`, `runaways`, `device_wait_timeouts`.
3. **Pass for item 1:** async lowers core-0 ms per frame by ≥ 3 ms and `flip_wait_us` mean by ≥ 50 % in both scenes,
   with no new hang or timeout. Then the default flips (one-line PR by the GPU agent).
4. **Recomp items:** each merged PR records its host proxy (A64 instructions per frame, guest ms per frame at the A57
   estimate) in FRAME_BUDGET.md; the console confirms them together in the following RC with each `NGB_*` switch
   off/on for one 5 minute window in scene (b).

### 4. 60 fps, honestly

60 fps at stock clocks is a **stretch goal, not a commitment**. It needs one tick, its render list and everything else
in ≤ 13.3 ms on core 0: about **2x** on lifted code from today. The full plan above is estimated at −35 to −50 % of
lifted time (E, overlapping items counted once); that makes 30 at full speed likely and 60 possible only in light
scenes. A 60 mode therefore stays a player choice with game speed following real time (ADR 0040: at 60 the game drops
to 2 ticks a frame rather than slowing down), never an automatic switch (ADR 0030 rule 3). The opt-in overclock is
headroom only and is not counted in any budget.

## Consequences

- Good: one ranked list with owners, gates and an off switch per item; the next console run sizes items 1 and 2 directly.
- Good: recomp items are A/B-gated on exact guest-visible counters, so a wrong optimisation shows up on the host first.
- Bad: items 3, 5 and 6 change what the compiler may assume about guest memory; a shared site that the classification
  misses is silent on the host if no counter catches it. The off switches and the console A/B are the defence.
- Bad: PGO (item 4) needs a new harness (arm64 Linux, devkitA64's GCC major) or a console profile path; until then it
  is the largest item without a date.
- Every number here except (C) is an estimate until the console run above.

## Amendment 1: async pusher default-on in rc5 (2026-12-18, orchestrator for the founder)

Decision: rc5 ships with the async push-buffer parse **on by default** in the game NRO; section 3's console A/B becomes a
post-ship check instead of the gate before the flip. Reason: the founder asked for rc5 to carry every fix ("whatever it
takes"), item 1 is the largest core-0 saving on the plan, and the risks the gate was meant to catch now have host gates
and a runtime way back:
- Host gates (all required before merging the flip): the host A/B with vblank and flip counts within 1 % of sync, no
  hang over the scripted gameplay and the t = 550-700 s mission window, the watchdog fallback exercised in a device test,
  and `make -C src/devices tsan` clean.
- Runtime fallback: a watchdog in `rt_boot` switches to the synchronous parse for the rest of the run on a runaway or
  3 s without progress with work pending (`PUSHER_FALLBACK` in `boot.log`); the render thread reads DMA objects without
  the device lock (the ticket-lock preemption risk); contention is counted in the `PUSHER` diag line.
- One-line fallback for the founder: `NGB_PUSHER=sync` in `<root>/ngb-env.txt`.
- The A/B of section 3 is still run on the console (CONSOLE_TEST_CHECKLIST, PUSH-2); a fail returns the default to sync
  in the next RC. The host harness, tests, replays and CI keep sync as their default.

## Amendment 2: rc5 back to sync by default; async exposes the title's shadow-map pass (2026-12-18)

Finding (host, M1, gameplay window 240-320 s, same flips): with the async parse the title itself emits more work, not a
counting artefact: push-buffer methods +8 % per flip, ISRs 3.0 -> 4.4 per flip, and one recurring draw pattern about
16.9k more times in 320 s (a vertex-program draw with polygon offset, a non-standard texture-shader mode and the
unhandled methods 0x1BB0-0x1BFC and 0x1E78): a shadow-map pass. Vertex-program instructions per flip go from 8.4k to
69k and the render thread's CPU transform from 0.22 to 1.70 ms per flip (about +15 ms on the A57, E). Likely cause (U):
the title's load-adaptive detail (shadow maps swapped for blob shadows under GPU load, SETTINGS `lower_detail`). In
sync the guest is blocked inside its push-buffer and flip writes while we parse and render, so the GPU looks saturated
and the title drops the pass; async removes the block, as a console at speed would. Faking GPU load to make async
"match" would hide correct rendering, so it is not done.

Decision: rc5 ships `sync` by default (`kDefaultAsync = false`); async stays opt-in (`NGB_PUSHER=async` in
`<root>/ngb-env.txt`) for the console A/B (CONSOLE_TEST_CHECKLIST PUSH-2, TEST-CHECKLIST step 11: `RENDER_PHASES
transform_ms` and whether shaped shadows appear). The cost is our CPU execution of the title's vertex programs: GFX-12
(vertex programs on the GPU) is the fix, after which async is reconsidered for default-on.


## Amendment 3: rc6 async by default again, with a "slower" fallback (ASYNC-2, 2026-12-18)

Amendment 2's reason for sync is gone: GFX-12 (ADR 0028 amendment 4) runs the title's vertex programs on the GPU, so
the shadow-map pass async lets the title draw no longer costs our render thread's CPU (transform 0.03 ms per flip in
both modes). The supervisor approved async as the rc6 default on three conditions, all met (DECISIONS_LOG ASYNC-2):

| Host, M1, ms per flip (H) | sync | async |
|---|---|---|
| Window 240-320 s (`gameplay.txt`, 4,797 flips): guest-thread CPU | 0.93 | **0.57** |
| render thread busy / transform / GPU | 1.23 / 0.03 / 0.95 | 1.49 / 0.03 / 1.02 |
| Mission window 550-700 s (`gameplay-long.txt`, 9,000 flips): guest-thread CPU | 0.47 | **0.36** |
| render thread busy / transform / GPU | 0.69 / 0.01 / 0.82 | 0.90 / 0.01 / 0.81 |

Counts: flips and vblanks equal within one flip, no hang, no fallback, no runaway, no device-wait timeout. The image
diff against the CPU reference is identical in both modes. A57 estimate (E, x10 as ADR 0041): guest core −3.6 ms per
flip in gameplay, −1.1 ms in the mission window; the render core +2.7 and +2.1 ms, which stays well under its 33 ms at 30 fps.

Safeguards added: the pusher and the render thread are kept off the guest's core whatever the core plan
(`platform::pusher_core`, `non_guest_mask`); the watchdog's third reason `slower` (`dev::PusherSlowGuard`: the render
thread at least 95 % busy while the guest flips under 27 times a second, 10 one-second windows in a row after 20 s)
falls back to sync for the rest of the run, since async can only lose when the title's extra work makes the render
thread the limit. `NGB_PUSHER=sync` in `<root>/ngb-env.txt` restores the rc5 default; `NGB_PUSHER_SLOW_FALLBACK=0` turns
the new rule off. The console A/B (CONSOLE_TEST_CHECKLIST PUSH-2, TEST-CHECKLIST step 11) confirms or reverts it.
