# Hitches: pipeline compiles, loading and the loading-screen stutter

Status: code in this PR; console numbers from rc4 logs (local, counters only); host numbers in section 4.

## 1. What blocked frames (rc4 evidence)

rc4 diag-004 (835 s mission run): 117 on-demand pipelines, uber_draws 26,715, 184 presenter frames of 50 ms or more,
max 1,160 ms. By 60 s block: t=540..600 added 57 on-demand pipelines, 25,777 uber draws and 86 hitches; the game ran at
3 to 7 flips/s right after (boot-ui TICK lines). Blocks t=420..540 had 78 hitches with no compile at all (section 3).

Cause of the compile hitches: `VkNvRenderer::draw` asked the worker for the specialised pipeline, then drew with the uber
twin via `pipeline(key)`, which **built that uber pipeline on the render thread** the first time a state appeared (the
uber fragment shader is the large UBO interpreter), while holding the device lock the presenter's `snapshot()` needs.
Those builds were not in the `PIPELINES` counters (only worker builds were), so the log looked clean.

## 2. Fix

- Async uber (`set_async_uber`, on in the game and the host harness; `NGB_PGRAPH_SYNC_UBER=1` restores the old path for
  A/B): the uber twin is requested from the compile worker ahead of the specialised build; a draw whose twin is not
  ready is skipped (`skipped_draws`) and drawn on a later frame. No pipeline is created on the render thread any more
  (`sync_compiles` must read 0; tests: `async uber` case).
