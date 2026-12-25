# Lex audit: what is reusable, what blocks reuse

Status: research, read-only audit, no code changed. Date 2026-12-24, base `origin/main` 4d306335 (RC13 plan merged).
Companion: [ADR 0048](../adr/0048-lex-project-layering-and-boundaries.md).

"Lex" is the reusable framework inside this repo (recompiler glue, kernel shim, scheduler, device bus, NV2A to GPU
backend, audio, settings and menu, packaging). The repo keeps its name. This audit lists, per module, what is already
clean, what breaks SOLID, and what is tied to this one game. It names categories only: no game data, addresses or
hashes appear here (rule R1, below).

Method: knowledge graph (project `ngb-switch`: classes by method count, include edges) plus bounded grep over `src/`,
`tools/`, `scripts/`. Counts are lines or files as stated; they are evidence for ranking, not a metric to chase.

## Rule R1: game data stays local-only

Unchanged and restated for Lex. Game bytes, lifted C, annotation sets, recipes, profiles, keys, XBE and disc hashes,
guest addresses and per-title tuning never enter the repository or the docs. Today this holds: `scripts/check_no_game_data.py`
blocks it by pattern, `docs/known-hashes.md` is the only hash table (hashes of inputs, no bytes), and the framework code
reads title facts at run time from the local annotation set (see `src/recomp_rt/game_speed.hpp:14`,
`src/recomp_rt/ngb_mv.hpp:5`). Every item in section 2 is therefore a coupling of *names, policy and shape*, not a data leak.

## 1. Headline

- Data coupling is already low: 0 guest addresses in `glue`, `settings`, `overlay`, `present`, `switch`; the few hex
  constants in `kshim`/`devices` are Xbox kernel or hardware ABI values (IOCTL codes, MMIO windows, AV region), which are
  console facts, not title facts.
- The real blockers are structural: one grab-bag module (`src/platform`), one monolithic Switch entry
  (`src/switch/boot/main.cpp`, 3009 lines), one 4270-line renderer, a flat `NGB_*` env-flag surface (442 distinct names),
  and title policy (game speed, intro skip, movie and scene classes) sitting inside generic modules.
- Build and packaging are the most title-bound part (tool name, title name, annotation-set naming, texts), but are shallow
  string coupling, cheap to lift into a profile.

## 2. Per module

Legend: C = clean and reusable, S = SOLID violation, G = game-specific coupling.

### 2.1 sched (`src/sched`, 1786 + 372 lines)
- C: no include of any other module except `platform/prof_hooks.hpp` (one profiler hook); consumed only through
  `kshim::ISched` (`src/kshim/sched_iface.h`) via the adapter in `src/glue/sched_adapter.cpp`. Deterministic scenarios in
  `src/sched/scenarios.cpp`. Already the portable core.
- S: `Scheduler` (`src/sched/scheduler.hpp:108`, 14 methods, 1786-line impl) mixes thread table, simulated clock, waits,
  timers and DPCs, tracing. Medium: split clock/timer from wait engine later. 31 `NGB_*` flag names read in module.
- G: 0 title items. Name prefix `ngb::sched`/`ngb_sched_c` only.

### 2.2 kshim (`src/kshim`)
- C: `ISched` and `IWaitTarget` (`sched_iface.h`), `IVfs` (`vfs.hpp:31`) with `PosixVfs`, `MemVfs`, archive and zpack VFS;
  `Kernel(cfg, IVfs&, ISched&)` (`kernel.hpp:124`) is constructor-injected. `SchedStub` makes it unit-testable.
- S: `Kernel` (`kernel.hpp:122`, 573-line header, 17 methods, state of several subsystems: object manager, memory manager,
  pool, IO, hal) is the god object of the shim. `file_io.cpp` (1415 lines) holds IO dispatch, locking VFS wrapper
  (`LockedVfs`, 15 methods) and ioctl handling together. `zpack_vfs.cpp` (1114) mixes container parse and caching.
  `kshim -> platform` 6 includes (`path_map`), a concrete dependency where a small `IPathMap` belongs.
- G: `KernelConfig::image_path` default is the standard disc XBE path (`kernel.hpp:47`, convention, not title);
  `av_region` default NTSC-M (`kernel.hpp:57`, a console region, configurable); archive part naming `game.zpk.NNN`
  (`archive_vfs.cpp:20`) is a packaging convention, generic.
