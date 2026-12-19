# Self-profiler (rc5)

A sampling profiler built into the NRO and the host harness, so one console run yields a hot-function list per scene.
Counters and code offsets only: no game data, no names. Names come from a local symbol map when the log is summarised.

## Turn it on
- `[general] profile = true` in `settings.toml` (`profile_hz`, 20 to 2000, default 500), or
- a file named `profile` next to the NRO (its text may say `hz=1000`).
- Host harness: `--profile [hz] [--profile-out file]`.

Off by default in the code; `ngb package --package-dir` ships `profile = true` in the test package's settings.toml
(`--no-profile` turns that off) and the INSTALL/TEST-CHECKLIST texts say so. The console overhead is **not measured yet** (no console run since the profiler existed); do the
10 s off / 10 s on comparison on the first console run and read `PROF_COST` (see Overhead). That is why it is not on by default.

## How the sample is taken
1. **Zone byte** (`src/platform/prof_hooks.hpp`), set by our runtime and never by lifted code: lifted, kernel shim
   (`rt_runtime.cpp`, waits told apart by export name), pusher (`Nv2a::run_pusher`), flip wait and ring wait
   (`PgraphTap`), vblank pacing sleep (`glue/vblank.cpp`). Sched, ISR, DPC, I/O and gamespeed are defined for later.
   The zone belongs to the guest thread: the scheduler saves it at every fiber switch and restores it when the thread
   resumes; a thread switched to starts in lifted code, the dispatcher's own context counts as sched (before rc6 a
   kernel wait left its zone on the next thread, so `PROF` showed no lifted samples at all).
   Render phase byte: parse (`PgraphTap::run`), vertex, state and record (`Kelvin::draw_end`: index and attribute
   setup, then `draw_state` with its combiner and texture-stage lookups, then the renderer call; before rc8 the state
   step counted as vertex), texture, submit and wait (`VkNvRenderer`). A phase is one relaxed store per kernel call, batch or draw.
