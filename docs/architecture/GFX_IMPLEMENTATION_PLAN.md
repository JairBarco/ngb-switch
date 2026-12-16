# Graphics implementation plan and status (`src/gfx`)

Owner: `gpu-renderer-engineer`. Module boundaries: [ADR 0011](../adr/0011-gfx-module-boundaries.md). Design it
implements: [RENDERER.md](RENDERER.md), [ADR 0003](../adr/0003-renderer-backend-switch.md),
[ADR 0004](../adr/0004-performance-strategy.md), [SETTINGS_GFX_MATRIX.md](SETTINGS_GFX_MATRIX.md).

**Read this first.**
- Everything in `src/gfx` and `tests/gfx` is written by us and runs on synthetic data. No game byte, shader, texture
  or capture is involved.
- No number in this document is a console measurement. The pacing results come from a model (`pacer_sim`), the
  render results from a CPU reference and, in CI, Mesa lavapipe. Console runs are listed as "next".
- State on 2026-12-15, branch `feat/renderer-harness`.

## 1. What exists

| # | Part | Files | What it does | Tested by |
|---|---|---|---|---|
| 1 | Frame pacer | `src/gfx/frame_pacer.*`, `frame_stats.*`, `rate_selector.*`, `pacer_sim.*` | Present scheduling phase-locked to the panel (never earlier than last shown vblank + N vblanks, never drops a frame, late frames re-phase); swap-interval guard that re-applies the interval after swapchain re-creation and never writes a stale non-zero interval over IMMEDIATE; the two 30 fps modes kept apart (`PresentCap30` submits every other guest frame, `FullSpeed30` asks the game for 2 ticks per frame through the ADR 0004 `TickModeController` contract); frame-time ring with nearest-rank P50/P95/P99 and the over-33/50/100 counts of RENDERER.md §12; adaptive 60 / 30-full-speed selector with hysteresis, dwell time and compile-hitch exclusion (a measurement tool only: ADR 0004 Q3 was decided "user-chosen only") | `tests/gfx/test_frame_pacer.cpp`: unit tests plus simulated-clock runs of 3,600-frame synthetic traces (steady, spiky, CPU-bound, shader-compile hitch, borderline-30) |
| 2 | Shader / pipeline cache storage | `src/gfx/pipeline_cache.*`, `cache_fs.*`, `hash.*` | SD layout `sdmc:/switch/ngb-switch/cache/<epoch>/{modules,pipelines,recipes}.bin`; epoch = SHA-256 over translator, IR, uber and our versions, backend id, driver identity (vendor, device, driver version, `pipelineCacheUUID`, driver pin) and title hash; record key = hash(epoch ‖ translated state); the 32-byte header of RENDERER.md §7.2 with CRC-32; LRU order persisted as record order; byte cap with LRU eviction; flush every 64 new entries or 60 s; SD-safe writes (tmp + fsync, old file to `.bak`, tmp into place, never a rename over an existing file; `recover_atomic()` on load); corrupt files quarantined to `<file>.corrupt` and the cache restarts empty; VkPipelineCache header check against the running driver; recipe book in first-seen order; budgeted prewarm with the stale-blob guard (≥ 8 items averaging > 20 ms with a warm L2 stops warming); pruning of old epoch directories (only 64-hex names) | `tests/gfx/test_pipeline_cache.cpp`: SHA-256/CRC-32 vectors, epoch sensitivity, power loss in mid-write and a power cut after every step of a flush, no rename-over-existing, bit flips/truncation/version bump, a 4,000-mutation fuzz under ASan/UBSan, POSIX round trip in a temp dir |
| 3 | Render-scale maths | `src/gfx/render_scale.*` | The five presets of RENDERER.md §13; scene size per aspect (4:3, 16:9, 16:10, even sizes); content rect (pillar/letterbox); output plan (identity, upscale filter, 2:1 box steps + area); edge-based viewport/scissor rounding; +0.5 console-pixel offset; target classification of §9 and scaled sizes with the 4,096 cap; resolve filter by ratio (< 1.25 nearest, ≤ 2 bilinear, > 2 area); corrected-bloom size; slope-only depth-bias scaling; point/line size with quad fallback; LOD bias; render-target memory | `tests/gfx/test_render_scale.cpp`: property tests (3,000 random tilings stay gap-free, monotonic edges, ≤ 0.5 px edge error, aspect error, cap) plus the doc tables |
| 4 | Combiner model, GLSL generator, FF translation, fallback shaders | `src/gfx/combiner.*`, `combiner_glsl.*`, `ff_combiner.*`, `src/gfx/shaders/*` | NV2A register combiners (8 general stages + final; 8 input mappings; NV2A output mappings, mux MSB/LSB, blue-to-alpha, v1+r0 complement flags; per-stage constants); a CPU reference evaluator; a text form; a branch-free GLSL 4.50 generator with explicit bindings; D3D fixed-function texture stages (22 colour ops, 18 alpha ops, complement / alpha-replicate) translated to combiners, with an independent D3D-semantics reference; the uber combiner shader that interprets the configuration from a UBO (game-independent, may ship); a passthrough harness vertex shader; an error checker shader; a full-screen triangle and a sharp-bilinear upscale filter | `tests/gfx/test_combiner.cpp`: hand-computed cases, validation rules, text round trip, **12,000 random evaluations generator vs evaluator** (the GLSL text is executed by `tests/gfx/glsl_mini`, a GLSL-subset interpreter), every colour op × every alpha op three-way (D3D reference = evaluator = generated GLSL), alpha-test variants; optional `glslangValidator` syntax check |
| 5 | Synthetic scene harness skeleton | `src/gfx/scene.*`, `image.*`, `tests/gfx/scene_tool.cpp`, `tests/gfx/scenes/*.scene`, `tests/gfx/golden/*.pam`, `tests/gfx/vk/vk_scene_runner.cpp`, `.github/workflows/gfx.yml` | Scene text format (triangles in pixels with v0/v1/t0-t3/fog attributes, scissor, clear, combiner or FF lines); CPU reference rasterizer (pixel centres, top-left rule, linear attributes) with an edge mask; goldens as PAM; compare with tolerance and allowed outliers; diff images as PNG; the "2x render box-downscaled to 1x" scale check; the Vulkan runner (core 1.0, render pass, offscreen RGBA8) rendering every scene with the specialized shader and the uber shader at 1x and 2x and comparing with the CPU reference | `tests/gfx/test_scene.cpp`, `make -C src/gfx scenes`, CI job `gfx scenes on lavapipe` |
| 6 | First renderer slice: Kelvin method decoder, CPU transform programs, Vulkan renderer (ADR 0025) | `src/gfx/kelvin.*`, `nv_vertex_program.*`, `nv_texture.*`, `nv_renderer.*`, `src/pgraph/*`, `tests/gfx/nv_streams.hpp`, `tests/gfx/golden/nv_*.pam` | PGRAPH (class 0x97) state from the NV2A puller's methods: surface, clears, inline arrays / draw arrays / array elements / immediate vertices, transform programs run on the CPU, texture stages (swizzled, linear, DXT1-5, 16/32-bit, A8/Y8 formats), register combiners decoded into `CombinerConfig`, blend and colour mask, flips; `NvRenderer` with a CPU reference and a Vulkan implementation (uber combiner shader with sampled t0-t3; MoltenVK on the host, the same code for NXVK); MMIO-side ring and render thread (`PgraphTap`); host `--frames N` PNG dump under `~/ngb-local/host-boot/frames/` | `tests/gfx/test_kelvin.cpp` (VP ops, texture decode, combiner decode, unimplemented counting, goldens nv_clear / nv_triangle / nv_textured_quad on the CPU reference), `tests/pgraph/test_pgraph_tap.cpp`, `tests/pgraph/test_vk_renderer.cpp` (same streams on Vulkan: MoltenVK locally, lavapipe in CI) |
| 7 | Renderer slice 2a (ADR 0025 amendment 1) | `src/gfx/kelvin.*`, `nv_renderer.*`, `nv_texture.*`, `src/pgraph/vk_renderer.*`, `src/pgraph/shaders/*`, `src/pgraph/host_frames.cpp` | Zeta surfaces, depth/stencil tests, writes and clears; culling and front face; alpha test; near-plane clipping in the CPU reference; palettised (P8) textures; window clip (one inclusive rectangle); decoded-texture cache (once per frame); host summary lists the most executed unimplemented methods | `tests/gfx/test_kelvin.cpp` (depth/stencil buffer values, cull/alpha spot checks, clipper, palette decode, goldens `nv_depth_stencil`, `nv_cull_alpha`, `nv_near_clip`, `nv_palette`), `tests/pgraph/test_vk_renderer.cpp` (same streams on MoltenVK/lavapipe) |
| 8 | Renderer slice 2b (ADR 0025 amendment 2) | `src/gfx/kelvin.*`, `src/pgraph/host_frames.cpp` | Fixed-function transform without lighting: model-view, texgen, texture matrices, fog distance and factor; fog colour as ABGR; the state methods with no visible effect at 1x; render-thread timing in the host summary | `tests/gfx/test_kelvin.cpp` (`ff_fog_and_texgen`, golden `nv_ff_fog_texgen`), `tests/pgraph/test_vk_renderer.cpp` |
| 9 | Renderer slice 2c (ADR 0025 amendment 3) | `src/gfx/nv_texture.*`, `nv_renderer.*`, `kelvin.cpp`, `src/pgraph/vk_renderer.*` | Mip chains (decode, upload, min/mag/mip filters; CPU LOD selection like Vulkan), linear YUY2/UYVY textures | `tests/gfx/test_kelvin.cpp` (`mipmaps_and_yuv`, golden `nv_mip_yuv`), `tests/pgraph/test_vk_renderer.cpp` |
| 10 | Gameplay correctness (ADR 0025 amendment 8) | `src/gfx/kelvin.*`, `nv_renderer.*`, `src/pgraph/vk_renderer.*`, `shaders/pgraph_tex.glsl`, `host_frames.cpp` | Render to texture at internal resolution (address match, sparse guest-byte hash for CPU writes); fixed-function lighting (infinite/local/spot, colour material, specular) and 2-4 matrix skinning; texgen eye vector from SET_TEXGEN_VIEW_MODEL; state-only decoding for late harness starts; draw-kind, RTT and GPU-work counters | `tests/gfx/test_kelvin.cpp` (`render_to_texture`, `ff_lighting_and_skinning`, goldens `nv_rtt`, `nv_ff_light`), `tests/pgraph/test_vk_renderer.cpp` (1x, 2x, MSAA 4x) |

