# Per-frame CPU budget (gate G0, proxy)

Owner: `perf-engineer`. Gate definition: [ADR 0021](../adr/0021-gate-g0-proxy.md). Raw rows:
[BENCH_RESULTS.md §10-11](../architecture/BENCH_RESULTS.md). Budgets and counts: [bench/runtime/budgets.json](../../bench/runtime/budgets.json),
checked by `bench/scripts/check_budgets.py` in the CI job **perf g0 (proxy, arm64)**.

> **No number on this page is a Switch measurement.** "Proxy" = measured by us on the GitHub `ubuntu-24.04-arm` runner
> (gcc 13, `-O2`, pinned to one core, 7 rounds, medians; workflow `perf-g0`, run 49630683731, PR #38), label (P).
> "Projected stock" = proxy × 10, our estimate (E) for a Cortex-A57 at 1020 MHz (PERFORMANCE.md §5: NX measured an 8-9x
> host-to-Switch gap; rounded up). Per-frame counts in the G0 tables below are planning estimates (E); since PR #87 the
> measured **gameplay** counts (section "G1 from gameplay") stand beside them and decide G1. The older G1 sections
> below are the idle present loop and the loading phase.
> Not fps: nothing here says how fast the game will run, only how much of the frame the runtime around it takes.

## G1 from gameplay (host, 2026-12-16, PR #87)

> **Host numbers (H) and projections (E), not Switch measurements.** Apple M1 (8 cores, macOS, Apple clang), shared
> with other jobs (load average 20-40 during the runs, hence CPU time and retired instructions rather than wall time).
> Lifted code `-O2` (ADR 0009 A1), runtime `-O2`, counters off unless stated. Lift: a private copy of the founder's
> gameplay lift (`~/ngb-local`, toolkit `7f884229`); base build `8fdbc3e` (main with #79) + this PR. Only counts and
> timings are published; logs, scripts, frames, binaries and the lift stay local (AGENTS.md).

**Scene.** Chapter 1, in the level: the M4 input script (local) taken through the menus and the intro, then the
player walking forward and turning (stick input) from 210 s of guest time. Measured window: **240-320 s of guest time,
4,800 vblanks and 4,801 guest flips**, so the title presents at the vblank rate here: one tick and one render list per
16.7 ms. Every per-frame number below is per vblank = per presented frame; the 33.3 ms column is two of them.

**Method.** `ngb-host-boot --perf-window-ms 240000` snapshots every counter at the first vblank at or after 240 s and
again at the end (`BootReport::window_start/window_end`), so one run measures the segment without the boot. Host
cost = CPU time of the one host thread that runs every guest fiber (`CLOCK_THREAD_CPUTIME_ID`), plus the process's
retired instructions and cycles (`proc_pid_rusage`), which do not depend on the machine's load; the renderer is off
in these runs (no `--frames`), so the process is the guest thread. Render-thread numbers come from a separate run with
the renderer on (below). A/Bs: same lifted objects, runtime rebuilt; 2-4 runs per variant, medians.

**Determinism first.** Two identical runs of the same build diverged (one reached the level, one did not): RDTSC and
the ACPI PM timer read the host clock, while the kernel's clocks follow the simulated guest clock (ADR 0014), so host
speed and load changed what the title did. Both now read the guest clock (`rt_runtime.cpp`; `NGB_HOST_TSC=1` restores
the old behaviour). Since then every run and every build variant in this section gives identical guest-visible counts
(flips, kernel calls, push-buffer words, MMIO faults), which is what makes the A/Bs below exact. The title reaches the
level earlier on the guest clock (about 184 s instead of 262 s with this script), so the local copy of the script
stops pressing Start at 199 s.

### Per-frame counts in gameplay (per 16.7 ms frame, H; `NGB_PERF=1` and `=2` builds, identical counts)

| Count | Gameplay per 16.7 ms frame (H) | Idle loop (H, PR #60) | Planning value per 16.7 ms (E) |
|---|---|---|---|
| Lifted function calls (entries) | **36,367** (6.2 of them host-to-guest entries) | 88 | 150,000 |
| Indirect calls (`RECOMP_ICALL*`) | **1,028** (311 of them kernel thunks) | 4 | — |
| Kernel calls | **311**: `RtlEnterCriticalSection` / `RtlLeaveCriticalSection` 135 each, `KfLowerIrql` 9.3, `KfRaiseIrql` 6.3, `MmSetAddressProtect` 6.0, the rest ≤ 3.1 each | 4 | 500 |
| Guest memory, fast path (lifted code through the direct window; 32-bit units) | **1,773,857** | 174,152 | — |
| Guest memory, slow path (kernel-shim checked accessor) | **5,110** (before this PR also one per push-buffer word, ≈ 71,000) | 309 | 75,000 |
| Guest memory, MMIO faults (ADR 0018 handler) | **197.9**: APU 58.9, NV2A 131.9 (PFB write-back flush register 46.5, PGRAPH interrupt service 44.0, USER DMA_PUT/GET 22.4, PMC 14.0, other 5.0), USB 7.0 | 35 | — |
| Fiber switches | **44.6**: 14.6 scheduler switches + 30.0 XAPI fiber switches | 333 | 200 |
| Spin back edges / spin pauses | 234 / 3.7 | 170,667 / 167 | 250,000 back edges |
| Entry checkpoints (every 64 entries) | 568 | — | — |
| Interrupts / DPCs / timers | 3.0 / 4.0 / 1.0 | 2 / 3 / 1 | — |
| Push-buffer words / methods / kicks | **70,972 / 65,615 / 15.5** | 249 / 194 / — | 60,000 words |
| Draws / triangles / vertices (renderer run, 240-300 s, see below) | 234 / 90,521 / 90,990 (210-270 s: 266 / 124,318 / 124,850) | — | — |

### Guest thread: host time, projection, budgets

| Build (M1, lifted `-O2`, counters off) | Guest-thread CPU ms/frame (H) | Retired instructions / cycles per frame (H) | Projected stock ms per 16.7 ms frame (E, ×10) |
|---|---|---|---|
| Before this PR (base + guest-clock TSC + window) | **2.92** | 32.32 M / 8.69 M | **29.2** |
| This PR | **2.72** (−6.8 %) | 29.47 M (−8.8 %) / 8.06 M (−7.3 %) | **27.2** |

Medians of 4 paired runs (each pair ran at the same time). Re-run after merging main `93e961c` (#85, scheduler and
kernel-shim changes): same scene and counts (309 kernel calls per frame instead of 311), 29.53 M instructions per frame. Cross-check of the ×10 factor (E, U): 29.5 M A64
instructions per frame on an A57 at 1020 MHz is 29 ms at an IPC of 1.0 (the M1 runs this code at an IPC of ≈ 3.7).

**Where the guest thread's time goes** (macOS `sample`, 1 ms, 30 s inside the window, share of samples, this PR):
lifted code **52 %**; the NV2A push-buffer parse and PGRAPH method stub, which run on the guest thread inside the
DMA_PUT fault (`Nv2a::run_pusher`, `pull`, `pgraph_method`, `MethodRecorder`) **27 %**; the MMIO fault path (signal
delivery and return, `_sigtramp`) **15.5 %**; the rest (kernel shim, scheduler, file I/O, libm) ≈ 6 %. Before this PR
the pusher's per-word guest lookups (`GuestMemory::ptr` and the RAM-view call) and the TLS register-block helper
(`_tlv_get_addr`) were another 3 % and 2 %.

**Against the budgets (stock, E).** One tick plus its render list costs ≈ **27 ms** at stock:

| Mode | Guest thread need (E) | Budget | Target with ≥ 20 % headroom | Verdict |
|---|---|---|---|---|
| 60 fps stretch (one tick per 16.7 ms) | ≈ 27 ms | 16.7 ms (P99 ≤ 15.5, ADR 0004) | ≤ 13.3 ms | **fail, 1.6x over the budget, 2.0x over the target** |
| 30 fps MVP, 2-tick mode (two ticks + one render list per 33.3 ms) | between ≈ 27 ms (if the render list dominated) and ≈ 54 ms (if logic did); the split inside lifted code is not measured | 33.3 ms | ≤ 26.7 ms | **fail at the target; budget met only in the render-heavy bound** |
| 30 fps, the title's own loop at half rate (one tick per 33.3 ms, game runs at half speed) | ≈ 27 ms | 33.3 ms | ≤ 26.7 ms | at the target (≈ 19 % headroom), not a valid mode (gameplay slows down) |

So **G1 is not passed** for the guest thread. The measured items that close the gap, in order of stock ms per tick (E):

1. **Push-buffer parse off the guest thread** (≈ 27 % of the tick, **≈ 7 ms stock**): the real NV2A consumes the push
   buffer asynchronously; here the DMA_PUT write runs the whole pusher, puller and PGRAPH stub inside the guest's MMIO
   fault. Moving it to the render core (or a device thread) with the guest seeing only DMA_GET/REF/semaphore updates
   is a device-model design change (owners: `gpu-renderer-engineer` with the device model; ADR needed). This PR
   only made the parse cheaper (−6.9 % of the tick's instructions).
2. **MMIO at lift time** (ADR 0009 B1, `recomp-engineer`; ≈ 15.5 % of the tick, **≈ 4 ms stock** at the macOS signal
   cost, more if Horizon's exception path is slower, MEM-1 (U)): 198 faults per frame from 76 lifted sites; 126 sites in
   the lift use constant APU/NV2A addresses (the APU's 59 per frame are among them), the rest go through a device base
   pointer. A write cannot be routed through a function from a prelude macro (`MEM32(a) = v` is an lvalue), so this
   needs the lifter. **Done in PR #92 (PERF-11, ADR 0021)** as a post-lift rewrite: 198 → 0 faults per frame, 29.52 →
   25.08 M instructions per frame (−15.0 %), guest thread 2.90 → 2.33 ms host, same guest-visible counts.
3. **The lifted code itself** (52 %, ≈ 14 ms stock per tick, against ≈ 11.4 ms per tick in the G0 allocation): ADR 0009
   B1-B3 and B3a in the lifter (36,400 lifted calls per frame × 23.5 ns ≈ **0.85 ms** stock for B3a, (E)), PGO (ADR
   0026), then hot-function rewrites. Hot lifted functions are known locally (sample profile); none dominates (the
   top one is 2 % of the tick).

### Runtime optimisations in this PR (A/B, same lifted objects, identical guest-visible counts)

| Change | Retired instructions per frame (H) | Note |
|---|---|---|
| Kernel calls without a mutex (counts and per-export hits are plain: one host thread runs guest code), 2 lock round trips per call before | 32.30 → 32.23 M (−0.2 %) | 311 calls per frame |
| Indirect-call cache: 4,096-entry direct-mapped cache in the manual tier (64 KiB), also for kernel thunks, which used to pay a failed binary search first | 32.23 → 32.14 M (−0.3 %) | instead of the lift's flat table (`recomp_dispatch_init`, ≈ 115 MB for this title: too much on the Switch). `NGB_RT_ICALL_CACHE=0` turns it off |
| NV2A pusher: one RAM-view lookup per 4 KiB push-buffer page instead of one checked lookup per word; word and method counters added once per run instead of one atomic add each | 32.14 → 29.94 M (**−6.9 %**) | synthetic test: pages, jumps back into a rewritten page, a DMA limit inside a page |
| Register block a plain global (ADR 0009 B4, now the default; `NGB_GLOBAL_REGS=0` restores `__thread`) | 29.94 → 29.51 M (−1.4 %) | on macOS every access went through `_tlv_get_addr`; on the Switch (`-mtp=soft`) through `__aarch64_read_tp` (U, larger) |
| **All four** | 32.32 → 29.47 M (**−8.8 %**), cycles −7.3 %, guest-thread CPU 2.92 → 2.72 ms | ≈ −2 ms per tick at stock (E) |

Not done, and why: a flat indirect-call table (memory, above); per-site MMIO avoidance in the prelude (lvalue, above);
skipping the register-block copy around kernel calls (≈ 600 bytes copied per call, ≈ 0.2 MB per frame: below 0.1 %).

### Render thread (renderer on, host; report for the renderer owner, not edited here)

Same build (this PR), renderer on (`--frames 1200`), window 240-300 s of guest time (3,600 frames, every one
presented; a frame read back locally shows the in-level HUD). Per frame (H): 234 draws, 90,990 vertices (90,521
triangles), 65,706 methods through the PGRAPH ring, 8.0 Vulkan submits, 52,000 "unsupported feature" events
(fixed-function lighting and skinning among them) and 5,190 methods without a handler (Kelvin 0x1000-0x113C).

| Render thread, per frame (H) | ms |
|---|---|
| Busy (wall, decoding to submit) | **304.6** |
| of which `VkNvRenderer` (draw path) | **232.2** |
| of which vertex transform (CPU vertex-program interpreter) | 7.8 |
| of which state | 0.5 |
| present (snapshot) | 0.2 |
| CPU of every thread but the guest's (render thread, MoltenVK) | **18.1** |
| Guest thread: waiting for ring space (backpressure) / CPU while waiting | 250.0 / 62.4 |

Reading. The render thread is mostly not on the CPU: 304.6 ms of wall time against ≈ 18 ms of CPU for all non-guest
threads, so ≈ 1 ms of waiting per draw inside the draw path (synchronous GPU or queue work on a loaded M1 with
MoltenVK; host-specific in part, U). The frame then runs at the renderer's pace (≈ 3 fps on this host), and the
guest thread burns CPU in a yield loop while it waits (`PgraphTap` backpressure and flip waits). Projected to stock
(×10, E) the renderer's CPU alone is ≈ **180 ms per frame** against a 25 ms renderer allocation (G0 table): the
largest item on the page, ahead of the guest thread. An earlier run (2026-12-16, 270 s) presented nothing after
≈ 3,800 frames (every snapshot failed, 0 submits in the level) while two 90 s runs did not show it: intermittent,
for the renderer owner.

Hotspots for the renderer owner (`gpu-renderer-engineer`; not edited here):
1. Blocking in `VkNvRenderer`'s draw path (≈ 232 ms per frame, 8 submits per frame): find the waits (fences, uploads,
   queue lock) and make draws record without a GPU round trip.
2. Vertex transform on the CPU: 7.8-10.6 ms host per frame for 91,000-125,000 vertices (≈ 85 ns each), the trigger
   GFX-12 set for moving vertex programs to the GPU.
3. Block instead of yield-spinning in the tap's backpressure and flip waits (62 ms of guest-thread CPU per frame here;
   on the Switch that core is the game's).
4. Fixed-function lighting/skinning (52,000 unsupported events per frame) and the Kelvin 0x1000-0x113C methods
   without a handler, for correctness.
5. The intermittent loss of presentation above.

### Re-measured for ADR 0030 (host, 2026-12-16, main `0e4bf69`)

Same scene, script and window as above, `NGB_PERF=1` (H): counts identical to #87 within rounding (29.99 M
instructions, 36,297 lifted calls, 1,026 indirect calls, 308.6 kernel calls, 198.1 MMIO faults, 70,970 push-buffer
words per frame), plus **0.36 `NtReadFile` per frame** (the title streams in gameplay). Guest-thread busy split:
lifted 55.5 %, push-buffer parse 22.6 %, MMIO 14.6 %, other 7 %. 121 of 11,557 lifted functions hold 80 % of lifted
time; 53 % of it is in FP/SIMD-heavy functions. Render thread (renderer started at 250 s, so a lower bound): 15.0 ms
CPU per frame (≈ 150 ms stock, E), FF transform 8.5 ms, 30 MB vertex upload, slowest pipeline compile 382 ms.
With #92 the guest tick projects to ≈ 23 ms stock (E). The ranked plan that closes the rest is
[ADR 0030](../adr/0030-performance-strategy-v2.md); details in [BENCH_RESULTS.md §12](../architecture/BENCH_RESULTS.md).

### ADR 0030 items 4 and 5 (host, 2026-12-16, PERF-14/15)

Method: a private copy of the current lift (`~/ngb-local/build-regs2`: the build-fx2 input and annotation set, stages
`lint-annotations` to `promote-registers` re-run with `main` at `1a9b9e3`, so it includes #92's MMIO rewrite (370
direct and 238,410 guarded accesses, 74 left to the fault path, `NGB_MMIO_CLASSIFY=auto` without a site list), #102's
discover fix and #104 with the review fixes), toolkit `7f884229`, `tools/host-boot` from that `main` with
`GEN_OPT="-O2 -DNGB_PERF=1"`; "before" is the same lift with `-DNGB_SSE_NEON=0` and without the promotion stage.
Fresh root per run, the PERF-7..13 input script and deterministic clock, renderer off, Apple M1 under a load average of
50-125 (other agents). Window 240-320 s of guest time (4,800 vblanks, Chapter 1 gameplay, as PERF-7..13); this
harness build does not hit the 89.8 s crash, and the 30-88 s window before it was measured too. Instructions are
stable to 0.2 % between runs; cycles and guest-thread CPU are the minimum of three runs, with the median in brackets
(single runs vary up to 2.5x under this load). All 136 guest-visible counters (flips, vblanks, push-buffer words and
methods, kernel calls by export, indirect calls, MMIO by device, fiber switches, spin edges, entry checkpoints) are
identical in every build. Per 16.7 ms frame:

| Build | Instructions | Cycles | Guest-thread CPU (H) | Stock (E, ×10) |
|---|---|---|---|---|
| before (#92 lift, toolkit packed helpers, no promotion) | 28.53 M | 7.22 M (7.65 M) | 2.40 ms (2.56) | 24.0 ms (25.6) |
| item 4: packed SSE as NEON (#101, PERF-14) | 27.79 M (−2.6 %) | 6.93 M (7.02 M) | 2.30 ms (2.33) | 23.0 ms (23.3) |
| items 4 + 5: GPR and XMM promotion (#104, PERF-15, default) | 25.28 M (−11.4 %) | 4.93 M (6.22 M) | 1.63 ms (2.09) | 16.3 ms (20.9) |

30-88 s window (3,480 frames, single runs): 43.5 M → 42.0 M (item 4) → 36.3 M (items 4 + 5) instructions per frame,
guest-thread CPU 3.46 → 3.39 → 2.70 ms.

Promotion covers 11,349 of 11,561 functions (GPRs in all of them, XMM in 3,425; 59,045 sync statements); the other
212 have too little register work outside calls to pay for the copies, and none is skipped for a `switch` (the lift
has none). Static code (one lifted object, A64, Apple clang `-O2`): 433 k instructions, 37.1 % loads or stores before;
508 k and 35.5 % with items 4 + 5 (the guarded MMIO accessors of #92 make every object larger; the publish and reload
copies at sync points add 17 %). Projection (E, labelled proxy, ×10 of guest-thread CPU): item 4 −1.0 ms (−2.3 by the
median) and item 5 −6.7 ms (−2.4 by the median) per tick, against ADR 0030's −0.5 to −1 and −2 to −4; the host
timing under this load cannot separate them better, the instruction counts (−2.6 % and a further −9.0 %) are the
stable figure. The guest tick goes from ≈ 24-26 to ≈ 16-21 ms stock: under the 26.7 ms per two ticks of the 30 fps
target, above 13.3 ms for 60 fps. The console A/B is CONSOLE_TEST_CHECKLIST §11 (register promotion and NEON).

The first PERF-14/15 measurement (a lift without #92 and before the review fixes to the promotion flow graph) gave
29.89 → 29.15 → 27.00 M instructions per frame; it is superseded by the table above.

### ADR 0030 item d: devirtualised indirect calls (host, 2026-12-16, PERF-16)

Method: the PERF-14/15 lift and harness (same input, annotations, toolkit `7f884229`, stages through `promote-registers`,
`tools/host-boot` from the `feat/devirt` runtime of #112 with `GEN_OPT="-O2 -DNGB_PERF=1"`, no zpack, fresh root, the same
input script and deterministic clock, renderer off, Apple M1, window 240-320 s = 4,800 frames, load average 3-5). One
recording run (`ngb icall-sites`, the same 320 s scripted gameplay) fed all three builds: "before" is `NGB_DEVIRT=off`
(no hooks, no arms), "poly off" is the default (`NGB_DEVIRT=on`, arms for sites with at most 4 targets), "poly top" is
`NGB_DEVIRT_POLY=top`. Builds interleaved, three runs each; instructions are stable to 0.05 % between runs, cycles and
guest-thread CPU vary up to 10 % under this load, so the minimum of three is shown with the median in brackets.

Static (lift: 2,037 indirect-call sites and 1,160 indirect tail jumps; the recording reached 628 of them, 86.3 M calls,
16.3 % of them to kernel thunks; 571 sites with one target carry 60.3 % of the calls, 34 sites with 2-4 targets 35.3 %,
23 sites with more 4.4 %):

| Mode | Sites armed (calls + tails) | Arms | Recorded calls covered |
|---|---|---|---|
| monomorphic only (`NGB_DEVIRT_MAX_ARITY=1`) | 283 + 7 | 290 | 46.0 % |
| default, `NGB_DEVIRT_POLY=off` (at most 4 targets) | 317 + 7 | 392 | 80.0 % |
| `NGB_DEVIRT_POLY=top` | 337 + 8 (21 polymorphic) | 476 | 83.1 % |

Dynamic, per 16.7 ms frame (1,040 indirect calls and tail jumps, 311 of them kernel thunks, which are never armed):

| Build | Direct arm hits (calls + tails) | Share of all indirect | Share of non-kernel | Instructions | Cycles | Guest-thread CPU (H) |
|---|---|---|---|---|---|---|
| before (`NGB_DEVIRT=off`) | 0 | 0 % | 0 % | 25.233 M | 4.63 M (4.68 M) | 1.48 ms (1.50) |
| poly off (default) | 296.2 + 8.3 | 29.3 % | 41.8 % | 25.220 M (−0.05 %) | 4.72 M (4.73 M) | 1.53 ms (1.53) |
| poly top | 603.5 + 8.3 | 58.8 % | 83.9 % | 25.217 M (−0.06 %) | 4.74 M (4.85 M) | 1.53 ms (1.60) |

Reading it: the arms take 29 % of dynamic indirect calls direct by default (42 % of those that are not kernel thunks)
and 59 % with `top`, but the host frame time does not move: instructions fall by 13 k of 25.2 M per frame (about
40 instructions per arm hit, as the arm replaces the generic dispatch and its 64 KiB cache probe) and cycles and guest-thread CPU are inside the
run-to-run spread (the default is 2 % above the baseline on the minimum and 1 % above on the median, `top` 2-4 %
above; none is significant). The projection (E, x10) is therefore **0 +/- 0.3 ms** per tick against ADR 0030's "at most
-0.2 ms"; the real gain item (d) was meant to unlock is inlining of the now-direct targets under LTO (item 7, counted
there), which this non-LTO host build cannot show. The host build also keeps the recording hook (one predictable
branch per site); the Switch build compiles it out. With `NGB_DEVIRT=on` and no target set the lift runs as before.

Guest-visible counters: the default build matches the baseline in all 102 counters. **`NGB_DEVIRT_POLY=top` does not**:
12 counters differ, deterministically across the three runs (kernel calls +0.3 %, spin edges +0.9 %, scheduler
switches +0.4 %, `RtlNtStatusToDosError` 42 to 1,723 per window), so some polymorphic arm changes scheduling or
control flow (the arms skip the generic path's bookkeeping; the cause is not found). It stays opt-in until that is
explained. Limits: the recording and the measured window come from the same script, so the coverage is an in-sample
upper bound; a recording from a different play-through, and the console A/B, are owed (CONSOLE_TEST_CHECKLIST §11).

### ADR 0033: the push-buffer parse on its own thread (host, 2026-12-16, PERF-10)

Opt-in (`NGB_PUSHER=async`, `tools/host-boot --pusher async`); `sync` stays the default everywhere. Apple M1, load average 2-4.

**Bench** (`make -C src/devices bench`, `bench_nv2a_pusher.cpp`: the gameplay-shaped synthetic stream of ADR 0033, 70,752
words and 16 kicks per frame, `MethodRecorder` sink, no render tap; 3 runs). Guest-side = time inside the `DMA_PUT` writes:

| Row | Guest-side per frame (H) | Pusher thread CPU per frame (H) |
|---|---|---|
| `sync` (parse inside the write) | **0.65-0.71 ms** (9.2-10.0 ns per word, x10 stock 6.5-7.1 ms, E) | - |
| `async paced` (the guest waits for the pusher between kicks, untimed) | **0.001 ms** | 0.74-0.76 ms (includes its idle yields) |
| `async polled` (the guest polls `DMA_GET` until it reaches `DMA_PUT`, contending for the device lock) | **0.002 ms** | 0.74-0.91 ms |

The bound of ADR 0033 is at most 0.05 ms per frame guest-side; the bench exits non-zero above it.

**Host-boot gameplay A/B** (`--perf-window-ms 240000`, window 240-320 s = 4,800 vblanks, `NGB_PERF=1`, renderer off, the
PERF-14/15 lift, `gameplay.txt` input script, fresh root each run, `NGB_ICALL_STRICT=1`; runs interleaved, medians):

| Mode | Runs | Vblanks / flips in the window | Guest-thread CPU per frame (H) | Push-buffer words per frame |
|---|---|---|---|---|
| `sync` | 3 | 4,800 / 4,797 (identical every run) | **0.902 ms** (0.901-0.903) | 26,228 |
| `async` | 4 | 4,800 / 4,796 (every run) | **0.792 ms** (0.791-0.794) | 28,312 |

Counts are within 0.03 % of `sync` (limit 1 %). `async` is not reproducible run to run (host timing decides what the guest
sees of `DMA_GET`; the title takes some extra waits, hence 8 % more push-buffer words per frame), so only counts and medians
are compared. The guest thread saves about 0.11 ms per frame here: the parse of this build's 26,000 words per frame is
smaller than the bench's 70,000, and the guest now spends part of that time polling `DMA_GET` through the device lock. With
the renderer on (`--frames`, one `sync`, two `async` runs): `sync` 1.242 ms, `async` 1.012-1.015 ms per frame (the flip
and ring-full waits no longer block the guest), 4,797 vs 4,796 flips. The async runs report
`errors=0 runaways=0 device_wait_timeouts=0`; `device_waits` is 22 k (renderer off) and 72 k (renderer on) over 320 s.
Process-wide instructions per frame rise (15.1 M against 12.0 M, renderer off; 62.7 M against 34.5 M, renderer on) because
the guest and the pusher spin on the lock and the guest polls `DMA_GET` in MMIO loops: on the console that is the guest
core polling while the pusher core works, as on the hardware.

**What the A/B found.** The first async runs (before the fix below) completed 6 of 7 times; the seventh, and the one
renderer-on run, stopped flipping at about 190-200 s and the title spun forever in a wait loop on PGRAPH `0x400B10`
(`NV_PGRAPH_PATT_COLOR0`) and `DMA_GET`. The title stores a progress marker there with NV04 pattern `SET_COLOR0` (class
0x44, method 0x310, one per semaphore release: 106,402 in the `sync` run), which the stub PGRAPH only recorded, so the
register read 0 and the wait ended only if the pusher position happened to be 32-byte aligned. In `sync` the guest never
sees `DMA_GET` behind `DMA_PUT`, so it never takes that wait; with `async` it can. The stub PGRAPH now stores the
parameter (`PGRAPH_PATT_COLOR0`, own commit and test); with it every async run (18 of 18, both renderer settings, three builds of the fix) completed,
and the `sync` run's guest-visible counts (kernel calls, MMIO faults, push-buffer words, indirect calls, ISRs) were
identical with and without it. The device lock is a ticket lock (`src/devices/spin_lock.hpp`), not the ADR's plain exchange: with the exchange a guest
polling in a tight loop re-took the lock before the pusher saw it free, and the software-method round-trip test needed
seconds instead of milliseconds in an optimised build. The wait was found only through async timing, so other unmodelled PGRAPH registers could
still hide behind it: keep `sync` the default until a console run.

**Adaptive spin-then-park (`NGB_PUSHER_PARK=1`, off by default; host, 2026-12-22).** The device lock already parks a
waiter on its ticket word after 256 spins and wakes it at the release. With the ticket order that makes a convoy under
polling: the holder releases to a waiter that is still waking up, queues behind it, spins 256 times (less than a wake
takes) and parks as well, and from then on the two hand the lock over at one kernel wake per acquisition. With the flag
the spin bound is the measured cost of a park (wake latency x spin rate, `SpinBudget` in `spin_lock.hpp`, 16 to 4,096
spins), so a waiter spins through a wake instead of joining the convoy, and the idle pusher yields by the same rule and
then parks on its doorbell word (woken by the kick, also from the MMIO fault handler) instead of 100 us timed sleeps.
`make -C src/devices bench`, `async polled` row (the guest polls `DMA_GET` in a tight loop, the worst case), per frame,
two runs each (H): parks 2,722-3,566 with the fixed bound against 4-8 with the flag, spins 1.8-2.1 M against 1.3 M,
pusher thread CPU 8.2-10.6 ms against 2.4-2.5 ms; guest-side share inside the 0.05 ms bound both ways; the `async paced`
row does not contend and is unchanged within noise. That is the synthetic worst case on an M1, not gameplay and not the
console: the `PUSHER` diag line carries the counters for a console A/B (CONSOLE_TEST_CHECKLIST), and the default changes
only after one.

### Memory (ADR 0030 item n, host, 2026-12-16)

The whole-process memory budget, its planner (caps and fallback) and the host peaks in Chapter 1 gameplay are in
[MEMORY_BUDGET.md](MEMORY_BUDGET.md). Allocation churn in the same window: 672 (1x) and 823 (2.25x + 4x MSAA) `operator new`
calls per frame across the process (renderer included); guest fibers do not churn (121 started in 320 s, 16 live).

## G1: measured on the lifted title (host, 2026-12-15)

> **Host numbers (H) and projections (E), not Switch measurements.** Measured on the founder's lift with the local
> host harness (`tools/host-boot`, ADR 0023) on an Apple M1 (8 cores, macOS, Apple clang), lifted code at `-O2`
> (ADR 0009 A1), runtime `-O2`. Only aggregate counts and timings are published; logs, binaries and the lift stay in
> `~/ngb-local` (AGENTS.md). Build hash: branch `feat/perf-g1` on `203b07f` (main with #48, #56).
>
> **What state was measured.** After GPU init the title sits in a steady 60 Hz present loop and does not advance
> (the M4 work on why is separate). So these counts describe that **idle present loop**, not gameplay: they are the
> floor of a frame, not its cost in a level. The gameplay counts stay (E) below until the title advances.

Method. Counters behind `NGB_PERF` (off by default, compiled out; `src/recomp_rt/ngb_perf.h`): level 1 counts
lifted-function entries (`RECOMP_ENTRY`), spin back edges, host-to-guest entries, and switches a two-state host timer
(lifted vs runtime) at the kernel trampoline, `ngb_rt_enter` and the spin hook; level 2 also counts every lifted
guest-memory access (through `XBOX_PTR`, 32-bit units) and every kernel-shim checked access (`GuestMemory::ptr`).
Lifted chunks get the hooks through a force-included header (`ngb_gen_prelude.h`, formerly `ngb_perf_gen.h`), so generated code is not edited.
Kernel calls, indirect calls, fiber switches, MMIO faults and push-buffer counts come from the existing runtime,
scheduler, fault-log and NV2A counters. The guest clock is simulated (ADR 0014), so runs are deterministic and host
time is pure work. **Steady state per frame = (run to 120 s guest − run to 30 s guest) / 5,400 frames**, which
removes boot; one frame = one 60 Hz vblank and one flip. Timings: medians of 5 runs per variant.

```sh
make -C tools/host-boot NGB_GEN_DIR=<lift> NGB_HOST_OUT=~/ngb-local/host-boot-perf1 NGB_RT_CFLAGS=-DNGB_PERF=1 \
  GEN_OPT="-O2 -DNGB_PERF=1"   # every lifted file gets src/recomp_rt/ngb_gen_prelude.h (since PR #67)
~/ngb-local/host-boot-perf1/ngb-host-boot --xbe <xbe> --root <root> --time-limit-ms 120000 --log /dev/null  # then 30000
```

### Per-frame counts (steady idle present loop, per 16.7 ms frame; double them for the 33.3 ms column)

| Count | Per frame (H, measured) | FRAME_BUDGET planning value per 16.7 ms (E, gameplay) |
|---|---|---|
| Lifted function calls (entries) | **88.2** (84.2 lifted-to-lifted + 4.0 host-to-guest entries) | 150,000 (B3a row: 300,000 per 33.3 ms) |
| Indirect calls (`RECOMP_ICALL*`) | **4.0**, all of them kernel thunks | — |
| Kernel calls | **4.0** | 500 |
| Guest-memory accesses, fast path (lifted code, direct window) | **174,152** (170,667 of them in one busy-wait loop; ≈ 3,485 outside it) | — |
| Guest-memory accesses, slow path (kernel-shim checked accessor, incl. the NV2A RAM view) | **309** | 75,000 (list walks + HLE reads) |
| Guest-memory accesses, fault path (MMIO through the ADR 0018 handler) | **35.2** | — |
| Fiber switches | **333.3** (2 per spin pause) | 200 |
| Spin back edges / spin pauses | **170,667 / 166.7** (pause every 1,024 iterations, 100 µs guest each) | 250,000 back-edge checkpoints |
| Interrupts / DPCs / timers | 2.0 / 3.0 / 1.0 | — |
| Push-buffer words / methods | **249 / 194** (1 flip) | 60,000 words |

### Host time per frame and projection to stock (proxy factor 10, (E))

| Build (M1, `-O2`) | Host ms/frame (H) | Lifted / runtime (H) | Projected stock ms (E, ×10) |
|---|---|---|---|
| Counters off | **0.191** | — | **1.9** |
| `NGB_PERF=1` (timer on; +15 % from the counter in the spin loop) | 0.220 | 0.202 / 0.018 (92 % / 8 %) | lifted ≈ 1.8, runtime ≈ 0.18 |
| A/B: spin pause every 64 iterations (`NGB_PERF_SPIN_MASK=63u`), same flips, kernel calls and faults | 0.117 (−0.103) | 0.100 / 0.017 | −1.0 |
| A/B: register block a plain global, not `__thread` (ADR 0009 B4) | 0.220 (−0.3 %, noise) | 0.202 / 0.018 | 0 on this host (the Switch's `-mtp=soft` TLS helper cannot be shown on the M1, (U)) |
| A/B: flat indirect-call table (`NGB_PERF_FLAT=1`, ADR 0009 B6) | 0.221 (+0.2 %, noise) | 0.203 / 0.018 | 0 here: no title-code indirect calls in this loop |

Where the lifted 0.20 ms goes (H): about 0.10 ms is the busy-wait loop (0.64 ns per back edge, from the A/B), and
about 0.08 ms is the 35 MMIO faults, at ≈ 2.2 µs per bare SIGSEGV round trip on this Mac (local microbenchmark: a
`PROT_NONE` load, handler steps the PC; decode and device work come on top). The title's own non-waiting work is
≈ 0.01-0.02 ms per frame. The runtime's 0.018 ms is 333 fiber switches, 167 timed delays and 4 kernel calls.

**Against the budgets (this state only):** projected ≈ 1.9 ms per 16.7 ms frame (3.8 ms per 33.3 ms frame) for
lifted code plus runtime, against 16.7 / 33.3 ms: **pass, for the idle present loop**. This does not pass G1: the
gameplay tick is not measured yet, and the M1 is faster than the CI runner the ×10 factor was set on, so ×10 is if
anything optimistic for M1 numbers (E).

### B3a (registers as C arguments vs the shared context)

Not runnable as a lifter A/B: the pinned toolkit's lifter (`tools/recomp/__main__.py` at `7f884229`) has no option
for it; every lifted function is `void(void)` with registers in the `g_regs` block (`recomp_types.h`, "All translated
functions are void(void)"). Estimate from the counts: 84.2 lifted-to-lifted calls per frame × 2.35 ns (F3, runner,
(P)) = 0.0002 ms proxy, **≈ 0.002 ms stock per frame (E): nothing in this state.** In gameplay the saving is
`calls per frame × 23.5 ns` at stock (E); it reaches 1 ms at ≈ 43,000 calls per 16.7 ms frame. B3a stays in recipe v1
as accepted (PERF-3) but moves behind the measured items below until a gameplay count exists.

### Top 3 optimisations by expected ms saved (this state; stock ms per 16.7 ms frame, (E))

1. **Spin waits: pause sooner, then block on the event** (owners `recomp-engineer` for `RECOMP_SPIN`, scheduler for
   the wait). Pausing every 64 iterations instead of 1,024 measured −0.103 ms host per frame with identical guest
   behaviour: **≈ −1.0 ms stock**. The macro is the toolkit's, so the game build would override it the same way
   `ngb_perf_gen.h` does. Blocking until the next timer or interrupt instead of a 100 µs timed delay also removes
   most of item 3.
2. **No MMIO faults on known register sites** (ADR 0009 B1's lift-time MMIO classification, or a direct bus call at
   sites that only ever touch NV2A/APU registers; owner `recomp-engineer`). 35 faults per frame ≈ 0.08 ms host:
   **≈ −0.8 ms stock**, more if Horizon's exception entry costs more than a macOS signal (U, MEM-1: no Horizon fault
   path exists yet).
3. **Fewer scheduler round trips per wait** (scheduler/glue): 333 fiber switches and 167 timed delays per frame are
   the runtime's whole 0.018 ms host: **≈ −0.15 ms stock** if waits block on the event (follows from item 1).

Then, for gameplay once it runs: B3a (above), B4 (TLS on Switch, U) and B6 (flat table; the generated
`recomp_dispatch_init` exists but our runtime never calls it, so title-code indirect calls use the binary search).

**Status (PR #67):** items 1 and 3 are done (section below). Item 2 stays open (`recomp-engineer`).

### Entry checkpoints and spin waits (host, 2026-12-15, PR #67)

> Host numbers (H) on the same Apple M1, projections (E) ×10 as above, **proxy, not Switch measurements**. Lift: the
> founder's local lift with the #61 fiber hook (a private copy, `~/ngb-local`); only counts and timings published.
> Build hash: branch `feat/perf-entry` (main `9e76d91` + this PR). Since #61 the title gets past the old present loop:
> it loads (≈ 260 files) during the first 30 s of guest time, then sits at its first interactive screen.

**Why.** #61 armed the function-entry checkpoint (ADR 0023, TIMING_AND_THREADS option A). With the toolkit's
`RECOMP_ENTRY` that makes **every** lifted entry an out-of-line call (`recomp_capture_entry`), which only counts down
to the every-64th checkpoint: the review estimated ≈ 3.5 ms per frame at stock for 150,000 gameplay entries (E).

**What changed.** (1) `src/recomp_rt/ngb_gen_prelude.h`, force-included into every lifted file (host-boot and the
Switch Makefile), redefines `RECOMP_ENTRY` as an inline countdown of a plain global: one load, decrement, store and
not-taken branch; only every 64th entry calls `ngb_rt_entry_slow()` (checked in the A64 object of the synthetic
fixture: `ldr/sub/str/cmp/b.le`, no call on the fast path). (2) #60's item 1: the same prelude pauses a busy-wait every
64 back edges instead of 1,024 (plain static counter, no TLS). (3) #60's items 1 and 3: the spin hook blocks in
`Scheduler::spin_wait()` until the next delivered interrupt, timer or DPC (at most 100 µs while another thread is
ready, up to the next deadline when none is) instead of a fixed 100 µs delay.

Method as above (steady state = (120 s − 30 s) / 5,400 frames; "loading" = the first 30 s / 1,800 frames, which
includes process start and XBE load), medians of 5 runs per variant, all variants in one batch on a shared machine.
Guest-visible results are unchanged in every variant: 7,187 flips / 7,200 vblanks, 264 files opened, 3,829,160 kernel
calls, 8 threads; MMIO faults 397,545 → 395,625 (a polled register is read fewer times).

| Build (M1, lifted `-O2`, counters off) | Steady host ms/frame (H) | Loading host ms/frame (H) | Steady, projected stock ms (E, proxy ×10) |
|---|---|---|---|
| Before (main `9e76d91`) | **0.309** | 1.517 | **3.1** |
| Inline entry countdown only (`-DNGB_SPIN_MASK=1023u`, `NGB_SPIN_TIMED=1`) | 0.307 | 1.478 (−0.039) | 3.1 |
| All three (this PR) | **0.202** (−0.107) | **1.389** (−0.128) | **2.0** (−1.1) |

Per-frame counts (`NGB_PERF=1`, steady / loading): lifted entries **2,253 / 36,410** (unchanged); spin back edges
168,454 → **232**; spin pauses 164.5 → **3.6**; fiber switches 338 → **13.9**; entry checkpoints = entries / 64; kernel
calls 78 / 1,894 (unchanged). With counters on: steady 0.343 → 0.204 ms, loading 1.589 → 1.439 ms (H).

Reading. The inline countdown saves **≈ 1.0 ns host per lifted entry** (loading phase: −0.039 ms over 36,410 entries
with counters off, −0.034 ms with them on), so **≈ 10 ns per entry at stock (E)**: ≈ −0.02 ms per frame in today's
steady state, ≈ −0.36 ms in the loading phase and **≈ −1.5 ms per 16.7 ms frame at the 150,000-entry gameplay planning
count (E)**, which is less than the review's 3.5 ms estimate (that used F3's 2.35 ns per call; the measured
out-of-line call costs ≈ 1 ns on the M1). The spin changes save ≈ 0.1 ms host per frame in both phases
(**≈ −1.0 ms stock, E**), matching #60's A/B. The lifted/runtime split of the `NGB_PERF` timer is not comparable across
these builds (the entry hook and the blocked spinner now run in the runtime mode); use the wall rows. Not separated:
pause-every-64 vs event blocking (#60 measured the first alone at −0.103 ms).

What is left in the steady 0.20 ms (H): mostly lifted code, of which ≈ 0.11 ms is the ≈ 50 MMIO faults per frame (≈ 2.2 µs each)
(item 2 above), and the Switch TLS helper (`__aarch64_read_tp` on every `g_regs` access under `-mtp=soft`, visible
in the same A64 object; ADR 0009 B4, U until measured on the console).

### Build profile (ADR 0026, host, 2026-12-15)

> Host (H) and proxy (P) numbers, not Switch measurements. The game NRO now links the runtime and the lifted C with
> LTO and compiles lifted references to runtime globals as hidden (no GOT loads). Loading phase on the M1 host:
> 1.400 → 1.339 ms/frame with thin LTO of everything (−4.4 %), 1.322 with full LTO (−5.6 %); `-O3`, runtime-only
> LTO and hidden references alone were inside the noise on the host.
> Hidden references: 1.15x on a lifted-shape arm64 microbenchmark (P). Steady idle loop unchanged (0.19 ms). Switch
> build: +11 % wall time, 1.6 GB link, NRO +0.1 %. Details: [ADR 0026](../adr/0026-game-build-optimisation-profile.md).

### zpack read-ahead and overlapped reads (ADR 0030 (m), host, 2026-12-16, PR #108)

> Host (H) numbers on the M1 harness, not Switch measurements. Design: [IO_PREFETCH.md](../architecture/IO_PREFETCH.md).
> Run: the scripted new game (menu, New Game, cutscenes skipped, into Chapter 1), 360 s of guest time, lifted code at
> `-O2`, no renderer; the game folder as extracted (plain) or packed with zstd 19 / 128 KiB blocks from the same local
> copy; fresh roots per run. Every run makes the same 5,589 reads (555 MB; 5,582 of them overlapped reads with an
> event), so the guest side is identical. "Blocked" = host wall time the guest's thread of control spent in reads
> (synchronous reads: inside the read; overlapped: issuing plus the completion point waiting or reading); "CPU" = that
> thread's CPU time in the same places, which a loaded host does not stretch. The host was shared with other jobs:
> load average 63 → 8 across the eight runs; the table is the second round (load ≤ 8), the first round is in brackets.

| Run | Blocked total, ms | Worst single stall, ms | Guest-thread CPU in reads, ms | Block-cache hit rate | Blocks decoded on the guest side |
|---|---|---|---|---|---|
| Plain files (uncompressed baseline, today) | 340 (352) | 2.9 (2.6) | 245 (234) | — | — |
| zpack before (m): synchronous, 1 MiB LRU | 1,107 (1,314) | 5.6 (25.1) | 1,024 (1,093) | 0.409 | 3,988 of 3,988 |
| zpack after: worker read-ahead, 16 + 4 MiB cache, overlapped reads | **267** (297) | 3.7 (4.0) | **137** (151) | **0.957** | 282 of 4,166 |
| zpack after + recorded list (from the plain run's trace) | **223** (149) | 4.8 (4.2) | **136** (104) | **0.994** | 25 of 5,359 |

Per load (second round; a load = reads closer than 1 s of guest time, guest second it starts at, MB read), blocked ms /
worst stall ms:

| Load | Plain | zpack before | zpack after | after + list |
|---|---|---|---|---|
| boot, 0 s, 43 MB | 31 / 0.8 | 108 / 5.6 | 63 / 3.7 | 22 / 4.8 |
| title and menus, 24 s, 141 MB | 73 / 1.5 | 286 / 2.2 | 32 / 0.9 | 28 / 0.3 |
| new game, 117 s, 79 MB | 34 / 0.8 | 141 / 2.3 | 26 / 2.5 | 29 / 1.5 |
| 179 s, 18 MB | 13 / 0.9 | 9 / 2.3 | 15 / 2.4 | 15 / 1.1 |
| into Chapter 1, 183 s, 273 MB | 189 / 2.9 | 559 / 2.7 | 131 / 3.1 | 128 / 1.8 |

Reading. Packing cost 3.3x the baseline's blocked time with synchronous decodes; read-ahead on the worker brings it
under the uncompressed baseline (−76 % against zpack before, −21 % against plain files), because the guest side now
mostly copies decoded blocks (CPU −87 %) while the worker decodes and reads ahead. The recorded list lifts the hit
rate to 99 % and takes the first loads further down. The worst single stall stays in the 3-5 ms range, set by the
first reads after boot (container headers and the first blocks before any stream is detected), not by load screens.
Read-ahead wastes 344 decoded blocks (9 %) with the sequential detector alone and 1,524 (29 %) with the list, all inside the
20 MiB cache. On the host the worker's wake-up is often slower than the read itself: 2,800-3,600 of the 5,582
overlapped reads were run by the completion point instead (it reads a request the worker has not started), so the
gain here comes from read-ahead, not from overlapping the guest's own reads.

Console (U): the A57 decodes several times slower than the M1 (E), which makes the gain larger and the first-read
stalls longer; SD card random reads, the worker on core 2 at 0x2D beside the presenter, and zpack in the game NRO
(libzstd not linked yet) are open.

Reproduce (local only; traces and lists hold game file names and stay under `~/ngb-local`): build the harness, then
`NGB_IO_TRACE=<abs path> ngb-host-boot --xbe <xbe> --root <root> --time-limit-ms 360000 --input-script <script>` with
`NGB_IO_ZPACK=0 NGB_IO_ASYNC=0` (plain), `NGB_IO_LEGACY=1 NGB_IO_ASYNC=0` (zpack before), nothing (after), or
`NGB_IO_PREFETCH_LIST=<list>` (after + list, the list from `tools/ngb io-prefetch-list`). The `io:` line at exit has the
totals.

## Frames

- **30 fps (MVP, ADR 0004):** the game's 2-tick mode, one presented frame per **33.3 ms** = 2 logic ticks + 1 render.
  Counts below are per 33.3 ms frame. This column is enforced by G0.
- **60 fps (stretch):** one tick per **16.7 ms**, P99 per tick ≤ 15.5 ms (ADR 0004). The 16.7 ms column takes half of
  each per-frame count and half the allocation; it is reported, not enforced.

## Game thread (one guest CPU, one core)

| Subsystem | Per 33.3 ms frame (E) | Proxy cost per op (P) | Proxy ms/frame (P) | Projected stock ms (E) | Budget @ 33.3 ms | Budget @ 16.7 ms | Status 30 / 60 |
|---|---|---|---|---|---|---|---|
| Kernel-shim calls, implemented exports (R3 InterlockedIncrement) | 1,000 calls | 36.6 ns | 0.037 | 0.37 | 1.0 | 0.5 | pass / pass |
| Scheduler switches, fibers (B2 event ping-pong) | 400 switches | 64.2 ns | 0.026 | 0.26 | 0.5 | 0.25 | pass / pass |
| Back-edge checkpoints, poll 64, host clock (B4 minus baseline) | 500,000 back-edges | +0.54 ns | 0.272 | 2.72 | 3.0 | 1.5 | pass / pass |
| Push-buffer parse, fast accessor (R2) | 120,000 words | 1.41 ns | 0.169 | 1.69 | 2.5 | 1.25 | pass / pass |
| Guest list walks, pointer chasing, fast accessor (R1) | 50,000 accesses | 2.35 ns | 0.118 | 1.18 | 1.5 | 0.75 | pass / pass |
| HLE state reads, sequential, fast accessor (R2 shape) | 100,000 accesses | 1.41 ns | 0.141 | 1.41 | 2.0 | 1.0 | pass / pass |
| **Runtime total on the game thread** | | | **0.761** | **7.61** | **10.5** | **5.25** (proj. 3.80) | **pass / pass** |
| **Lifted game code** (both ticks, + its own render-list preparation) | needs the disc | — | — | **G1** | **≤ 22.8** (33.3 − 10.5) | **≤ 11.7** per tick (15.5 − 3.8) | G1 / G2 |

Reading: if the runtime stays inside its allocation, the lifted code has about **11.4 ms per tick** at stock for 30 fps
(22.8 / 2) and about **11.7 ms** for 60 fps (E). PERFORMANCE.md §1 projects today's fork at 26-31 ms per tick at stock
(E); ADR 0004 and BENCH_RESULTS.md §6 explain why recipe v1 alone does not close that gap and what else is needed (the
2-tick mode, the HLE draw path, native rewrites).

## Other cores

| Subsystem | Core | Per 33.3 ms frame | Proxy ms/frame (P) | Projected stock ms (E) | Budget @ 33.3 ms | Status |
|---|---|---|---|---|---|---|
| Audio mix, 32 resampled voices (R6) | audio + I/O core | 2 × 16.7 ms of 48 kHz stereo | 0.212 | 2.12 | 8.0 (24 % of a core) | pass |
| Renderer CPU: Vulkan recording, state diffing, pipeline lookups | render core | real draw stream | — | **G1** (synthetic draw stream: G0 follow-up) | 25 (E) (NX: 11.8 ms at 1785 MHz, (M) PERFORMANCE.md §1) | open |
| GPU | GPU | — | — | **G2** | 33.3 / 16.7 | open |

## Reported, not enforced (findings, ADR 0021)

| Item | Per frame (E) | Proxy ms (P) | Projected stock ms (E) | What it means |
|---|---|---|---|---|
| Push-buffer parse through the shim accessor instead of the fast one | 120,000 words | 0.234 | 2.34 | +0.65 ms per frame if the FIFO parser used `GuestMemory` (F5) |
| Calls to STUB exports (debug trace path, 600 ns each) | 50 calls | 0.030 | 0.30 | F1: fix in `Diag`, proposed to the kernel-shim owner |
| Lifted call ABI: context spill vs register arguments (+2.35 ns per call) | 300,000 calls | 0.705 | **7.05** | F3: the largest item on the page; recipe amendment B3a, lifter A/B at G1 |

## How to reproduce

```sh
make -C bench/runtime g0            # equivalence test, ngb-rt-bench, ngb-sched-bench, budget check, report in build/g0-report.md
make -C bench/runtime bench ROUNDS=7
python3 bench/scripts/check_budgets.py --budgets bench/runtime/budgets.json bench/runtime/build/*.csv
```

The absolute budgets are calibrated to the CI runner. On another host (a Mac, an emulator) read the ratio rows and the
projection; absolute rows may fail there for reasons unrelated to the change. Emulator runs, when they exist, are
labelled "emulator-verified, console unconfirmed" (EMU) and never replace a row on this page.

## PERF-17: texture re-hash (2026-12-17, host M1)

> Host numbers (H), projections (E, x10 proxy), not Switch measurements.

The decoded-texture cache (GFX-9, ADR 0035) already hashed a texture only when a draw bound it, once per frame per
cache key; entries not bound in a frame cost nothing. Two changes keep that contract and make it cheaper:

1. `gfx::hash64_wide` (`src/gfx/hash.cpp`), used for the texture source and palette bytes. On AArch64 with the AES
   extension (the Switch build is `-march=armv8-a+crc+crypto`; Apple cores) it runs eight independent 128-bit lanes of
   one AESE+AESMC per 16 bytes; elsewhere it is `hash64_fast`. Own code, nothing vendored (no ATTRIBUTION entry; XXH3
   was not needed). A change confined to one 16-byte block always changes its lane (each round is a bijection of the
   lane for a fixed block); several changed blocks collide with probability about 2^-64. Test:
   `hash64_wide_sees_every_single_byte_change`. Micro-benchmark (M1, 16 KiB to 3.7 MiB, warm): `hash64_fast` 14.6 GB/s,
   `hash64_wide` 86-103 GB/s.
2. A same-frame memo of hashes by guest range (source pointer, bytes, palette): a second cache key over the same
   bytes (another sampler format) reuses the hash. It is the same contract as before (a write within a frame is seen
   from the next frame; `rehash_default_sees_a_write_on_the_next_frame_only` is unchanged). It saved only 0.5 MB in
   320 s (0.0026 %), so the duplicates were not the cost.

Rejected: amortising over several frames (a change would be seen late, not exact); a "cannot have been written"
signal (none exists without page protection, which stays parked in ADR 0035).

Host A/B, same lift (`~/ngb-local/build/gen`), same input script (`gameplay.txt`), renderer on, `sync`, fresh root,
`--frames 20`, 320 s guest time, one run per variant (the counts are deterministic). Window = flips 14,377 to 19,173
(4,796 flips, runs to 240 s subtracted from runs to 320 s; time is the render thread's steady clock around the hash).

| | Before (`hash64_fast`) | After (`hash64_wide` + memo) |
|---|---|---|
| Texture bytes hashed per flip, window | 0.952 MiB | 0.952 MiB (same: every bound texture, once per frame) |
| Hash time per flip, window (H) | 0.0755 ms | 0.0212 ms (3.6x less) |
| Hash time per flip, whole run, 19,173 flips (H) | 0.0841 ms | 0.0228 ms |
| Projected stock per flip (E, x10 proxy) | 0.76 ms | 0.21 ms |
| Frames written (959 PNGs, every 20th flip) | SHA-256 over all identical | identical |

The measured volume is lower than ADR 0035's 3.69 MiB per flip (that probe counted distinct ranges at binds with its
own lift of 2026-12-16 and may have included ranges that a cache hit did not hash). If a later chapter binds more, the
cost scales with it; the page-protection route (ADR 0035 `pages`) would remove it. A57 note (E): the AES path needs
one AESE+AESMC pair per 16 bytes, which a Cortex-A57 issues at about one per cycle; only the x10 proxy is stated here.

## ADR 0041 recomp items R1-R6 (host, 2026-12-18)

Method: the gameplay lift (toolkit `7f884229`, movie hooks), stages re-run locally for each item's pass, `tools/host-boot`
in the console layout (`NGB_CONSOLE_MEM=1`, run with `--console-memory`), lifted `-O2`, sync pusher, deterministic
guest clock, fresh root per run, Apple M1. Each item against its parent: (a) scripted gameplay to 320 s, perf window
240-320 s (4,800 frames), renderer off; (b) gameplay capture 0-300 s, `--deterministic-capture --frames 60`, WAV;
(c) movie 0-56 s, `--frames 6`, WAV. Gate: all 264 guest-visible counters of (a) identical, frames and WAV of (b)
(300 frames) and (c) (557 frames) byte-identical, `console_stray=0`. Every item passed. "A57 estimate" is the A64
instructions of the window at IPC 1.0 and 1.02 GHz (PERF-2's cross-check); instructions are stable to about 0.5 %
between runs (an audio thread runs on wall time), M1 cycles and CPU time vary more than the effects measured here.

| Item (PR) | Switch (default) | A64 instructions per frame | A57 estimate |
|---|---|---|---|
| before R1 (main `f4a4f24`) | | 10.18 M | 10.0 ms |
| R1 guest base in a local (#187) | `NGB_BASE_LOCAL` (1) | 9.79 M (−3.8 %) | 9.6 ms |
| R2 guest RAM without volatile, back-edge barriers (#190) | `NGB_GUEST_VOLATILE` (0) | 9.75 M (−0.2 %) | 9.6 ms |
| R3b register-based range check alone | `NGB_RANGE_BASE` (shipped off in #192) | 10.12 M (+3.5 %) | 9.9 ms |
| R4 alias fold on the register, R3b on (#194) | `NGB_ALIAS_MASK` (1), `NGB_RANGE_BASE` (1) | 9.72 M (−0.4 % against R2) | 9.5 ms |
| R6 x87 control word hoisted (#198) | `NGB_X87_PC_HOIST` (1) | 9.71-9.73 M (noise) | 9.5 ms |
| R5 callee-saved reloads trimmed (this PR) | `NGB_CS_TRIM` (0) | 9.70 M (−0.2 %) when on | 9.5 ms |

Total R1-R6 as shipped: 10.18 → 9.72 M instructions per frame (−4.5 %), A57 estimate 10.0 → 9.5 ms. Static code per
lifted chunk moved more (R1 −9 to −17 %, R2 −1.3 %), as did the review's estimates (R2 −10 to −18 % of lifted time):
register promotion (ADR 0030 item 5) had already removed most register-block traffic that volatile forced, so the
gains left are scheduling freedom and fewer loads of the base, which the M1 hides. The console A/B with the switches
(`NGB_GEN_DEFS=-D...=0/1`, ADR 0041 measurement plan) decides what they are worth on the A57.

Findings: R3b alone sent every access through a register in the RAM alias (push buffer, textures) out of line; R4's
register alias test fixes that. A 64 MiB power-of-two bound for R3b (one `tst`) cost +3 % (heap pointers above it).
The fold placed before every access cost window accesses two instructions (+7 to +18 % static code) and was dropped.
R5's verify build (`NGB_CS_VERIFY=1`) logged one direct callee, kept by the static rule, that changed a callee-saved
register (0x00DB0071 → 0x00000071) in the scripted window; the output did not change, but trimming stays off. The
R3b verify build (`NGB_ELIDE_VERIFY=1`) found no mismatch. This is a host number (H) for every row; no row is a
Switch measurement.

### R3b for negative displacements (rc9, host, 2026-12-19)

`rangebase.py` VERSION 2 gives `[reg - disp]` accesses (lifted as `reg + -disp`, mostly `ebp` frame slots; 14,693
guarded sites of the current lift, beside 198,989 `[reg + disp]` sites) the register check: `reg` in
`[0x10000, NGB_RB_LIMIT)` keeps `reg - disp` in the window, the alias likewise; every other value takes the unchanged
accessor (`ngb_gldNm` / `ngb_gstNm`, ngb_gen_prelude.h). Method as the R1-R6 table (main `2110443` lift with the pass
applied to a copy, console layout, sync pusher, renderer off, deterministic clock), two interleaved pairs per scene:

| Window (host, per frame) | A64 instructions | M1 cycles | Guest-thread CPU |
|---|---|---|---|
| Fight (`fight.txt` 300-335 s, 2,100 frames) | 18.14 → 18.08 M (−0.3 %) | 3.27 → 3.24 M (−1.0 %) | 1.030 → 1.026 ms |
| Walk (`gameplay.txt` 240-320 s, 4,800 frames) | 9.62 → 9.62 M (0 %) | 1.845 → 1.829 M (−0.8 %) | 0.583 → 0.578 ms |

All 94 window counters identical, fight capture from boot (210 frames) and its WAV byte-identical, `console_stray=0`,
and a `NGB_ELIDE_VERIFY=1` build ran the fight route to 420 s with no mismatch. Console model (E, x14.5 of the
guest-thread CPU): about −0.1 ms per fight frame; the guest thread is not the console's limit (render thread is).

## Hot-function hooks, kernel fast path and the 60 fps assessment (host, 2026-12-18)

Labels as in ADR 0021: (H) measured on the macOS host harness, (E) estimate, (C) the founder's rc4 console logs,
(U) unverified. **No row is a Switch measurement**; the console profiler (PROFILER.md) gives the real numbers in the next run.

**Method.** The gameplay lift (toolkit `7f884229`, movie hooks), stages 8-8b re-run locally with the hooks below added to a
scratch copy of the annotation set (re-running them without the new hooks reproduces the build's lift byte for byte),
`tools/host-boot` in the console layout (`NGB_CONSOLE_MEM=1`, `--console-memory`), lifted `-O2`, sync pusher,
deterministic guest clock, fresh root per run, Apple M1. Profiles: (a) the self-profiler (`--profile 1000`) with the
GPU renderer, the real-time vblank and the real-time game-speed controller (`--realtime --game-speed auto`), 700 s
of the long scripted play-through; (b) macOS `sample` (1 ms) of the free-running guest thread, renderer off, between
guest-time boundaries of the same script. "A57 (IPC 1)" is the window's A64 instructions per frame at 1.02 GHz
and one instruction per cycle, the convention of the R1-R6 table above; it is a lower bound.

**What (a) says.** With the real-time clock the M1 guest thread waits for the vblank 90-96 % of every 10 s scene at
60 flips per second (game speed 1.000 over 700 s), and the GPU renderer's thread is idle 93-98 %: on the host both
have ample headroom, so (a) only confirms the pacing. Its zones were wrong (no "lifted" samples at all): a kernel wait
set the zone byte and the scheduler switched to another guest thread without resetting it. Fixed here (the zone now
belongs to the guest thread, saved and restored at each fiber switch, `src/sched/scheduler.cpp`), so the console's
`PROF` lines split lifted / shim / waits correctly from rc6 on.

**Profile (b), guest thread, before the changes (share of busy samples).** Scripted Chapter 1 play: menus, New Game,
cutscenes skipped, then walking forward; it presses no attack button after 262 s, so **fights are not covered**.

| Window (guest s) | Scene | Lifted | Sync pusher (`Nv2a::*`, `MethodRecorder`) | Movie kernels | Kernel shim + scheduler | Host memmove (mostly the kernel trampoline's register-block copies) | File I/O syscalls (sync on the host) | Other |
|---|---|---|---|---|---|---|---|---|
| 30-200 | title, intro movie, menus | 37 % | 32 % | 19 % | 4 % | 3 % | 2 % | 3 % |
| 200-262 | loading, cutscenes skipped with Start | 37 % | 56 % | 0 | 2 % | 2 % | 2 % | 1 % |
| 262-400 | exploration | 53 % | 27 % | 0 | 8 % | 5 % | 4 % | 3 % |
| 400-550 | exploration | 58 % | 21 % | 0 | 9 % | 4 % | 4 % | 4 % |
| 550-700 | exploration (the script's own 550-700 s; not rc4's mission windows) | 56 % | 25 % | 0 | 9 % | 5 % | 2 % | 3 % |

Top functions, 262-700 s together: the C runtime's float-to-integer helper **8.1 %**, `Nv2a::run_pusher_l` 7.7 %,
`Nv2a::pull` 7.5 %, a game routine that scans a fixed table every tick 6.1 %, `Nv2a::pgraph_method` 5.3 %, two
SEH-framed library-style routines (4.1 % and 2.3 %), two game-object update routines (4.1 %, 3.3 %), host memmove 3.9 %,
`MethodRecorder::method` 3.5 %. Below that the lifted profile is flat (no other function above 2.1 %). Of the
candidate classes (math, skinning, collision, memcpy/memset/strlen, decompression) only the float-to-integer helper
is a self-contained standard routine in the hot set; the game's own math sits inside game functions (an SSE-heavy game
routine at 3.3 % calls the helper five times) and no memcpy/memset/strlen or decompressor is above 0.5 %.

**Changes (all bit-exact, default on, each with an off switch):**

| Item | Gate results | A64 instr/frame, 240-320 s (H) | M1 P-core guest thread, 240-320 s, 4 sequential runs each (H) | A57 estimate (E) |
|---|---|---|---|---|
| baseline (`NGB_HOT_HOOKS=off NGB_KSHIM_FAST=0`) | | 9.80 M | 0.597 ms, 1.872 M cycles | 9.6 ms (IPC 1) |
| Kernel fast path: `RtlEnterCriticalSection` / `RtlLeaveCriticalSection` when uncontended (the free or recursive enter, the leave with no waiter) skip the export lookup, the bridge and the trampoline's two register-block copies; anything else takes the full path. Off: `NGB_KSHIM_FAST=0` | `test_dispatch` equivalence (every case against `Kernel::call`, the declines change nothing); G3 below | 9.47 M (−3.4 %) | 0.575 ms (−3.7 %), 1.805 M (−3.6 %) | **−0.35 ms** |
| Hook: the C runtime's float-to-integer helper (x87 top to a truncated 64-bit integer, 2,120 calls per frame) in `src/recomp_rt/ngb_hk.cpp`, on the movie kernels' contract (ADR 0037). Off: `NGB_HOT_HOOKS=off` or `NGB_MV_OFF=ftol` | G1 `test_hk`: 6.6 M checks (the four rounding modes, both precision controls, edge and random values) against references from the instruction semantics; G2 40,692,703 real calls (0-320 s), 0 mismatches in memory, the eight registers, entries and the rest of the register block (x87 slots included), 2,038 full-RAM compares | 9.76 M (−0.2 %) | 0.585 ms (−2.0 %), 1.836 M (−1.9 %) | **−0.2 ms** (cycle share; the instruction count barely moves) |
| Both (default) | G3: all 264 guest-visible counters of the perf window identical, the gameplay capture (300 frames) and the movie capture (557 frames) and both WAVs byte-identical, `console_stray=0` | 9.42 M (−3.8 %) | 0.565 ms (−5.4 %), 1.774 M (−5.2 %) | **−0.5 ms** (IPC 1); about −1 ms at IPC 0.5 |

The hook takes a quarter of the helper's 8 % of time: its lifted body is short (the x87 stack in the register block
is what costs, through store-to-load chains), so a native body saves cycles rather than instructions.

**Per-scene guest-thread cost after the changes** (core 0, sync pusher included, renderer and audio on other cores;
the A64 instructions per frame of each window are measured (H), the ms are estimates (E)). The rc4 console run (C)
put a game frame at about 32 ms on core 0 where the host proxy of that build said about 10 M instructions, so the
A57 delivers well under one instruction per cycle on this code; the IPC 0.5 column is the planning value until the
console profiler measures it (U).

| Scene class (host window) | A64 instr/frame before → after (H) | A57 IPC 1 (E) | A57 IPC 0.5 (E, U) | 16.7 ms (60) | 33.3 ms (30) |
|---|---|---|---|---|---|
| Menus, boot screens (5-30 s) | 5.98 → 5.68 M | 5.6 ms | 11.1 ms | fits | fits |
| Movies: intro and title with the movie kernels (30-200 s) | 10.17 → 9.83 M | 9.6 ms | 19.3 ms | fits at IPC 1 only | fits |
| Cutscenes and loading, skipped with Start (200-262 s) | 21.43 → 21.18 M | 20.8 ms | 41.5 ms | **no** | IPC 1 only; 56 % of it is the sync push-buffer parse |
| Exploration, light (262-700 s, three windows) | 5.49-5.98 → 5.14-5.60 M | 5.0-5.5 ms | 10.1-11.0 ms | fits | fits |
| Exploration, busy (`gameplay.txt` 240-320 s, the ADR 0041 window) | 9.80 → 9.42 M | 9.2 ms | 18.5 ms | IPC 1 only | fits |
| Fights | not reached by the script | — | ≥ busy exploration (U) | unknown | unknown |
| Heavy effects, rc4's mission windows (t ≈ 550-700 s of the founder's run, 5 flips/s) | not reproduced by the script | — | rc4 (C): ≈ 32 ms per game frame on core 0 including waits, before R1-R6 | **no** | not at rc4; open |

**60 fps, honestly.** On the host numbers, the guest instructions of menus, movies and light exploration fit 16.7 ms
even at half an instruction per cycle; busy exploration fits only if the A57 runs this code near one instruction per
cycle, which the rc4 console reading contradicts; loading and skipped cutscenes do not fit (they are short and
non-interactive); fights and the heavy mission windows are not measured on the host and were at about 32 ms per
frame on the console (C). So stable 60 at stock clocks is **not** in reach with today's code in the heavy scenes. What
it would take, in order of size:
1. The push-buffer parse off core 0 (21-56 % of the guest thread in these windows). The async pusher exists (ADR 0033);
   rc5 kept sync because async let the title draw its shadow-map pass with vertex programs on our CPU (ADR 0041
   amendment 2). GFX-12 has since moved vertex programs to the GPU (#203), which removes that blocker: re-measuring
   async and flipping its default is a decision for the main session (it changes what the title draws, so it is not
   routine).
2. The console's own IPC and stall profile (I-cache and iTLB on a 24 MB `.text`): PGO and function order (the PGO
   agent's work) and the self-profiler's per-scene split from the console.
3. The lifted code itself: the hot set is flat (the largest game function is 6 %), so further hooks of standard
   routines have little left to take; the remaining levers are generic codegen (check elision by dataflow, x87 on
   registers instead of the register block, devirtualisation plus inlining under LTO) and game-specific rewrites,
   which RECOMP-3 allows only from behaviour notes and which are larger work.
4. Kernel shim: after this change about 41 kernel calls per frame remain on the full path (waits, IRQL, events); moving
   the register-block save from the trampoline into the fiber switch would remove their two 600-byte copies
   (estimate −0.05 to −0.1 ms, not done: it changes when the block is saved, so it needs its own A/B).
Not worth it on this profile: audio mixing (APU 0.8 % of the guest thread), file I/O (2-4 % here, with `NGB_IO_ASYNC=0` on the
host; the console default completes overlapped reads off the guest thread).

## rc6 render thread, sync and async (host, 2026-12-18, ASYNC-2)

Harness from main `c07b472` (GFX-12, zpack v2, kernel fast path) plus the ASYNC-2 change, console memory layout,
`gameplay.txt`, renderer on from boot, window 240-320 s, ms per flip (H, Apple M1/MoltenVK). The rc5 columns are the
GFX-12 (B) runs with GPU vertex programs off (`NGB_PGRAPH_GPU_VP=0`, the rc5 renderer; guest code before #205/#207).
The host report now carries the renderer's phase clocks (`pgraph: phases ...`, the console's `RENDER_PHASES` fields):
`fence` is the wait for the previous submit inside the flip's snapshot, `snap` the whole snapshot.

| ms per flip | rc5 sync | rc5 async | rc6 sync | rc6 async |
|---|---|---|---|---|
| guest-thread CPU | 1.08 | 0.80 | 0.93 | **0.57** |
| render thread busy | 1.36 | 3.03 | 1.23 | 1.49 |
| transform (CPU vertex programs) | 0.221 | 1.746 | 0.028 | 0.029 |
| Kelvin state | 0.099 | 0.108 | 0.089 | 0.095 |
| renderer draw path | 0.209 | 0.230 | 0.187 | 0.201 |
| present (snapshot + compositor) | 0.250 | 0.275 | 0.365 | 0.513 |
| of which fence wait | - | - | 0.166 | 0.311 |
| GPU | 0.847 | 0.802 | 0.953 | 1.020 |
| producer flip wait (guest in sync, pusher in async) | 1.058 | 2.423 | 0.928 | 0.927 |
| vertex KB uploaded | 772 | 1,179 | 713 | 804 |

Mission window 550-700 s (`gameplay-long.txt`, 9,000 flips), rc6: guest 0.47 → 0.36, render busy 0.69 → 0.90, GPU
0.82 → 0.81 ms per flip, sync → async. Reading: with GFX-12 async no longer moves cost onto the render thread's CPU
(transform stays 0.03 ms); the guest saves 0.36 ms per flip (−39 %) in gameplay; the render thread's extra 0.27 ms is the
shadow pass's draws and a longer fence wait (the GPU is the limit on this host when the guest is not blocked). The
fence wait is the largest single render-thread item left: the N-2 wait (three submit contexts) is the next renderer PR.

## rc6 renderer: redundant render-thread work removed (host, 2026-12-18)

Three changes that record the same commands (frames bit-identical), each with an off switch:
- **N-2 fence waits** (`NGB_PGRAPH_CONTEXTS=2` restores two contexts): three submit contexts, so the flip's snapshot waits
  for the submit two flips back instead of the previous one. In sync mode that wait is inside the guest's flip wait.
- **Persistent descriptor sets** (`NGB_PGRAPH_DESC_PERSIST=0`): each context keeps its cache across its submits; sets that
  name a destroyed image view are purged; the pool resets only when three quarters full.
- **Cheaper lookups** (`NGB_PGRAPH_DRAW_CACHE=0`): a draw with the previous draw's pipeline key reuses its pipeline
  without a map lookup; the specialisation id and the combiner UBO write follow a serial of the packed combiner words
  instead of comparing the words on every draw; no per-draw copy of the words.

Same binary, all three off vs on, `gameplay.txt` window 240-320 s, ms per flip (H, Apple M1):

| ms per flip | sync off | sync on | async off | async on |
|---|---|---|---|---|
| render thread busy | 1.223 | **1.045** | 1.493 | **1.306** |
| fence wait (in the snapshot) | 0.153 | 0.010 | 0.318 | 0.065 |
| snapshot | 0.336 | 0.187 | 0.500 | 0.267 |
| draw path / descriptors / pipeline | 0.173 / 0.034 / 0.029 | 0.132 / 0.007 / 0.021 | 0.185 / 0.037 / 0.030 | 0.148 / 0.009 / 0.023 |
| producer flip wait (guest in sync) | 0.916 | **0.726** | 0.930 | 0.724 |
| GPU | 0.958 | 0.992 | 1.020 | 1.042 |
| guest-thread CPU | 0.94 | 0.94 | 0.56 | 0.60 |

Gates: deterministic capture (60 s, every second frame) on vs off **1,791 / 1,791 frames identical**; image diff against
the CPU reference in async (45 flips 14,400-15,720) equal on every flip to the run before this change; counts equal
(flips, vblanks, draws, vertex bytes). Memory: rings 50.0 → 68.0 MiB in the window (MEMORY_BUDGET.md). A57 estimate (x10,
E): render thread about −1.8 ms per flip (sync and async); in sync the guest's flip wait drops by about −1.9 ms where the
console's GPU, not the render thread, is the limit (it is 0 where the render thread is). Console: not run (U).

## rc5 vs rc6 (host, 2026-12-19)

**Mac proxy, console unconfirmed.** Every number is measured on the Apple M1 host harness (H) or is a x10 estimate (E);
none is a Switch measurement. Counts and timings only.

**Method.** The same harness code and the same input script (`gameplay-long.txt`, identical to `gameplay.txt` up to 330 s)
for both builds, console memory layout (`--console-memory`), lifted code `-O2`, GPU renderer on from boot, fresh root and
a warm pipeline cache per build. rc5 = commit `a4c27bc` with its defaults (sync pusher, CPU vertex programs, no kernel
fast path or hooks) and the lift without the hot-function hooks; rc6 = `origin/main` `88d779b` with the defaults of the
game NRO (`--pusher async`, GPU vertex programs, kernel fast path and hooks, N-2 fence waits and the other renderer changes;
the PGO of #212 is opt-in and not in these runs). zpack v2 is a packaging default and not in the host harness (plain
files), so it is not in either column. Both binaries carry the same local harness patch: `--frame-log` also writes the wall
clock, the game-speed counters and the audio underruns per vblank, and `--realtime-from-ms` / `--throttle-after-ms` switch
the real-time vblank, the Auto game-speed controller and the per-flip throttle on at a guest time, so a scene far into the
script can run at console-like speed without playing the minutes before it in real time.

- **Table 1** (free-running, no throttle): perf window per scene (`--perf-window-ms`), means from the window deltas, p95
  from the per-vblank guest-thread CPU. "Render" is the render thread's busy time per flip, GPU the GPU time per flip,
  transform the CPU vertex-program transform per flip (the CPU interpreter in rc5, almost nothing in rc6 where it is on the GPU).
  "All threads" is the whole process's CPU per flip (guest, pusher, render, audio). A57 estimate (E) = host ms x 10, the
  FRAME_BUDGET proxy factor, for the guest thread and the render thread; it is a planning figure only.
- **Table 2** (real-time, console-like throttle): `--realtime` vblank, `--game-speed auto`, `--audio-out` (CoreAudio
  device side, underruns counted by the pacer), `--throttle-after-ms 30` and `15` (each flip costs that much extra on the
  guest thread; 30 ms gives about 26 flips/s, 15 ms holds 30). Real time starts 10 s before each scene's window (boot and
  movie run from 0). Cells are "30 ms / 15 ms". Game speed = title ticks per wall second / 60. Hitch = wall gap of 50 ms
  or more between consecutive guest vblanks (a flip normally spans 33-43 ms at 30 ms, 33 ms at 15 ms).

### Table 1: guest, render and GPU cost, free-running (H, E)

| Scene (guest s) | Build | Guest CPU ms/frame mean (p95) | All threads CPU ms/frame | Render ms/flip | GPU ms/flip | transform ms/flip | A57 est. guest / render ms (x10, E) |
|---|---|---|---|---|---|---|---|
| Boot/attract 0-120 | rc5 | 0.79 (1.75) | 2.22 | 1.55 | 0.27 | 0.059 | 7.9 / 15.5 |
| Boot/attract 0-120 | rc6 | 0.75 (1.73) | 2.32 | 1.16 | 0.41 | 0.004 | 7.5 / 11.6 |
| Intro movie 38-54 | rc5 | 0.96 (1.95) | 2.56 | 1.77 | 0.27 | 0.020 | 9.6 / 17.7 |
| Intro movie 38-54 | rc6 | 0.95 (1.92) | 2.74 | 1.34 | 0.41 | 0.002 | 9.5 / 13.4 |
| Gameplay 240-320 | rc5 | 0.96 (4.60) | 2.48 | 1.27 | 0.84 | 0.213 | 9.6 / 12.7 |
| Gameplay 240-320 | rc6 | **0.57 (2.19)** | 2.65 | 1.30 | 1.04 | 0.029 | **5.7** / 13.0 |
| Mission window 550-700 | rc5 | 0.50 (0.56) | 1.46 | 0.71 | 0.71 | 0.227 | 5.0 / 7.1 |
| Mission window 550-700 | rc6 | 0.41 (0.49) | 1.54 | 0.71 | 0.86 | 0.015 | 4.1 / 7.1 |

### Table 2: real-time with a console-like throttle, 30 ms / 15 ms per flip (H)

| Scene (guest s) | Build | Game speed % | Flips/s | Audio underruns/s | Hitches >= 50 ms (count in the scene) | Longest vblank gap ms |
|---|---|---|---|---|---|---|
| Boot/attract 0-120 | rc5 | 100 / 100 | 26.1 / 30.0 | 4.71 / 0.03 | 94 / 1 | 87 / 65 |
| Boot/attract 0-120 | rc6 | 100 / 100 | 26.6 / 30.0 | 4.81 / 0.03 | 33 / 0 | 94 / 47 |
| Intro movie 38-54 | rc5 | 100 / 100 | 26.3 / 30.0 | 4.83 / 0.00 | 0 / 0 | 44 / 45 |
| Intro movie 38-54 | rc6 | 100 / 100 | 26.3 / 30.0 | 4.82 / 0.00 | 0 / 0 | 43 / 45 |
| Gameplay 240-320 | rc5 | 100 / 100 | 25.6 / 30.0 | 4.73 / 0.13 | 10 / 0 | 91 / 47 |
| Gameplay 240-320 | rc6 | 100 / 100 | 26.7 / 30.0 | 4.69 / 0.09 | 61 / 0 | 83 / 48 |
| Mission window 550-700 | rc5 | 100 / 100 | 26.3 / 30.0 | 4.82 / 0.00 | 1 / 0 | 82 / 47 |
| Mission window 550-700 | rc6 | 100 / 100 | 27.1 / 30.0 | 4.72 / 0.00 | 105 / 0 | 65 / 47 |

**Reading.**
- **Guest thread.** The async pusher is what moves the guest: gameplay 0.96 to 0.57 ms per frame (-41 %, p95 4.60 to 2.19),
  A57 estimate 9.6 to 5.7 ms. Boot, movie and the mission window move little (-1 % to -18 %): the script's menus and walking
  push few words, so the parse is a small share there. The hooks and the kernel fast path add a few percent (see the
  hooks section above).
- **Render thread and transform.** Render busy drops about 25 % in boot and the movie (N-2 fence waits, cheaper lookups), and
  1.27 to 1.30 in gameplay is flat: the extra shadow-pass draws that async no longer hides on the guest thread land here,
  and the mission window is flat (0.71). The CPU transform falls 7-14x (gameplay 0.213 to 0.029 ms per flip) because vertex
  programs now run on the GPU.
- **GPU.** GPU time per flip rises (gameplay 0.84 to 1.04, mission 0.71 to 0.86, boot 0.27 to 0.41): the transform moved
  there. It stays under 1.1 ms on the M1; the console's GPU is the open number.
- **Game speed.** 100 % in every scene and at both throttles on both builds: the Auto controller holds real time from
  the guest side. So the host cannot tell rc5 from rc6 by speed; the difference is in the frame cost that the controller is
  absorbing (above) and in pacing (below).
- **Audio.** At 30 ms (26 flips/s) both builds underrun about 4.7 times per second, which is the harness throttle starving the
  audio engine (it is fed per guest frame), not a build difference. At 15 ms (30 flips/s) both are at or near zero.
- **Pacing, a regression to look at.** With the 30 ms throttle rc6 has more vblank gaps of 50-65 ms than rc5 (gameplay 61
  vs 10, mission 105 vs 1, boot 33 vs 94 in the other direction) and a fraction of back-to-back vblanks (0 ms gaps,
  614 of 9,000 in the mission window) where rc5's spacing is a steady 30-43 ms; the longest gap is not worse (65 vs 82 ms
  in the mission window). With the async pusher the guest no longer waits at the flip, so the throttle's 30 ms sleep
  and the vblank grid beat against each other; at 15 ms (frames the title holds at interval two) there are no hitches
  in either build. Follow-up below: a harness artefact of where the fixed sleep is placed, not an async pacing defect
  (H); the console's PACING_STATS `late=` and `vblanks_1..6` remain the real check.
- **Not covered.** Fights (the script presses no attack after 262 s), the console's GPU and IPC, zpack v2 loading
  (plain files here), and a cold pipeline cache (both builds ran warm).

## Async pusher pacing under realistic load models (host, 2026-12-19)

**Mac proxy, console unconfirmed (H).** Question from the table above: does the async pusher stutter more than sync, or
is the 30 ms per-flip throttle the cause? One harness binary (`origin/main` `e14d235`, rc6 defaults, console memory,
`-O2`), run with `--pusher sync` and `--pusher async` on the same script (`gameplay-long.txt`), real-time vblank and
Auto game speed from guest 540 s (`--realtime-from-ms 540000`), window guest 550-610 s, warm pipeline cache, one run per
cell. Load models (`tools/host-boot --load`, harness only; the hooks are null in the game NRO):

- `vblank-fixed:30`: the #214 throttle, 30 ms slept in the vblank service at the first vblank that sees a new flip in
  the NV2A model's counter;
- `guest-jitter:A:B`: A..B ms (uniform) per guest frame, paid in small sleeps at the lifted-code entry checkpoints over
  the next frame's own work (a slower CPU);
- `render:A:B`: the render thread takes A..B ms more per frame (sleep after the flip's batch, before the producer's flip
  wait is released);
- `gpu:A:B`: a GPU timeline of A..B ms per frame, the render thread waits for frame N-2's fence, the frame is shown when
  its GPU work ends.

"Presented" is what a 60 Hz display shows: each frame at the first vsync after it is ready, the newest frame per vsync
(the presenter's FIFO swap interval 1 rule); intervals are in display vsyncs. "Ready" is the raw interval between
frames finishing on the render thread (or GPU). Game speed was 100 % (99.9 % in one cell) in every run.

| Load | Pusher | Flips/s | Vblank gaps >= 50 ms / back-to-back | Presented p95 / p99 / max ms | Held >= 50 ms (frames) | Held 4 vsyncs | Ready p99 ms | Ready > 50 ms |
|---|---|---|---|---|---|---|---|---|
| vblank-fixed 30 | sync | 25.7 | 1 / 5 | 50 / 50 / 66.7 | 1226 (3592) | 2 | 42.3 | 2 |
| vblank-fixed 30 | async | 26.6 | 0 / 187 | 50 / 50 / 66.7 | 914 (3323) | **31** | **56.9** | **61** |
| guest-jitter 25-35 | sync | 29.9 | 8 / 852 | 50 / 50 / 66.7 | 194 (2137) | 5 | 51.5 | 33 |
| guest-jitter 25-35 | async | 30.1 | 7 / 739 | 50 / 50 / 66.7 | 164 (2032) | 3 | 49.0 | 19 |
| guest-jitter 35-45 | sync | 23.8 | 302 / 0 | 50 / 66.7 / 66.7 | 1859 (3599) | 37 | 53.1 | 318 |
| guest-jitter 35-45 | async | 24.5 | 183 / 0 | 50 / 50 / 66.7 | 1662 (3599) | 10 | 51.5 | 164 |
| render 28-36 | sync | 25.4 | 0 / 41 | 50 / 50 / 66.7 | 1325 (3543) | 9 | 47.8 | 14 |
| render 28-36 | async | 25.2 | 0 / 46 | 50 / 50 / 66.7 | 1348 (3528) | 17 | 48.0 | 23 |
| gpu 28-36 | sync | 30.8 | 0 / 66 | 33.3 / 50 / 50 | 62 (1942) | 0 | 40.3 | 0 |
| gpu 28-36 | async | 30.8 | 0 / 59 | 50 / 50 / 50 | 99 (1966) | 0 | 40.4 | 0 |
| guest 20-30 + gpu 26-34 | sync | 30.0 | 0 / 208 | 50 / 50 / 50 | 415 (1800) | 0 | 42.3 | 0 |
| guest 20-30 + gpu 26-34 | async | 30.0 | 0 / 138 | 50 / 50 / 50 | 191 (1800) | 0 | 42.8 | 0 |

**Reading.**
- **Only the fixed vblank throttle makes async worse**, and it reproduces the #214 finding (here as frames held four
  vsyncs, 31 vs 2, and ready intervals over 50 ms, 61 vs 2). Cause: the sleep is keyed on the NV2A flip counter, which
  in async mode the pusher thread advances when it parses the flip, after the guest's vblank ISR released FLIP_STALL.
  In 276 of 3,600 vblanks (7 in sync) the vblank service ran before the flip was counted, so that vblank got no sleep
  (a back-to-back vblank) and the sleep landed one vblank later, splitting a frame across two throttle periods. That
  is the throttle's placement, not anything the console does: its extra frame time is in the guest's own work, the
  render thread or the GPU, not a sleep at the vblank.
- **With the extra time where the console has it, async is equal or better.** Guest-bound (the realistic CPU case):
  fewer long holds (164 vs 194 at 25-35 ms; 10 vs 37 four-vsync holds and p99 50 vs 66.7 ms at 35-45 ms) and a lower
  ready p99. Render-bound: the same within one run's noise (17 vs 9 four-vsync holds of about 3,500 frames, ready p99
  48.0 vs 47.8). GPU-bound: identical ready times (p99 40.4 vs 40.3 ms); the 3-vsync count (99 vs 62) is display-phase
  quantisation of frames close to 33 ms, and the mixed case shows the opposite (191 vs 415).
- **Vblank gaps are not what the player sees.** With guest load the guest's vblanks follow its frames (guest time
  advances with its work), so gaps of 50 ms or back-to-back vblanks appear in both modes and say nothing about the
  presented cadence; the flip log (`--flip-log`) is the measure to use.
- **Tick controller.** The Auto controller sees flips on the same counter, but under the realistic models the frames it
  ran at 4 ticks (the catch-up cap) were fewer with async (12 vs 19 at 25-35 ms, 17 vs 41 at 35-45 ms): no oscillation
  or ring-full/flip back-pressure bursts were seen. No fix is needed; the async default stands.
- **Not covered.** One run per cell; the console's real display phase, IPC and GPU; fights.

## rc8 budget model (console rc6 log + host harness, 2026-12-19)

**First model built on a console log (C), with host (H) and estimated (E) parts marked.** Source: the founder's rc6
diag log (build `c26d74e4`, handheld, balanced preset, scale 1.5, about 835 s: title, intro, menus, mission 1). Counters
only. Tool: `python3 -I scripts/frame-budget diag.txt` (per 10 s profiler scene and per class; the unit test is
`tools/tests/test_frame_budget.py`).

**Model.** Per game frame (ms between guest flips), three costs run in parallel on three cores: the guest thread (its
thread CPU from `PROF guest_cpu`), the render thread (its non-idle, non-wait zone samples: parse, vertex, texture,
record, submit) and the GPU (`RENDER_PHASES gpu_ms` of the enclosing 60 s block). The frame takes the largest of the
three, rounded up to the 60 Hz grid: `model = ceil(max(guest, render, gpu) / 16.7) * 16.7`. The 30 fps budget is
33.3 ms. The render thread's fence and snapshot waits are not added: they are the GPU term showing through.

**Check against the console (C).** In every one of the 37 non-loading scenes the model equals the measured game-frame
p50 (16.7 ms in the title, intro and menus; 33.3 ms in the mission). Loading and pipeline-compile windows (t = 330-450 s)
are where it under-reads: there the render thread waits for the GPU and the compile worker for hundreds of ms, which is
a stall, not a per-frame cost.

| Class (console scenes, rc6) | Guest ms | Render ms | GPU ms | Model | Measured gframe p50 / p95 | 30 fps |
|---|---|---|---|---|---|---|
| Menus, title and attract (14) | 1-5 | 1-6 | 2-2.6 | 16.7 | 16.8 / 17-34 | yes |
| Movies and cutscenes (11) | 1-5 | 2-6 | 2.5-4.3 | 16.7 | 16.8 / 17-200 | yes at p50; p95 spikes are compiles |
| Mission start and loading (t 330-450 s, 13) | 2-90 | 17-950 | 15-23 | 33-967 | 150-9740 | **no**: 377 on-demand compiles, 254k skipped draws, GPU waits 240-490 ms |
| Mission 1 gameplay (t 460-500 s, 4) | 9.6-11 | **24.6-25.7** | 15.8-16.3 | 33.3 | 33.5 / 67-167 | **at p50, misses at p95** |
| Fights (host route, E) | ~10 | **~40** | ~22 | 50 | — (not in the console log) | **no**: render thread about 1.6x the walk |

**Where gameplay time goes (C).** The render thread is the critical path: 75 % busy, its samples split parse 43 %
(Kelvin method dispatch, clears, render-target notes, the flip's snapshot), vertex 19 % (vertex gather and upload,
draw state), record 12 % (Vulkan command recording), about 14 + 6 + 4 ms per game frame. The guest thread waits at the
flip most of the time (flip zone 85 %, lifted code under 1 % of its samples), so guest CPU is not the limit at stock.
The GPU at scale 1.5 is 16 ms per flip: second.

**Host to console factors (H vs C, same scenes).** Host run: `origin/main` `e1f7b4f` harness, `gameplay-long.txt`,
console memory, async pusher, scale 1.5, warm pipeline cache, per-flip `NGB_PGRAPH_FRAME_LOG`. Mission gameplay (guest
190-260 s, about 310 draws per flip): host render CPU 2.7-4.1 ms per flip, GPU 1.95-2.5 ms. Factors: render CPU about
**8.2x** in the mission, **5.5x** in the menus; GPU **7.5-8.3x** at scale 1.5 (the console block at 768 MHz GPU gives the
lower one). The spread between classes is 25-35 %: per-draw cost depends on content (vertex bytes, state changes), so a
single factor is a planning number (E), not a measurement.

**Fights (H, then E).** A local fight route (the gameplay route to 300 s guest, then light and strong attacks with
movement; `main` `94d291a` harness, scale 1.5, warm cache, no frame readbacks) against the walk of the same run: render
thread 3.63 vs 2.28 ms per flip (1.59x) at about 295 vs 310 draws per flip, GPU 2.78 vs 1.95 ms (1.42x). Scaled by the
console's walk (render 25 ms, GPU 16 ms) a fight needs about 40 ms on the render thread and 22 ms on the GPU: 50 ms per
game frame, 20 fps (at `94d291a`, heartbeat included; after #241-#245 the fight's render thread is about 25 ms (E), see
"rc8 render split"). Draw count does not explain it (fewer draws); the extra is per-draw work (state, effects, render
targets).

**Measured and dropped (H, identical frames).** A per-stage texture memo (repeat texture stages in a frame returned
without the format, render-target and cache lookups) hit 2.09 M times on the fight route and changed render-thread time
by under 0.5 % (2.074 vs 2.066 ms walk, 3.217 vs 3.213 fight): the cost is the once-per-frame hashing, not the repeat
lookups. A prefetching sparse render-target hash was no faster on the M1 (12 us per 1.2 MB target cold, either way);
it may help the A57, which cannot be shown on the Mac. Harness only: `HostFrames` called the producer's heartbeat (an
atomic add) per method, 8-10 % of the harness's render thread, which the console does not pay; now every 64 methods
(walk 2.28 to 2.07 ms, fight 3.63 to 3.21 ms per flip, frames identical). Host factors above were taken before this
fix; with it the render factor is about 9-12x.

**Index and program words in one call (H, identical frames).** The push buffer carries about 50,000 methods per flip on
the fight route (1.25 G over 25,172 flips), mostly `ARRAY_ELEMENT16` index words, each a full trip through the method
dispatch and a `vector::push_back`. `Kelvin::method_span` takes a run of one index or inline-array method, or of words
in the transform-program or constant window, in one loop (both consumers, the game's `GameFrames` and the harness).
Render thread per flip: walk 1.72-1.82 to 1.47 ms (-15 to -19 %), fight 2.59-2.72 to 2.12 ms (-18 to -22 %), two
paired runs each; frames identical (210 of 210), the same counters. On the console model that is about 25 to 21 ms
in the walk and 40 to 32 ms in a fight (E: the ratio applied to the console's render term).

**rc7 and rc8 expectations (E).** rc7 ships the persistent pipeline cache, prewarm and the draw wait: the loading class
should lose its compile stalls after the first launch. Dynamic resolution (rc7 default) lowers the GPU term when it is
over budget. Neither changes the render thread's 25 ms in gameplay, so gameplay holds 30 fps at p50 with about 8 ms of
headroom and keeps missing at p95 (frames where the render thread needs over 33 ms). The levers, biggest first: the
render thread's parse and record work (identical frames), the vertex path (separate track), then the GPU.

## rc8 GPU passes: where a fight's GPU time goes (host, 2026-12-19)

**Tool.** `NGB_PGRAPH_GPU_PASSES=1` (host harness and console `ngb-env.txt`, off by default) writes a timestamp at every
boundary between render passes and transfers of a command buffer, never inside a pass, and sums the segments per class:
kind (`pass`, `clear_image`, `resolve`, `upload`, `copy`, `readback`), target size, depth, samples, with draws, blended
draws, uber-combiner draws and clears per flip (`src/pgraph/gpu_pass_prof.hpp`). Host: `pgraph: gpu_pass` lines in the
run summary, `NGB_PGRAPH_GPU_PASSES_FLIPS=from-to` for a window. Console (rc11 R1): one `GPU_PASSES` table per refresh
(`NGB_PGRAPH_GPU_PASSES_SECS`, default 60 s, the diag block period), cumulative since boot and split by the profiler's
scene class (`PROF_CLASS`: menu, movie, loading, gameplay; `all` when the profiler is off): a header with the device's
timestamp support (`ts_valid_bits`, `period_ns`; timing needs valid bits on the graphics queue family, results are masked
to them), then per class `flips`, GPU ms per flip p50/p95, draws per flip and the specialised/uber share, and its six
costliest passes with ms p50/p95 (over the flips the pass ran in), `in_pct` (share of flips it ran in), draws and uber
share (`GpuPassTable`). Timestamps are read after the context's fence wait the renderer already does (one query pool per
submit context, a frame or two later): no added stall. `scripts/diag-summary` prints the last table. A segment includes
the barriers in front of it. Frames with the profiler on are
byte-identical to frames with it off (690 of 690, fight route below).

**Fight window (H).** `fight.txt` route (gameplay to 300 s, then attacks with movement), deterministic capture, console
memory, scale 1.5 (main target 1080x720), specialised pipelines (`NGB_PGRAPH_SPEC=sync`), flips 18,950-20,650. GPU
2.26 ms per flip on the M1 (the console's fight estimate is about 22 ms: factor about 10).

| Class (per flip) | Segments | GPU ms | Share | Draws | Blended | Notes |
|---|---|---|---|---|---|---|
| main target 1080x720 + depth | 4.55 | 1.51 | 67 % | 263 | 112 | split 4.5 times by render-to-texture work; 1 quad clear, 1 depth clear |
| 384x384 + depth | 3.00 | 0.28 | 12 % | 3 | 1 | one quad clear each |
| 384x192 + depth | 1.00 | 0.16 | 7 % | 1 | 0 | |
| 192x192 + depth | 2.00 | 0.15 | 7 % | 18 | 0 | one depth clear |
| snapshot copy 1080x720 | 1.00 | 0.10 | 4.5 % | — | — | the flip's copy for the compositor |
| 768x768, start of buffer, uploads | — | 0.05 | 2 % | — | — | texture uploads 0.01 per flip once warm |

No draw went through the uber combiner in the window (warm specialised pipelines; the rc7 cache and prewarm give the
console the same steady state). No resolves (MSAA off), no readbacks, about 10 image barriers per flip. The cost is the
main scene: two thirds of the time, 43 % of its draws blended. The small targets are about a quarter on the host, but
their segments are mostly fixed per-pass cost there (one or three draws each).

**Cuts with identical frames (PR #246).** Image barriers wait for the stages that use the image instead of all
commands, pairs share one call; whole-surface colour clears are `vkCmdClearAttachments` instead of a quad. Fight window
2.26 -> 2.16 ms per flip on the host (-4 %), frames 690 of 690 identical.

**What remains (E).** With dynamic resolution a fight's GPU is 12-17 ms per flip at 1.0, under the 33.3 ms frame: the GPU
does not stop 30 fps in a fight; the render thread was the limit (about 40 ms on the pre-#241 harness, about 25 ms (E)
on `1eba75f`, see "rc8 render split"). Still over: a GPU onset spike above 33 ms for up to
1 s before the controller reaches 1.0, and fence waits once the GPU passes about 20 ms per flip. Options, none enabled,
each image-changing unless noted (supervisor decides): (1) faster first step on a big overshoot (one 0.25 s window when
the mean is over 1.5x the budget; no image change at steady state); (2) anisotropy 2x -> 1x in Balanced while the scale
is at its floor; (3) the 384x384 and 384x192 effect targets at a quarter of their scaled size (about a fifth of the
fight's GPU time on the host); (4) sub-native floor 0.8 in Performance only (Balanced keeps 1.0); (5) the flip's
1080x720 snapshot copy replaced by presenting from a ping-pong target (identical frames, about 4.5 %, needs a second
target per presented surface).

**Option 5 done (rc9, identical frames, on by default; `NGB_PGRAPH_PRESENT_COPY=1` copies again).** A flip hands out the
target's own image and the oldest present image becomes the target, owing the frame's pixels until the title writes the
whole surface (a whole-surface colour clear; a depth/stencil clear leaves the debt) or reads it, which copies them back.
Fight route 420 s: 25,169 swaps, 34 copies back, 25,133 skipped; GPU 1.232 -> 1.137 ms per flip over the route (-8 %),
fight window 19,200-24,600 2.094 -> 2.041 ms; frames 210 of 210 and WAV identical on `fight.txt` and
`gameplay-long.txt`.

## rc8 render split (host, 2026-12-19; on by default since the follow-up below, `NGB_RENDER_SPLIT=0` turns it off)

**What.** `src/pgraph/render_split.hpp`: Kelvin (method decode, state, vertex gather, texture decode) stays on the render
thread and draws through `RenderSplit`, an `NvRenderer` that queues every renderer call (bounded, ordered SPSC queue:
512 commands, a 16 MiB attribute arena, 32 MiB other payload); a record thread replays them on `VkNvRenderer` (Vulkan
recording, submits, clears, the flip's snapshot). Commands carry copies of everything the renderer reads, taken at the
call (guest attribute bytes packed exactly as `VkNvRenderer` packs them), so the record thread never reads guest memory.
`read()` drains, a flip waits until at most one flip is unrecorded (latency bound: one frame), `stop()` drains. The
async pusher (ADR 0033) only moves the push-buffer word fetch and the puller off the guest; the 43 % "parse" of the
rc6 profile is Kelvin's method dispatch on the render thread, so the split had not existed before. Console placement:
record thread on the presenter's core (core 2) at 0x2D (`platform::record_core`, `kRecordThreadPriority`), never the
guest's core 0; the decode stays beside the pusher on core 1. Diag `SPLIT ...` line per block (queue depth, parse
stalls on a full queue and on the flip bound, record busy/idle, flip lag); PROF `record=` zones; `scripts/frame-budget`
takes the larger thread and `--split` models a log without the split.

**Identity (H).** `tools/host-boot --deterministic-capture --console-memory`, `fight.txt` from boot to 420 s (intro
movie, menus, mission 1, walk, the fight from 320 s): 420 PNG frames (every 60th) and the WAV byte-identical, split on vs
`origin/main` (`1eba75f`) and split off vs main. Unit tests: every synthetic stream through the split gives the same
renderer calls, the same vertex-ring bytes and layouts and the same image as direct (CPU paths and the raw-attribute
GPU paths, with a slow record thread); a guest write after the call never reaches a queued draw; TSan clean
(`make -C src/pgraph tsan`, CI job `pgraph-tsan`).

**Cost (H, M1, same harness, 2 runs each, no frame dumps).** Per flip, fight = guest 320-415 s, walk = 190-260 s, host
ms of thread CPU:

| | decode thread | record thread | GPU | guest |
|---|---|---|---|---|
| fight, main | 2.08 (all) | - | 1.81 | 1.68 |
| fight, split | 1.75-1.96 | 1.26-1.46 | 1.84-1.89 | 1.93-2.06 |
| walk, main | 1.43 (all) | - | 1.37 | 1.05 |
| walk, split | 1.13-1.22 | 0.87-0.97 | 1.42 | 1.19-1.22 |

**Console estimate (E).** The render factor that applies to these runs is the one taken after #241 removed the
harness's per-method heartbeat: about **9-12x** ("Fights" above; the 8.2x of the rc8 model was taken with the
heartbeat). GPU x8, guest x10. Per-flip model `ceil(max(guest, render, GPU) / 16.7) * 16.7`, p50 / p95 over the window
(per-flip deltas, so the p95 is noisy), at 12x and, as an upper bound, 14.5x:

| | render (E) | GPU | guest | model p50 / p95 at 12x | critical path p50 / p95 at 12x | model p50 / p95 at 14.5x |
|---|---|---|---|---|---|---|
| fight, main | 25.1 | 14.5 | 16.8 | 33.3 / 33.3 | 25.0 / 29.0 | 33.3 / 50.0 |
| fight, split | 21.8-23.7 (the larger thread) | 14.7-15.1 | 19.7-20.6 | 33.3 / 33.3 | 21.4-23.2 / 26.5-29.6 | 33.3 / 33.3-50.0 |
| walk, main | 17.3 | 11.0 | 10.5 | 16.7 / 33.3 | 14.6 / 32.5 | 33.3 / 50.0 |
| walk, split | 13.7-14.3 | 11.4 | 12.0 | 16.7 / 33.3 | 12.3 / 27.5-30.0 | 16.7 / 33.3-50.0 |

`scripts/frame-budget` applies no host factor: it reads console diag logs (factors default to 1), and a host
`--profile` log has no `frames=` breakdown, so it cannot model these runs; the tables above use the same formula on the
harness's per-flip log.

**Reading.** The fight's render thread on today's main is about 25 ms (E, 12x), not the 40 ms of the rc8 model: that
figure scaled the pre-#241 harness (heartbeat included, before #242 and #245). At 12x every class already models 30
fps at p50 and p95 with or without the split; the split takes 3-4 ms off the fight's critical path but adds total render
CPU (+50 %: the record thread spends 1.3 ms per flip on work that took about 0.3 ms inline, data written on one core
and read on another) and slows the guest thread 15-20 % on the host. Only at the upper factor (14.5x) does it change a
p95 (fight 50 -> 33.3 in one of two runs, walk 50 -> 33.3). Lag: 0.7 ms mean, 144-162 ms max (load screens).
**Decision (first pass): stays opt-in**; superseded by the follow-up below.

### rc8 render split follow-up: lag, overhead, default on (host, 2026-12-19)

**Flip lag (H).** Per-flip lag in the frame log (`lag_us`, `flip_exec_us`) and two new counters: the flip's own call
(`present_ms_max`) and `lag_prev` (the part of a flip's lag spent finishing the previous frame, i.e. the latency the
one-frame lookahead adds over drawing inline, where the guest would have waited for that frame). Fight route, no frame
dumps: lag avg 0.7 ms, p99 2.3, p99.9 7.7, max 130-135 ms. The worst flips are not queue stalls: flip 2 at boot (pipeline
creation, 200 ms of record work) and two GPU-bound frames at a scene change (flips 11064-11065, GPU 65-70 ms each, first
use of new pipelines on the host GPU; the present waits for the frame's fence). The same frames take 70-78 ms of render
thread time with the split off. `lag_prev_ms_max` 68-69 ms is exactly the previous frame's present: at most one frame by
construction (`frames_ahead` 1), and no frame is shown later than inline would show it. With frame dumps the present also
writes the PNG (host only, about 210 ms max).

**Overhead cut (H).** The FF and VP state blocks (2.7 and 3.4 KB per draw) travel as 16-word chunk deltas against a
shadow of the record thread's scratch block (VP constants compared only when `const_gen` changes): 16 GB -> 0.5 GB queued
over the 420 s route. Counters are single-writer (load and store, no read-modify-write: the A57 has no LSE atomics),
each thread reads the other's position only when it would block, and texture and program references are released by
the parse thread when it reuses a slot (no reference counts moving between the cores). Per draw (fight / walk): record
4.55 -> 4.1 / 2.96 -> 2.65 us, parse 6.15 -> 5.8 / 3.70 -> 3.43 us. Not cut: the guest attribute bytes are still copied
twice (parse into the arena, record into the vertex ring; about 9 KB per draw, 2 MB per fight flip); removing one copy
needs the parse thread to write into the renderer's ring (done in rc9: "rc9: the render split's upload ring" below). A 2 MiB arena instead of 16 MiB changed nothing measurable.

**Guest on the host.** Guest CPU per flip is 12-15 % higher with the split on (fight 1.82 vs 1.58 ms) with the same
kernel calls, MMIO and kicks. Forcing the record thread onto the efficiency cores (QoS utility) leaves it at 1.80, so it
is not the record thread taking the guest's performance core: it is cluster contention on the M1 (4 performance cores
for guest, pusher, decode, record and the driver threads). On the console the guest has core 0 to itself
(`platform::record_core` never returns it); the model below keeps the host guest number as an upper bound.

**Identity (H).** `--deterministic-capture --console-memory`, from boot, 420 s, frames every 120th: split on vs
`origin/main` (`ddf1ca6`) on `fight.txt` and on `gameplay-long.txt`: 210/210 PNG frames and the WAV byte-identical; split
off vs main identical too. TSan clean (`make -C src/pgraph tsan`); unit test for the state deltas (partial last chunk,
skipped draws, equal constant generation, stop/start).

**Model (E)**, same formula and windows as above, on `ddf1ca6` (with #250's index path, which the split does not take:
`RenderSplit` keeps `index_gen()` false), two reversed-order on/off pairs on one binary (noise between pairs under 3 %).
Per draw on this base: record 3.8 / 2.4 us (fight / walk), parse 5.8 / 3.4 us.

| | render (larger thread) | guest | model p50 / p95 at 12x | model p50 / p95 at 14.5x |
|---|---|---|---|---|
| fight, off (main) | 24.1-24.6 | 15.9-16.4 | 33.3 / 33.3 | 33.3 / 33.3-50.0 |
| fight, split | 20.1-20.6 | 17.8-18.0 | 33.3 / 33.3 | 33.3 / 33.3 |
| walk, off (main) | 16.1 | 9.9 | 16.7 / 33.3 | 16.7 / 50.0 |
| walk, split | 13.1 | 10.9 | 16.7 / 33.3 | 16.7 / 33.3 |

Critical path p50 / p95 at 12x: fight 24.2 / 27.5-29.3 -> 20.0-20.5 / 23.5-24.0, walk 13.3 / 31.0 -> 10.9 / 27.0.
Lag on this base: avg 0.68 ms, max 134-141 ms, `lag_prev_ms_max` 67-71 ms (the GPU-bound present above), `ahead_max` 2,
no automatic fallback. Default on (no `NGB_RENDER_SPLIT` set) vs main: 210/210 frames and the WAV identical (fight).

**Decision: on by default.** Identical frames and sound, TSan clean, the added latency is one frame (structural), and
the model is at or under 33.3 ms p95 for fight and walk at both factors, better than main at 14.5x (walk p95 50 -> 33.3,
fight 33.3-50 -> 33.3). `NGB_RENDER_SPLIT=0` (host env, console `ngb-env.txt`) is the way back (`SPLIT on=0 mode=off reason=env`).
Safety nets: the split stops itself (`mode=inline fallback=N reason=record_busy|queue_stalls`) after two 10 s windows
in a row that had under 27 flips/s with the record thread working at least 95 % of the time, or the decode stalled on a
full queue for at least 20 % of it. The record thread's work is its busy time without the presents: a present waits for
the frame's fence, so a GPU-bound scene keeps the record thread busy and slow without the split being the cause (rc11
console, build 64204385: one 10 s window of a heavy level-2 scene, record 25 ms per flip of which 10 ms fence wait, turned
the split off for the rest of a 30 min session). The fallback is a probation: after 30 s inline the split starts again;
a split that falls back again before 6 good windows in a row doubles the inline time (240 s at most).
`NGB_SPLIT_RETRY_MS=0` keeps the fallback for the session, `=<n>` sets the first inline time. `NGB_SPLIT_WATCH=<watch_ms>:<min_fps>:<busy_pct>` is the harness knob that forces fallbacks and restarts (identity runs). The `SPLIT` line ends with
`transitions=` (fallbacks and restarts), `restarts=`, `last_reason=`, `inline_ms=` (time inline after fallbacks) and
`bad_windows=`; `reason=gpu_lost` after the R-06 fallback; with fewer than 3 cores for the game it never starts
(`reason=cores`: the record thread never goes on the guest's core, and on the decode's it would only add work). The
`SPLIT` line also has `ahead_max` (flips posted and not finished, 2 at most). The console A/B (CONSOLE_TEST_CHECKLIST "Render
split A/B") checks it on the hardware.

### rc9: the render split's upload ring (host, 2026-12-19)

**What.** The rc8 split copied each raw draw's guest attribute bytes twice (parse thread into its arena, record thread
into the renderer's vertex ring; about 2 MB per fight flip) and its triangle list three times (Kelvin's list, the queued
copy, the index ring). `VkNvRenderer::upload_ring()` now hands the split one host-coherent buffer (32 MiB, storage and
index usage, shared by the submit contexts): the parse thread writes the attribute blocks (the same packing as before)
and the triangle list (built from Kelvin's index description, `index_gen`) into it once, and the record thread's draw
names them there (descriptor binding 5 and the index buffer point at the ring; no copy). Ring bytes are reused only after
the GPU finished the submit of the last draw that named them (the record thread notes `gpu_next()` per draw and
publishes positions as `gpu_done()` passes them); a draw that does not fit is copied as before, so the parse thread
never waits for the GPU. 16 MiB missed about 10 % of the fight route's draws (the GPU is two submits behind with three
contexts), 32 MiB none; the copy arena drops from 16 to 4 MiB (it now holds the state deltas and the rare miss).
`NGB_SPLIT_RING=0` (host env, console `ngb-env.txt`) turns it off, `=<n>` sizes it in MiB; `SPLIT` / `pgraph: split`
lines gain `ring_mb` and `ring_misses`.

**Identity and tests (H).** `fight.txt` and `gameplay-long.txt` from boot to 420 s, `--deterministic-capture
--console-memory`, `NGB_CONSOLE_MEM=1` build, frames every 120th: 210/210 PNG frames and the WAV byte-identical against
`origin/main` on both routes. Unit tests: every synthetic stream through the split with a ring target gives the same
calls, vertex-ring bytes, layouts and lists as direct; a 4 KiB ring and a GPU that never completes (misses, wrap) give
the same and never rewrite a byte a pending submit names; Vulkan: every stream through the split with the ring, both
GPU vertex paths, pixel-identical to direct (MoltenVK, lavapipe). TSan clean (`make -C src/pgraph tsan`).

**Cost (H, M1, two pairs, second pair in reversed order).** Copied bytes over the fight route 50.9 GB -> 0.5 GB (the
state deltas). Per flip, ms of thread CPU, and the model (render x12 / x14.5, GPU x8, guest x10, as above):

| | parse | record | render p50 / p95 x12 | render p50 / p95 x14.5 | model p50 / p95 x12 | model p50 / p95 x14.5 |
|---|---|---|---|---|---|---|
| fight, main | 1.71-1.78 | 1.19-1.20 | 20.4-21.1 / 23.9-24.3 | 24.6-25.5 / 28.9-29.3 | 33.3 / 33.3 | 33.3 / 33.3 |
| fight, ring | 1.64-1.68 | 0.81-0.82 | 19.5-20.1 / 22.1-23.2 | 23.6-24.3 / 26.7-28.0 | 33.3 / 33.3 | 33.3 / 33.3 |
| walk, main | 1.09-1.10 | 0.80-0.82 | 10.2-10.5 / 26.9-27.9 | 12.4-12.7 / 32.6-33.7 | 16.7 / 33.3 | 16.7 / 33.3-50.0 |
| walk, ring | 1.04-1.06 | 0.63-0.66 | 9.3-9.5 / 25.5-26.6 | 11.2-11.5 / 30.8-32.1 | 16.7 / 33.3 | 16.7 / 33.3 |

Record thread -31 % (fight) and -20 % (walk), parse thread (the larger of the two, the render term) -4 to -5 %: the
parse keeps one copy (guest into the ring) and loses the list copy. Fight profile (`sample`, fight window): record-thread
`memmove` 11.8 % -> 2.2 %, parse-thread `memmove` 10.0 % -> 6.2 %, the list copy (`vector::assign`, 2.5 %) gone. Next on
the parse thread: `vtx::tri_list` 7.6-8.4 %, Kelvin's method dispatch about 8 %, texture hashing about 4-6 %.

## ADR 0042 PGO (host proxies, 2026-12-19)

Method: the same lift built twice on Linux arm64 (colima, M1) with GCC 15.2.0 = devkitA64's GCC, the Switch flags for
the lifted C and LTO; A without a profile, B with the training profile (`NGB_PGO_USE` flags). Console layout, sync
pusher, deterministic guest clock, renderer off. The VM has no hardware counters (no PMU), so the A57-like proxy is
Valgrind's cachegrind with an A57-sized cache: L1I 48 KiB 3-way, L1D 32 KiB 2-way, L2 2 MiB 16-way, 64-byte lines,
instrumenting only guest time 240-270 s (1,800 gameplay frames, `NGB_CACHEGRIND_WINDOW`). Whole process (the guest
thread dominates; the audio and I/O threads are included). One run per arm; cachegrind counts are deterministic for
a deterministic run.

| Measure (window 240-270 s) | A: no PGO | B: PGO | Change |
|---|---|---|---|
| Instructions | 34.26 G (19.0 M/frame) | 31.25 G (17.4 M/frame) | **−8.8 %** |
| L1I misses (A57-sized) | 81.5 M (0.24 %) | 60.0 M (0.19 %) | **−26 %** |
| L2 instruction misses | 9.82 M | 9.04 M | −8 % |
| L1D misses | 56.3 M | 55.3 M | −1.8 % |
| Guest-thread CPU, 240-320 s, M1 in the VM (one run, noisy) | 0.939 ms/frame | 0.910 ms/frame | −3.1 % |
| Harness `.text` | 30.8 MB | 34.6 MB | +12 % |

Reading: fewer instructions (hot paths inlined and their blocks laid out straight) and a quarter fewer instruction-cache
misses at the A57's L1I size. On the console the I-cache and iTLB share of lifted time is estimated at 10-15 %
(ADR 0041), which the M1 does not show. Taken together, a gain of several percent of lifted time is plausible (E),
but **the real number is console-only** (CONSOLE_TEST_CHECKLIST.md §11). The gates (guest counters, WAV, frames,
`console_stray`) are in ADR 0042.

### PGO default-on gates, rc8 lift (host, 2026-12-19)

Fresh lift of main `adcc486`'s tools (annotation set ntsc-u-5), fresh training profile (intro 0-120 s + Chapter 1
0-720 s), arms as above (Linux arm64 GCC 15.2.0, Switch flags, LTO; no `-Wlto-type-mismatch` after the rt_gen_bridge
weak-reference fix). Console layout, sync pusher, deterministic guest clock, renderer on lavapipe for the captures.

| Gate | Result |
|---|---|
| Frames, gameplay capture from boot 0-300 s (`--deterministic-capture --frames 60`) | 300 / 300 identical |
| Frames, intro movie 0-56 s (`--frames 6`) | 557 / 557 identical |
| WAV (both captures) | byte-identical |
| Guest counters (perf, play, movie) | 275 / 197 / 196, 0 differ; `console_stray=0` |
| Smoke, PGO arm, 120 s, `--realtime --game-speed auto` | rc 0, 7,182 frames, speed 0.997, 59.8 fps |
| Guest-thread CPU per frame, walk (gameplay 240-320 s), median of 3 interleaved | 0.7415 -> 0.6610 ms (**-10.9 %**) |
| Guest-thread CPU per frame, fight (fight route 300-335 s), median of 3 interleaved | 1.2994 -> 1.1844 ms (**-8.8 %**) |

The CPU numbers are M1 in the colima VM (H). The console gain is not measured (U); CONSOLE_TEST_CHECKLIST §11 has the A/B.
`perf-runs/ab.sh` compares macOS clang harnesses, which cannot use a GCC profile, so the A/B ran on the GCC arms.

## Open items

**G1 (needs the disc, on PC and host):** measured in gameplay since PR #87 (section "G1 from gameplay"): not passed.
Open: the push-buffer parse off the guest thread (PERF-10: implemented behind `NGB_PUSHER=async`, default `sync`; flip the game NRO default after a console run), MMIO at lift time (B1), the lifter items B1-B3/B3a and PGO,
the renderer thread's CPU cost (transform on the GPU), the 2-tick mode (ADR 0004 G1) and the logic/render-list split
inside the lifted tick (needs per-function attribution in a perf build).

**G2 (final build, on the console at stock clocks, once):** the proxy-to-A57 factor (10, E) measured with the same
benches as NROs (`ngb-bench-*.nro`, `ngb-sched.nro`, and an `ngb-rt-bench` NRO, still to be written); `armGetSystemTick`
cost (F4, decides poll 64 vs 256); TLS cost under `-mtp=soft` (ADR 0009 B4); the 4 GB window (BENCH-1); the old G0
criterion (levers 2, 3, 4, 7 ≥ 30 % on the A57); GPU time; then ADR 0004's MVP and stretch tables.

## zpack v2 decode rows (ADR 0034 G4, 2026-12-16, `make -C src/kshim bench SAN= CXXFLAGS='-std=c++17 -O2'`, 64 MiB synthetic)
| Row | P-core MB/s (worst ms) | E-core MB/s (worst ms) | A57 est. MB/s (0.3 x E, proxy) |
|---|---:|---:|---:|
| plain block, variant (v1) | 1166 (0.18) | 506 (0.67) | 152 |
| v2 ref block, base cold | 835 (0.24) | 391 (0.82) | 117 |
| v2 ref block, base cached | 4235 (0.05) | 1994 (0.18) | 598 |
| plain block, base (v1) | 969 (0.22) | 452 (0.71) | 136 |
| v2 dup block | 977 (0.23) | 451 (0.77) | 135 |