2. **Program counter**: the sampling thread (core of the presenter, priority 0x2A, above audio; it runs about 10 us per tick)
   pauses the guest thread with `svcSetThreadActivity`, reads its context with `svcGetThreadContext3`, resumes it, and
   stores `pc - module base` (the offset in the NRO's ELF; the crash lines use the same base). The lifted functions are
   host code, so a pc maps to a function through the build's map. Nothing allocates while the target is stopped.
   If the kernel refuses 20 times in a row with no success, it falls back to zones only and `PROF_SRC` says so with the
   result code. The host build does the same with Mach `thread_suspend` and `thread_get_state`.
   Chosen over a per-function entry store in the prelude: no change to the lifted code, no regeneration, and the cost is
   only paid while profiling.
3. The offset is bucketed to 64 bytes (`key=pc64`) in a fixed 4096-slot table per scene; the summary merges buckets into
   functions with the map. If a build supplies a symbol table (`Profiler::set_symbols`) the key is the function start (`key=fn`).

## Output (logs/diag-NNN.txt, at most 64 KiB per run)
```
PROF_CFG v=1 hz=500 scene_ms=10000 top=30 key=pc64 src=pc max_bytes=65536
PROF s=3 t=20 ms=10000 samples=4980 nopc=0 [label=x] cls=gameplay guest=lifted:3012,shim:1500,.. render=parse:..,idle:.. frames=612 frame=33.5/50.0/66.0 gframe=a/b/c over30=n guest_cpu=a/b/c pusher=.. render=.. gpu_wait=.. vblank=..
WORST s=3 r=1 frame=120.0 guest_cpu=.. pusher=.. render=.. gpu_wait=.. vblank=.. why=render
HOT s=3 r=1 id=0x1a2b40 n=812
PROF_CLASS cls=gameplay scenes=n gframes=n gframe=p50/p95/p99 over30=n over30_pct=x worst=ms why=phase s=n
HOTR s=gameplay r=1 id=0x1a2b40 n=812 of=2400
PROF_COST hz=500 ticks=.. missed=.. no_pc=.. src_us_avg=.. stopped_pct=..
PROF_SRC pc_ok=.. pc_failed=.. last_rc=0x.. mode=pc|zone-only
PROF_END scenes=.. dropped=.. lost=.. bytes=..
```
With the render split (rc8, on by default; `NGB_RENDER_SPLIT=0` turns it off) the `PROF` line also has `record=idle:..,record:..,submit:..`: the
record thread's phases (it replays the renderer calls; `render=` is then the decoding thread only). The field is absent
when the split is off. `scripts/frame-budget` takes the larger of the two threads as the render cost.
`s=` is the scene number, `T` the whole run. A scene is a 10 s window. `Profiler::marker` closes it early with a label (no
game hook calls it yet: the game exposes no level change we read). `frame` is per presented frame, `gframe` per guest flip (the game's own frame, ms between flips). Frame times are
milliseconds p50/p95/p99 per presented frame: guest CPU and render-thread CPU (thread tick counts), the guest's waits on the renderer (flip plus full ring), and
the vblank pacing sleep. The sync pusher runs inside the guest thread, so `pusher` is 0 until the async pusher reports.
Size bound: the run total, the `PROF_CLASS` lines and `PROF_END` always fit (4 KiB reserved). Scenes are written in full
(top 30, 8 WORST) for the first quarter of the budget, then with the 3 slowest frames and the top 10, then as the `PROF`
line with its frame breakdown only (rc8: the frame line is never dropped before the scene is), then dropped and counted
in `PROF_END dropped=`. A 64 KiB log keeps about 80 scenes of 10 s (rc6 kept about 40, then lost the frame lines).

**Scene classes and the 30 fps verdict (rc8).** Each scene gets `cls=`, a heuristic from its own counters: `loading`
(no game flips, the guest waiting on objects at least half the time or on a full ring 30 %, or game frames of 120 ms and
more), `movie` (guest 35 % or more in the kernel shim, where the native movie kernels run), `menu` (render thread under
15 % busy at the display rate), else `gameplay`. `over30` counts game frames longer than 34 ms (missed 30 fps). `why=` on
a WORST line is the phase that dominates that frame (the largest of guest CPU, pusher, render thread, GPU wait, vblank
sleep), or `unattributed` when none reaches a quarter of it (a compile or I/O wait the presenter does not see). At the end
of the run one `PROF_CLASS` line per class sums every scene of the class, written or dropped: game-frame percentiles,
`over30` (for `movie` the cinematic drop counter) and the slowest frame with its cause and scene. `scripts/diag-summary`
prints them with a one-line verdict naming the classes that miss 30 fps (more than 1 % of game frames over budget,
loading excluded).

**Render-thread pcs (rc8).** The sampler also pauses the render thread (the same SVCs, its handle published when it
starts) on the ticks where the render phase slot says busy (not idle, not waiting on a fence), and counts its pc.
`HOTR` lines give the top 5 per full scene, the top 8 per class after its `PROF_CLASS` line and the top 30 for the run;
`of=` is the number of busy render samples. `PROF_SRC` adds `render_ok`, `render_failed` and `render_rc`. With the
build's map, `scripts/diag-summary --symbols` names them: this is what says where the console's render thread spends
its 25 ms per gameplay frame (rc6: parse 43 %, vertex 19 %, record 12 % of samples, no finer attribution).
The lines are written to the diag file every 10 s and at exit.

## Reading it
`python3 -I scripts/diag-summary [--symbols MAP] [--symbol-bias 0x100000000] [--top N] logs/diag-NNN.txt`
MAP is `nm -n ngb-switch.elf` output or a GNU ld map, kept under `~/ngb-local`. Per scene: guest and render-thread shares,
the frame breakdown, the top functions; then the run total (top 30) and the slowest frames. The WorkMeter note from the
design review (20.3 ms of CPU in a 16.7 ms interval) is not explained by this change; `FrameTimes` uses the same
thread tick counts, so compare them against `frame` in the first console profile.

## Overhead
Host (macOS, arm64, a busy thread, 1 kHz, Mach suspend): 8.0 to 8.3 us per sample, 0.8 % of wall time stopped, throughput
within noise (+-2 %) of the unsampled run. Console: unmeasured. The expected cost is two to three SVCs per sample; at 500 Hz
the default stays under 1 % only if a sample stays under 20 us, which `PROF_COST` (`src_us_avg`, `stopped_pct`) will show.