Eight scenes so far (subsets of RENDERER.md §16.2): `s01_triangle` (S01), `s04a_modulate_mux`, `s04b_dot3`,
`s04c_random8`, `s04d_final_ef` (S04), `s05_ff_fog_specular` (S05), `s06_ff_chain` (FF chain), `s09_hud_rects`
(S09 subset). Textures, depth, blending, MSAA and the post chain are not in the skeleton yet (section 3).

### 1.1 How to run

```
make -C src/gfx test        # all host tests (ASan + UBSan) + CPU scene check; ~20 s on an M-series Mac
make -C src/gfx scenes      # CPU scene check only, PNGs in src/gfx/build/scene-out/
make -C src/gfx bless       # rewrite goldens (only in a PR that says why)
make -C src/gfx vk-runner   # needs libvulkan-dev + glslangValidator (CI installs them)
NGB_VERBOSE=1 ...           # print the pacing summaries and generator statistics
```

Host counts on 2026-12-15 (macOS arm64, Apple clang 21): render_scale 12 cases / 100,134 checks; frame_pacer
16 / 93; pipeline_cache 14 / 9,134; combiner 10 / 59,765; scene 6 / 158; CPU scene check 8 / 8. All pass.

CI on PR #15 (ubuntu-latest, gcc, Mesa lavapipe `llvmpipe (LLVM 22.1.2)`, Vulkan 1.4): the same host suites pass
(combiner 59,777 checks there, the extra 12 being the `glslangValidator` check of generated shaders), and the Vulkan
runner passes **32 / 32 runs** (8 scenes × {1x, 2x} × {specialized, uber}) against the CPU reference with a
maximum per-channel difference of 1/255 outside the edge mask. The CPU golden check shows at most 1/255 between
macOS clang and Linux gcc (tolerated by design).

