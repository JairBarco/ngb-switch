# Frame pacing, input latency, thermals and battery

Design and decisions: [ADR 0031](../adr/0031-frame-pacing-and-input-latency.md). Code: `src/present/frame_pacing.*`
(swap-interval selection, `PresentPacer`, `FrameTimeStats`, `WorkMeter`), `src/glue/vblank*` (real-time anchor and the
pre-vblank hook), `src/platform/input_pump.*` (late input), `src/switch/boot/main.cpp` (wiring), backends in
`src/switch/present{,_vk}/`. Number labels as in [PERFORMANCE.md](../architecture/PERFORMANCE.md): **(H)** host
measurement, **(E)** estimate, **(U)** unverified.

## 1. How a frame is paced on the console

| Step | 60 fps | 30 lock |
|---|---|---|
| Guest vblank (game logic clock) | 60 Hz, anchored to the wall clock | 60 Hz, unchanged |
| Pad sampled | right before each guest vblank | right before each guest vblank |
| Presenter starts a frame | after every display vsync (vsync lock) | after every second display vsync |
| Frame shown | newest finished guest frame | newest finished guest frame (every second one) |
| FIFO swap interval | 1 | 2: the display holds each frame two vblanks |
| Frames queued in FIFO | 1 in steady state with the vsync lock (a late frame can make it 2 for a moment); 2 without the vsync event | same |

Milestones in `boot-ui.log`: `PACING` (fps, label, swap interval, `hold=display|software`, `vsync_lock`), `VSYNC_EVENT`,
`WORK_METER` (which counters read), and `PACING_STATS` every 10 s (mean, standard deviation, P99, max, late and early
presents, the interval histogram in vblanks, guest vblanks, re-anchors, time the guest waited for the wall clock, where the
pad was sampled).

## 2. Host measurements (H)

The game's host harness (`tools/host-boot`) runs the guest on the simulated clock and has no presenter, so it cannot
measure input-to-present. What it does show (local lift copy, fresh root, 20 s guest time): `vblanks=1200 flips=1186` in
**2.8 s of wall time**, i.e. on a fast host the guest runs about 7x faster than real time when nothing anchors it. The
real-time anchor (ADR 0031 decision 3) is what keeps the console's guest at 60 Hz once it is fast enough.

Latency and jitter come from the **host pacing harness** (`make -C src/present harness`,
`src/present/build/pace_harness [seconds]`): real host threads and clock, the real `RealtimeAnchor`, `InputPump`,
`XboxPadBridge` and `PresentPacer`, a model of Horizon's FIFO queue (3 images: one on screen, at most 2 queued, swap
interval N, 60 Hz vsync from a host timer), fixed synthetic work (guest 6 ms, render 5 ms, compose 1 ms per frame) and
an arbitrary phase between the guest's vblank and the display's vsync. Input: a button toggles every 180-260 ms; latency
= from the toggle to the first displayed frame whose guest tick read the new state, in 16.67 ms display frames.

Run 2026-12-16 on an Apple M1 (8 cores) shared with other jobs (load average 17), 20 s per case, about 90 input events
per case (`src/present/build/pace_harness 20`). Latency in display frames (16.67 ms); present intervals in ms.

| fps | Pad sampled | Presenter | Latency mean | P95 | max | Present mean | **SD (jitter)** | P99 | Repeats | Max queued |
|---|---|---|---|---|---|---|---|---|---|---|
| 60 | guest vblank | **vsync lock (as built)** | **3.16** | 4.13 | 4.43 | 16.675 | **3.68** | 25.3 | 99 / 1200 | 2 |
| 60 | guest vblank | FIFO block (no vsync event) | 4.84 | 5.49 | 5.58 | 16.685 | 3.71 | 24.5 | 252 / 1200 | 2 |
| 60 | per present (before) | FIFO block (before) | 5.35 | 5.90 | 6.77 | 16.681 | 4.03 | 24.8 | 115 / 1200 | 2 |
| 30 lock | guest vblank | **vsync lock (as built)** | **4.88** | 6.11 | 6.33 | 33.266 | **3.32** | 40.9 | 0 / 600 | 2 |
| 30 lock | guest vblank | FIFO block (no vsync event) | 8.36 | 9.18 | 9.35 | 33.306 | 4.52 | 44.4 | 4 / 600 | 2 |
| 30 lock | per present (before) | FIFO block (before) | 9.05 | 11.41 | 11.66 | 33.305 | 4.78 | 45.0 | 5 / 600 | 2 |

