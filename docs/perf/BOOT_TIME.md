# Boot time: where it goes, and what to change

Owner: `perf-engineer`. Measurement and research only (2026-12-17); no behaviour change except two local diagnostics
(`[boot] stage_ms` log line, `tools/host-boot --boot-times`). Number labels as in [PERFORMANCE.md](../architecture/PERFORMANCE.md):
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
