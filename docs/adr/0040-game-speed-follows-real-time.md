# ADR 0040: Game speed follows real time (the title's own tick count, driven by the wall clock)

- Status: Accepted (2026-12-18, standing policy)
- Date: 2026-12-18
- Deciders: founder (accepts); proposed by perf-engineer
- Amends: [ADR 0031](0031-frame-pacing-and-input-latency.md) (the 30 lock now runs the title's 2-tick mode; PACE-Q1),
  [ADR 0004](0004-performance-strategy.md) (the MVP "30 fps full speed" is now forced, not hoped for)

## Context

rc4 on the console (first mission, 835 s; [FRAME_PACING.md §5](../perf/FRAME_PACING.md)): the presenter held 60 Hz while
the game flipped about 31 times a second, and the founder saw slow motion. The guest's clock is simulated: time advances
with guest work and idle jumps (ADR 0014), and the real-time anchor (ADR 0031) only holds back a guest that runs
**ahead** of 60 Hz. A guest that needs 32 ms of wall time for a frame still sees one 16.7 ms vblank per frame. The title
steps its logic in fixed 1/60 s ticks, a fixed number per frame
([TIMING_AND_THREADS.md §1](../architecture/TIMING_AND_THREADS.md), "Frame clock"; behaviour notes from ngbrecomp
docs/TECHNICAL.md "Keep 60 FPS", pinned there). The result is slow motion: rc4 ran at about 0.52 of real speed. Its
slowest scenes ran at about 5 frames a second, which is 0.08 of real speed.

Options:
1. **Deliver vblanks, timers and time queries on the wall clock** by advancing the simulated clock to the wall clock and
   dropping missed vblanks. Rejected as the fix for speed: the title does not count elapsed vblanks. It runs its tick
   count per frame, so it would see 30 vblanks a second and still run 30 ticks. The cost would be determinism (the
   harness and replays) and every in-guest timer jumping.
2. **Scale guest time** (ADR 0031 option 2). Rejected for the same reason: one tick per frame is one tick per frame.
3. **Drive the title's own tick count from the wall clock.** The title already has the mechanism: a few scenes ask for
   two ticks a frame with presentation interval two (its own 30 fps at full speed). The count the next frame runs, the
   count the current frame runs and the interval it asks for (4 = ONE_OR_IMMEDIATE, 5 = TWO_OR_IMMEDIATE, 7 = none) are
   game variables. Chosen.

## Decision

`ngb::rt::GameSpeed` ([src/recomp_rt/game_speed.hpp](../../src/recomp_rt/game_speed.hpp)) runs once per guest vblank on
the guest thread, between the title's frames. It is our own code and reads and writes those three variables (RECOMP-3:
no lifted code is edited or committed). Their addresses are title data, so they live only in the local annotation set
(`data.json` names `game_ticks_next_frame`, `game_ticks_this_frame`, `game_present_request`), which reaches the runtime
through `ngb_rt_data_va` as the movie kernels' data does (ADR 0037). The repository holds the mechanism and synthetic
tests only. Without the names the controller stays off and logs why.

- **Measures.** At each guest flip it records the ticks the frame ran and the frame's busy wall time: flip-to-flip wall
  time minus the real-time anchor's slack, so a frame held to two vblanks still shows how much of them it used.
- **Auto** (default, frame rate "60"). The tick count follows the wall clock through a time debt. Each frame adds its
  flip-to-flip wall time in periods (at most `max_ticks` = 4: a load is not caught up) and subtracts the ticks it ran.
  The next frame runs its expected periods plus whatever debt is beyond one tick, rounded, never more than 4. The
  expected periods are 1 at the 60 cadence and a smoothed average at the 30 cadence, so a flip seen a vblank early or
  late does not make 1-3-1-3 ticks. So 2.5-period frames run 2 and 3 ticks in turn, a 5 fps scene runs 4 (0.35 of real
  speed instead of 0.08: below 15 frames a second the game slows down, with no spiral), and game time stays within about
  a tick of the wall clock. The cadence is chosen from the frame's busy time:
  - interval two (exact 30 Hz) after 2 frames in a row between 1.15 and 1.9 periods;
  - interval one again after 2 frames over 2.05 periods (interval two would hold them to a third vblank: on the harness,
    38 ms frames ran 20 a second under interval two and 25 under interval one, at the same 100 % speed);
  - interval one again after 45 frames under 0.85 of a period.
- **Lock30** (frame rate "30 (full speed)", fps_mode `30_2tick`, the Performance preset): always interval two (frames
  slower than 33.3 ms then wait for the third vblank, as any 30 lock does), with the tick count following the wall clock
  as above (2 when the frame is held 33.3 ms). The display holds each frame two
  vblanks (swap interval 2, as before).
- **The title's own requests win.** If the title sets a higher count itself (a 2-tick scene), the controller never runs
  fewer. The title only ever asks for 1 or 2; a larger value it writes back is one of ours it saved, not a request.
  The title consumes the interval request each frame, so the controller asks again every frame while it wants two.
- **Measure / Off.** Measure is the counters only: the game NRO always counts, so the overlay and diag show game speed
  even with the controller off. Off means nothing is read or written: the host harness and every replay and test stay
  bit-for-bit deterministic unless a run asks (`--game-speed`).
- **Visible.** Game speed = ticks per wall second / 60. It appears in four places:
  - the HUD's first line ("game 30.0 fps  100% speed"); the verdict is Over under 95 %;
  - `GUEST_STATS` `speed_pct` / `ticks_per_frame` every 10 s;
  - `GAME_SPEED` (10 s windows of ticks per second, the worst ones) in every diag block;
  - `scripts/diag-summary`.

Harness A/B: `tools/host-boot --realtime --throttle-flip-ms N --game-speed off|measure|auto|lock30`. `--throttle-flip-ms`
sleeps N ms on the guest thread per flip, which stands in for the console's longer frames. The numbers are in
[FRAME_PACING.md §6](../perf/FRAME_PACING.md).

## Consequences

- Good: the game keeps real time down to 15 frames a second, using its own mechanism (its 2-tick scenes are the same
  code path). This is the ADR 0004 MVP ("30 fps full speed") without hooking lifted code.
- Good: audio (ADR 0039) and the guest's own time stay one time base. The VP follows the wall clock and the title's
  ticks now do too.
- Bad: at 3-4 ticks a frame, motion is steppier (15-20 shown frames a second of real-time motion). That is the honest
  trade at that cost, and the guest CPU work (ADR 0030) is what removes it.
- Bad: each tick costs CPU, so a frame of 2 ticks costs more than a frame of 1. The busy-time measurement sees this and
  the cap stops a spiral. Logic cost per tick is still to be measured on the console (`GUEST_STATS` `cpu_pct_guest`
  against `ticks_per_frame`).
- Risk (unverified beyond the host harness): ticks above 2 per frame are a count the title never asks for itself. The
  harness run below exercised 2-4 without a failure, but scenes such as cutscenes timed by event, physics at 3-4 steps a
  frame, and input sampled once per frame for several ticks need the console run (CONSOLE_TEST_CHECKLIST §12).
- The names are for the founder's copy (the annotation set of the targeted build). A different build of the title
  needs its own entries; until then the feature is simply off.