Guest re-anchors were 0 in every case (the guest kept up with real time). The work stand-ins are timed waits, so on a
loaded host each one also carries a wake-up delay. An earlier 4 s-per-case run with busy-loop work gave the same order:
2.36 / 4.35 / 5.07 frames at 60 and 3.04 / 8.16 / 8.76 at the 30 lock (rows in the order above); not the reference.

Reading:
- **Latency.** Sampling at the guest vblank removes the wait for the next presenter pass (up to one presented frame);
  the vsync lock removes the frame that otherwise always waits in the FIFO queue. At the 30 lock both matter twice as
  much, since a presented frame lasts two vblanks.
- **Jitter.** `sd_ms` is the standard deviation of the presenter's present-to-present intervals on this host. With FIFO
  the display shows frames at exact vblank multiples whatever this number is; on the host it is set by macOS timer
  wake-ups under load (load average in the run's header line), not by the pacer. The console figure comes from `PACING_STATS` (checklist 12).
- **Repeats** are display vsyncs that re-showed the previous guest frame because the next one was not finished: the beat
  between two 60 Hz clocks with an arbitrary phase (PACE-Q3).

## 3. Thermal and battery notes: what to check on the console

The 30 lock exists partly for battery and heat: the GPU composes and scans out half as many frames, but the guest and the
render thread still run at 60 (no CPU saving, ADR 0031 decision 1). Nothing here is measured yet; every line is a check.

- **What to log.** Handheld, battery only, brightness fixed at 50 %, Wi-Fi off, a 30-minute soak per case: Balanced at 60
  and Performance (30 lock), on Erista (heats sooner) and on Mariko if available. Per case: battery % at start and end
  (drain per hour), `PACING_STATS` every 10 s (late presents and re-anchors must stay near 0), and the SoC and skin
  temperatures if the founder has a tool that shows them (for example a system overlay; homebrew only, no console
  modification instructions here).
- **What would be a problem.** Rising `late` or `reanchors` over the soak (throttling: the guest falls behind real time);
  a docked run that is fine while the same profile handheld is not (GPU clock 768 vs 307.2/460.8 MHz, ADR 0030 item 19);
  battery drain at the 30 lock no better than at 60 (would mean the CPU, not the GPU, dominates power).
- **What the build does about it.** Nothing automatic: no setting changes because of temperature or battery (ADR 0030
  rule 3, ADR 0004 Q3). The player picks the preset; the frame-time readout shows CPU and GPU work so the choice is informed.
- **Docked.** The dock powers the console; check only that a 30-minute docked soak at Quality shows no late presents
  growing over time (the fan curve keeps up).

## 4. Q-05 audit: the fps lock end to end, on synthetic timings

Test: `tests/present/test_render_pacing.cpp` (`make -C src/present test`). The real `PresentPacer` (swap interval, vsync
lock, late frames) drives a model of the console's FIFO swapchain (60 Hz vsync with an arbitrary phase, swap interval N,
three images: one on screen, at most two queued, `present` blocks when two are queued), and the frame-time readout
(`FrameHud`) takes its samples from the pacer as `src/switch/boot/main.cpp` now does. Synthetic numbers (H, model), not a
console measurement; the console figures come from `PACING_STATS` (checklist 12).

| Case | Result |
|---|---|
| 60, vsync lock, 9 ms of work, 600 frames | 600 presents, 600 flips, every flip exactly one vblank after the last, 0 late, 0 early, at most one frame queued, mean 16.667 ms, SD under 0.001 ms |
| 30 lock, vsync lock, 14 ms of work | 600 flips, every gap exactly 2 vblanks (never closer: no frame is shown twice within a hold), mean 33.333 ms, at most one frame queued |
| Any vsync phase (0, 1, 8.3, 16 ms) at 60, 30 and 30-2tick | the cadence is the swap interval, no late frames |
| One frame in 50 takes 21 ms at 60 | all 500 shown (none dropped), exactly 10 late, each recovers on the next frame |
| One frame in 40 takes 36 ms at the 30 lock | 400 of 400 shown, exactly 10 late (a 3-vblank interval), no flip sooner than 2 vblanks, at most one frame queued |
| No vsync event (FIFO block) at 60 and 30 | flips still exactly N vblanks apart; the queue runs two deep (one more frame of latency, the section 2 figures) |
| GPU-bound 60 (21 ms every frame) | readout 21.0 ms, verdict Over, queue never beyond its two slots, nothing dropped |

