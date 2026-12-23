# Next: work items after the final rc11

Status: list for "next" (2026-12-22). Each item says what to change, why, and the evidence. Host-model numbers only
unless an item says console. Related notes: [NEXT_PACING_MODEL.md](NEXT_PACING_MODEL.md) (presenter model, grace,
vblank phase).

## 1. Stable 30: undo a step up the ladder that does not pay, with a lockout

Status 2026-12-23: implemented in the controller (hold check every 10 windows, one level back per failed check; step
up at a late share of at most 4 %; GPU spikes pass the gate). See QUALITY_KNOBS.md section 5. The host pair and the
console A/B below are still the proof to collect.

What: in `gfx::Stable30Controller` (`src/gfx/stable30.hpp`), treat a level held after a run of steps down like a step
that must keep earning its place. After N decision windows at a level (N about 10), compare M1 (share of frames within
their 30 fps slot) over those windows with M1 over the windows before the run of steps; if M1 did not improve by a
margin (for example 2 points), step back up one level and lock further steps down out for a while (start 1 min, double
each time in a row, cap 10 min, as the existing revert lockout does). Today the only undo is the check six windows after
the last step down (late share cut by a third, or mean frame time by a tenth); once it passes on noise, a level can stay
for the rest of the run, because a step up needs ten windows in a row with no late frame at all, which the game's own
3-vblank / 1-vblank judder never allows. A related small change: step up on a small late share (for example under 2 %)
instead of none.

Why: Stable 30 is EXPERIMENTAL in the final rc11 because on the host model it lowered the picture for no gain.

Evidence (host model, [QUALITY_KNOBS.md](../perf/QUALITY_KNOBS.md) section 5; one `gameplay-long.txt` run, 262-713 s
of guest time): with the mode on the controller sat at level 4 (render scale 0.667 + FSR1) for 415 of 457 s, with no
step up and no revert, and M1 went from 68.0 % (mode off) to 64.7 % (mode on). The walk window of the same run showed
the same pattern (level 4 from 36 s, M1 67.3 % -> 65.0 %).

Test plan: a `tests/gfx/test_stable30.cpp` case that feeds a CPU-bound / judder frame-time stream after a run of steps
down and expects the level back up within N windows plus the lockout; then the same host pair (mode off / on) on
`gameplay-long.txt`, where the time at level 4 should fall to a few windows. Console answer: the `STABLE30` line
(`time_s=`, `down=`, `up=`, `reverts=`) with `UNDER30` (M1 `m1_pct`, M2 `win_under`, M3 `judder_pm`;
[UNDER30.md](../perf/UNDER30.md)), `GFRAME_VBL`, `FRAMES` and `WORST` from one run on and one off.