- Prewarm builds the uber twin of every recipe (every state's first draw goes through it), most-used first, on the same
  worker, after on-demand builds.
- The compile worker runs on the I/O worker's core one step lower (priority 0x2E, `kCompileThreadPriority`), so a compile
  never preempts guest, render, presenter, audio or I/O.
- The cache is written by the worker every 32 new pipelines or 15 s (was 64 / 60 s) and at exit, so leaving with HOME
  loses at most 15 s of recipes. `cache_saves` counts writes.
- Recipes are game-derived runtime files (ADR 0028 amendment 3): written under the SD cache root, never in the repo.

### 2.1 rc7: skipped draws and the white "Now Loading" flashes

rc6 console (fresh install, 835 s): 377 specialised + 201 uber pipelines built on demand, compile 115.7 s on the A57
(~200 ms a pipeline, max 2.7 s), **253,779 skipped draws** (160,451 of them in the t=360 s block with 121 on-demand
compiles). The worker queue was FIFO over uber twins and specialised builds, so a new state's twin waited behind every
specialised build already queued (up to ~121 x 300 ms): its draws were skipped for seconds, which is the white flash and
the missing assets of the loading scenes.

- Twins first (default, frames identical): on-demand uber twins have their own queue, served before specialised builds
  and prewarm. A twin now waits for at most the build in flight.
- `NGB_PGRAPH_DRAW_WAIT=skip|critical|all` (ngb-env.txt or host env; default `all` since rc9, DECISIONS_LOG
  GFX-RC9-1, `critical` was the rc7-rc8 default; `skip` restores rc6): `critical` makes a 2D draw (depth test off: full-screen quads, fades, loading screens, HUD) wait for its
  twin instead of vanishing; `all` makes every draw wait. A twin still in the prewarm queue moves to the front. A wait
  gives up after 400 ms (`kDrawWaitCapMs`), then the draw is skipped and counted. Clears never go through pipelines.
  rc9: all waits of one frame share 400 ms (`kDrawWaitFrameCapMs`); past it the frame's remaining twinless draws are
  skipped at once and counted as timeouts (host summary: `draw_wait_frame_caps=`, `draw_wait_frame_max_ms=`).
  Counters: `PIPELINES ... draw_waits= draw_wait_ms= draw_wait_max_ms= ... draw_wait_timeouts=`.
  Host, fight route 420 s (M1, warm and empty pipeline cache alike, since macOS keeps its own Metal shader cache):
  `critical` skipped 2,600-3,106 draws in 2-3 scene-entry frames; `all` skipped 0, waited 80-84 times for 96-105 ms in
  total, at most 52 ms in one frame, no frame cap reached, longest flip unchanged (about 150 ms, the scene load).
  Sampled frames (every 120th) and WAV identical to `critical` on `fight.txt` and `gameplay-long.txt` (the waits fall
  in scene-entry frames only); frame-time model unchanged (fight render p95 at 12x 22.1-22.4 vs 22.6 ms).
- Prewarm builds every recorded recipe: the 120 s wall-clock cap is gone (`PrewarmLimits::max_total_ms` 0 = none);
  `prewarm_left=` counts what is not released yet.
- "Preparing shaders... N" (bottom-right, dim) while N pipelines are queued or recipes wait for the prewarm, held 1 s
  after the queue empties; `NGB_SHADER_PROGRESS=0` hides it.

Why a console compile costs ~200-300 ms: every combiner pipeline compiles the uber fragment shader (the UBO interpreter
of all 8 general combiner stages + final combiner + 4 texture stages); the specialised one is the same shader with 138
specialisation constants (`kSpecConstants` = 3 + 8 x 16 + 7) that the driver must fold and dead-code-eliminate on the
A57, and every state also has its uber twin (fixed-function key: blend, depth/stencil incl. stencil ref and masks,
zeta format, samples, vertex variant). A first launch cannot be prewarmed (recipes are game-derived and never shipped,
RECOMP-4); from the second launch the recipes and the VkPipelineCache blob on the SD card are reused (epoch = our
SPIR-V + recipe format + driver vendor/device/version/pipelineCacheUUID).

## 3. Diagnostics

`PIPELINES ... uber_built= compile_ms= compile_max_ms= skipped_draws= sync_compiles= sync_ms= sync_max_ms= cache_saves=`;
`HITCHES n50= n100= max_ms= with_sync_compile= with_worker_compile= with_tex_upload= with_reanchor= unexplained=` per diag
block; `HITCH ms= sync_compiles= worker_builds= skipped_draws= tex_uploads= reanchors= queue=` for the first 30 frames of
50 ms or more (rc11b: then the first 4 of every diag block, so a long session still shows its late scenes), each tied to
what moved since the previous presented frame. rc11b adds `with_gpu= with_render= with_guest=` to `HITCHES` and
`gpu_ms= render_busy_ms= guest_wait_ms=` to `HITCH`: the rc11 console log (diag-006) left 749 of 1441 hitches
"unexplained". Order of the causes: render-thread compile, draw wait, drain / new target, file IO, render split, GPU (the
GPU work finished in the frame is at least half of it), render thread (consumer busy at least half), worker compile, texture
upload, guest code (the guest waited on flips, vblanks, the split and file reads for less than a quarter of the frame),
pacer reanchor, unexplained. rc12: `PRESENTS total= unique= dup= unique_pct= dup_run_max= dup_runs_ge3=` (cumulative, GPU present path) separates
presents that showed a new game frame from presents that repeated the previous one; `FRAMES` counts both, so a frozen
image reads there as a steady rate. `dup_run_max` is the longest run of repeats in presents, `dup_runs_ge3` the runs of
three or more. `scripts/diag-summary` prints per-scene
(60 s block) hitch and compile deltas, the compile totals and the prefetch counters.

## 4. Loading and stutter

See the PR description for the host profile. Hitches with no compile (rc4 t=420..540) are classified by the `HITCH` lines:
a reanchor in the same frame points at the pacer (the guest-CPU owner's area: `ngb_boot_vblank_clock` reanchors, 4,277 in
the 835 s run), a texture upload at the texture cache, neither at a blocked guest or render thread.

## 5. Prefetch learner

`pattern_hits=0` on the console: the recorded list (`ngb-io-prefetch.txt`) only existed when the founder ran a local
trace tool with the game, which a console user cannot do, so no list was ever loaded. `ZpackVfs` now records the
first-touch order of (file, block) pairs itself and writes `<root>/ngb-io-prefetch.txt` (atomic, on the I/O worker, every
20 s with at least 64 new pairs, and at exit), replacing the file only when the run saw more pairs than the loaded list.
The next run follows it (`pattern_hits` > 0). `NGB_IO_PREFETCH_LEARN=0` turns it off. Game-derived and local: the
learner refuses a path inside a git checkout and the guard blocks the name.