**Tearing.** The presenter always uses FIFO (`VK_PRESENT_MODE_FIFO_KHR`, `src/switch/present_vk/vk_backend.cpp`) and the
framebuffer path blocks on the display's vsync, so a frame changes only on a vblank; the model flips only on vblanks by
construction. The profile key `vsync` (off may tear) is stored and shown but not honoured: nothing selects IMMEDIATE
(ADR 0031 decision 2).

**Defect found and fixed.** After a late frame the vsync lock restarted the count and started the next frame **at once**
on the stale vsync signal (the event is auto-clearing, so a vsync that passed while the presenter was busy wakes it
immediately, at no vsync). At the 30 lock that second frame was presented about 14 ms after the late one, waited a whole
hold behind it in the FIFO, and because the presenter then ran at the display's rate the queue stayed two deep: two
vblanks (33 ms) of extra input latency for good, until the next hiccup. `PresentPacer::on_vsync` now returns false on a
gap at the 30 lock and lets the next real vsync restart the count. At 60 the catch-up frame still starts at once (waiting
would drop a run that just misses 60 to 30 fps) and one vblank of queue stays after a late frame; the model shows it
(`max_queued <= 2`), the fix for that would trade fps for latency, so it is left as designed. Console check: `PACING_STATS`
`vblanks_` histogram at the 30 lock after a heavy scene; the 3-vblank bucket must not be followed by a run of 1-vblank
intervals.

**Frame-time readout.** It used to time loop passes with its own clock, including passes that did not present (dropped
frame, mode change) and with the sample taken at the top of the loop rather than at the present. It now takes the pacer's
present-to-present interval (`PresentPacer::take_interval_ms`, one sample per present, none for the first present of a
cadence), the same number `PACING_STATS` counts. The test shows the HUD's mean, maximum and P99 over a window equal
`FrameTimeStats`' (to 1e-9), the verdict follows the profile's fps target (Ok at a steady 30 lock against the 33.3 ms
budget, Over if it were judged against 16.7), and that each preset maps to its lock (Performance: swap interval 2, the rest 1,
guest vblank always 60). The presenter-side numbers on the console still need the checklist 12 run.

## 5. rc4 on the console: who waits on what (2026-12-18)

Founder's run (rc4 `b71a43e`, handheld, stock clocks, Chapter 1, 835 s; logs local). Presenter: 48,600 frames, mean
17.15 ms ("60 fps" on the readout). Game: **25,791 guest flips, about 31 a second**, with 10 s windows from 60 (menus,
movies) down to **5 flips a second** (t = 550-700 s; worst windows from the TICK lines: 0.1, 4.6, 4.7, 5.0, 5.3, 5.5).
The readout measured the presenter, not the game, hence "60 fps that does not feel like 60".

| Counter (835 s) | What it is | Reading |
|---|---|---|
| `waited_ms=100388` | the guest's vblank sleeping until the wall clock reaches the guest time it is due at (`RealtimeAnchor`): the guest was **ahead** of 60 Hz | All of it accrued in the menus, intro and movies (the guest at 60/s, about 9 ms per vblank), **none in the mission** (the counter is flat from 540 s on). Pacing doing its job, not lost speed. The guest's whole host thread sleeps there, so in a loading screen that runs ahead it also holds back the loader's threads (for the loading owner). |
| `reanchors=4277` | the guest's vblank came more than two periods late against the wall clock; the anchor drops the debt | In the mission about one per two guest vblanks: the guest needs about 32 ms of wall time for a 16.7 ms tick. Each one is a frame of **slow motion**: the guest's clock is simulated (time advances with guest work and idle jumps, `Scheduler`), so the title sees one vblank per frame and runs its fixed 1/60 s tick (TIMING_AND_THREADS.md section 1): the game ran at about 31/60 = 0.52 of real speed, not at 31 fps of full-speed play (ADR 0004, Speed). |
| `flip_timeouts=581`, `taken 22,633 of 25,805` | the guest (sync pusher) blocks at every flip until the render thread has drawn that frame (`PgraphTap::wait_flip`, limit 50 ms); the presenter shows the newest finished frame | 581 flips waited the full 50 ms (at least 29 s of the guest blocked on the render thread, most in the 5 fps stretch); the rest of the flip wait time was not counted in rc4. 3,172 guest frames were never shown (two finished within one display frame). |
| `late=254 early=307` | presenter intervals off the 16.7 ms grid | the presenter itself held its cadence (p99 16.8-17.0 ms outside hitches). |

