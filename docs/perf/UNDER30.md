# UNDER30: game frames that miss 30 fps, per scene class

Status: in the console diag from this PR on (rc11 lane, founder goal "0 % of gameplay windows under 30 fps"). Code:
[`src/gfx/under30.hpp`](../../src/gfx/under30.hpp), fed by `PgraphTap::wait_flip` (`src/pgraph/pgraph_tap.cpp`);
offline: [`scripts/under30-from-fliplog`](../../scripts/under30-from-fliplog); summary: `scripts/diag-summary`.

## Lines

Every periodic diag block (60 s) and the exit block print six lines after `GFRAME_VBL`, cumulative since boot:

```
UNDER30 cls=gameplay frames=<n> m1_pct=<x> p95_ms=<x> p99_ms=<x> win_under=<n> win=<n> judder_pm=<x> judder=<n> min=<x> gaps=<n> level=<lv>
UNDER30 cls=fight frames=0 class=n/a why=no_signal
UNDER30 cls=menu ...      (same fields as gameplay)
UNDER30 cls=movie ...
UNDER30 cls=loading ...
UNDER30 cls=all ... gaps=<n> win_mixed=<n> level=<lv>
```

Without the self-profiler ([PROFILER.md](PROFILER.md); off by default in the code) there are no scene classes: the four
profiler classes print `frames=0 class=n/a why=profiler_off` and only `cls=all` has numbers. The scene class is the
profiler's own classification of its sampled scenes, so there is no cheaper signal to keep the class lines on without it.
**Per-class numbers on the console:** turn the profiler on with `profile = true` under `[general]` in `settings.toml`
(test packages from `ngb package` ship it on), or put a file named `profile` next to the NRO. The `cls=all` line is
always there.

The host harness (`tools/host-boot`, with `--frames`) prints the same six lines at exit with the prefix `under30:`, with
numbers on the all line only: it does not feed the profiler's guest-frame histogram (`Profiler::guest_flip`, called by
the console's main loop), so its scenes would all classify as loading. On a
fight input route (the script's file name contains `fight`) the harness reports the route's gameplay frames (all frames
without `--profile`) as `cls=fight`, and the gameplay line says `why=fight_route`; `scripts/under30-from-fliplog
--fight-route` does the same offline.

## Definitions

A **frame** is one interval between two consecutive game frames (guest flips, the frames `GFRAME_VBL` counts), timed
with the same timestamp `GFRAME_VBL` uses. The presenter's 60 Hz frames (`FRAMES`) are not used.

| Field | Meaning |
| --- | --- |
| `frames` | intervals in the class (the first flip and the flip after a gap have none) |
| `m1_pct` (M1) | share of frames whose interval is at most 33.3 ms (strict, 33 333 us) |
| `m1j_pct` (M1j) | the same at 34.0 ms: 33.3 ms plus the 0.7 ms of timer jitter the profiler's `over30` allows (`prof::kBudget30Ms`), so a steady 30 fps scene with timer jitter is 100 %. Both are printed so the threshold is not a matter of opinion |
| `p95_ms`, `p99_ms` | nearest-rank percentiles of the interval from a fixed histogram: bin 0 up to 4 ms, then bins 3 % wide (geometric middle reported, about 1.5 % either way), never above the longest interval |
| `win_under`, `win` (M2) | 10 s windows of frame time (consecutive intervals summed until they reach 10 s) whose average, frames / window time, is under 29.5 fps; and all windows. A window counts for a class only if every frame in it is of that class, so a window that touches loading, menu or movie time never counts for gameplay. Mixed windows count on the all line only (`win_mixed`). The unfinished last window is not counted |
| `judder_pm`, `judder` (M3) | judder pairs per minute of the class's frame time, and the count. An interval's vblanks are `(us + 8333) / 16667` (the `GFRAME_VBL` rule); a pair is a 3-vblank interval next to a 1-vblank one, in either order, each interval in at most one pair (the "n3 with as many n1" of `GFRAME_VBL`, but in sequence, not by totals) |
| `min` | frame time of the class in minutes |
| `gaps` | intervals over 2 s, and the interval that ends a park (in-game menu, HOME): not frames, not window time; they also break a judder pair |
| `level` | seconds of frame time at each STABLE30 level, `level=0:12.3,2:40.0`; `level=-` while no level source exists |

Scene classes come from the profiler: it classifies each scene (10 s, or shorter when a marker closes it) when it closes
and publishes the close (`prof_hooks.hpp` `g_scene_closed`); the frames since the previous close become that class's,
and a window that touched the open scene waits for its class. The close is seen at the next flip, so a frame or two at
a scene boundary can land in the neighbouring class (as for `GPU_PASSES`).

**fight**: no class on the console. Nothing cheap and validated tells a fight from walking: the profiler's classes come from thread
states and render work, and the game's own state is not visible to the runtime. The line stays `class=n/a
why=no_signal` until such a signal exists; fights are inside `gameplay`.

**STABLE30 level**: `ngb::gfx::set_stable30_level(int)` (an atomic int, -1 = no source, default) is the hook for the
lane that owns the level; each frame's interval is added to the level in force when the flip is seen (0..7).

## Cost

Per flip, on the thread that waits for the flip: an atomic load of the scene-close word, one `std::log` for the
histogram bin and a few relaxed atomic adds; no allocation, no lock. Once per scene close: about 250 adds to hand the
open scene to its class. The diag lines are formatted on the main thread once per diag block. It reads timestamps only:
frames and audio are unchanged. There is no switch (always on, always cheap).

## Offline: builds without the line

```
python3 -I scripts/under30-from-fliplog [--column shown_ns] [--json out.json] flip-log.csv
```

reads a harness `--flip-log` CSV (`shown_ns,done_ns,gs_frames,gs_ticks,ticks_now`; the `shown_ns` column by default) and
prints the six `under30:` lines with the same definitions, class all (or per class when the CSV has a `cls` column: a
run of rows of one class is one scene). Note that the flip log times the render thread's finished frames, the diag line
the guest flips: on one run the two differ by the render thread's jitter. `tools/tests/test_under30.py` and
`tests/gfx/test_under30.cpp` run both on one synthetic sequence and expect the same lines.

## Summary and chart data

`scripts/diag-summary` shows an "under 30 fps" block (the last UNDER30 line of each class; also the harness's
`under30:` lines). `--charts-out FILE` writes one row per file and class with numbers (JSON when FILE ends in `.json`,
CSV otherwise: file, build, cls, frames, m1_pct, p95_ms, p99_ms, win_under, win, judder_pm, judder, min, gaps, level,
win_under_pct), the input for charts across builds.

Settings > Lab > Export logs bundles the newest `logs/diag-NNN.txt` (flushed first; `src/platform/log_bundle.hpp`), so
the lines reach us with no extra step; the bundle keeps the newest 256 KiB of the diag, where the latest UNDER30 lines are.
