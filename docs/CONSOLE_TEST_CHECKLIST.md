# Console test checklist (final install test)

Every item still marked "awaiting console run" across [M1-M6](ROADMAP.md) and the open console questions in
[OPEN_QUESTIONS.md](OPEN_QUESTIONS.md), in the order to run them. Build and install first with
[FINAL_BUILD.md](FINAL_BUILD.md). The Mac emulator is out of scope.

**What you may share:** text logs (`diag.json`, `logs/*.log`, CSVs) and photos of the screen. **Never** attach a
`.nro`, anything from `game/`, `gen/` or `dist/`, or `boot.log` (the M4 boot log can name game files and addresses;
photograph the on-screen report instead). Run everything in **application mode** (open the homebrew menu through a
game title), at **stock clocks**, battery above 50 % or on the charger, and do not change any clock setting.

The console package also carries a short `TEST-CHECKLIST.txt` for the first run (boot, video, audio, input, save/load,
fps feel per preset, memory, how to report); the sections below are the full list.

## 0. SD card layout

```
sdmc:/switch/ngb-switch/        game NRO from dist/sd/ (ngb-switch.nro, game/, saves/, cache/, logs/)
sdmc:/switch/ngb-hello/         ngb-hello-fb.nro  and  ngb-hello-vk.nro   (renamed from ngb-switch.nro)
sdmc:/switch/ngb-diag/          ngb-diag.nro
sdmc:/switch/ngb-sched/         ngb-sched.nro
sdmc:/switch/ngb-bench/         ngb-bench-nxref.nro, -o3, -lto, -recipe_v1 (CI artefact "ngb-bench")
```

Pass: all folders exist and each NRO appears in the homebrew menu. After each run, copy the named files off the SD
card to the Mac before the next run overwrites them (`diag.json` and `diag.log` are rewritten on every run).

## 1. ngb-diag, handheld: PC-6, BENCH-1, MEM-1 (run 1 of 2)

- **Run:** undocked, launch `ngb-diag`. Wait for the summary screen (the spin and the guest-window probes take a
  few seconds). Photograph the screen. Press `-` for the controller viewer and press every button once, then `Y`
  for the audio test tone, then `+` to exit. Rename `diag.json` to `diag-handheld.json` and `logs/diag.log` to
  `diag-handheld.log` on the Mac.
