# ADR 0011: Module boundaries of the graphics library (`src/gfx`)

- Status: Accepted (2026-12-15, standing policy); GFX-2..GFX-5 stay unverified until hardware/game evidence
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by `gpu-renderer-engineer` (task GFX, branch `feat/renderer-harness`)
- Related: [ADR 0003](0003-renderer-backend-switch.md) (accepted 2026-12-15; backend: ngbrecomp's Vulkan renderer on NVK now, deko3d only
  behind measurement gates, an RHI seam in our code), [ADR 0004](0004-performance-strategy.md) (the 2-tick
  "30 fps full speed" MVP, gates), [RENDERER.md](../architecture/RENDERER.md),
  [GFX_IMPLEMENTATION_PLAN.md](../architecture/GFX_IMPLEMENTATION_PLAN.md)

## Context

ADR 0003 makes the in-game renderer a pinned upstream (ngbrecomp's `src/d3d/*`, fetched at build time per ADR 0001)
plus our own Switch-side parts: the presenter and pacer, the cache layout and prewarm, settings and presets,
telemetry, the test harness, and the "RHI seam" those parts use. None of these need the game, so they can be
written and tested now. They must:

1. build and test on a host with no Vulkan SDK, no devkitPro and no game data (wave-2 rule: macOS arm64 with
   clang/make only);
2. survive either backend outcome of ADR 0003 (Vulkan on NVK, or a later deko3d `DkBackend`);
3. keep game-derived artifacts (specialized shaders, pipeline caches, recipe lists) out of the repository, while the
   game-independent ones (uber shaders, harness shaders, present filters) may ship (RENDERER.md §6.4);
4. not depend on modules owned by other tasks in a way that makes their PRs and ours collide.

## Options considered

1. **One renderer library that links Vulkan and libnx directly.** Simple, but nothing can be tested on the host
   without a GPU, and a deko3d backend would mean a rewrite of the pacer and cache code. Rejected.
2. **Patch the logic straight into the fetched upstream renderer.** No new seams, but our logic would live only as
   patches against a moving upstream and could not be unit-tested at all. Rejected (ADR 0001 keeps our code in our
   layer and patches small).
3. **A pure-logic library with narrow platform seams (chosen).** Every module is portable C++17 with no Vulkan,
   libnx or game includes; time, files, the game loop and the GPU come in through small interfaces or as plain
   arguments. Backends and platform glue live elsewhere and depend on `src/gfx`, never the other way round.

## Decision

`src/gfx` is a portable C++17 static library (`libngbgfx.a`, namespace `ngb::gfx`) made of these modules:

| Module | Files | Owns | Inputs from outside | Must not include |
|---|---|---|---|---|
| Render-scale maths | `render_scale.*` | presets, aspect/content rect, edge-rounded viewport/scissor scaling, target classes and scaled sizes, effect sizing rules | plain values | anything platform |
| Frame pacing | `frame_stats.*`, `frame_pacer.*`, `rate_selector.*` | present scheduling, frame-time statistics, swap-interval guard, 60/30 selection logic for benches (players choose the mode: ADR 0004 Q3) | timestamps as `int64` ns; `TickModeController` (ADR 0004 contract) | clocks, threads, NWindow |
| Pacing simulator | `pacer_sim.*` | synthetic traces and the display model used by tests and future benches | none | |
| Cache storage | `cache_fs.*`, `pipeline_cache.*`, `hash.*` | epoch, versioned keys, file format, LRU cap, atomic writes, corruption handling, recipes/prewarm | `FileSystem` interface; compile callback; driver identity | `vulkan.h` (the VkPipelineCache header is parsed by hand) |
| Shader generation | `combiner.*`, `combiner_glsl.*`, `ff_combiner.*`, `shaders/*.{vert,frag}` | NV2A combiner model and CPU reference, GLSL 4.50 generator, D3D fixed-function translation, uber/fallback shader sources, UBO packing | configuration structs | glslang, uam (compilation happens in the backend or a tool) |
| Scene harness core | `image.*`, `scene.*` | scene text format, CPU reference renderer, image compare/diff, PAM/PNG | scene files | |

Rules:

- **Dependency direction.** `src/gfx` depends only on the C++ standard library (plus POSIX `<dirent.h>`/`<unistd.h>`
  inside `PosixFileSystem`, which newlib on Horizon also provides; unverified on the console). Backends
  (`VkBackend` patches, a future `DkBackend`), the Switch presenter glue and the settings adapter depend on `src/gfx`.
  `src/gfx` does not include `src/settings`: the settings layer maps its `GraphicsProfile` onto `gfx` types in an
  adapter owned jointly with `settings-ux-engineer`.
- **Seams.** `FileSystem` (cache I/O), `TickModeController` (the game loop's 1-or-2 ticks per frame; implemented by
  the runtime, owners `perf-engineer` + `recomp-engineer`), time as arguments (`FramePacer::present_time(now, ...)`,
  `on_frame_shown(vblank)`), and a compile callback for prewarm. The RHI of ADR 0003 is not in this PR; it will
  consume these modules.
- **Vulkan appears only in test tooling** (`tests/gfx/vk/vk_scene_runner.cpp`, CI) until the backend work starts.
- **Generated vs shipped shaders.** Anything generated from a game configuration is a runtime artifact (SD card,
  `sdmc:/switch/ngb-switch/cache/<epoch>/`), never committed. Files under `src/gfx/shaders/` are written by us and
  may ship. Generated test shaders exist only in build directories.
- **Tests** live in `tests/gfx/`, use synthetic data only, and run with `make -C src/gfx test` (ASan + UBSan). The
  Vulkan scene job runs in `.github/workflows/gfx.yml` when lavapipe is installable.

## Consequences

- Good: all of this is testable today; a backend switch (ADR 0003 option B) reuses the pacer, caches, scale rules,
  generator and harness unchanged; game-derived data has one well-defined home.
- Bad: one more seam to keep thin. The renderer's real present path must feed `on_frame_shown` with a trustworthy
  vblank time; whether Horizon gives us one (vsync event vs present timing) is unverified (see the plan's open
  questions).
- The GLSL generator exists before ADR 0003 decides to move off upstream's HLSL. Until then it serves the uber
  fallback, the harness and the deko3d spike; upstream's HLSL stays the in-game path (RENDERER.md §6.2).
- Follow-ups: RHI interface ADR when the backend work starts; settings adapter with `settings-ux-engineer`;
  console validation of the pacer model (scene S15) and of `PosixFileSystem` on `sdmc:`.