Answers to the questions asked: the guest does **not** wait for presenter pickup (the presenter only reads the newest
finished frame) nor for the real-time anchor in gameplay; it **does** wait for the render thread at every flip (sync
pusher, the ADR 0033 default) and, when the ring fills, for ring space; that wait is the one rc4 could not size. The
async pusher (ADR 0033) moves both waits (and the push-buffer parse) off the guest thread. `THREAD_CORES guest=0
render=1 presenter=2`: Horizon's system services run on core 3; cores 0-2 belong to the application, so core 0 is not
shared with the OS (unverified beyond the documented core split, switchbrew "Threads"); the guest thread runs at
priority 0x2C, the render thread and the pusher on core 1, audio and the I/O worker on core 2 below the presenter.

**Made visible (rc5).** `GUEST_STATS` in `boot-ui.log` after each `PACING_STATS`: the game's flips per wall second and
frame time over the same 10 s, the wall time the guest waited at flips (`flip_wait_ms`) and on a full ring
(`full_wait_ms`), vblank waits, re-anchors, and the CPU share of the guest, render and presenter threads. The diag log
gets `GUEST_FPS` (10 s windows by flips per second, idle windows apart, the six worst) and `WAITS` (cumulative) in every
block, and `RENDERER_STATS` gains `flip_wait_ms`, `full_wait_ms`, `render_busy_ms`, `render_cpu_ms` (0 on the Switch:
newlib has no thread CPU clock). `scripts/diag-summary` prints the game's rate and, for older logs, rebuilds the
timeline from the TICK lines. The frame-time readout's first line is now **"game N fps M ms"** (the guest's flips over
the last second) above **"display ..."** (the presenter), and the verdict and the Enhanced gate judge the game's rate
against the profile's budget.

## 6. Game speed on the host harness (ADR 0040, 2026-12-18)

Method: `tools/host-boot --realtime` (the game NRO's real-time vblank), the Chapter 1 input script (menus, a cutscene,
then walking from about 240 s of guest time), console memory layout, renderer off. `--throttle-flip-ms 30` sleeps 30 ms
on the guest thread for every guest flip, a stand-in for the console's longer frames: with it the harness makes 25-26
frames a second, close to rc4's 31. Game speed = the title's logic ticks per wall second / 60, counted from the variable
the title records each frame. The table gives 10 s windows: the Chapter 1 window (guest 240-330 s) and, in brackets, the
range over the whole run. Apple M1, other agents' jobs running alongside. These are host numbers, unconfirmed on the
console.

| Run | Frames per second | Game speed | Ticks per frame |
|---|---|---|---|
| Throttled 30 ms, controller off (measure) | 26.0 | **0.433** (0.26-0.45 over the run) | 1 |
| Throttled 30 ms, Auto | 23.2 (20.5-26.6 over the run) | **1.000** | 2 or 3 (9,627 and 7,275 of 17,532 frames) |
| Throttled 15 ms (about 22 ms frames), Auto | 30.0, exact (interval two) | **1.000** | 2 (9,879 of 9,898) |
| No throttle, Auto | 60.0 | **1.000** | 1 (19,773 of 19,781) |
| No throttle, Lock30 ("30 (full speed)") | 30.0, exact | **1.001** | 2 (8,984 of 8,996) |

Before: the slower the frames, the slower the game (0.43 here; 0.52 on rc4). After: real time at every frame rate the
controller can cover. The interval request matters for cadence only. Without asking again every frame the title ignored
it (Lock30 ran at 60). With 38 ms frames, interval two held frames to the third vblank, 20 frames a second against 25
with interval one at the same speed, so Auto asks for interval two only where frames fit 33.3 ms. Guest-visible state:
the title's own 2-tick scene (a cutscene) is kept (`title_requests`), and nothing else differs. Regression check:
the stability suite's `chapter1-game-speed` scene (real-time, 30 ms throttle, Auto) fails under 98 %.