- **Look for:**
  - PC-6: `executable memory: type=... executed=1`. In `diag.json`: `executable_memory.executed_generated_code`
    true, `rw_rx_alias_distinct` true, all five `syscall_hints` hinted.
  - BENCH-1: `guest window: base=0x... backing=... b2=1`. In `diag.json`: `guest_window.reserved` true,
    `range_free` true, `tail_unmapped` true, `rw_ok` true, `b2_load_ok` true.
  - MEM-1: `mmio fault: resumed=1 load=1 store=1 <n> ns/fault, <m> ns direct`. In `diag.json`: `mmio_fault`
    `handler_entered`, `resumed`, `load_ok`, `store_ok` true and `ns_per_fault` filled.
  - Clocks: CPU 1020.0 MHz, GPU at most 768 MHz, EMC at most 1600 MHz (the bench's own "stock" rule). Cores mask
    `0x7`.
  - Saves path: `diag.json written (final): ok` in the log (atomic write to the SD card).
- **Attach:** `diag-handheld.json`, `diag-handheld.log`, the summary photo.
- **Pass:**
  - PC-6 yes if the generated code ran. If `executed=0`, record "no runtime codegen" (that is the default answer,
    nothing else changes).
  - BENCH-1 yes if `reserved`, `range_free`, `rw_ok` and `b2_load_ok` are all true. Otherwise record which one
    failed; the fallback is the page-checked path (ADR 0009 B2).
  - MEM-1 yes if `resumed`, `load_ok` and `store_ok` are true. **If the console crashes or freezes at the fault**,
    that is the answer "no": relaunch, `diag.json` ends at the note `checkpoint: about to fault on purpose`. Attach
    that file. To get the other results anyway, create an empty file `sdmc:/switch/ngb-diag/nofault` and run again.
  - Record `ns_per_fault` and `ns_per_direct_call` (stock-clock fault cost, MEM-1).

## 2. ngb-diag, docked, and the dock switch (run 2 of 2)

- **Run:** dock the console, launch `ngb-diag` from the dock. When the summary shows, **undock and redock once**
  while the viewer is open. Press `+` to exit. Rename the files to `diag-docked.json` and `diag-docked.log`.
- **Look for:** `operation_mode` and `performance_mode` differ from run 1 (console versus handheld). In the log,
  lines `applet action ResolveSettings (handheld)` and `(docked)` after each switch, and `PauseGame`/`ResumeGame`
  or `StopPresenting`/`ResumePresenting` pairs if the console sent them.
- **Attach:** `diag-docked.json`, `diag-docked.log`.
- **Pass:** the dock and undock each produced one `ResolveSettings` action with the right mode, nothing crashed,
  and items 1's PC-6, BENCH-1 and MEM-1 answers are the same docked (note any difference). Also record
  `performance_mode` docked clocks (read only).

## 3. ngb-sched

- **Run:** launch `ngb-sched` (handheld), wait for the end message, press `+`.
- **Look for:** `All replays match` (not `REPLAY MISMATCH`) on screen.
- **Attach:** `sdmc:/switch/ngb-sched/sched.csv` and, only if it says `REPLAY MISMATCH`, the `trace-*.csv` files, plus
  a photo.
- **Pass:** all scenario replays match the recorded traces on the console (ADR 0014). Record the timing columns.

## 4. ngb-bench and G2 at stock clocks: handheld and docked, BENCH-2

- **Run:** for each flag set `nxref`, `o3`, `lto`, `recipe_v1`, in the order A B B A (`nxref`, `o3`, `o3`,
  `nxref`, then `lto`, `recipe_v1`, `recipe_v1`, `lto`), launch the NRO, press `A` and wait a few minutes (to run
  unattended put `autostart=1` in `sdmc:/switch/ngb-bench/config.txt`). Do the whole set **handheld**, then
  the whole set **docked**. Do not run anything else meanwhile. On the Mac:
  `python3 bench/scripts/analyze.py --ref nxref <the CSVs under a folder in the repository clone>` (see
  [bench/README.md](../bench/README.md)).
- **Look for:** `clock_ok` true on every row (the app never changes clocks, so it flags rows at non-stock clocks);
  the proxy-to-A57 factor against the assumed 10 (PERF-2); `armGetSystemTick` cost (decides poll 64 versus 256,
  F4); TLS cost under `-mtp=soft` (ADR 0009 B4); the lever results for levers 2, 3, 4 and 7 (old G0 criterion,
  at least 30 %).
- **Attach:** the CSVs `sdmc:/switch/ngb-bench/<flagset>-<time>.csv` (both modes), the analysis tables as text.
- **Pass (G2 proxy part):** every kept row has `clock_ok`; handheld and docked sets are both complete; the factor
  and the lever table are recorded in [BENCH_RESULTS.md](architecture/BENCH_RESULTS.md) and
  [FRAME_BUDGET.md](perf/FRAME_BUDGET.md). **Not measurable yet:** the game's own frame time at stock clocks in
  handheld and docked. The game NRO now has a presenter loop and a first renderer (item 9), but the title does not
  reach gameplay and the `ngb-rt-bench` NRO is still to be written, so the 30 fps and 60 fps gate numbers (ADR 0004
  tables) stay open (G1/G2).

## 5. Hello NRO, framebuffer: boot, display, dock switch, overlay combo (M1, M6)

- **Run:** launch `ngb-hello-fb` handheld. You should see the hello screen. Press any button. Hold **Minus + R**
  (the overlay combo, ADR 2-Q7): the settings overlay opens. Move through it (D-pad, `A`), change a value, switch
  pages with `ZL`/`ZR`, close with `B` or the combo again. Dock, then undock. Press `+`. Photograph the hello
  screen, the open overlay handheld and the open overlay docked.
- **Look for:** `NGB_HELLO` lines in `sdmc:/switch/ngb-switch/logs/hello.log`: `START`, `VK_DEVICE_SKIPPED`,
  `DISPLAY_OK backend=... mode=handheld 1280x720`, `CLEAR_OK`, `BUTTON_READ`, `MODE_CHANGE mode=docked 1920x1080`
  then `mode=handheld 1280x720`, `EXIT_REQUESTED`, `EXIT_OK`. No `FAIL`.
- **Attach:** `hello.log` (rename it `hello-fb.log`), the photos.
- **Pass:** every milestone above appears once in order; the picture is the reviewed hello screen (compare with
  `tests/present/golden/hello-handheld.png`, `hello-docked.png`, `hello-overlay-open.png`); the overlay opens and
  closes with the combo, the game input is not leaked while it is open (nothing else reacts to the combo's buttons),
  the screen is the right size after each dock change with no black frame longer than a second; `+` returns to the
  homebrew menu. A launch with no input exits by itself after 30 s with `EXIT_REQUESTED`.

## 6. Hello NRO, Vulkan on NXVK: "Vulkan hello" (M1)

- **Run:** launch `ngb-hello-vk` handheld, then docked (dock it while it runs), then `+`. Rename the log
  `hello-vk.log`.
- **Look for:** `VK_DEVICE_OK` and one `VK_FEATURES` line (extended dynamic state 1/2/3 and sub-features, shader_object, pipeline library, timeline semaphores; report only) and one `VK_CAPS` line (dynamic rendering, synchronization2, push descriptors,
  anisotropy), `DISPLAY_OK backend=vulkan ...`, `CLEAR_OK ... path=gpu-clear`, `MODE_CHANGE` at the dock with the
  swapchain recreated.
- **Attach:** `hello-vk.log`, a photo of the screen.
- **Pass:** a Vulkan device and swapchain open on the console, the GPU clear shows (the clear colour fills the
  screen), the capability line is recorded, and the dock change keeps rendering. `VK_DEVICE_FAIL` with a framebuffer
  fallback is a **fail for NXVK** (the app still works): attach the log, the line says which step failed.

## 7. Settings persistence (M6)

- **Run:** launch the game NRO (item 9) handheld. Open the overlay with **Minus + R**, change a Graphics value and
  one Input value, save from the Save page, close the overlay, press `+`. Launch again and open the overlay. Then
  dock and open it once more. Last, on the Mac, replace `sdmc:/switch/ngb-switch/settings.toml` with a few random
  bytes and launch once more.
- **Look for:** in `sdmc:/switch/ngb-switch/boot-ui.log`: `SETTINGS_LOADED path=... ok=1`, `SETTINGS_SAVED`,
  `SETTINGS_APPLIED mode=handheld ...` and, after docking, `MODE_CHANGE mode=docked` with `SETTINGS_APPLIED
  mode=docked render=...`. After the corrupt file: `ok=0 ... corrupt_kept=1`, a `settings.toml.bad` beside it, and
  the overlay shows defaults with a warning on its Info page.
- **Attach:** `boot-ui.log` from each launch (rename them), `settings.toml` (it holds only our settings).
- **Pass:** the changed values are there after the restart; the docked and handheld profiles switch on the mode
  change; the corrupt file is kept as `.bad` and the app starts with defaults.

## 7b. Controls layouts, quality presets, frame-time readout (ADR 0029)

- **Run (each layout, on a Pro Controller and on handheld Joy-Cons):** open the overlay with Minus + R, Input page, pick Switch, then
  Xbox, Classic, Custom (set Xbox Y to ZR and check the diagram). Close the overlay and press every face button, L, R, ZL, ZR, Plus,
  Minus and both stick clicks in a game menu where the effect is visible. Reopen with Minus + R while Custom is active. Edit the
  Custom table so Minus is Xbox A: the chord must still open and close the menu.
- **Run (each preset, docked and handheld):** Graphics page, pick Performance, Balanced, Quality; for each turn the frame-time readout
  on and play one minute in a busy area. Record the fps shown (average and P99) and whether it says "within budget". Try Enhanced:
  it must refuse until the readout has shown headroom (expected: refuses while the build reports no work time).
- **Look for:** the layout applies without a restart; the diagram matches what the buttons do; the preset row reads Custom after
  you change one value; resolution presets show the 10 s keep-or-revert dialog; `settings.toml` has `layout_preset`, `[controls]`
  and `frame_time_hud`.
- **Attach:** `settings.toml`, `boot-ui.log`, a photo of the readout per preset (no game content beyond the screen photo you keep).
- **Pass:** every layout matches its diagram on both controllers; the chord works under every layout; each preset's fps and P99 are
  recorded; no preset changes by itself.

## 8. Saves (M2/M4)

- **Run:** the atomic SD write already ran in items 1 and 2 (`diag.json`). Power the console off and on, and open
  the SD card on the Mac.
- **Look for:** `diag.json` complete and valid JSON after a normal exit; no `.part` or temporary leftovers beside it.
- **Attach:** nothing more.
- **Also look for:** after item 9, the folders `saves/TDATA/<title id>/` (T:\) and `saves/UDATA/<title id>/` (U:\)
  next to the game NRO, and the line `SAVE_PATHS E=... T=saves/TDATA/<id> U=... failed=0` in `boot-ui.log`.
- **Pass:** the file is intact and the save folders exist. **Awaiting:** a game save under `saves/TDATA/<title id>/`
  that loads after a restart (M4 criterion); the game does not get that far yet.

## 9. Game NRO: display, renderer, overlay pause, boot to title (M3/M4/M5/M6)

- **Run:** launch `sdmc:/switch/ngb-switch/ngb-switch.nro` from a game title, handheld. Wait up to about 60 seconds
  (the boot has a 60 s guest-time limit). Open the overlay with **Minus + R** while the boot runs, wait 5 seconds,
  close it. Dock and undock once. Photograph the screen at each step, press `+`. Optional: a second run with a
  `--no-vulkan` build (framebuffer and CPU renderer), and one with a `--game-files compress` build for the zpack
  decode (ZPACK-1), noting load time.
- **Look for:** in `boot-ui.log`: `START ... game-build`, `DISPLAY_OK backend=nxvk` (Vulkan build; `framebuffer` on
  the other), `SAVE_PATHS ... failed=0`, `RENDERER kind=vulkan shared-device=nxvk` (or `kind=cpu reason=...`),
  `SETTINGS_LOADED`, then, if the title presents, `FIRST_GAME_FRAME <w>x<h>`. At the overlay: `OVERLAY_OPEN`,
  `GAME_PAUSE requested=1 parked=1` (the guest really stopped), then
  `OVERLAY_CLOSE`. `BOOT_DONE rc=...`, `RENDERER_STATS renderer=... flips=... dropped=...`, `EXIT_OK`. On screen:
  the boot status screen until the first flip, then the title's frames (whatever the first renderer slice can draw)
  under the overlay. The boot report names how far the title ran and, if it stopped, the missing kernel service.
  The target ladder (ROADMAP M4): warnings and logo screens, opening movie with sound, title screen, main menu, new
  game into Chapter 1, no unimplemented-service stop on that path.
- **Core pinning (R-05):** `boot-ui.log` has `THREAD_CORES guest=0 render=1 presenter=2 pusher=1 relocated=0 shared=0 rc=0x0` (the async pusher and the render thread never on the guest's core, ASYNC-2)
  (an `rc` other than 0x0 or a `relocated=1` or `shared=1` is a result to report: the application did not get the
  cores asked for). Verify there is no starvation (the overlay stays responsive and the picture keeps updating while
  the guest runs; no frozen frame or stalled `+`), and measure fps with the overlay stats or `RENDERER_STATS`
  over the same 60 seconds. If it stutters, note it; a build with `-DNGB_CORES_DEFAULT='"off"'` is the comparison.
- **Attach:** `boot-ui.log` and photos only (not `boot.log`). Say which rung of the ladder was reached.
- **Pass today:** the NRO starts, opens the display (Vulkan on the Vulkan build), shows the boot screen and then any
  game frames, the overlay opens over it and parks the guest (`parked=1`), the dock change keeps the picture, `+`
  returns to the homebrew menu and the console did not crash. The title does not see the pad yet (the USB/XID model
  is pending), so pressing game buttons changes nothing. **Pass for M4:** the whole ladder, then a save and a
  restart. Anything short of that is a result, not a failure: report the last rung and the missing service.

## 10. Console questions this closes

| Question | Item | Becomes |
|---|---|---|
| PC-6 executable memory | 1, 2 | confirmed on console (was emulator-verified only) |
| BENCH-1 4 GB window | 1, 2 | confirmed on console |
| MEM-1 fault resume and cost | 1 | answered; sets the cost for ADR 0018 |
| BENCH-2 bench NROs at stock clocks | 4 | done |
| PERF-2 factor 10 | 4 | measured factor |
| GFX-2 vblank source, PC-5 HOME versus sleep | 2, 5 | observe `PauseGame` on HOME and on sleep in `diag.log` (press HOME once during item 2) |
| ZPACK-1 compress as default | 9 | decide after the decode cost is measured |
| M1 hello (framebuffer and Vulkan) | 5, 6 | console confirmed |
| M6 combo, dock sets, persistence, pause | 5, 7, 9 | combo, persistence and the real guest pause confirmed |
| M5 first renderer slice on the console | 9 | `FIRST_GAME_FRAME` and the `RENDERER_STATS` counts |
| M4 boot ladder, G1/G2 game frame time | 9 | awaiting the game reaching the title |

Record results in a PR as text and photos; update the statuses in [OPEN_QUESTIONS.md](OPEN_QUESTIONS.md) and
[ROADMAP.md](ROADMAP.md) from the answers (the owner decides; agents only record).

## 11. Performance strategy v2: console-only measurements (ADR 0030)

These need a game build that reaches gameplay; run them when item 9 passes M4. Stock clocks unless stated, both
handheld and docked, overclock setting Off. Share only the CSV and text logs (frame times, counters, clocks), never
profiles with symbol names, the function order file or the pipeline cache.

| What | How | Decides |
|---|---|---|
| ×10 host-to-A57 factor (PERF-2) on the gameplay window | game NRO with `NGB_PERF=1`, the same scripted window; guest-thread ms per frame | the (E) column of ADR 0030 |
| Register promotion and NEON A/Bs (b, f) | two NROs differing only in the option; guest ms per frame | keep or downgrade items 4-5 |
| Devirtualised indirect calls (d, PERF-16) | two game NROs from the same lift, one built with `NGB_DEVIRT=off`, one with a target set recorded on your own harness run (`ngb icall-sites`); guest ms per frame on the same window; the host showed no change (-0.05 % instructions), the gain is expected through LTO inlining (item 7), so also compare with LTO on | keep the default on, and whether `NGB_DEVIRT_POLY=top` is worth fixing |
| Function order and PGO A/Bs (c) | NRO with and without the order file (`tools/ngb profile --order` on your own harness run writes it under `~/ngb-local/profile`; build with `NGB_FUNC_ORDER=<func_order.ld>`); then the PGO build (ADR 0042: `tools/host-boot/pgo-train.sh` writes a matching profile from the Linux arm64 harness; `ngb install --pgo <out>/pgo` vs `--no-pgo`, same lift): game ms/frame (`PROF` lines) in the Chapter 1 gameplay window, A B B A, stock clocks, handheld | item 7, ADR 0041 item 4 |
| Horizon MMIO fault cost (MEM-1) | `ngb-diag` `probe_mmio_fault` and #92 on/off | how much #92 saves on the console |
| 4 GiB window, big pages, lazy commit (BENCH-1, n) | `ngb-diag`; guest ms with and without big pages | item 16 |
| Memory available, application vs applet (n, MEM-6) | start the game NRO once from a game's title (application) and once from the album (applet); copy the `MEM_BUDGET` line (mode, `limit_mib`, caps, fallbacks) and, in applet mode, `MEM_BUDGET_OVER` and the boot-screen message from `boot-ui.log`; after 10 min of gameplay copy `MEM_STATS` (`used_peak_mib`, heap, code, guest window) | applet support, the planner's fixed figures ([MEMORY_BUDGET.md](perf/MEMORY_BUDGET.md)) |
| Big pages for the guest window (n, MEM-5) | two game NROs, one with the owned window 2 MiB aligned (default) and one with it deliberately 4 KiB-offset; guest ms per frame on the same window | whether alignment buys block mappings on Horizon (no libnx API exposes the page size) |
| Guest window committed vs reserved (n, MEM-4) | `MEM_STATS` `guest_window=cur/peak` after the gameplay window | the size of the Horizon lazy-backing follow-up |
| GPU ms per preset at 307.2 / 460.8 / 768 MHz (i, k, l) | renderer GPU timestamps (×1.627 ns) | preset defaults, item 19 |
| Pipeline prewarm time at first run, and in-frame compiles after it (i) | `RENDERER_STATS` pipeline counters | item 6 (target: 0 in-frame compiles) |
| zpack decode cost while streaming (m, ZPACK-1) | I/O worker CPU % in gameplay | item 11 |
| 30/60 pacing (P99, frames over 33.3 / 50 ms), IMMEDIATE + pacer vs FIFO interval 2 | 10 s rolling frame log | item 9 |
| Input-to-photon latency | high-speed phone camera on a button press, 20 presses | item 9 |
| 30-minute handheld soak (Erista and Mariko if available) | clocks, temperature, battery % per hour, frame times | thermal notes; never an automatic quality change |

## 12. Frame pacing, 30 lock, input latency, work counters (ADR 0031)

Game NRO, any scene that reaches gameplay or the title loop. Results go into `boot-ui.log`; share its `PACING*`,
`VSYNC_EVENT` and `WORK_METER` lines only. Details and the soak plan: [FRAME_PACING.md](perf/FRAME_PACING.md).

- [ ] **Fallbacks taken.** `VSYNC_EVENT ok` (else the presenter blocks on the acquire: one frame more latency);
      `WORK_METER gpu_load=nvhost-ctrl-gpu` (else the readout shows `GPU -` and Enhanced stays locked); the readout's
      `CPU` value is not `-` (thread tick counts readable). Note each one: these are the three unverified calls.
- [ ] **60.** Balanced, docked then handheld, 2 minutes: `PACING fps=60 swap_interval=1 hold=display`; every
      `PACING_STATS` line: `vblanks_1..6` almost all in the first bucket, `late` small. `reanchors` stays 0 only while the game keeps its full
      rate; today's guest is slower than real time (ADR 0030), so it grows (the guest runs late, by design, never in a burst).
- [ ] **30 lock.** Performance (or `fps_mode = "30_present"`): `PACING fps=30 ... swap_interval=2`; `PACING_STATS` intervals
      in the second bucket, `early=0` (no frame shown after one vblank), the game runs at normal speed (a cutscene
      lasts as long as at 60), and motion has no judder by eye. Switch 60 -> 30 -> 60 in the menu without a restart.
- [ ] **Phase lock A/B (rc6, opt-in).** In a scene where the game makes 60 (menus, a light area), and again at the 30 lock:
      5 minutes without and 5 minutes with `NGB_PACE_PHASE_LOCK=1` in `ngb-env.txt`. Compare `PACING_STATS` (`vblanks_1..6`
      repeats in bucket 2 at 60, `late`), `GUEST_STATS` frames shown, and the feel (judder, input lag). With it on the
      line ends `phase_lock=1 locked=1 slack_ms≈8`. Decision owed (FRAME_PACING.md section 8): on by default only if it
      removes judder without adding lag.
- [ ] **Game speed (ADR 0040).** The overlay's first line reads "game N fps  M% speed". In the first mission at the
      default frame rate (60, Auto), `GUEST_STATS speed_pct` stays at 98-102 in every 10 s window while `guest_fps` is 25-35
      and `ticks_per_frame` is 2 (rc4 was 31 fps at 52 %). By eye: Ryu walks and fights at normal speed (compare the
      intro cutscene's length with a stopwatch). With "30 (full speed)": `guest_fps` 30, `speed_pct` about 100, no judder.
      `boot.log` has `[boot] game speed (ADR 0040): controller on` (else the annotation set lacks the names). Note
      anything that looks wrong at 3-4 ticks a frame (SPEED-Q2): physics, input in fights, event-timed cutscenes.
- [ ] **Dock switch at the 30 lock** (swapchain recreated): still `swap_interval=2` behaviour after the switch (no 60 fps
      motion); NXVK resets the interval at creation and the backend re-applies it.
- [ ] **Guest clock.** Once the guest keeps up: `guest_vblanks` grows by about 600 per 10 s line while not paused,
      `waited_ms` grows (the guest waits for the wall clock instead of running fast), and `reanchors` grows only after a
      menu pause or a load. Before that it grows by less than 600 and `reanchors` keeps growing (slower than real time).
- [ ] **Enhanced gate.** Frame-time readout on, Balanced, a calm scene for 10 s with the menu open: Enhanced becomes
      selectable only if the readout shows CPU and GPU below about 13 ms; it stays locked otherwise.
- [ ] **Input latency.** High-speed phone camera (240 fps) on a button whose effect is immediate on screen (menu
      cursor), 20 presses at 60 and at the 30 lock: frames from the press to the first changed frame. Host harness
      expectation: about 2-3 display frames plus the game's own reaction time.
- [ ] **Soak.** FRAME_PACING.md section 3: 30 minutes handheld at Balanced (60) and Performance (30 lock): battery % per
      hour, `late` and `reanchors` over time, temperatures if a tool shows them.

## Settings audit: screen size and effective values (rc5)
Open Minus+R, Info page: the **Effective values** rows must match what you set (internal size, swapchain, picture, lock, AA, filtering).
After each step copy `boot-ui.log` and the diag file; the lines to read are `EFFECTIVE`, `VIDEO_FLAGS`, `FIRST_GAME_FRAME`, `SETTINGS_APPLIED`.
For each row: change the option, close the menu, look at the screen, and note what changed. Handheld first, then docked, then undock/dock while running.

| Option | Do | Expect | Applies |
|---|---|---|---|
| Resolution 480p / 720p / 1080p / custom 0.5 .. 3.0 | change in the menu, close | `EFFECTIVE internal=` follows (720x480, 1080x720, 1620x1080 ...), the picture visibly sharper or softer; above 3.0 shows `(clamped)` | live |
| Widescreen on / off | change, Save, restart the game | `VIDEO_FLAGS widescreen=` matches; on: the picture fills the screen, circles stay round; off: black bars left and right, 4:3 | restart |
| Anti-aliasing, anisotropic | change | `EFFECTIVE aniso= msaa=` follow; edges / floor textures differ | live |
| Frame-rate lock 60 / 30 | change | `PACING fps=`; the HUD shows presenter fps halve (game speed unchanged for the present lock) | live |
| Presets Performance / Balanced / Quality | pick each | `SETTINGS_APPLIED preset=` names it (not custom) and `EFFECTIVE` sizes match the table in docs/perf/QUALITY_KNOBS.md | live |
| Dock / undock | switch while running | `DOCK_CHANGE`, `EFFECTIVE swapchain=` 1920x1080 / 1280x720 | live |
| Master volume 0 / 50 / 100 | change while a sound plays | the game's sound gets quieter at once, silent at 0, no click | live |
| Camera sensitivity 25 / 100 / 200, Invert camera Y | change, move the right stick in the game | the camera turns slower / faster; Invert Y flips up and down (left stick and movement unchanged) | live |
| Not in the menu | V-Sync, Shadows, Bloom, Post-processing, Lower detail, the game's HUD | not listed: report if any appears. The keys stay in settings.toml and still load | none |

## Overclock diagnostics (rc5, read-only)
Select Mild, then Boosted, wait 35 s each. Send the `OC_INIT`, `OC_SET`, `OC_CLOCKS` lines (boot-ui.log and diag file). They give the libnx
result codes of the clkrst session opens and set-rate calls, the clock rates read back before, right after and 2 / 10 / 30 s after a
change (CPU, GPU, EMC), and the apm performance mode and configuration. `moved=0` with `set_rc=0x0` means the call succeeded but the
rate did not change; a later `OC_CLOCKS` back at the stock value means the system took it back.

## Official performance configuration and CPU boost (rc10, no overclock)
At boot the title asks apm for the highest official configuration of the mode and, while it boots, for the official CPU boost
(FastLoad), as commercial games do (`src/platform/perf_config.hpp`). Send the `PERF_CONFIG`, `PERF_BOOST`, `OC_CLOCKS`, `OC_RATES`
and `OC_SOC` lines (boot-ui.log and diag file). Expected, handheld: `PERF_CONFIG ... conf=0x92220007(cpu=1020 gpu=460.8 emc=1600)
... ok=1`, `PERF_BOOST ... mode=fastload reason=boot ... ok=1`, `OC_CLOCKS tag=perf-applied cpu_hz=1785000000 gpu_hz=76800000`,
then `PERF_BOOST ... mode=normal` at the first game frame and `OC_CLOCKS tag=perf boot+10s` at CPU 1020 / GPU 460.8 / EMC 1600.
Docked: `conf=0x00010001(cpu=1020 gpu=768 emc=1600)`. Dock or undock: a new `PERF_CONFIG why=mode-change` and `OC_CLOCKS tag=perf
mode-change`, `+2s`, `+10s`. A user overclock profile still applies on top. `NGB_BOOST_INGAME=1` (ngb-env.txt) also boosts in-game
loads (GPU drops to 76.8 MHz while boosted). `NGB_OC_PROBE=1` adds one `OC_PROBE` line: each listed CPU rate above 1785 MHz
requested and read back, then restored.

## Overclock (optional) setting

- **Overclock: Off by default; test Mild then Boosted; confirm restore after exit** (the same line is item 8 of the package's `TEST-CHECKLIST.txt`).
- Launch with defaults: confirm clocks are stock (plus the official handheld boost only) and nothing changes on launch (ngb-diag reads clocks).
- With Overclock Off, confirm each preset default (Performance, Balanced, Quality) holds its target fps at stock clocks, handheld and docked.
- **OC-2 (handheld, firmware 23.5.0 finding):** pick Mild in handheld: the status/Info `Clocks` row reads `overclock active: CPU 1428 MHz, GPU 614 MHz` and the log shows `OC_APPLY` with `effective_*` above `stock_*`, and `OC_SET ... moved=1`. Pick Boosted: CPU 1785, GPU 768. If a row says `not applied` or `failed rc=...`, send the `OC_INIT` / `OC_SET` / `OC_CLOCKS` / `OC_APPLY` lines. Leave it 2 minutes, press HOME and return, dock and undock: look for `OC_REASSERT` / `OC_MODE` and that the Info row still shows the boosted clocks (or Off after HOME, as designed). Quit: `OC_CLOCKS` shows stock.
- **OC-4 (OLED, handheld then docked):** boot lines `OC_RATES module=cpu|gpu|emc ... mhz=...` and `OC_SOC hw=5 name=Aula soc=mariko`: note the highest CPU/GPU/EMC rate listed. Select Mild, Boosted, Max: each `OC_PLAN profile= dom= source=rates ... target_mhz=` must name a listed rate; `OC_SET ... after_hz=` equals `requested_hz` for GPU (up to 921.6) and EMC (up to 2131.2). CPU: only above 1785 if `OC_RATES module=cpu` lists it. Any `OC_CLAMP` line = the OS honoured less: record `requested_mhz` / `honoured_mhz`; no `OC_REVERT` flood should follow. `OC_CLOCKS ... settle+2s/+10s/+30s` must keep the same clocks. Info row shows `CPU x MHz (asked y, console allows x)` after a clamp. Watch temperature (`temp_c`) and battery at Max.
- **OC-3 (handheld, then docked):** Mild, Boosted, High each: `OC_APPLY` shows `effective_cpu_mhz` AND `effective_gpu_mhz` above `stock_*` (stock seen: CPU 1785, GPU 614 handheld). Read `OC_CLOCKS ... settle+2s / +10s / +30s`: do both clocks still hold? Grep `OC_REVERT`: the `reason=` (apm_mode_changed, apm_config_changed, thermal, os_unknown), `since_set_ms`, `count`, `fights=1`. Note temperature (`temp_c`) and battery drain over 20 minutes per profile; crash or freeze at High means stay on Boosted or Mild and report. Heat guard: `OC_REVERT reason=thermal action=restore_stock`; low battery: `reason=battery_low`. Crash loop: force two crashes with a profile on, relaunch: Boosted/High refused with "repeated crashes", Mild works, clean quit clears it.
- Select Mild, then Boosted: the warning is shown before applying; clocks change as listed (log); clocks return to stock after a normal exit, HOME/close, sleep/wake and a forced crash. Without 'remember', the next launch starts at stock.
- **Remembered overclock (OC-1):** choose Mild, tick Remember, Save, quit. Relaunch: after the title is up the footer shows "Overclock: Mild (remembered)" and the clocks are raised (log `OC_BOOT remembered_applied=1`). Relaunch holding L+R+Minus: stock clocks, "skipped" notice, `OC_BOOT skipped=1`, choice still remembered. Relaunch normally: applied again. Force a crash (or power off) with it on, relaunch: not applied, remember cleared (`settings.toml` shows `remember = false`), notice shown, `OC_BOOT safe_mode=1`; the launch after that is stock with no notice. With Remember off or Overclock Off: nothing applied at launch. Note temperature and battery drain over 20 minutes handheld per profile.

## Run diagnostics (0.9.0-rc2 and later)

The game NRO writes `logs/diag-NNN.txt` (one file per run, the last 5 kept, rotated at 1 MiB into `diag-NNN.old.txt`).
It is written on a 60 s tick, at exit and by the crash hooks, never per frame. Blocks: `BUILD`, `SYSTEM` (firmware,
application/applet, dock, preset, overclock), `MEM_BUDGET`, then every minute `MEM` (heap, ledger peaks), `GPU` (texture
cache bytes, peak, evictions, hit rate, device peak), `IO` (read stalls, zpack hit rate) and `FRAMES` per preset and dock
state (n, mean, p95, p99, max, bands <16.7/<20/<25/<33.3/<40/<50/>=50 ms). `CRASH <reason> at <host pc> after <s>s` marks
an abort, a CPU exception, an out-of-memory in `operator new`, a failed present, or a renderer loss. Share it with
`boot-ui.log`; never `boot.log`, `saves/`, `game/` or the NRO. Counters only. Hardware status: unverified until the
first console run (the exception and abort hooks have never fired on a console).

## Async NV2A pusher (ADR 0033, PERF-10; opt-in, default sync)

The game NRO still defaults to `sync`; the flip to `async` is a separate one-line PR after this run. The build must start
with `NGB_PUSHER=async` in the environment (a sidecar launcher or a build-time default for the test NRO).

- [ ] **Starts and plays.** Boot, reach gameplay, play 10 minutes docked and handheld: no hang, no stuck vblank
      (`guest_vblanks` in the 10 s lines keeps growing), `boot.log` has `NV2A pusher: async`.
- [ ] **Counters.** The report's NV2A line shows `pusher=async`, `runaways=0`, `errors=0`; `device_wait_timeouts` stays 0
      (a timeout means the guest gave up waiting for a hung render thread).
- [ ] **Core placement.** The pusher thread sits on the render core at priority 0x2C (thread dump or `ngb-diag`); core 0 shows
      the guest alone. Compare the guest thread's CPU per frame with `sync` (expected: about 6 ms stock lower, E).
- [ ] **Frame time A/B.** Same scene, `sync` vs `async`: frame-time readout p95/p99 at Balanced (60) and Performance (30);
      async must not be worse. Watch the render core: it carries the parse now.
- [ ] **Pause and relaunch.** Open and close the overlay menu during play and take a same-title relaunch: the pusher stops
      and restarts cleanly (no stuck pause, no crash log).

## Movie decoder kernels (ADR 0037, gate G4 owed)

Each kernel is on by default once it passed G1 to G3 on the host ([MOVIE_DECODE.md](perf/MOVIE_DECODE.md) section
6). G4 is this console measurement. Game NRO built from a lift with the local annotation set's movie hooks; the intro
and the New Game opening cinematic.

- [ ] **Real-time factor.** With `NGB_PERF=1`, guest-thread ms per movie frame over the intro (guest 38 to 54 s) and
      over 30 s of the opening cinematic, kernels on, then a second NRO (or `NGB_MOVIE_KERNELS=off`) for the lifted
      path. Expected (E, host E-core x 3.3): see the latest row of MOVIE_DECODE.md section 6.
- [ ] **Pacing.** `PACING_STATS` during the movie: `reanchors` stops growing once the decode keeps up (the guest no
      longer runs late), and the movie lasts its real length with sound in sync.
- [ ] **Same picture.** By eye: no blocks, colour shifts or tearing in the movie with the kernels on; the host G3
      equality is the proof, this is the console sanity check.

## Real-time audio output (ADR 0039, console confirmation owed)

rc4 baseline: `AUDIO_STATS ring_underruns=27451` in an 835 s mission run (about 33 per second). Play the same first
mission for at least 10 minutes, handheld, then `python3 -I scripts/diag-summary logs/diag-NNN.txt`.

- [ ] **No break-up.** The `audio:` line shows `vp wall` and `underruns/s` below 0.1 (rc4: 33); no `SOUND BREAKS UP`.
- [ ] **Sounds right.** By ear: music, voices and effects continuous, at the right pitch and speed, no clicks, while the
      game itself runs slow (about 31 guest flips per second); a load hitch is at most a short fade, not a crackle.
- [ ] **Streams keep up.** Music and voice streams do not repeat or drop out for long stretches; `vp skipped` stays small
      (it counts only stalls over 100 ms).
- [ ] **Movie sync.** The opening movie's picture keeps up with its sound.
- [ ] **Latency and drift.** `latency` near 97 ms, `fill avg` near the 60 ms target, `drift` within a few hundred ppm.

## DXT as BC1-3 on NXVK (BC-1, console confirmation owed)

rc4 baseline: `RENDERER_STATS tex_bc=0`, textures at 255.9 of 256 MiB, `tex_evicted=3139` in an 835 s run.

- [ ] **Decision line.** `boot.log` has `TEXTURE_BC bc=1`. If it reads `bc=0 reason=...`, send the line (feature off, or the
      format id and its feature bits).
- [ ] **Used.** `RENDERER_STATS tex_bc` above 0 and `tex_mb` well below the rc4 figure in the same scene; fewer
      `tex_evicted`, fewer `HITCH ... tex_uploads=` lines.
- [ ] **Same picture.** By eye: no block artefacts or colour shifts on DXT textures (terrain, characters, HUD). If any
      show, rerun with `NGB_PGRAPH_BC=0` to confirm and report.

## Simple shadows A/B (NGB_PGRAPH_SHADOWS, `lit` by default since rc7)

rc6 baseline: `UNSUPPORTED fmt:2e*129963 mode:2*129963` (shadow-map stages drawn as `(0, 0, 0, 1)`).

- [ ] **Default (lit).** The `UNSUPPORTED` line shows `shadow_lit*N` and `fmt:2e` drops to about 0.
- [ ] **rc6 image for comparison.** Add `NGB_PGRAPH_SHADOWS=legacy` to `ngb-env.txt`: the stage samples black again
      (`fmt:2e` back in the census).
- [ ] **Same scene, both ways.** Compare a lit outdoor scene with the default and with `legacy`: with the default, no character or ground
      patch should be darker than the rest; there are no shadows at all (expected). Report which looks right.
- [ ] **Real shadows (Settings > Graphics > Shadows, on by default since rc10; `NGB_PGRAPH_SHADOWS=map|lit` A/B).** The stage compares with the zeta buffer the title drew
      (RENDERER.md "Shadow maps"). Census: `shadow_map*N`, `shadow_miss*N` near 0. Same scene as above: a soft shadow under
      the character on the ground, pointing away from the light, no black blobs, no stripes (acne) on lit ground. Note
      `gpu_ms` against the default in the same scene.

## Frame capture (Settings > Lab "Capture next frame"; developer diagnostic, off until used)

Use it only when asked to capture a scene that looks wrong (rc11: the red lake and the sliver on Ryu on level 2).
- [ ] **Capture.** Stand where the problem shows. Open the menu, go to Lab, choose "Capture next frame" and close the
      menu. The game stops for about a second once. The diag shows `CAPTURE_ARMED path=...` and then
      `CAPTURE path=sdmc:/switch/ngb-switch/capture/frame-<stamp>.ngbcap.zst bytes=...` (or `fail=` and a reason).
- [ ] **Hand-off.** The file holds game data (the guest's memory). It stays on the SD card: copy it to the developer's
      machine by hand, never upload, attach or share it anywhere. Export logs does not include it.
- [ ] **No capture, no change.** Without the Lab action nothing is recorded: frames, audio and the diag counters are as
      before.

## Render-thread phases (ADR 0041 item 3, console data owed)

Every diag block has a `RENDER_PHASES flips=N per_flip ...` line: the render thread's busy time per flip and where it
goes (`transform_ms`, `state_ms`, `tex_hash_ms`, `renderer_ms`; inside the draw path `draw_ms`, of which `tex_ms`,
`pipe_ms`, `desc_ms`, `fence_ms`; the flip's `snap_ms`), the producer's `flip_wait_ms` and `full_wait_ms`, and `draws`,
`submits`, `ring_flushes` and `vertex_kb` per flip. `scripts/diag-summary` prints the last block's line.

- [ ] **Send the lines.** After 10 minutes of the first mission, the `RENDER_PHASES` lines of the last three blocks
      decide the order of the renderer work (one submit per flip, persistent descriptors, vertex caching).
- [ ] **No cost.** `NGB_PGRAPH_PHASES=0` (in `<root>/ngb-env.txt`) turns the clock reads off; the
      `busy_ms` difference should be within noise.

## Render split A/B (rc8, on by default; `NGB_RENDER_SPLIT=0` turns it off)

The render thread decodes (Kelvin) and a record thread on the presenter's core records the Vulkan commands
(`src/pgraph/render_split.hpp`). On by default (milestone `RENDER_SPLIT on=1 record_core=2 priority=0x2d`); the A/B run
puts `NGB_RENDER_SPLIT=0` in `<root>/ngb-env.txt` (boot log `ENV_FILE ... keys=NGB_RENDER_SPLIT`, no `RENDER_SPLIT`
milestone, `SPLIT on=0`), the way back to one thread. Same scene both ways: the first mission's first fight and a walk.

- [ ] **Image.** Frames look the same as without the split (no missing, late or flickering draws, HUD and movies intact).
- [ ] **Per-frame cost.** `scripts/frame-budget diag.txt` per class: gameplay `render` with the split (the larger of
      the PROF `render=` and `record=` shares) against the run without; `gframe` p50/p95 in gameplay.
- [ ] **Mode.** `SPLIT on=1 mode=split fallback=0 reason=none ahead_max=1..2`. The split turns itself off
      (`on=0 mode=inline fallback=N reason=record_busy|queue_stalls`) when two 10 s windows in a row made things
      worse: under 27 flips/s with the record thread working (presents and their GPU wait not counted) at least 95 %
      of the time, or the decode stalled on a full queue for at least 20 % of the window. It starts again after 30 s
      inline (doubled up to 240 s while it keeps falling back; `NGB_SPLIT_RETRY_MS=0`: inline for the session). The
      line ends with `transitions=`, `restarts=`, `last_reason=`, `inline_ms=`, `bad_windows=`: report them when
      `transitions` is not 0. `reason=gpu_lost` after the R-06 fallback. With fewer than 3 cores for the game
      (milestone `RENDER_SPLIT on=0 reason=cores`, `SPLIT on=0 mode=off reason=cores`) it never starts: the record
      thread never shares the guest's core, and on the decode's core it would only add work. `NGB_RENDER_SPLIT=0`:
      `SPLIT on=0 mode=off reason=env`. Compare stutter (`HITCHES`, `PACING`) between the two runs.
- [ ] **Queue.** Each diag block has the SPLIT counters: `lag_ms_avg` below one frame (33 ms),
      `lag_prev_ms_max` (the latency the one-frame lookahead adds) no larger than the slowest frame's present
      (`present_ms_max`; a GPU-bound or compiling frame), `fallback=1` only after an R-06 GPU loss, `parse_flip_ms` and
      `parse_full_ms` growing slowly (the decode waiting for the record thread), `record_busy_ms` per minute below 60 %
      of a core.
- [ ] **Upload ring (rc9).** `SPLIT ... ring_mb=` grows with the draws and `ring_misses` stays near 0 in gameplay (a
      miss copies the draw instead; many misses: the GPU is far behind or the ring is small, try `NGB_SPLIT_RING=48`).
      A/B with `NGB_SPLIT_RING=0` (the rc8 copies, `ring_mb=0`): same image, `record=` share lower with the ring.
- [ ] **No new stalls.** No `HITCHES` increase, audio without new crackle (the record thread shares core 2 with audio
      and the presenter, below both).

## Async push-buffer parse A/B (PUSH-2, ADR 0041 amendment 2: opt-in in rc5)

rc4 baseline (sync): about 31 guest flips/s in the first mission, `flip_timeouts=581` in 835 s. rc5 parses **sync** by
default; the async run uses `<root>/ngb-env.txt` with `NGB_PUSHER=async` (boot log `ENV_FILE applied=1 keys=NGB_PUSHER`,
`[boot] NV2A pusher: async`). TEST-CHECKLIST.txt step 11 is the player-facing version.

- [ ] **Shadows and cost.** Under async the title draws its shadow-map pass (host: vertex-program vertices x5.6 per
      flip, render-thread transform 0.22 -> 1.70 ms on the M1). Compare `RENDER_PHASES transform_ms` and `busy_ms`
      sync vs async in the same scene, and note whether characters cast shaped shadows in each run.
- [ ] **GFX-12 (rc6).** Vertex programs run on the GPU by default: `RENDER_PHASES vp_cpu_verts=0` and
      `vp_gpu_draws` above 0 in gameplay; `transform_ms` near 0 in both sync and async, `gpu_ms` up by well under 1 ms.
      `NGB_PGRAPH_GPU_VP=0` in `ngb-env.txt` brings back the CPU interpreter for an A/B; models, skinning and shadows
      must look the same both ways.
- [ ] **No fallback.** Every diag block has `PUSHER mode=async fallbacks=0`; no `PUSHER_FALLBACK` line in `boot.log`.
- [ ] **Lock contention.** In `PUSHER`, `lock_max_us` stays below about 1000 and `lock_sleeps` grows slowly.
- [ ] **Spin-then-park A/B (optional, off by default).** `NGB_PUSHER_PARK=1` in `ngb-env.txt` (`PUSHER park=1`): the
      device lock spins for about as long as a park costs before it parks, and the idle pusher parks on its doorbell
      instead of timed sleeps. Same scene both ways, compare in `PUSHER`: `lock_parks`, `lock_spins`, `lock_wait_ms`,
      `lock_wake_us` / `lock_wake_max_us` (release to the parked waiter running), `idle_parks`, `idle_spins`,
      `idle_wake_us` / `idle_wake_max_us` (kick to the pusher running), and `lock_spin_bound` / `idle_spin_bound`
      (the bounds in use). Better = fewer `lock_parks` and less `lock_wait_ms` at the same frame rate, no fallback.
- [ ] **Pass for default-on (ADR 0041 section 3).** Core-0 ms per frame at least 3 ms lower and `flip_wait` mean at
      least 50 % lower with async, no new hang or timeout, and the render thread (`busy_ms`) within its budget with the
      shadow pass; otherwise async waits for GFX-12.