- Count: 3 weak items.

### 2.3 glue (`src/glue`, `sched_adapter.cpp` 923)
- C: thin adapters (`SchedAdapter`, `vblank`, `guest_seh`) behind interfaces; zero guest addresses.
- S: `SchedAdapter` (16 methods) implements all of ISched; split into threads/timers/DPC adapters if ISched is split.
- G: 0.

### 2.4 devices (`src/devices`) and the NV2A/APU split
- C: `MmioBus` registration contract, `XboxDevices` assembly (`xbox_devices.hpp:13,43`), `StubDevice`, `Irq`, `ready_gate`,
  `spin_lock`, `addr_wait`. `Nv2a` renders only through `gfx::NvRenderer` (`nv_renderer.hpp:295`), never a concrete
  backend. **`GpuBackend` (#404, `src/pgraph/gpu_backend.hpp:173`)** is the model interface: pure virtual (about 30
  methods), `GpuBackendKind {Vulkan, Deko3d}` (`:29`), consumed by `src/switch/boot` (`game_frames.cpp`, `main.cpp`)
  without naming `VkNvRenderer`; both `VkNvRenderer` (`vk_renderer.hpp:93`) and the deko3d `dk_renderer.hpp` implement it.
- S: `Nv2a` (`nv2a.hpp:307`, 514-line header, 1143-line impl) holds MMIO decode, PFIFO/pusher, PGRAPH state machine, DMA and
  the render hand-off in one class. `Apu` (`apu.hpp:71`, 21 methods) holds MMIO, voice processor, and sink routing; it
  includes `nv2a.hpp` for `RamView` (`apu.hpp:62`), a needless cross-device include (move `RamView` to a shared header).
  `GpuBackend` itself extends `NvRenderer` and adds about 20 pipeline-cache, prewarm, budget and profiling methods: an
  interface-segregation smell (draw path vs pipeline cache vs profiling should be separate facets).
- G: `devices` has 18 hex constants, all NV2A/APU/AC97 register or ABI values (hardware, reusable by any Xbox title).
  `SceneClass`-style knowledge is not here.

### 2.5 pgraph + gfx (NV2A to GPU)
- C: `gfx::NvRenderer` draw-state structs (`nv_renderer.hpp:23-295`), `NvCpuRenderer` as a reference backend, pure
  `combiner`, `kelvin`, `pipeline_cache`, `hash`, `frame_pacer`, `rate_selector` logic, `GpuBackend` (above).
- S: `VkNvRenderer` (`vk_renderer.hpp`, 881-line header; `vk_renderer.cpp` 4270 lines; 42 methods; 25 `getenv` in the
  file) is the largest god object: pipelines, descriptors, upload rings, textures, shadows, movie upscale, profiling,
  readback. `pgraph` depends on `overlay` (4 includes: `vk_compositor.hpp:22`, `host_frames.cpp:22`) and `present` (3), so
  the HUD/overlay and presenter are reached from the renderer: an inverted dependency. `gfx -> settings`
  (`quality_map.hpp:11`, `effective_state.hpp:23`) ties pure renderer logic to the settings schema. `pgraph` reads
  `platform::prof` classes (`pgraph_tap.cpp:9`).
- G: scene-class model `menu, movie, loading, gameplay` (`platform/profiler.hpp:62`, `gpu_pass_prof.hpp:112,157,163`,
  `gfx/under30.hpp`), movie detection heuristics tuned to the title's decoder output (`gfx/kelvin.hpp:300,322`:
  window, promote count, pixel format), `GpuSeg::MovieFsr` (`gpu_pass_prof.hpp:23`), movie FSR minimum size default 320x240
  (`vk_renderer.hpp:293`), shadow-map stage detection (`pgraph_tap.cpp:183`), 64 env names in `pgraph`. Count: 9 items.

### 2.6 audio (APU, `src/devices/apu*`, `src/platform/audio_*`, `src/switch/backend/audout_sink.*`)
- C: `AudioSink` interface (`platform/audio_sink.hpp:18`) with `NullSink`, `WavSink`, `RingSink`; `ApuVoiceTap`; the Xbox ADPCM
  decoder (`adpcm_xbox.cpp`), mixer, resampler, ring, pacer are pure and host-testable. Reverb (ADR 0047) is a send, not
  a title effect.
