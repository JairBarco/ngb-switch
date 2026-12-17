# Boot time: where it goes, and what to change

Owner: `perf-engineer`. Sections 1 to 6: measurement and research (2026-12-17, first pass). Sections 7 to 10: the rc4 pass
(console memory layout, our overhead re-measured, what was cut, the game's own content, the skip-intro option). Number labels as in [PERFORMANCE.md](../architecture/PERFORMANCE.md):
**(H)** host measurement, **(E)** estimate, **(U)** unverified. Aggregate numbers only; no game data.

## 1. Stage table

Setup (H): Apple M1, lift = the rc2 lift (`~/ngb-local/build/gen`, annotation set applied), harness built from `main` at
`5b56b3c` plus the two diagnostics, game files = the package's zpack containers (level 19, `default.xbe` raw) reached
through a throwaway root with `game/` linked read-only, as the package smoke run does (`tools/ngbtool/smoke.py`), no input,
`NGB_ICALL_STRICT=1`, fresh root each run (so the first-boot quick reboot happens, see 1.3). **P** = M1 P-cores, **E** = the
same binary under `taskpolicy -b` (E-cores). **A57 est.** = E x 3.3 (the zpack-v2 rows in [FRAME_BUDGET.md](FRAME_BUDGET.md) use
A57 = 0.3 x E for decode); the older proxy P x 10 is shown in brackets. Three runs each; the numbers are medians, the
spread between runs was about 10 % on P and up to 2x on E (E-core runs on a shared host).

### 1.1 One process, from exec to the first guest frame (steady state: warm root)

| # | Stage | Host P ms | Host E ms | Console est. ms (A57) | Ours or game |
|---|---|---:|---:|---:|---|
| 1 | exec to `main`: dyld, 32 MB image, static init (function, vtable, icall tables are plain data; no big constructor) | 7 to 9 (first ever run, cold page cache: 439) | 25 to 31 | 85 to 100 (+ NRO read from SD, 42.5 MB: U) | ours |
| 2 | guest window reserve (4 GiB) and zpack reader | 0.03 | 0.11 | 1 | ours |
| 3 | writable dirs and `partition0.img` | 0.03 | 0.16 | 1 | ours |
| 4 | kernel shim, scheduler, memory manager | 0.10 | 0.6 | 2 | ours |
| 5 | device bus, MMIO fault handler | 0.08 | 0.3 | 1 | ours |
| 6 | **read `default.xbe` (4.57 MB) into a vector** (`istreambuf_iterator`, `rt_boot.cpp`) | **12.1** | **44 to 51** | **150 to 170** (+ SD read of 4.6 MB, about 60 ms at 80 MB/s: U) | **ours** |
| 7 | XBE load: sections, relocations | 1.3 to 1.5 | 5.3 to 6.0 | 18 to 20 | ours |
| 8 | kernel import binding (145 slots) | 0.06 | 0.2 to 0.3 | 1 | ours |
| 9 | entry thread to the first NV2A flip: XAPI init, 274 `NtCreateFile`, 27 reads, GPU init, display mode (guest 33 ms, sim. clock) | 7 to 10 | 28 to 38 | 95 to 125 (P x 10: 70 to 100) | game code on our lift |
| | **Sum, process start to first flip, no renderer** | **28 to 40** | **110 to 140** | **about 330 to 420** | |

The first flip is at guest time 33 ms, with a vblank at the same moment. The guest has not read a game file but
`cache/partition0.img` (one 512-byte read) by then, and uploaded no texture. Audio init, the zpack index of the large files and
prewarm are not on this path (see 1.4).

### 1.2 From the first flip to the title menu (game-side, not our overhead)

The harness does not anchor the guest to the wall clock; the console does (ADR 0031: 60 Hz guest clock = real time). So these
stages cost guest time = console wall time, whatever our speed, as long as the A57 keeps up (see "headroom" below).

| Stage (no input) | Guest time | Host P wall (unanchored) | Console wall | Ours or game |
|---|---:|---:|---:|---|
| first flip to end of the notice screens | about 10 to 26 s | about 1.5 to 2 s | same as guest (>= 26 s) | game: fixed-length screens |
| intro movie and logo | about 35 to 56 s | about 4 s | same | game: movie decode runs in the lifted code |
| title screen ("press start") first visible | **between 54 s and 62 s (checked on dumped frames at 2 s steps: logo at 54 s, title at 62 s)** | about 6 s | **>= about 58 s** | game |

Headroom (E): with the renderer off the M1 P-core runs the first 20 s of guest time in 1.5 to 1.9 s (11 to 13x real time),
the E-cores in 4.4 to 8.5 s (2.4 to 4.5x), so the A57 estimate (E / 3.3) is 0.7 to 1.4x real time. That is no headroom at all
before the renderer is added; a guest that falls behind makes the real-time anchor re-anchor (counted in `PACING_STATS`) and
the title later than 58 s.

### 1.3 Console-only costs the host cannot show

| Stage | Why not measurable here | Where the number will come from |
|---|---|---|
| NRO load from SD, libnx init | host exec is 32 MB mmap | `boot-ui.log` milestone times (first line to `DISPLAY_OK`) |
| Display and Vulkan device open (NXVK), swapchain | MoltenVK took 40 ms to 600 ms in runs here, no relation to NVN | `DISPLAY_OK`, `PRESENT_PATH` milestones |
| Audio init (audren) | harness has no sink unless `--audio-out` | `AUDIO` milestone |
| Settings load, overlay session, `game_xbox_language` (SD reads, `setInitialize`) | host reads local files | `GAME_LANGUAGE`, `SETTINGS_LOADED` |
| **First-boot quick reboot (fresh root only)** | the title formats its cache partition, then `HalReturnToFirmware(2)`; the NRO restarts itself through `envSetNextLoad` | `RELAUNCH` milestone, `SYSTEM relaunch=` |

On the host the quick reboot is an `execv` (11 to 18 ms P for the first process). On the console it is a full second NRO start:
NRO read, display, renderer, audio, in the order of seconds (U). It happens once per fresh root (every new install), which is
exactly what the founder sees first.

### 1.4 Items asked about

| Item | Host measurement (H) | Console estimate (E) |
|---|---|---|
| zpack open and index | reader init 0.03 ms; per-file index read on first open; `default.xbe` is raw. 249 containers, 5.29 GB packed of 6.34 GB | index reads are SD small reads; about 1 to 3 ms each (U) |
| XBE load and relocations | 12.1 ms read plus 1.4 ms load (table 1.1 rows 6, 7) | 170 to 190 ms plus SD read |
| Static init of lifted tables | 7 to 9 ms exec-to-main total, nothing dominant | 85 to 100 ms |
| Guest memory reserve and commit | reserve 0.03 ms; pages commit lazily; RSS 87 MB peak footprint at 6 s of guest time | commit cost is Horizon's `svcMapMemory`-style path (U: MEM-1 open) |
| Kernel and scheduler warm-up | 0.1 ms | 2 ms |
| Audio init | not run in the harness | U |
| Pipeline cache load and prewarm (#131) | does **not** block the first frame: on the console `open_pipeline_cache` runs on the main thread before the boot thread starts (reads the blob and recipes, creates the `VkPipelineCache`, `wait_pipelines()` is a no-op with an idle worker); `prewarm_tick` only releases batches to the worker. Host, 180 KB blob, 4 recipes: prewarm 1.5 ms total, on the worker. Cold cache (first run): first specialised pipeline compile 498 ms on the worker, 17 uber-shader fallback frames, nothing waits on it | blob and recipes grow with use; the synchronous part on the main thread is one SD read of the blob (cap `kCacheReadCap`) plus `vkCreatePipelineCache`; keep it under 100 ms (U) |
| Texture uploads before the first frame | none (0 textures); 168 textures by 45 s of guest time | none on the boot path |
| File reads before the first frame | 1 read, 512 B, sync | none |
| File reads to the title (guest 58 s) | 265 reads, 56.6 MB decoded, 11 sync and 254 async, total blocked 3 ms (warm page cache), 20 files; zpack decode on a worker | SD read about 47 MB compressed (60 to 90 MB/s UHS-I: U, so 0.5 to 0.8 s spread over 58 s) plus decode 56.6 MB / 136 MB/s (A57 est. from the zpack decode row) = 0.4 s on the I/O worker; async, so not on the critical path unless a read is demanded early (prefetch hit rate 0.84) |

## 2. Why "Booting..." can last forever on the console

Code facts (`src/switch/boot/main.cpp`, `src/present/boot_scene.cpp`):

- The text "Booting..." is drawn only while `have_game_frame` is false. It turns to "Boot finished." if the boot job ends first
  (`job.done`). `have_game_frame` becomes true on the first `frames.take_gpu()` (zero-copy) or `frames.take()` (readback) that
  returns a frame: the **FIRST_GAME_FRAME** milestone. Nothing else ends it; it does not depend on the guest reaching the title.
- A frame exists only if (1) the guest does its first NV2A flip, (2) the render thread's `GameFrames::present()` publishes it
  (`snap()` on the GPU path, `renderer->read()` on the readback path; a failure only bumps `read_failures` and returns), and
  (3) the presenter can take it: `gpu_path` needs `compositor.is_open() && frames.gpu_present() && pres->gpu_capable()`.
- The host harness provides (1) only. It has no `GameFrames`, presenter or compositor (it uses `pgraph::HostFrames`, which
  writes PNGs), so it proves the guest flips at guest 33 ms in every run, and says nothing about (2) and (3). Those two paths
  are console-only and unmeasured. The first thing to read in the founder's logs: `GameFrames::summary` (`flips`, `taken`,
  `read_failures`, "gpu"/"readback"), `PRESENT_PATH`, `FIRST_GAME_FRAME`. `flips=0`: the guest never flipped (a console-side
  guest stall, not a presenter fault). `flips>0, taken=0`: the presenter or compositor. `read_failures>0`: the snapshot.
- Two more console-only conditions that will bite right after: `boot_runtime.cpp` sets `time_limit_ns = 60 s` of **guest**
  time (the harness smoke passes its own limit), and the title appears at 54 to 62 s of guest time (table 1.2). The guest
  therefore ends (BOOT_DONE, "Boot finished.") at or just before the first title screen, even when the frames flow. Raise or
  remove it (`-1`).
- Fresh root: the first process ends in a quick reboot and a second NRO start (table 1.3); "Booting..." shows twice.

## 3. How comparable projects start fast (public sources)

Public documentation of startup is thin; what exists:

- **Install step instead of boot-time work.** Unleashed Recompiled has an installer wizard that checks the game files once
  and stores them in a prepared folder (`--install` re-runs it): https://github.com/hedge-dev/UnleashedRecomp. Zelda64Recomp reads
  the player's copy directly, "no separate extraction step": https://github.com/Zelda64Recomp/Zelda64Recomp.
- **Pipelines built ahead, in the background.** Unleashed Recompiled compiles the pipelines an asset needs in parallel worker
  threads while the asset loads (so no hitch on first use) and compiles a fixed list for things it cannot detect (post effects,
  2D) in the background during boot; no persistent on-disk cache is mentioned (same repo). RT64 (N64Recomp ports' renderer)
  uses ubershaders so a missing pipeline never stalls: https://github.com/rt64/rt64. Persisting a `VkPipelineCache` across runs
  is the standard Vulkan route: https://docs.vulkan.org/guide/latest/pipeline_cache.html. We already do the combination
  (ubershader fallback, worker compiles, blob and recipe cache, ADR 0028).
- **Recompiled code needs a runtime lookup for indirect calls.** N64Recomp output relies on a runtime that keeps the
  function and overlay address list (https://github.com/N64Recomp/N64Recomp); XenonRecomp-style output has a generated
  `ppc_func_mapping.cpp` table (https://github.com/hedge-dev/XenonRecomp, listing via search). Both are link-time data; none of
  these pages gives a startup cost or says tables are built at run time.
- **Not found / unverified:** no public document on NFS Most Wanted recomp ports' (SpeedBreaker, nfsmw-nx) startup was found;
  nothing on memory-mapped pre-decoded assets or constant-folded init tables in any of these projects. Treat those ideas as
  general practice (U), not as something these ports are documented to do.

## 4. Ranked wins for our code

Console estimates (E) from section 1; none is a Switch measurement. Ranked by seconds the founder will notice, then by cost.

| Rank | Win | Expected saving (console est.) | Files |
|---|---|---|---|
| 1 | **Stop the 60 s guest time limit on the console** (`-1`); keep a watchdog only for the smoke. Without it the game stops at about the title screen | the game runs past 60 s (functional; no limit at the title at 54 to 62 s) | `src/switch/boot/boot_runtime.cpp` (and the boot-screen agent if it also reads `done`) |
| 2 | **Find why no frame is taken**: read `GameFrames::summary`, `PRESENT_PATH`, `FIRST_GAME_FRAME` from the founder's logs; add a host test or harness mode that drives the real `GameFrames` and `VkCompositor` (MoltenVK) so (2) and (3) in section 2 are covered off the console | removes the endless "Booting..." (unknown without logs) | `src/switch/boot/game_frames.cpp`, `tests/boot/`, `tools/host-boot/main.cpp` |
| 3 | **Skip the first-boot quick reboot**: have `ngb install` (or the first run, before the guest) write what XAPI wants in `cache/partition0.img` and the config area so the title does not reboot, or restart the guest inside the process instead of `envSetNextLoad` | one whole NRO start on every fresh install: seconds (U) | `tools/ngbtool/install.py`, `src/recomp_rt/rt_boot.cpp`, `src/switch/boot/main.cpp`, `src/switch/boot/relaunch.hpp` |
| 4 | **Read `default.xbe` with one `fread` (or map it), not `istreambuf_iterator`** | 12 ms to about 1 ms on P; about 150 ms to 15 ms on the A57 (before the SD read itself) | `src/recomp_rt/rt_boot.cpp` (the non-archive branch) |
| 5 | **Start the boot thread before display, Vulkan, renderer and audio finish**, or at least before the SD reads in `game_xbox_language` and `ngb_boot_check_game`; the guest does not need the presenter until its first flip (the tap queues; flip waits 50 ms at most) | hides the display, pipeline cache and audio init (U, likely 0.3 to 1 s) behind the 7 to 10 ms of guest bring-up | `src/switch/boot/main.cpp` |
| 6 | Keep the guest at 60 Hz of real time while booting: skip `realtime` anchoring until the first title frame, or raise the guest core priority during boot; headroom is about 1x (section 1.2) so any extra work lengthens the 58 s | up to the full re-anchor loss | `src/glue/vblank.cpp`, `src/switch/boot/main.cpp` |
| 7 | Bake what is stable at install time: lift-hash-keyed `VkPipelineCache` blob and recipes for the common first scenes (the notice and logo pipelines), so the cold 498 ms compile and 17 fallback frames never happen on a new install | removes the first-run compile; a few hundred ms of uber frames (U on NVN) | `tools/ngbtool/` (new stage), `src/pgraph/vk_renderer.cpp` (`open_pipeline_cache`) |
| 8 | Prefetch list for the first minute (zpack prefetch already hits 84 %): ship the first 56 MB block order from the host run; keeps the SD reads off the worker's critical path | small (the reads are async, 0.5 to 0.8 s of SD time spread over 58 s, U) | `tools/ngbtool/ioprefetch.py`, `src/kshim/` |

## 5. Method and reproduction (local only)

1. `bash ~/ngb-local/clean.sh`; free space >= 15 GB; new `~/ngb-local/host-boot-boottime`.
2. Build: `NGB_GEN_DIR=~/ngb-local/build/gen NGB_HOST_OUT=<dir> sh tools/host-boot/build.sh`.
3. Pack the game files: `zpack.pack_tree_any(game_files, <dir>/app/game, keep_raw=("default.xbe",))`.
4. Run: `ngb-host-boot --xbe <root>/game/default.xbe --root <root> --time-limit-ms 20000 --input-script none.txt --boot-times`,
   stderr through a line timestamper; `NGB_IO_TRACE=<abs path>` for the file reads; `taskpolicy -b` in front for the E-cores.
5. Title time: `--frames 120 --frames-dir <dir>` with a 150 s guest run, frames viewed locally and deleted afterwards.
6. `[boot] stage_ms ...` (one line per boot) gives table 1.1 rows 2 to 8 on any harness run and on the console `boot.log`.

## 6. Status of ranks 1, 3 and 4 (2026-12-17)

- **Rank 1 done.** `ngb_boot_runtime_init` no longer sets a guest time limit (`game_time_limit_ns`: -1 unless the test/diag
  env var `NGB_TIME_LIMIT_MS` holds a positive number of milliseconds). Checked the other stops on the console path: the
  scheduler time limit was the only one; `main.cpp` has no frame or time cap, and the stall watchdog only logs.
- **Rank 4 done.** The XBE is read with `read_file_bytes` (size query, one `fread`) in `rt_boot.cpp`.
- **Rank 3 not done, on purpose.** The reboot is the title's own: after formatting its cache partition it calls
  `HalReturnToFirmware(2)` with a LaunchDataPage. What it writes to `cache/partition0.img` and the config area is game
  logic, known only by running the title (or reading game code, which the repo must not contain), so pre-seeding bytes from
  here would be a guess that can corrupt the title's state. An in-process restart needs a second guest lifetime (scheduler,
  kernel shim, guest window, rt globals reset), which the runtime does not support safely (many process-wide statics), and
  would touch the fault and lift paths. Decision: keep the relaunch (`envSetNextLoad`, capped at 3), once per fresh root.
  Safe follow-up for the founder's dump: after the first boot, diff `partition0.img` and bake that image into `ngb install`.

## 7. rc4 pass: the game's own content, and the skip-intro option (BOOT-SKIP)

Setup (H): the rc4 lift (`NGB_ANNOTATIONS_ROOT=~/ngb-local/annotations`, rebuilt), harness built with `NGB_CONSOLE_MEM=1` and run
with `--console-memory` (ADR 0036 bounds checks, no reserved space), game files in the `copy` layout (the default), fresh root,
no input, frames dumped every 0.5 s of guest time and read locally (no frame is kept; aggregate times only). Guest time is
console wall time while the guest keeps up (ADR 0031).

### 7.1 What the game shows between boot and the title (no input)

| Guest time | What | Length | Ours or game |
|---|---|---:|---|
| 0.0 to about 1.0 s | black (first flip at 33 ms, first text about 1 s) | 1 s | game (plus our overhead, section 9) |
| about 1.0 to about 37 s | the "Warnings" legal notice, scrolling pages | about 36 s | game: fixed length; Start is ignored before about 10 s |
| about 37.5 to about 54.5 s | intro movie (a film-grain card, then the opening footage) | about 17 s | game: decode runs in the lifted code |
| about 55 to about 58 s | black, then the title art fades in | about 3.5 s | game |
| about 58.5 s | title screen, "PRESS START BUTTON" | | |

So the game's own content is about 58 s of the 58.5 s to the title; our fixed overhead is the 0.3 to 0.5 s in 9.1 plus the
console-only items in 9.3. Whether the console reaches the title at 58.5 s depends on the guest keeping up with 60 Hz
(next paragraph); that is the part that "waits on our side".

Headroom per phase, no renderer (H = M1 as measured; E-core = `taskpolicy -b`; the A57 estimate follows the proxy used in
section 1, A57 = E x 3.3, (E)):

| Guest phase | M1 P-core | M1 E-core | A57 estimate | Verdict |
|---|---:|---:|---:|---|
| notices (7 to 37 s) | 14 to 24x real time | 3 to 9.5x | 0.9 to 2.9x | keeps up |
| intro movie (37 to 55 s) | 2.5 to 2.9x | 0.44 to 0.52x | **0.13 to 0.16x** | **does not keep up**: the movie decode (software, in the lifted code) is about 6x slower than real time on the proxy, so the 17 s of movie would take about 2 minutes, the 60 Hz anchor re-anchors, and the title comes late |
| title idle | 8x | 2.6x | 0.8x | borderline |

The A57 row is the section-1 proxy, not a measurement (U): the movie decode is the one place where the guest is clearly the
bottleneck, which is the strongest reason for the skip option below, and the thing to read first in the founder's
`PACING_STATS` (re-anchors) after the movie.

### 7.2 Skip intro: the game lets a player skip, so the option only presses Start

Experiment (H, scripted pad on the guest clock, no game change): Start pressed once, at different times.

| Press at (guest) | Result |
|---|---|
| 3.0, 6.0, 9.0 s | nothing: the notices ignore Start for about the first 10 s |
| 10.0 s and later | the notices end at once and the movie starts |
| a second press 0.5 to 2 s after the first | the movie ends at once, the title fades in; it is fully up about 2.5 s later |
| 10.5 s then 11.5 s (the shipped schedule, 200 ms holds) | title art fading in from 11.5 s, "PRESS START" fully visible by about 13.5 s, idle title from there (no-input run: 58.5 s) |

A third press would land on the title and open its menu, so the schedule is exactly two presses and never repeats
(`src/platform/skip_intro.hpp`, tested: two edges in 120 s of guest time).

Outcome: **feasible and safe, implemented behind `[general] skip_intro = false` (default off, `config_version` 10).** It is the
controller input the game itself accepts, injected into the Xbox pad bridge on port 0 (not while the menu is open, not
without a connected pad, the player's own Start still works), keyed on the guest clock so it is the same on a slow or fast
host and frozen while the game is paused. Nothing in the game is patched, no screen is skipped by us. Saves: about 45 s of
game time on the host, more on the console where the movie does not keep up (7.1). When the game does not react to a press
(for example the first one lands inside the ignore window if the console runs the guest clock late) it just plays on, so the
failure mode is "no skip", never a wrong state. Recorded as BOOT-SKIP in OPEN_QUESTIONS (default unchanged). Not yet seen on
a console: check `SKIP_INTRO on` in `boot-ui.log` and the title time.

## 8. rc4 pass: what was cut

Found by sampling the guest thread (`--sample-ms`, local triage) while a console-layout boot sat at guest 0.26 s: 19 of 24
samples were inside **our** file-name resolution. Every `NtCreateFile` lists each folder on its path to fold the case of
the name (`resolve_case`), and the listing of the zpack layer opened and read the header of every file in the folder to tell
containers from plain files, again for every call; with 274 opens and 249 files that was the first second of the game after
its first flip (not in the 33 ms before it). Cuts (all in our code, none changes what the game sees):

| Change | Where | Effect (H, console layout, median of 3, process start to guest 1.9 s) |
|---|---|---|
| Plain files are probed once, not on every listing | `ZpackVfs::plain_` (`src/kshim/zpack_vfs.*`) | P 1.11 s to 0.27 s (with the next row: 0.13 s), E 4.4 s to 1.5 s |
| The read-only game tree is listed once per folder for name resolution (names only; writable drives always list afresh) | `Kernel::IoState::game_dirs` (`src/kshim/file_io.cpp`) | P 0.27 s to 0.13 s, E 1.5 s to 0.7 s |
| `boot-ui.log` and `boot-stage.txt`: no fsync per line; urgent lines (failure, stall, run end, relaunch) sync at once, the rest in one batch by the watchdog thread within a second | `src/switch/boot/boot_progress.cpp` | about 50 appends before the first frame, each with an fsync, now 2 syncs per second at most; SD cost per fsync U (5 to 20 ms: 0.25 to 1 s), not measurable on the host |

Checked and left alone:

- **Pipeline precompile does not block the first frame.** `open_pipeline_cache` runs on the main thread before the boot
  thread starts (one SD read of the blob and recipes, `vkCreatePipelineCache`); `wait_pipelines()` inside it runs with an idle
  worker and an empty prewarm queue, and `prewarm_tick` only releases batches to the worker. It is on the path before the
  guest starts, not after: keep the blob under the read cap (`kCacheReadCap`).
- **Prefetch of the boot working set.** Reads before the first flip: 1 (512 B, `cache/partition0.img`). By 50 ms of guest
  time: 3 reads, 53 KB, 2 game files (the title's config files). By 1 s: 21 reads, 1.5 MB, 8 game files. By 10 s: 188 reads,
  14.1 MB, 8 game files (the notices' fonts and the movie's start). By 60 s: 307 reads, 63.9 MB, 14 files (the movie and
  the title). With the `copy` layout there is no read-ahead and the cost is the SD read only (14 MB in 10 s is 1.4 MB/s,
  nowhere near the card's speed, so nothing waits on it); with `compress` the recorded list
  (`ngb io-prefetch-list` from `NGB_IO_TRACE`, `ngb-io-prefetch.txt` next to `game/`) already prefetches these on the I/O
  worker (hit rate 0.84 on the host, 3 ms blocked in 58 s). The list holds game file names, so it is built on the user's
  machine, never shipped.
- **Lazy init of the rest**: audio, settings, language, renderer are all before the boot thread and cost SD and service
  calls the host cannot show (9.3). Moving them behind the guest start is the next step (rank 1 in section 10), and it
  touches `main.cpp`, which the boot-screen work was changing; not done here.

## 9. rc4 pass: our overhead, console layout, before and after

Stages as in table 1.1, with the ADR 0036 build (`--console-memory`), medians of 3, host-measured; **A57 est.** = E x 3.3 as in
section 1 (E), console-only parts marked U.

### 9.1 Second launch (partition already formatted): process start to first guest flip

| Stage | P ms | E ms | A57 est. ms |
|---|---:|---:|---:|
| exec to `main` (dyld, static init) | 8.5 | 41 | 135 |
| guest window, zpack reader, dirs, `partition0.img`, kernel, scheduler, devices, XBE read (one `fread`) and load, import binding | 2.4 | 10.5 | 35 |
| entry thread to the first NV2A flip (game code on our lift) | 8.4 | 41 | 135 |
| **Sum to the first flip** | **17** | **88** | **about 290** |

### 9.2 Fresh card (first launch: cache partition format, `HalReturnToFirmware(2)`, second process)

The first process runs to the reboot request about 7 ms after its guest start (P), then restarts itself: the host `execv` costs
nothing visible, so the sum to the first flip is 29 ms (P), 130 ms (E), about 430 ms A57 est., against the second-launch 290 ms.
On the console the restart is a whole second NRO start (9.3).

### 9.3 Before and after, to the first picture of the game's own content

The first flip is a black frame; the first notice text is at guest 1 s. Time from process start to guest 1.9 s, the first
second after the first flip included (before: this PR's base, `main` at `4a147ea`; after: this branch):

| Case | P before | P after | E before | E after | A57 est. before | A57 est. after |
|---|---:|---:|---:|---:|---:|---:|
| second launch, to the first flip | 17 ms | 17 ms | 82 ms | 92 ms | 0.27 s | 0.30 s |
| second launch, to guest 1.9 s | 1.11 s | 0.13 s | 4.39 s | 0.70 s | 14.5 s | 2.3 s |
| fresh card, to the first flip | 30 ms | 29 ms | 92 ms | 131 ms | 0.30 s | 0.43 s |
| fresh card, to guest 1.9 s | 1.11 s | 0.15 s | 4.36 s | 0.74 s | 14.4 s | 2.4 s |

Over the guest's own 1.9 s clock, our overhead before was therefore about 12.5 s on the A57 estimate (the guest was not at
60 Hz yet and the anchor had nothing to hold) and is now about 0.4 s (second launch) to 0.5 s (fresh card), measured parts
only. (The "to the first flip" rows move by run noise, 10 to 40 ms E; nothing on that path changed.)

Console-only parts, not measured, each an estimate (U) to be replaced from `boot-ui.log` times (`START` to `DISPLAY_OK` to
`FIRST_GAME_FRAME`):

| Part | Estimate | Cut here |
|---|---|---|
| NRO read from the SD card (42.5 MB at 60 to 90 MB/s) | 0.5 to 0.7 s per start, twice on a fresh card | no |
| libnx, display, NXVK device, swapchain | 0.3 to 1 s per start | no |
| renderer, pipeline cache blob, audio, settings, language, save folders | 0.2 to 0.6 s per start | no |
| boot log fsyncs before the first frame (about 50) | 0.25 to 1 s per start | **yes** (about 0.1 s left) |

So on the console, to the first flip: second launch about 0.3 s measured-scaled plus 1.0 to 2.3 s console-only = 1.3 to 2.6 s,
fresh card about 0.4 s plus two starts of 1.0 to 2.3 s = 2.4 to 5.0 s (before: add the log fsyncs, 0.25 to 1 s per start). That is
inside the 5 s target for our overhead, with the fresh card the one to watch (it is the founder's first look, and the second NRO
start is the biggest single item). The 12.5 s that the name resolution cost between the first flip and the first text is gone.

## 10. Ranked next steps

| Rank | Step | Expected (E/U) |
|---|---|---|
| 1 | **Done in section 11.** Start the guest before display, renderer and audio come up; the fresh card's first process skips the renderer and audio | estimate 0.15 to 0.4 s per start that stays, 0.2 to 0.6 s more on a fresh card (U) |
| 2 | Read the console `boot-ui.log`: fill the console-only rows of 9.3, `PACING_STATS` re-anchors after the movie (7.1), `SKIP_INTRO` with the option on | replaces the U numbers |
| 3 | Movie decode on the A57: profiled and the generic codegen wins taken in [MOVIE_DECODE.md](MOVIE_DECODE.md) (1.31x, A57 est. 0.26x to 0.34x on the console-faithful build); native decoder kernels (ADR 0037, proposed) are what reaches real time; skip-intro stays the user-side answer | the 17 s movie is the only phase below real time on the proxy |
| 4 | Ship the first-boot `cache/partition0.img` baked at install (still needs the founder's dump, section 6) | the second NRO start on a fresh card |


## 11. Guest boot in parallel with display, renderer and audio (rank 1 of section 10)

Before: `main` opened the display, started the renderer (NXVK device, pipeline-cache blob) and the audio engine, and only then
created the guest boot thread. Now the guest-side prerequisites that are cheap (save folders, memory plan, input bridge,
game language, game-file check) run first and the boot thread starts right after them; display, renderer and audio come up on
the main thread while the guest loads the XBE, builds the kernel and the scheduler and runs its first code.

### 11.1 Where the guest waits (ready gates, `src/devices/ready_gate.hpp`)

The guest touches a service in exactly two places before the first frame; each is a gate, armed before the guest thread
exists, opened by the main thread once the service is installed:

| Gate | The guest first needs it at | Waits for | Where |
|---|---|---|---|
| renderer (`NGB_GATE_RENDERER`) | the first write of the NV2A put pointer (the first push-buffer kick: first method, hence first draw and flip) | the renderer's tap installed (`GameFrames::install`) | `Nv2a::mmio_write` before the device lock (`await_gpu_gate`); the tap, installed after `set_ram`, is attached there |
| audio (`NGB_GATE_AUDIO`) | the first voice-processor frame (the first audio buffer) | the voice tap set (`audio.start`) | `Apu::vp_frame` (`attached_tap_`, attached late) |

Not gated, on purpose: the guest's 60 Hz vblank is a timer of the runtime, not of the presenter (its pad hook uses the input
bridge, which is set up before the guest thread); the presenter only consumes finished frames, which exist only after the
first kick. So the display itself needs no gate.

Rules: a never-armed gate (host harness, tests) costs one atomic load and changes nothing. A Pending gate blocks only the
thread that needs it, polling at 1 ms with no lock or condition variable (the model's callbacks may run in a fault handler on
the host), bounded by 30 s (`kBudgetMs`). Every wait writes `WAIT ready-gate <gpu|audio>: guest blocked at <where>` and
`... released at <where>, N ms, ready|unavailable` to `boot-ui.log` (through `boot_progress_log_line`); the first kick's
milliseconds are in `READY_GATES gpu_wait_ms=... audio_wait_ms=...` at exit, and `SERVICES_UP` says how long after the guest
thread start the three services were up. Gates end in one of three ways:

- ready: the guest goes on with the service;
- unavailable (the service failed: `AUDIO_FAIL`; display open failed; the guest thread could not start; user quit, via
  `ngb_boot_request_stop`; or the 30 s budget ran out): the guest goes on without it and a service that arrives late is not
  installed (`GATE_LATE`). Display failure ends in the console fallback, which now waits for the already running guest instead
  of booting a second time (`console_fallback(..., &job)`), shows the status and keeps '+' working;
- never armed: unchanged behaviour.

### 11.2 What stays correct

- **'+' during the overlap.** The pad is read between the three steps (`poll_early_quit`): a '+' skips audio start and ends
  the first loop pass into the existing bounded shutdown (guest stop request, which also releases every pending gate).
  Blocking driver calls (`viInitialize`, `vkCreateDevice`) cannot be interrupted, as before.
- **#153 black screen.** Unchanged: the boot UI is hidden until a trigger (8 s without a game frame, stall, Y, details option);
  the stage clock starts at `Start`, and the display shows black from its first present.
- **Stages never go back.** `boot_progress_set_background` sets Graphics and Audio only while the boot is before the kernel;
  later it is a tick, so the first-draw detection (Kernel or GuestStart to FirstDraw) is not broken by a late audio start.
- **#152 memory layout.** Untouched (bounds-checked accesses, no reserved space). The memory plan runs before the guest thread,
  so both threads allocate against the same plan; the order of the Vulkan device and the guest RAM allocations is now
  concurrent, which the host cannot show (U, to read from `MEM_STATS` on the console).
- **Fresh card.** The first process reaches `HalReturnToFirmware(2)` about 7 ms (P) after its guest start, long before the
  display is open. `main` checks this right after the display opens and relaunches from there (`RELAUNCH ... early=1`):
  renderer and audio are never started in that process.

### 11.3 Expected console saving (an estimate, not measured on a console)

What the host can show (section 9.1, A57 est. = E x 3.3): the guest needs about 10.5 ms (E) from `main` to the entry and
at most 41 ms more until its first flip, so the first kick is at most about 52 ms E, 170 ms on the A57 estimate. The gate
then holds the guest until the services are up; the console-only init is 0.5 to 1.6 s (9.3: display, NXVK 0.3 to 1 s, renderer,
cache blob, audio 0.2 to 0.6 s). So the overlap hides the guest's own pre-kick work, not the whole init:

| Case | Saving (estimate, U) | Why |
|---|---|---|
| second launch (title menu path) | **0.15 to 0.4 s** | the guest's pre-kick work (about 0.17 s A57 est. plus its SD reads: XBE, archive index, `partition0.img`, not measurable here) now runs inside the init instead of after it |
| fresh card, first process | **0.2 to 0.6 s** more | renderer and audio never start in the process that only reboots (the display open still runs) |
| fresh card, total | **0.35 to 1.0 s** | both of the above |

The 0.3 to 1 s range first asked for is therefore only reachable on a fresh card; on a second launch the guest reaches its first
kick too early to hide more than its own start-up. The next lever is making the init itself shorter (rank 2, read the real
`SERVICES_UP` and `READY_GATES` lines from a console `boot-ui.log`: `gpu_wait_ms` is the part of the init the guest still
waits for, and `SERVICES_UP` minus `gpu_wait_ms` is what the overlap has hidden). Host cost of the gates: one acquire load
per NV2A put write and per VP frame until the first one passes; nothing measurable.

Tests: `tests/devices/test_devices_ready_gate.cpp` (the gate: never armed, opened late, failed, budget, quit; NV2A: the guest blocks
at the first kick until the tap is installed, then the tap is attached and sees every method; a failed or hung renderer
releases the guest; APU: the same for the first audio frame), also under TSan (`make -C src/devices tsan`), and
`tests/boot/test_boot_progress.cpp` (background stages never move the stage back). `main.cpp` itself builds only in the
switch-nro job (CI).