### 1.2 Pacing model results (model, not console)

3,600-frame traces, 60 Hz panel, IMMEDIATE + our pacer unless stated. "Speed" is ADR 0004's logic-ticks per wall
second / 60; the model runs CPU work serially, so speeds below 1 are pessimistic where the real render thread
would overlap the game thread.

| Trace / mode | Shown-interval P95 / P99 / max (ms) | Off cadence | Speed (overall / worst 10 s) |
|---|---|---|---|
| Steady, 60 | 16.67 / 16.67 / 16.7 | 0 % | 1.000 / 1.000 |
| Spiky (3 % spikes to 20-30 ms), auto | 16.67 / 33.33 / 33.3 | 2.8 %, no mode switch | 0.973 / 0.962 |
| CPU-bound (≈ 21 ms per 1-tick frame), manual 60 | 33.33 / 33.33 / 33.3 | 50 % | 0.667 / 0.666 (slow motion) |
| CPU-bound, manual full-speed 30 (2 ticks) | 33.33 / 33.33 / 33.3 | 0 % | 1.000 / 1.000 |
| CPU-bound, present cap 30 | 50.0 / 50.0 / 50.0 | 59 % | 0.772 (no CPU saved, as RENDERER.md §12 says) |
| CPU-bound, auto | one switch to full-speed 30 | 3.3 % (before the switch) | 0.983 |
| Shader hitch (60-245 ms), auto | 16.67 / 16.67 / 250 | 0.36 %, no switch, no catch-up burst | 0.959 |
| Borderline 30 (31 ms ± spikes), **FIFO interval 2** | 50.0 / 50.0 / 66.7 | 30 % | 0.868 |
| Borderline 30, **IMMEDIATE + pacer** | 33.33 / 50.0 / 50.0 | 4.2 %, never 66.7 | 0.979 |
| Steady 30, free-running 30 Hz timer, 59.94 Hz panel | 33.37 / 33.37 / 33.4 | 0.22 %, 8 early shows | 1.000 |
| Steady 30, phase-locked pacer, 59.94 Hz panel | 33.37 / 33.37 / 33.4 | 0 % | 0.999 |