- S: `Apu` (above) owns VP thread lifetime and tap wiring; `ApuMixer` (588 lines) mixes, spatialises and reverbs in one class.
  Audio utility code lives in `platform`, not beside the APU.
- G: 3D mix tuning and reverb defaults tuned on one title's voice setups (ADR 0047), `apu_*` pacing constants measured on
  this game (ADR 0039/0043). Count: 3 items, all tunables.

### 2.7 settings engine and presets (`src/settings`)
- C: `toml_lite`, versioned schema, migration, validation, `game_language_from_switch` mapper are generic and host-tested
  (`src/settings/tests`). 4 env names only.
- S: `settings.hpp` is one flat struct: engine (parse/migrate/validate) and schema (every key) in one unit; a second game
  must edit the engine file to add a key. Needs a key-registry so a game profile contributes keys and presets.
- G: `skip_intro` (`settings.hpp:128`), `movie_upscaling` (`:94`), `shadow_quality`, frame-rate modes tied to the title's tick
  model, quality presets and `[docked]`/`[handheld]` tables in `default_settings.toml` (lines 89-170) tuned to this game's
  measured GPU cost, controller layout presets (Xbox naming, fine for any Xbox title). Count: 8 items.

### 2.8 overlay / menu (`src/overlay`)
- C: software `drawlist`, `raster`, `font`, `png`, `loc` (localisation), golden-image tests with synthetic scenes
  (`scenes.cpp:1-4`: "no game content"). `Menu` (26 methods) is data-driven by `Field`.
- S: `Menu` (`menu.cpp`, 1117 lines) hardcodes the field list, string tables and every experimental env toggle
  (`menu.cpp:204`: `NGB_PGRAPH_FSR_MOVIE`), so menu content is code, not data. `Session` (19 methods) mixes pad navigation,
  pause, quit policy and settings apply. `pgraph` pulls overlay in (see 2.5).
- G: menu content (`Field::MovieUpscaling`, `Stable30`, `Even30`, help strings `HelpMovieUpscaling`), `perf_overlay`
  naming of scene classes. Count: 6 items.

### 2.9 platform (`src/platform`, ~60 files)
- C: `PerfController` + `IPerfBackend` (`perf_config.hpp:76,85`), overclock logic behind a clock interface
  (`overclock.hpp`), input mapping, atomic save, path map, diag log, profiler sampler: pure logic with Switch behind
  interfaces. This is the best-factored pattern in the tree.
- S: it is the dependency sink: 9 of 13 other modules include it. It mixes five concerns: Switch policy (perf, overclock,
  applet, quit), portable runtime (`path_map`, `diag_log`, `json_writer`), audio DSP (`audio_*`, `adpcm_xbox`), input,
  and title policy (`skip_intro.hpp`, `game_speed` consumers). `overclock.hpp` includes `settings.hpp` (`:12`).