## 7. Console checks

[CONSOLE_TEST_CHECKLIST.md section 12](../CONSOLE_TEST_CHECKLIST.md): which fallbacks the console takes (vsync event,
thread ticks, GPU load), `PACING_STATS` at 60 and at the 30 lock docked and handheld, the Enhanced gate opening, input
latency with a high-speed camera, and the soak above.

## 8. rc6 pacing review (2026-12-18)

What was checked, against ADR 0031 and ADR 0040:

- **30 is exact when the game cannot make 60.** ADR 0040 asks the title for interval two only where frames fit 33.3 ms,
  and the display holds each frame two vblanks (FIFO swap interval 2, vsync lock on every second vsync). Nothing to change.
- **Game logic stays correct on a 60 Hz output.** The guest's vblank is 60 Hz of wall time (real-time anchor) and its
  clock is simulated; the presenter only reads the newest finished frame. Nothing in pacing touches guest time.
- **Overlap of guest, render thread and GPU.** Two waits serialised them: the guest's flip wait (sync pusher) and the
  render thread's wait for the previous submit inside the flip. rc6 removes both from the default: async pusher
  (ASYNC-2, #208) and three submit contexts (N-2 wait, #209). Host: guest flip wait 0.916 → 0.726 ms per flip in sync;
  in async the guest no longer waits at flips.
- **60 without judder when the guest makes it: a gap.** The guest's vblank phase against the display's vsync is
  arbitrary. When frames become ready close to the vsync the presenter wakes on, timing noise alternates "just made it"
  and "just missed": a repeated frame followed by a skipped one, which is judder although every guest frame was made
  (rc4: 3,172 guest frames never shown). A phase lock (`present::PhaseLock`, opt-in `NGB_PACE_PHASE_LOCK=1`) measures each
  presented frame's slack before its vsync and nudges the anchor's phase (at most 0.5 ms per frame) toward 8 ms of slack.
  Only the wall time at which the guest's vblank sleep ends changes; guest time and vblank counts do not. With a guest
  that cannot keep up the anchor never waits and the lock does nothing.

Evidence, host pacing harness (`src/present/build/pace_harness 12 x`, M1 under load, 12 s per case, guest 6 ms and
render 5 ± 2 ms per frame, the 30 lock with the title's 2-tick flips). Repeats are frames shown twice, drops guest frames never shown,
latency in display frames:

| fps | guest phase (ms) | repeats / drops, lock off | repeats / drops, lock on | latency mean off → on |
|---|---|---|---|---|
| 60 | 0 | 190 / 158 | 33 / 30 | 2.62 → 2.66 |
| 60 | 2 | 4 / 1 | 8 / 3 | 2.63 → 2.72 |
| 60 | 5 | 27 / 23 | 6 / 5 | 2.81 → 2.63 |
| 60 | 9 | 116 / 95 | 5 / 1 | 2.55 → 2.65 |
| 60 | 13 | 81 / 65 | 9 / 4 | 2.54 → 2.68 |
| 30 lock | 0 | 32 / 29 | 9 / 3 | 4.20 → 3.10 |
| 30 lock | 2 | 6 / 2 | 12 / 5 | 3.93 → 3.31 |
| 30 lock | 5 | 1 / 0 | 6 / 4 | 3.79 → 3.10 |
| 30 lock | 9 | 1 / 0 | 7 / 6 | 3.88 → 3.05 |
| 30 lock | 13 | 1 / 0 | 2 / 1 | 3.44 → 3.12 |

Reading: at 60 the lock cuts repeats from 418 to 61 over the five phases (−85 %) at about the same latency. At the 30 lock
it cuts latency by 0.3-1.1 frames; repeats there are low either way (41 vs 36). A 4 ms target did not help (60: 385 vs 424
repeats), so the target is 8 ms. The host's timer noise is several ms, larger than the console's (U), so these
numbers show the direction, not the console's size.
Status: **off by default** (it changes when frames reach the display). It is on the list for the supervisor's
decision and the console A/B (CONSOLE_TEST_CHECKLIST section 12): `NGB_PACE_PHASE_LOCK=1` in `ngb-env.txt`. The
`PACING_STATS` line then adds `phase_lock=1 locked= slack_ms= nudge_ms=`. Compare `vblanks_1..6`, the `late=` count and
the feel at 60 with and without it.

## 9. Grace window (rc11 feature round, 2026-12-22)

With the vsync lock the presenter wakes on a display vsync and shows the newest finished game frame. A frame that
finishes a little after the wake waits a whole cadence while the previous one is shown again: one repeat, the hiccup of
a tiny overrun. `present::GraceWindow` (opt-in, `NGB_PACE_GRACE_MS=1..8` in `ngb-env.txt`; 0, unset or not a number =
off; larger values clamp to 8) lets the presenter wait up to that many ms after the wake for the frame and present it for
the same vblank (FIFO shows a frame queued before the next vblank at it).

- Armed only after two cycles in a row with a fresh frame, so a game at half the present rate never waits; a wait that
  ends without a frame disarms it until the game is back on the cadence. A parked game (the menu is open), a boot
  without a game frame yet, a vsync timeout or a lost vsync lock never wait.
- Guest time, the swap interval, `FrameTimeStats` and the hitch counters are untouched. Off, the loop is as before.
- Risk (why it is opt-in): the present starts up to the grace later, so composition plus the present call must fit in
  the rest of the vblank. If they do not, the frame slips a vblank anyway (`vblanks_1..6`, `late=`).
- Diag: `PACE_GRACE ms=` once at start and, on each `PACING_STATS` line, `grace_ms= grace_hits_s= grace_hits=
  grace_misses= grace_waits=` (hits per second since the previous line; totals; waits = hits + misses).
- Tests: `tests/present/test_frame_pacing.cpp` (clamp, arming, hit, miss and a 60 Hz loop model: every 10th frame 3 ms
  late gives 60 repeats in 600 cycles off, 0 with a 4 ms grace).

## Following the game's cadence (rc12, opt-in)

`NGB_PACE_FOLLOW=1` in `ngb-env.txt`. With a 60 fps target the presenter shows a frame on every vblank, while in heavy
scenes the game itself runs at 30 (two ticks a frame). Its flips do not land on a fixed display vblank, so a frame stays
on screen for one, two or three vblanks. The rc11b console log (diag-007) has 85 % of the level's game frames at the 30
cadence under a 60 target.

`present::CadenceFollow` (`src/present/cadence_follow.hpp`) counts the game's flips per second as the presenter sees
them and switches the presenter to swap interval two while the game holds 24-36 flips a second for two one-second
windows, and back to one after a window at 50 or more. Changes are at least 3 s apart. A return to 30 within 10 s of
leaving it doubles the windows the next step to 60 needs (up to 16), so a scene at the edge settles at 30. Windows
outside both bands (loading, pause, stalls) decide nothing. A 30 fps profile, an open menu and a parked guest keep the
profile's interval. The game's own speed control (ADR 0040) is not touched.

Diag: `PACE_FOLLOW interval= game_fps= changes= bounces= need_one_windows=` at each change; `PACING` shows the label
`30 (following the game)`.

Off by default. It is not tested on the console and the host harness has no presenter, so there are no numbers yet. The
open risk: at interval two a frame that misses its vblank waits two vblanks instead of one (66.7 ms on screen for the
previous one), so the mode can be worse where the game's flips drift against the display. The console A/B to run:
the same route with it off and on, comparing `UNDER30` (`m1j_pct`, `judder_pm`), `GFRAME_VBL` and `PACING_STATS
vblanks_1..6`. With `NGB_PACE_PHASE_LOCK=1` or `NGB_PACE_GRACE_MS` as a second pair if the first shows late frames.

## One presentation scheduler (rc12 design, core only)

`present::PresentScheduler` (`src/present/present_scheduler.hpp`) is the decision logic for RC12-SPEC 6.1 as one pure
unit: one call per display vsync, one decision (skip, present new, present repeat, or "you may wait up to the grace").
It is **not wired into the console loop yet**; this section is the design the wiring follows.

What moves into it:

| Today, in the loop | In the scheduler |
| --- | --- |
| `PresentPacer::on_vsync` counts every N-th vsync on a fixed grid | the slot grid, which at 30 moves to the game's flips (re-phase) |
| `frames.take_gpu` takes whatever is newest; nobody counts repeats | newest frame only; `unique`, `repeats`, `dropped`, `held[1..5]`, `repeat_run_max` |
| `CadenceFollow` (NGB_PACE_FOLLOW) | owned by the scheduler |
| `GraceWindow` (NGB_PACE_GRACE_MS) | `Wait` decision with a bounded grace, armed only while the cadence holds |
| `PhaseLock` steers the guest vblank from `ready_ns` | `lead_ns()`: the smoothed ready-to-shown time it steers by |

Rules:

- The display's vsync count is the only presentation clock. The scheduler never sleeps and never adds a host wait to
  the vsync wake; the only wait it can ask for is the grace, bounded and optional. The guest's vblank stays a separate
  clock that is steered towards the display's (PhaseLock), never waited for in series with it.
- At the 30 cadence a slot with no new frame is given up at the next vsync that has one, and the grid moves there. One
  frame is on screen for three vsyncs; after that frames arrive about one vsync before their slot, so timing noise no
  longer crosses the slot. At most one re-phase per 8 slots.
- A repeat is never progress: a stall shows as `repeats` and `repeat_run_max`, not as frames.

Host model (synthetic streams, `tests/present/test_present_scheduler.cpp`; measured on the Mac, not on a console):

- 30 flips a second with +-3 ms of noise, 60 s, at 13 phases of the grid: the fixed grid drops 138-276 of 1797 frames
  and holds as many for four vsyncs at 3 of the 13 phases. The scheduler shows at least 1792 of them for exactly two
  vsyncs at every phase, with at most 2 re-phases and 1 dropped frame.
- 60 target, the game at 30 for 40 s with flips straddling the vsync: presenting on every vsync gives 184 three-vsync
  holds (and as many one-vsync frames); the scheduler gives 9, all in the hand-over seconds, and drops 31 frames while
  the game is back at 60 before the follower lets go.

Console wiring: done behind `NGB_PRESENT_SCHED=1` (off by default; compiled by CI only, never run on a console). With
it on, `NGB_PACE_FOLLOW` is ignored and `NGB_PACE_GRACE_MS` sets the scheduler's grace. Each diag block has

`PRESENT_SCHED interval= vsyncs= presents= unique= repeats= dropped= sched_held=a,b,c,d,e wall_held=a,b,c,d,e rephases=
cadence_changes= grace=hits/offers repeat_run_max= denied= present_ms_avg= present_ms_max=`

- `sched_held`: new frames by the vsync wakes the frame before them stayed (1, 2, 3, 4, 5 or more), as the scheduler
  counted them.
- `wall_held`: the same from the wall clock when the present call returned.
- The two agree when the display shows each present at the next vblank. `wall_held` shifted towards longer holds than
  `sched_held`, or `present_ms_max` near or over one vblank (16.7 ms), means the display queue holds frames: the answer
  to the open question below.
- `denied`: presents where the scheduler allowed a new frame and none could be taken (the flip was counted before the
  frame was finished). It should stay near zero.
- Known gap: frames the renderer replaced before the presenter took one are not in `dropped` on the console (the loop
  sees the guest's flip count and "a frame is waiting", not each finished frame).

The plan it followed:

1. Each vsync wake: `d = sched.on_vsync(now, frames.flips_done(), frames.newest_ready_ns())`.
2. `Skip`: back to the vsync wait (replaces the pacer's N-th vsync count; the swap interval stays 1 on the display).
3. `Wait`: the existing grace wait, then `after_grace`.
4. `Present`: `take_gpu` only when `d.fresh`; compose and present.
5. `PRESENTS` diag from `sched.stats()`; `PhaseLock` fed from `lead_ns()`.
6. `reset()` on menu open, park, profile or backend change.

Open points: the scheduler presents on single vsyncs at interval two (a re-phase needs it), so the display must stay at
swap interval 1 and the loop must skip the present on `Skip`; whether NXVK's FIFO queue then holds a frame exactly two
vsyncs needs the console. Recorded console flip times are local, game-derived data and cannot be test inputs in the
repository; `scripts/vsync-model` remains the tool for local logs.