The model reproduces the two swap-interval-2 problems nfsmw-nx describes (quantisation plus the producer blocked
inside present, and two 30 Hz clocks beating) and shows the pacer avoiding both. Whether the Horizon compositor
behaves like the model is the first thing to check on the console (scene S15, section 4).

## 2. What blocks on the disc dump (or on other tasks)

| Item | Blocked on | Why |
|---|---|---|
| Wiring the pacer into the real present path | renderer integration (upstream pin, ADR 0001/0003) and a Switch build | needs NWindow / WSI present and a vblank source; no game needed for the S15 trace run on the console |
| `TickModeController` implementation | **dump**: the hook for the game's ticks-per-frame variable (TIMING_AND_THREADS.md §1, "Frame clock") lives in the lifted code; `recomp-engineer` + `perf-engineer` | the contract is here; the implementation is game-specific |
| Gate G1 of ADR 0004 (2 ticks keep the game correct) | **dump** | game behaviour |
| Real recipe lists, specialized shaders, pipeline-cache blobs | **dump** (and the console for driver blobs) | they are game-derived by definition; they never enter the repo |
| Thresholds of the adaptive selector (bench/hint use) | **dump** (B1-B4 scenes) | needs real cost distributions; not a player setting (ADR 0004 Q3 decided) |
| Translating the game's `D3DPIXELSHADERDEF` blobs into `CombinerConfig` | **dump** for test vectors; the decoder itself can be written from public XDK-era documentation later | we have no legal source of real blobs; synthetic ones only |
| Vertex programs / fixed-function vertex (lights, texgen, skinning) | nothing (next work item) | not in this PR |
| Widescreen descriptor (aspect constants, HUD hooks) | **dump**, plus `legal-steward` on committing addresses (RENDERER.md §17) | game-specific |
| Texture formats, swizzle, palettes in the harness | nothing (next work item) | not in this PR |
| `PosixFileSystem` on `sdmc:` | a Switch build (`switch-platform-engineer`) | unverified on Horizon |

## 3. Per-setting status against SETTINGS_GFX_MATRIX.md

Legend: **logic ready** = decision code and tests exist here; **design** = only in the docs; **blocked** = see section 2.