- G: `skip_intro.hpp:1-8` (timed Start presses for the title's notice screens), `profiler.hpp:62` scene classes, `path_map`
  title-id folder layout `TDATA/UDATA/<title id>` is an Xbox convention (generic), `xbe_title_id` reads it at run time (generic).
  Count: 4 items.

### 2.10 recomp_rt (`src/recomp_rt`, 7876 lines)
- C: `rt_fibers`, memory layout and console-memory prelude (`ngb_rt.h`, `ngb_gen_prelude.h`), x87 and x86 helper semantics
  (`ngb_hk.h`: `ngb_hk_round24`, `ngb_hk_fist64`, a CRT-generic float-to-int helper), `ngb_gen_mmx/sse.h` intrinsics. Binding
  to a title is through the local annotation set (`hooks.json`, `data.json`), read by name at run time.
- S: `rt_boot.cpp` (1465 lines) does XBE load, memory map, device assembly, kernel binding, thread start and boot progress
  in one file (`rt_boot.hpp:25` `xbe_path`). `rt_boot.cpp:906-939` hardcodes `default.xbe` read path (an Xbox convention).
- G: **largest game-bound area.** `game_speed.hpp` (321 lines): title tick model, fixed 1/60 ticks, present request
  variable names (`:3-20`), names looked up from `data.json`. `ngb_mv*.cpp` (2300+ lines: coefficients, IDCT, motion
  compensation, colour): kernels for the title's MPEG-1 movie player (ADR 0037); generic only for titles using the same
  player middleware. `ngb_hk.cpp` hot-function hooks (selected from this title's profile; stages are generic). Hook names
  `kHk*`. 227 `NGB_*` env names. Count: 12 items (names, not data).

### 2.11 present + switch (`src/present`, `src/switch`)
- C: `present::Backend`/`Presenter` interface (`presenter.hpp`), `present_scheduler.hpp` pure logic, backends `fb_backend`,
  `present_vk/vk_backend`, `gfx_dk/dk_renderer`; `backend/{applet,clock,pad,perf,audout}_backend` each behind an interface.
- S: `src/switch/boot/main.cpp` (3009 lines): arg parse, boot, setup/relaunch flow, diagnostics, frame loop and exit paths
  in one translation unit; the title boot flow and the platform boot are not separable. `present` includes `overlay`
  (`present -> overlay` 2) and `settings`.
- G: `kSplashTitle = "Ninja Gaiden Black (ngb-switch)"` (`present/boot_scene.hpp:61`), `kSetupDoneMessage` ("start Ninja
  Gaiden Black again", `switch/boot/relaunch.hpp:46`, used `main.cpp:2691`), title-specific boot sequence order, `romfs:/game`
  layout, title ID of the forwarder (see 2.12). 10 uses of the title strings. Count: 7 items.

### 2.12 packaging and tooling (`tools/ngbtool`, `scripts`, `tools/host-boot`)
- C: staged resumable pipeline with fingerprints (`build.py`), closed-schema annotation validators (`annotations.py`: no
  bytes can ride along), `check_no_game_data.py`, `zpack.py` container, `pkgverify.py`, deliver allowlist script.
- S: `build.py` (1088 lines), `zpack.py` (1009), `regpromote.py` (969) are big but cohesive; `cli.py` (491) binds stages
  to a single `ngb` command. Per-title facts and generic stages share the same package.
- G: `forwarder.py:36` `TITLE_NAME = "Ninja Gaiden Black"`, `:44` repo icon path, `known_hashes.py` + `docs/known-hashes.md`
  (input hashes, one title), annotation-set naming `<region>-<version>` with 12 references to a single set name in tools and
  tests, `templates/INSTALL*.txt`, `TEST-CHECKLIST.txt`, `NOTICES.txt` (title text), `titlensp.py`, `assets/icon`,
  432 `ngb`-prefixed string literals in `tools/ngbtool`, test texts (`tools/tests/test_forwarder.py:47,51`,
  `test_pkgverify.py:324,337`). Count: 14 items.

### 2.13 diag / trace
- C: `diag_log`, `diag_report`, `log_format`, `json_writer`, `sched/trace`, `scripts/diag-summary`, read-only checker
  `scripts/check-diag-readonly.sh`; all pure.
- S: diag report is assembled by the Switch main; no registry of "sections" per module.
- G: 0 apart from key names in report text.

## 3. Ranked coupling table

Rank = how hard it blocks a second game (1 = blocks most). Effort: S, M, L.

| # | Item | Where | Kind | Blocks reuse | Effort |
|---|------|-------|------|--------------|--------|
| 1 | Title policy in runtime: game-speed tick model, hot hooks, movie kernels | `recomp_rt/game_speed.hpp`, `ngb_hk.cpp`, `ngb_mv*.cpp` | G | A new title needs its own policy modules; today they are compiled into the one runtime | M |
| 2 | `platform` grab-bag, depended on by 9 modules | `src/platform` | S | Cannot pick portable parts without Switch policy | M |
| 3 | Switch entry monolith, title boot flow inline | `switch/boot/main.cpp` (3009 lines) | S+G | Second title forks the file | L |
| 4 | Renderer god object + overlay/present reach-in | `pgraph/vk_renderer.cpp` (4270), `vk_compositor.hpp:22` | S | New backend or title edits a 4k-line file; GpuBackend facets too wide | L |
| 5 | Flat env surface, 442 `NGB_*` names, 64 in pgraph, 227 in recomp_rt | all | S | No per-title or per-layer config; flags are also the experiment API | M |
| 6 | Settings schema and menu content as code | `settings/settings.hpp`, `overlay/menu.cpp:204` | S+G | Adding a key or a preset means editing the engine | M |
| 7 | Scene classes and movie detection heuristics | `platform/profiler.hpp:62`, `gfx/kelvin.hpp:300,322`, `gpu_pass_prof.hpp:112` | G | Metrics and renderer heuristics assume menu/movie/loading/gameplay | M |
| 8 | Presets and tunables measured on this title | `default_settings.toml:89-170`, ADR 0039/0043/0047 constants | G | Wrong defaults for any other game | S |
| 9 | Title names and texts in packaging and boot UI | `forwarder.py:36`, `boot_scene.hpp:61`, `relaunch.hpp:46`, templates | G | Cosmetic, mechanical | S |
| 10 | Hash table, annotation set naming, icon assets | `known_hashes.py`, `docs/known-hashes.md`, `assets/icon` | G | Per-title input; already data-driven | S |
| 11 | Kernel god object and file_io mixing | `kshim/kernel.hpp:122`, `file_io.cpp` | S | Hard to test or replace one subsystem | M |
| 12 | Nv2a/Apu in single classes; `apu.hpp:62` includes nv2a | `devices/` | S | Moderate | M |
| 13 | `ngb` identifiers: namespace `ngb::`, `NGB_` macros, `ngb_` C symbols (1166 lines in recomp_rt, 439 switch, 349 sched) | all | G | Cosmetic; do NOT rename the repo; alias later | S (alias) |

Per-module game-coupling counts (section 2): pgraph+gfx 9, settings 8, present+switch 7, recomp_rt 12, overlay 6, platform 4, audio 3, kshim 3, packaging 14: 66 listed items. None is a guest address or hash in code; all are names, policy, tunables or text.

## 4. What is already the model to copy

1. `GpuBackend` (#404): pure interface, two implementations, consumer holds `GpuBackend*`.
2. `ISched` + `IWaitTarget` + `SchedStub`: the shim never includes the scheduler.
3. `IPerfBackend`, clock backend, pad backend, `AudioSink`: logic in `platform`, libnx in `switch/backend`.
4. Annotation set as the single carrier of title facts, validated by closed schema; framework reads names at run time.
5. Identity gates (sync pusher, frames + WAV) and golden images with synthetic scenes: the safety net for extraction.

## 5. Gaps to fix first (cheap, no hot path)

- Document the layer of every directory (ADR 0048 table) and add an include-direction check script (read-only, CI) so new
  code cannot add edges against the rules.
- New code only: put title policy behind an interface in `game-ngb`; do not add keys to the flat settings struct without
  a registry plan; no new env names in framework code without a `LEX_` prefix proposal approved.
- Lift pure logic out of `platform` when touched anyway (identity-gated), never as a drive-by.

## 6. Quality audit (whole repo except generated lifted code)

Scope widened by the founder: SOLID and best practice apply to all existing code, not only new code. Lifted output (`gen/`)
is excluded; the generator glue (`tools/ngbtool`, `src/recomp_rt`) is in. Numbers from bounded grep, approximate.

| Area | Finding (evidence) |
|------|--------------------|
| Function size | `main()` in `src/switch/boot/main.cpp:781` is about 2228 lines; `run()` in `src/recomp_rt/rt_boot.cpp:485` about 611; `VkNvRenderer::init_common` `vk_renderer.cpp:429` about 280; `Menu::items` `menu.cpp:702` about 211; `Nv2a::run_pusher_l` `nv2a.cpp:333` about 142; `Kernel::complete_async_one` `file_io.cpp:1422` about 133; `load_from_string` `settings.cpp:642` about 122; `mfsr_open` `vk_renderer.cpp:3088` about 120 |
| File size | `vk_renderer.cpp` 4270, `switch/boot/main.cpp` 3009, `scheduler.cpp` 1786, `rt_boot.cpp` 1465, `file_io.cpp` 1415, `nv2a.cpp` 1143, `menu.cpp` 1117, `zpack_vfs.cpp` 1114; Python: `build.py` 1088, `zpack.py` 1009, `regpromote.py` 969 |
| Global state | `g_*` variables: platform 32, glue 9, pgraph 5, sched 2, kshim 1, devices 1, gfx 1, settings 1 (platform profiler and prof hooks are process-wide by design, but block two instances in one process and unit isolation) |
| Config surface | 442 distinct `NGB_*` env names; `getenv` calls: pgraph 64, switch 30, recomp_rt 28, devices 2, kshim 4, settings 3; read at scattered sites, no central registry or documentation check |
| Error handling | no `catch(...)` in src (exceptions largely avoided: good); 9 `abort/exit` calls; status is returned as `bool` plus out-string in several APIs (`GpuBackend::error()` string), no common result type |
| Memory and threads | about 220 raw `new`/`malloc`/`free` hits (includes arena and guest-memory code; needs triage, not all defects); locks: kshim 113 mutex uses, pgraph 44, switch 54, devices 17, sched 12; atomics: devices 64, pgraph 51; one big kernel lock model (ISched contract) with pusher, VP and IO threads outside it: race surface sits on those seams |
| Naming | one prefix `ngb`/`NGB_` everywhere (namespace, macros, C symbols); module dirs named by implementation (`gfx`, `pgraph`) with overlap of role (both render) |
| Duplication | likely in the Vulkan and deko3d backends and the `platform` pad/clock backends; not measured (no clone detector in CI) |
| Dead code | not measured; candidates: pre-GpuBackend paths, env flags that are decided defaults (`NGB_PUSHER=sync`, `NGB_PGRAPH_GPU_VP=0` kept as rollbacks), 26 TODO/FIXME/XXX/HACK markers |
| Tests | C++ tests under `tests/` for boot, devices, gfx, glue, kshim, overlay, perf, pgraph, platform, present, recomp_rt, sched, settings (own dir); 48 Python test files for 40 `ngbtool` modules. Gaps: `switch/boot/main.cpp` flow (5 boot unit tests, the 2228-line `main` is untestable as one unit), `VkNvRenderer` internals (9 pgraph tests, most need a Vulkan device, so CI coverage is partial), `scheduler.cpp` only via scenarios, no coverage report in CI |
| Static analysis | no `.clang-tidy`, no `.clang-format`, no `sonar-project.properties` in repo (SonarCloud runs from CI settings, not from a checked-in config); sanitizer targets exist in module Makefiles, CI wiring: `sched`, `gfx`, `devices`, `glue` workflows reference them; no cppcheck |
| SonarCloud | open findings NOT listed here: the API call needs the project key, which carries the owner's name, and this audit lane does not send personal identifiers to outside services without the user's explicit ask. The orchestrator should paste the open-issue export (rule, file, severity) into `docs/research/LEX_SONAR.md` or tell this lane to fetch it. Backlog item R12 is the placeholder |
| Docs and ADR gaps | 49 ADR files; no ADR for: the `platform` split, env-flag policy, GpuBackend (#404) facets, the annotation-set contract versioning, the layering (ADR 0048 now). `docs/architecture/REUSE_MAP.md` and `PLATFORM_LAYER.md` pre-date deko3d and Lex and need a pointer to ADR 0048 |

## 7. Ranked remediation backlog

Rank by value over risk. Gates: **ID** = identity sync pusher (`--pusher sync`, frames + WAV identical); **TSan**/**ASan**;
**ctest** = module `make test` plus Python tests; **A/B** = perf A/B (profiler, same build flags); **doc** = link checker
and no-game-data guard only.
HOT = hot path (pusher, sched, pgraph translator, apu): one at a time, ID + A/B + TSan.
WAIT = cannot be proven identical, no work until proof exists.
Nothing in section 7 starts before RC13 and the founder saying "stable" (ADR 0048), except items marked NOW (docs, scripts,
config, CI: no runtime behaviour).

| id | Item | Files | Risk | Size (days) | Gate | Notes |
|----|------|-------|------|-------------|------|-------|
| R01 | NOW: include-direction check script + CI job (read-only, fails on layer-rule violations; baseline allowlist of existing edges) | `scripts/`, `.github/workflows/guard.yml` | low | 1 | ctest (self-test) | encodes ADR 0048 rules; prevents regressions |
| R02 | NOW: `.clang-format` + `.clang-tidy` (checks off by default, advisory CI job, no mass reformat) | repo root, CI | low | 1 | doc | no source change; a reformat PR is a separate step |
| R03 | NOW: `sonar-project.properties` checked in, same settings as the dashboard | repo root | low | 0.5 | Sonar green | needs founder OK on key exposure (it is public already via CI) |
| R04 | NOW: env-flag registry doc, generated list of the 442 `NGB_*` names with owner module, default, status (decided / experiment / rollback) | `docs/`, `scripts/` | low | 1.5 | doc | feeds R14 |
| R05 | NOW: title strings to one profile data file for tools (title name, splash title, setup message, icon path) read by `forwarder.py`, templates | `tools/ngbtool/forwarder.py:36`, `templates/`, tests | low | 1.5 | ctest | no runtime C++ |
| R06 | NOW: `known_hashes` and annotation-set name made profile inputs (not constants) | `tools/ngbtool/known_hashes.py`, `annotations.py` | low | 1 | ctest | data stays local |
| R07 | Move title strings in C++ (`kSplashTitle`, `kSetupDoneMessage`) to a build-time `game_profile.hpp` | `present/boot_scene.hpp:61`, `switch/boot/relaunch.hpp:46` | low | 0.5 | ID (not hot) + ctest | text only |
| R08 | Move `RamView` out of `nv2a.hpp` so `apu.hpp:62` stops including it | `devices/` | low | 0.5 | ctest + TSan (devices) | pure header move |
| R09 | `gfx -> settings` edge: pass a plain `QualityParams` struct, settings maps it | `gfx/quality_map.hpp:11`, `effective_state.hpp:23` | low | 1.5 | ID + ctest | pure mapping |
| R10 | Split `platform` into portable and switch-policy subfolders, no behaviour change (files moved, headers unchanged via forwarding) | `src/platform` | med | 3 | ID + ctest | step 1 of ADR 0048 |
| R11 | `scenes` and `SceneClass` into a game-owned enum behind an interface (`ISceneClassifier`) | `platform/profiler.hpp:62`, `gpu_pass_prof.hpp`, `gfx/under30.hpp` | med | 3 | ID + A/B | profiler output must stay byte-identical |
| R12 | Sonar open-issue triage: export, group by rule, fix blockers and critical, accept or mark the rest | whole repo | low | 2 | Sonar green | needs issue export (see 6) |
| R13 | Settings engine/schema split: registry of keys and presets; `default_settings.toml` per-game section | `settings/` | med | 4 | ctest (settings tests) + ID | migration must keep v-N files loading |
| R14 | Central config reader (`lex::Config`) replaces scattered `getenv`; same names, same defaults | all modules | med | 4 | ID + ctest | HOT readers (pgraph 64) last, one module per PR |
| R15 | Menu content as data (field table + string ids) | `overlay/menu.cpp:204`, `loc.cpp` | med | 3 | golden images (overlay tests) | goldens exist |
| R16 | `pgraph -> overlay/present` inversion: compositor takes `IOverlaySink` and `IPresenter` interfaces | `pgraph/vk_compositor.hpp:22`, `host_frames.cpp:22` | med | 3 | ID + A/B | HOT-adjacent, one at a time |
| R17 | Split `switch/boot/main.cpp` `main()` into boot stages with a `BootContext`; no logic change | `switch/boot/main.cpp:781` | high | 6 | ID + ctest + console smoke | WAIT for console proof; Mac cannot cover Switch-only paths |
| R18 | Split `rt_boot.cpp` `run()` into load / memory map / device assembly / bind / start | `recomp_rt/rt_boot.cpp:485` | med | 4 | ID + ctest | boot is deterministic: identity holds |
| R19 | `Kernel` split into object manager, memory manager, io manager facades behind the same `Kernel` | `kshim/kernel.hpp:122`, `file_io.cpp` | med | 6 | ctest + ID + TSan | kernel lock contract unchanged |
| R20 | `Scheduler` split: clock/timer vs wait engine | `sched/scheduler.cpp` | high | 5 | ID + A/B + TSan | HOT, one at a time |
| R21 | `Nv2a` split: MMIO decode, pusher, PGRAPH state | `devices/nv2a.cpp:333` | high | 8 | ID + A/B + TSan | HOT (pusher), one at a time |
| R22 | `GpuBackend` facets: `IDrawPath`, `IPipelineCache`, `IGpuProfile`; backend implements all three | `pgraph/gpu_backend.hpp:173`, `dk_renderer.hpp` | med | 3 | ID + ctest | deko3d in RC13: do after it lands |
| R23 | `VkNvRenderer` decomposition (pipelines, textures, upload ring, shadows, movie upscale) | `pgraph/vk_renderer.cpp` | high | 15 | ID + A/B + TSan | HOT (translator), one at a time, many PRs |
| R24 | `Apu` + `ApuMixer` split (voice processor / mixer / sink routing) | `devices/apu.*`, `apu_mixer.cpp` | high | 5 | ID (WAV) + A/B + TSan | HOT (apu); WAV identity is the proof |
| R25 | Game policy modules behind `IGamePolicy` (game speed, skip intro, movie kernels, hot hooks registered by game-ngb) | `recomp_rt/game_speed.hpp`, `ngb_mv*`, `ngb_hk.cpp`, `platform/skip_intro.hpp` | med | 5 | ID + A/B | movie/hook diff mode (G2) is the proof |
| R26 | Global state: wrap profiler and prof hooks in an injectable `Profiler` instance (default global kept) | `platform/profiler.*`, `prof_hooks.hpp` | med | 3 | ID + A/B | hot-path hooks: measure |
| R27 | Raw `new/malloc/free` triage: owners, bounds; convert where ownership is clear | kshim, pgraph, devices | med | 4 | ASan + TSan + ID | triage first (0.5 day), fixes per module |
| R28 | Test gaps: boot flow harness, scheduler property tests, coverage report in CI | `tests/`, CI | low | 3 | ctest | no source change |
| R29 | ADR backlog: platform split, env policy, GpuBackend facets, annotation contract versioning, REUSE_MAP refresh | `docs/` | low | 1.5 | doc | |
| R30 | Dead code sweep: decided-default rollbacks older than two RCs, TODO/FIXME list (26) | whole repo | low | 2 | ID + ctest | list first, remove one flag per PR |
| R31 | Rename aliases: `lex::` namespace alias, `LEX_` macro aliases for new code; no repo rename, no mass rename | headers | low | 1 | ctest | optional, last |

### Top 10 for small PR lanes (low risk, no runtime change, can start NOW)

R01, R02, R04, R05, R06, R12 (triage), R28, R29, R03, R07. Ordered next once RC13 is out and "stable" is said: R08, R09, R10, R15, R13.

### Status (2026-12-25, after RC13)

PR numbers are GitHub PRs, all merged unless a row says otherwise.

| id | state | PR / note |
|----|-------|-----------|
| R01 | done | #420 (report mode; CI never fails on it; flip to `--enforce` once the baseline is understood). Three hidden edges it exposed were fixed by seams in #497 |
| R02 | done | #419 |
| R03 | not done | needs the founder's OK on committing the Sonar key |
| R04 | done | #421; regenerated in #470 |
| R05, R06 | done | #425 |
| R07 | done | #456 (`present/game_profile.hpp`) |
| R08 | done | #462 (`devices/ram_view.hpp`) |
| R09 | dropped | the checker does not flag `gfx` -> `settings`; moving `quality_map.hpp` / `effective_state.hpp` to `present` only swaps it for a `pgraph/host_frames.cpp` -> `present` edge. Revisit with R16 |
| R10 | held, scripted | `~/ngb-local/notes/lex/r10-split.sh` (re-runnable; 61 files moved, 131 rewritten; build and tests pass on a fresh main); ADR 0049 (#502). Applied only after the founder says "stable" |
| R12 | done | live SonarCloud query cleared in #463 |
| R13 | done | settings key registry (#496); GCC 15 false positive fixed in #518 |
| R15 | done | menu per-field data as one table (#495) |
| R16 | started | `Compositor` interface (#430), `GpuFrameHandle` kind + aux (#461), `DisplayStack::gpu_fatal()/frame_dropped()` (#454), overlay atlas and quad builder out of `VkCompositor`, pad-source and skip-intro seams (#497) |
| R22 | partly | `GpuBackend` is used by the host harness (#440) and injectable there (#447); facets still to do |
| R27 | partly | triage in `RAW_ALLOC_TRIAGE.md` (#508): no defect found by classification; class A `.reset(new T)` sites made `make_unique` in #523 (identity: card/fight/movie identical); the `rt_boot.cpp` and `main.cpp` sites wait for the PRs that edit those files. Not done on purpose: the Vulkan extension list in `vk_backend.cpp` (`calloc`/`free` to a vector) because a vector turns the graceful out-of-memory return into an abort; the arrays (`make_unique<T[]>` zero-fills, not identity-neutral); fibers (hot path, R20) |
| R28 | partly | advisory line-coverage workflow (#522, gcovr summary and artifact); no gate on the number; boot-flow harness and scheduler property tests still open |
| R29 | done | #422; ADR 0049 added |
| R30 | checked | the 22 TODO/FIXME hits are test placeholders (sha rows), 3 in the vendored FSR header and 2 comments quoting upstream; no code TODOs. Decided-default rollbacks older than two RCs are not removed (each needs its own identity gate) |
