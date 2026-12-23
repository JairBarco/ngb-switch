# Locked 30: pacing audit and how others hold it

Status: research note, 2026-12-23. Goal (founder): the game never drops below 30 fps, fights included. An automatic
load-shedding ladder is allowed when it only engages under load.

Inputs: the rc11b console log `diag-007` (build ca5b25a6, OLED handheld, 12 min, Custom preset: 2.25x, 2x MSAA, 8x
filtering, 60 fps target), the rc11 log `diag-006` (30 min), and the code at `ca5b25a`. Console numbers are from those
two logs. Nothing in this note was measured on the host harness. External facts carry their source; a claim marked
"unverified" had no source we could read.

Related: [NEXT.md](NEXT.md), [NEXT_PACING_MODEL.md](NEXT_PACING_MODEL.md), [UNDER30.md](../perf/UNDER30.md),
[HITCHES.md](../perf/HITCHES.md), [QUALITY_KNOBS.md](../perf/QUALITY_KNOBS.md).

## 1. Summary

- The average is not the problem. In level scenes the GPU takes 10.6-16.0 ms per flip and the render thread 6.7-10.2 ms.
  The drops are single long frames: 98 hitches of 50 ms or more in the 8 minutes of level play (12 a minute).
- 60 % of those (59) are guest code: the GPU and the render thread are idle and the guest is not waiting on anything
  we measure. 31 % (30) are GPU spikes of 42-75 ms in one frame. The rest: 5 texture uploads, 3 render split, 1 render
  thread.
- The session ran with a 60 fps target, so dynamic resolution used a 16.7 ms budget while the game itself ran at the
  30 cadence for 85 % of level frames. The scaler did not thrash (15 changes in 12 min), but it sat at its 1.0 floor for
  most of the level and had no headroom rule at all in the movie.
- In the prologue movie the scale stayed at 2.25 for 86.8 s with the GPU as the limit. The controller did not see it:
  it reads GPU timestamps (10.75 ms per flip) while the render thread waited 15.12 ms per flip on the fence. That scene
  alone produced 177 of the run's 336 hitches.
- Stable 30 was on and never left level 0: 57 of its 60 late windows were classed CPU bound, because it gates on the
  window mean, which hides the spikes.

## 2. Pacing and budget audit

### 2.1 What drives what