| Setting (matrix §) | Status | What exists | Next |
|---|---|---|---|
| Render scale / internal resolution (2.1) | logic ready | presets, custom 0.5-3.0, target classes, scaled sizes, viewport/scissor rounding, slope bias, point/line, 2x→1x scene check | wire into `TargetManager` patch; S07/S08/S10/S11 scenes |
| Output resolution (2.1) | logic ready | per-preset output size, content rect, output plan | swapchain re-creation path on the console (S16) |
| Upscale filter (2.1) | partial | filter choice in `plan_output`; sharp-bilinear shader source (compiled in CI) | FSR 1 (MIT, attribution) later; S09/S12 |
| Downscale filter (2.1) | logic ready | 2:1 box-step count + area flag | shader pass |
| Dynamic resolution (2.1) | design | — | after S15 GPU timestamps exist |
| Anisotropic filtering (2.2) | design | preset values only | sampler override rules in the backend patch; S14 |
| Texture LOD bias at scale (2.2) | logic ready | `lod_bias_for_scale` (off by default) | sampler patch |
| Texture cache size (2.2) | design | — | texture cache (RENDERER.md §8) |
| Keep 16-bit / BC native (2.2) | design | — | format table + S02/S03 |
| MSAA (2.3) | partial | preset value; memory formula | resolve rules; S13 |
| FXAA / SMAA (2.3) | design | — | post pass + HUD boundary; S09+S13 |
| Shadow resolution (2.4) | logic ready | shadow class, `shadow_scale`, cap | S10 |
| Bloom / glow (2.4) | logic ready (sizing) | corrected 256×256 size; glow class scaled only with `High` | S08 energy check |
| Lower detail under load (2.4) | blocked | — | upstream behaviour; game only |
| Colour presets, gamma (2.4) | design | — | final pass |
| Aspect ratio (2.5) | logic ready (sizing) / blocked (game) | 4:3, 16:9, 16:10 scene sizes and content rects | descriptor needs the dump |
| HUD aspect / scale (2.5) | design | — | HUD grouping in the backend patch; S09 |
| Frame-rate cap (present cap) (2.6) | logic ready | `RateMode::PresentCap30`: submit every other guest frame, 2-vblank cadence | console S15 |
| 30 fps full speed (2.6, ADR 0004 MVP) | logic ready (renderer side) / blocked (game side) | `RateMode::FullSpeed30`, `TickModeController`, interval guard; model meets the MVP cadence/speed gate on the CPU-bound trace | runtime hook (dump) |
| Present mode (2.6) | logic ready | IMMEDIATE + pacer default; FIFO path with interval guard; model comparison | console S15 histogram, IMMEDIATE vs FIFO |
| Keep 60 FPS (2.6) | blocked | — | upstream hook; mutually exclusive with the caps |
| Shader mode hybrid / sync / async-skip (2.7) | partial | uber shader + UBO packing; specialized generator | backend miss path; S04/S05/S17 uber vs specialized (S04/S05 subsets already run in CI) |
| Pipeline prewarm (2.7) | logic ready | recipe book, budgeted prewarm, stale guard, epoch pruning | worker thread + backend compile callback |
| Multithreaded renderer (2.7) | design | — | backend |
| Handheld GPU clock (2.7) | design | preset field `gpu_mhz_request` (design default) | `switch-platform-engineer` |
| Clock-aware presets (2.7) | logic ready | `presets()` table matches RENDERER.md §13 | settings adapter with `settings-ux-engineer` (`src/settings` has its own `ResolutionPreset`: map 480/720/1080/Scale onto these presets) |

## 4. Next steps (no dump needed)

1. Texture path in the harness: procedural generators, Morton swizzle round trip, DXT encoder of our own, P8;
   scenes S02/S03.
2. Depth, blending and alpha test in the CPU reference and the runner; scenes S06/S07.
3. Vertex-program IR and fixed-function vertex generator; S17.
4. S15 stress trace and a console test NRO (`switch-platform-engineer`, `perf-engineer`) to validate the pacing
   model on hardware: IMMEDIATE vs FIFO histograms at stock clocks.
5. Settings adapter (`settings-ux-engineer`) from `src/settings` profiles to `gfx::Preset`/`RateMode`.
6. RHI interface ADR, then the Switch presenter patch that calls `FramePacer`.

## 5. Open questions (for the founder / other owners; not added to docs/OPEN_QUESTIONS.md by this task)

| ID | Question | Default proposed |
|---|---|---|
| GFX-1 | May the selector drive a menu *hint* ("this area may not hold 60") without switching modes? ADR 0004 Q3 already rules out automatic switching | Yes, hint only |
| GFX-2 | Which vblank time source feeds `on_frame_shown` on Horizon (vsync event vs present timing)? | Vsync event, validated on the console with S15 (unverified) |
| GFX-3 | NV2A combiner precision: do we emulate an internal fixed-point format or keep float? | Keep float until a measured difference shows up in a game scene |
| GFX-4 | Mux LSB: round or truncate `r0.a * 255`? (xemu truncates) | Round (our choice), revisit with hardware evidence |
| GFX-5 | When a stage selects a dot product and also writes the sum output, which value is written? (spec versions disagree) | Rejected by `validate()` until evidence exists |
| GFX-6 | Commit goldens as PAM (simple, not previewable on GitHub) or PNG (needs an inflate reader)? | PAM for now |