| Piece | Source | Target in diag-007 |
| --- | --- | --- |
| Presenter swap interval | `present::plan_pacing(fps_mode)`: 1 at 60, 2 at both 30 modes | 1 (Custom has `fps_lock=60`) |
| Game cadence (60 or 30) | `rt::GameSpeed` (ADR 0040), Auto mode: interval two after 2 frames over 1.15 periods of guest busy time, back to one after 45-360 frames under 0.85, or 20 frames under 0.60 (the light path, #297) | mixed |
| Dynamic resolution budget | `gfx::dyn_res_budget_ms(fps_cap, knee)` = min(1000 / fps cap, 20 ms) | 16.7 ms |
| Stable 30 | `gfx::Stable30Controller` on presented frame time, GPU gate 18 ms mean | level 0 throughout |

The budget follows the preset's fps cap, not the cadence the game is really at. `budget_ms=20.0` in diag-006 is the
same formula on a 30 fps profile (33.3 capped by the 20 ms knee). So the answer to "does the controller pick 60-vblank
pacing with a 16.7 ms budget" is yes, whenever the preset's target is 60. Balanced handheld also has `fps_lock=60`.

### 2.2 What the scaler did

`RENDER_SCALE` at the end of diag-007: `changes=15`, time at scale 2.25: 86.8 s, 2.0: 6.5 s, 1.75: 7.6 s, 1.5: 47.4 s,
1.25: 97.0 s, 1.0: 362.2 s (the floor for a ceiling above 720p).

- No thrash. Three step-ups were undone (1.75 -> 1.5 once, 1.25 -> 1.0 twice, at `gpu_ms` 15.8-21.5 against 16.7) and
  the 10 s lockout engaged once. Each change re-creates the render targets.
- No headroom. The step-down threshold is 0.95 x budget = 15.9 ms of GPU time out of a 16.7 ms frame. That leaves
  0.8 ms for everything the timestamps do not cover. Unreal's controller, for comparison, keeps an explicit GPU headroom
  percentage of the budget and has a panic rule after a number of consecutive over-budget frames
  ([Unreal dynamic resolution](https://dev.epicgames.com/documentation/en-us/unreal-engine/dynamic-resolution-in-unreal-engine)).
- Slow to react. A step down needs two 500 ms windows over the threshold, then a 2 s cooldown before the next.
- Blind in the movie. Minute 3 of the log: `gpu_ms=10.75`, `fence_ms=15.12`, `busy_ms=15.03`, 3322 flips (55 a second),
  scale 2.25. The founder's video of this scene shows the overlay at GPU 20-26 ms and 36-47 presented fps. The
  timestamp queries cover the game's passes only, so the controller saw a GPU with room. `HITCH` lines there are all
  alike: 65-66 ms, `split_wait_ms` 46-48, `gpu_ms` 33.

Raising the budget to match the 30 cadence is not recommended. The stall lane found that the simulated-clock scheduler
does not advance guest time while the NV2A device is busy, so GPU time per frame also slows the guest clock. Lower GPU
time is worth more than the scale it buys.

### 2.3 The cadence

`GFRAME_VBL` over the level blocks (minute 5 to 12): 1757 game frames lasted one vblank, 11 528 two, 27 three, 7 four,
302 five or more (the last bucket includes pauses, which the line does not separate). The game is at 30 for 85 % of
level frames, with short visits to 60. `GAME_SPEED_BACKOFF` reports
62 light step-downs to 60 over the run, 60 of them before the level; in the level the backoff threshold went 45 -> 90
-> 180 frames. The Performance preset in the same log (swap interval 2) shows what a real 30 lock looks like:
2221 of 2484 frames in the 33-40 ms bin, p99 39.95 ms.

`UNDER30` at the end: `m1_pct=66.6` (33.3 ms strict), `m1j_pct=96.0` (34.0 ms), `p95_ms=34.1`, `p99_ms=200.9`,
`win_under=18` of 67 ten-second windows.

### 2.4 Why frames drop with the GPU at 11-14 ms

Hitch attribution (#355), diag-007. A hitch is a presented frame of 50 ms or more.

| Cause | Whole run (336) | Level only, min 5-12 (98) |
| --- | --- | --- |
| render split (`with_split`) | 180 | 3 |
| guest code (`with_guest`) | 115 | 59 |
| GPU (`with_gpu`) | 30 | 30 |
| texture upload | 5 | 5 |
| pacer reanchor | 2 | 0 |
| worker compile | 1 | 0 |
| render thread | 1 | 1 |
| unexplained | 2 | 0 |
| sync compile, draw wait, target, IO | 0 | 0 |

- **Split, 180.** 177 of them fall in minutes 3-4, the prologue movie at scale 2.25 (section 2.2). Not a level problem.
- **Guest code, 59 in the level.** Frames of 65-155 ms with `gpu_ms` 0-16, `render_busy_ms` 0-5, `guest_wait_ms` 0-2 and
  `io_blocked_ms` 0 (one frame: 15.9). They come in clusters of 3-4 within two or three seconds (t = 240, 343, 390, 490, 610, 680 s),
  roughly one cluster every 50-100 s. The logs do not say what the guest is doing. Candidates: the game's own asset
  setup at area or encounter boundaries, or the scheduler's device hold (stall lane). The profiler was off in this run
  (`UNDER30 cls=gameplay ... why=profiler_off`), so there is no per-class split and no hot symbol.
- **GPU, 30.** Fights at scale 1.0-1.25: `gpu_ms` 42.3, 74.8, 58.5, 46.9, 49.0, 59.9, 45.9 in single frames, with
  `render_busy_ms` 23-72 and the guest waiting 31-134 ms. Bursts of one to three frames. The half-second mean never
  shows them.
- **Compiles are solved.** 878 recipes, 877 prewarmed, 3 on demand, `sync_compiles=0`, `draw_waits=0`, one hitch.

diag-006 (rc11, 30 min) for comparison: 1441 hitches, of which 749 unexplained (before #355), 445 reanchor (fixed by
#354: 2 in diag-007), 202 split.

## 3. How others do it

### 3.1 Shader and pipeline stutter

- **Dolphin** could not precompile: "roughly 5.64 x 10^511 potential configurations of TEV unit alone". Its answer is an
  interpreter shader on the GPU compiled at game start; hybrid mode draws with it while the specialised shader compiles
  in the background. The older alternative skips the draw instead, which trades stutter for pop-in
  ([Ubershaders](https://dolphin-emu.org/blog/2017/07/30/ubershaders/)).
- **RPCS3** has the same split: "Async with Shader Interpreter (no stalls)"
  ([libretro docs](https://docs.libretro.com/library/rpcs3/)); the interpreter takes over "when no shader is available
  and the compiler has yet to finish generating one" ([PR 8106](https://github.com/RPCS3/rpcs3/pull/8106)).
- **yuzu** added a disk pipeline cache with parallel building on "all CPU threads, save for one"
  ([Jul 2021](https://yuzu-mirror.github.io/entry/yuzu-progress-report-jul-2021)), keeps its own copy of the driver's
  Vulkan cache ([Jan 2023](https://yuzu-mirror.github.io/entry/yuzu-progress-report-jan-2023)), and cut permutations with
  dynamic-state extensions ([Dec 2022](https://yuzu-mirror.github.io/entry/yuzu-progress-report-dec-2022)).
- **Ryujinx** rebuilds its disk shader cache at boot after an invalidating event
  ([Wccftech](https://wccftech.com/ryujinx-nintendo-switch-emulator-now-has-disk-based-shader-cache/)).
- **xemu** caches GL program binaries on disk
  ([shaders.c](https://raw.githubusercontent.com/xemu-project/xemu/master/hw/xbox/nv2a/pgraph/gl/shaders.c)). Its Vulkan
  backend keeps the pipeline cache in memory only; disk persistence is an open PR that reports about 557 ms of compile
  stalls on a cold run against about 46 ms seeded ([PR 2993](https://github.com/xemu-project/xemu/pull/2993)). No async
  compile or ubershader was found in xemu (unverified).
- **Khronos**: "Create known pipelines early"; never at draw time without a cache
  ([pipeline cache sample](https://docs.vulkan.org/samples/latest/samples/performance/pipeline_cache/README.html)).
  `VK_EXT_graphics_pipeline_library` allows a fast link first and the optimised pipeline from a background thread
  ([Khronos blog](https://www.khronos.org/blog/reducing-draw-time-hitching-with-vk-ext-graphics-pipeline-library)).

Us: we already have all of it (uber fragment shader, specialised twins on workers, recipes on the SD card, the driver
cache blob, a first-launch prewarm). The log confirms it: one compile hitch in 12 minutes. What is left is a quality
matter, not a pacing one: `uber_draws=1646` and `fallback_frames=1372`.

### 3.2 Dynamic resolution and frame-time control

- **Unreal** drives the screen percentage from the previous frames' GPU time with a frame budget (default 33.3 ms), a
  headroom percentage, a history, a panic drop after consecutive over-budget frames, a minimum change period, and a
  separate screen percentage when the frame is CPU bound
  ([docs](https://dev.epicgames.com/documentation/en-us/unreal-engine/dynamic-resolution-in-unreal-engine)).
- **Shipped Switch ports** scale far: Doom Eternal 720p-540p docked and 612p-360p handheld at 30 fps
  ([Digital Foundry via MNN](https://mynintendonews.com/2021/01/17/digital-foundry-doom-eternal-docked-is-720p-540p-handheld-612p-360p-and-30fps/));
  Wolfenstein II from 720p down to 640x360
  ([Nintendo Life](https://www.nintendolife.com/news/2018/07/video_digital_foundry_gives_panic_buttons_wolfenstein_ii_port_the_tick_of_approval)).
  Both are secondary reports.
- **PPSSPP** auto frameskip skips a frame when the current frame time is past the next frame time, at most 8 in a row
  ([sceDisplay.cpp](https://raw.githubusercontent.com/hrydgard/ppsspp/master/Core/HLE/sceDisplay.cpp)); the docs call it
  "not generally recommended" outside very low-power devices
  ([docs](https://www.ppsspp.org/docs/settings/graphics/)).

Us: the floor of a preset above 720p is 1.0 (480 lines) and the controller has no headroom and no panic rule. Shipped
30 fps Switch games go to 360 lines. Our ladder below 1.0 (0.875, 0.75, 0.6) exists, but only presets at or under 720p may use it (floor 0.75,
Performance 0.6), and Stable 30 level 4 (0.667 + FSR 1).

### 3.3 Frame pacing at 30

- Digital Foundry on bad pacing: "Frames should arrive paced at clean 33ms intervals, but instead they persist for 16ms,
  33ms or even 50ms" ([quote](https://gamrconnect.vgchartz.com/post.php?id=8175138)). Doom on Switch had the same pattern
  at launch ([Nintendo Life](https://www.nintendolife.com/news/2017/11/digital_foundry_gives_its_full_analysis_of_doom_on_nintendo_switch)).
  The fix is to present on a fixed vblank count.
- It costs latency: the unofficial FromSoftware pacing patch measured 78 ms more input lag in Bloodborne
  ([Wccftech](https://wccftech.com/fromsoftware-games-get-frame-pacing-stutter-fix-on-hacked-ps4-consoles/)).
- Switch games pace with a present interval counted in 60 Hz vblanks
  ([yuzu Jan 2023](https://yuzu-mirror.github.io/entry/yuzu-progress-report-jan-2023)).
- Khronos and Samsung: FIFO with three swapchain images; with two, a 20 ms frame is shown at 30 fps
  ([swapchain sample](https://docs.vulkan.org/samples/latest/samples/performance/swapchain_images/README.html),
  [Samsung](https://developer.samsung.com/sdp/blog/en/2019/07/26/vulkan-mobile-best-practice-how-to-configure-your-vulkan-swapchain)).
- yuzu: a fence-manager delay caused stutter "even if the framerate counter showed a solid 30 or 60 FPS"
  ([Jul 2021](https://yuzu-mirror.github.io/entry/yuzu-progress-report-jul-2021)).

Us: swap interval 2 exists and works (section 2.3). The swapchain already asks for three images
(`present::swapchain_image_count`). The 16/33/50 pattern is what a 60 target gives a game that mostly runs at 30.

### 3.4 Degradation ladders

- **Unity Adaptive Performance** orders its scalers by visual impact and picks by bottleneck (CPU, GPU, fill rate):
  resolution is low impact, frame rate high; others are LOD, shadow cascade / distance / quality / resolution, MSAA,
  transparency ([guide](https://docs.unity3d.com/Packages/com.unity.adaptiveperformance@5.1/manual/user-guide.html)).
- **Unreal** scalability groups: shadow resolution and cascades, effects, anisotropy 0/2/4/8, mip bias
  ([reference](https://dev.epicgames.com/documentation/en-us/unreal-engine/scalability-reference-for-unreal-engine)).
- **Android ADPF**: thermal headroom forecast, reduce work before throttling
  ([thermal](https://developer.android.com/games/optimize/adpf/thermal)).

Us: Stable 30 has the ladder (scale floor, MSAA off, 1-tap shadows, sub-native + FSR 1, filtering 1x) and a CPU / GPU
bottleneck gate. The gate is the weak part (section 2.4).

### 3.5 Clocks, threads, waits

- Official Switch configurations: CPU 1020 MHz; GPU 307.2 / 384 / 460.8 MHz handheld and 768 MHz docked only; boost
  mode CPU 1785 MHz with GPU 76.8 MHz ([switchbrew PTM](https://switchbrew.org/wiki/PTM_services)). sys-clk: 460 MHz is
  the handheld maximum, 921 MHz the absolute one
  ([README](https://github.com/retronx-team/sys-clk/blob/master/README.md)).
- Horizon thread priority 0-0x3F, lower is higher; cores 0-3 ([switchbrew SVC](https://switchbrew.org/wiki/SVC)).
- DuckStation sleeps while more than 1 ms remains, then spins
  ([commit](https://github.com/stenzek/duckstation/commit/ae0d60fcd8976a0d3e682f4cdd12ae2e41d5721c)).
- Shield ports: Doom 3 BFG shipped with "no changes to the renderer from the PC version"
  ([NVIDIA](https://developer.nvidia.com/content/bringing-doom-3-bfg-edition-nvidia-shield)). What Borderlands and Tomb
  Raider cut on Shield: unverified.

Us: roles are pinned and prioritised (`platform::plan_cores`, guest alone on its core). The pusher lock is not a cost:
`lock_wait_ms=551.5` over 12 minutes, `lock_max_us=60.0`. diag-007 ran with the GPU at 614 MHz (another lane).

## 4. Ranking for us

Gain is the share of the 98 level hitches a lever can reach, or the stated number. "Lane" means another lane owns it.

| # | Lever | Reach (our logs) | Risk | State |
| --- | --- | --- | --- | --- |
| 1 | Guest-wait elimination: scheduler device hold, guest-code hitches | 59 of 98 level hitches (60 %); clusters of 65-155 ms | medium (guest timing) | stall lane (`NGB_SCHED_DEVICE_HOLD_MS`). Needs one console run with the profiler on to name the guest work |
| 2 | GPU spike shedding in fights | 30 of 98 (31 %); 42-75 ms frames | low when gated | #358 PCF budget (opt-in); Stable 30 spike gate (PR, this lane) |
| 3 | Fence-aware dynamic resolution | 177 hitches in the 2.25x movie; 86.8 s GPU bound unseen | low, opt-in | PR, this lane (`NGB_DYN_RES_FENCE_MS`) |
| 4 | 30 Hz present (swap interval 2) while the game is at 30 | cadence: 85 % of level frames already at 30; Performance preset p99 39.95 ms | image unchanged; latency up to one vblank; changes a default | proposal 5.1, supervisor |
| 5 | Dynamic-resolution headroom and panic rule | today 0.8 ms headroom at 60; 2.5-3 s to react | low | proposal 5.2 |
| 6 | Movie scale cap | movie frames are 720x480 drawn into 1620x1080 2x MSAA | low; image change in movies | proposal 5.3 |
| 7 | Per-draw cost model, preemptive shed | the same 30 spikes, before they land | high (needs pass classification) | proposal 5.4; first step `NGB_PGRAPH_GPU_PASSES=1` on the console |
| 8 | Texture cache keep-warm | 5 hitches; 326 re-uploads with 10 of 768 MB in use | low | proposal 5.5 |
| 9 | Stable 30 level undo | host model: level 4 for 415 of 457 s, no gain | low, opt-in mode | PR, this lane |
| 10 | Next-scene asset prefetch | `with_io=0`; 3.2 s blocked in 12 min, longest 48.6 ms; hit rate 0.925 | low | no pacing gain now |
| 11 | Full pipeline precompile | 1 compile hitch; 877 of 878 prewarmed | none | done |
| 12 | Triple buffering | level fence wait 0.03-1.8 ms per flip; three images already | latency | no gain now |
| 13 | Async upload on a second queue | `upload_ms` at most 0.99 per flip (movie), 0.00 in the level | medium | no gain now |
| 14 | Core affinity, priorities, pusher park | lock wait 0.08 % of the run; park cost more on the host (55 -> 140 ms) | low | no gain now |
| 15 | GPU clock | 614 MHz in this run against a 921.6 request | - | OC lane |

Items 1 and 2 cover 91 % of the level hitches. Nothing below item 9 can move the founder's number.

## 5. Proposals not implemented here

### 5.1 Present at 30 while the game is at 30

When the preset targets 60 and `GameSpeed` has been at interval two for N seconds, switch the presenter to swap
interval 2 (and back with the game). Today the display takes whatever arrives on any vblank, which is the 16/33/50
pattern of section 3.3. Cheaper alternative: make 30 the handheld default of Balanced and Quality. Both change what
the player sees by default, so the supervisor decides. Console A/B: `UNDER30 m1_pct`, `judder_pm`, `GFRAME_VBL`.

### 5.2 Headroom and a panic step

Step down at 0.85 x budget instead of 0.95 at a 60 target, and drop at once when a single window is over 1.5 x budget
(today: two windows, then two steps). Follows Unreal's headroom and panic rules. Behind a flag first; the dyn-res unit
model covers it.

### 5.3 Movies at no more than native scale

A movie frame is 720x480. With movie FSR on, drawing it into the preset's supersampled, multisampled target buys
nothing. Cap the scale at 1.0 while the movie decoder is the only source of draws. Needs the scene class the UNDER30
lines already use.

### 5.4 Per-draw cost model

The fight spikes are one to three frames long, so no controller that reacts to measured frame time can remove the first
one. A model would count, per frame, the shadow-map draws and the blended pixels, and shed before the frame is submitted: fewer PCF taps (#358 does this for
shadow draws), a cap on blended overdraw, bump mapping off. It needs the per-pass GPU table from the console first
(`NGB_PGRAPH_GPU_PASSES=1`); without it the weights are guesses.

### 5.5 Textures evicted with the budget empty

`GPU tex_mb=10.4 tex_budget_mb=768.0 tex_evicted=909` and `TEXTURES reuploads=326`: textures are dropped by age with
1 % of the budget in use, then uploaded again. Keeping them until the budget fills would remove the re-uploads. Five
hitches at most.

## 6. What to ask of the next console run

1. Profiler on (so `UNDER30 cls=fight` and `cls=gameplay` exist) and `NGB_PGRAPH_GPU_PASSES=1`.
2. One run with a 30 fps preset, one with the 60 target, same route: `UNDER30`, `GFRAME_VBL`, `HITCHES`.
3. `NGB_DYN_RES_FENCE_MS=4` through the prologue: `DYN_RES ... fence_downs=`, time at scale 2.25.
4. Stable 30 on through two fights: `STABLE30 ... spike= hold_reverts=` and the level times.
