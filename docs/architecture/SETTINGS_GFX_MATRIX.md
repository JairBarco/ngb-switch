# Graphics settings matrix (Switch)

Companion to [RENDERER.md](RENDERER.md) and [ADR 0003](../adr/0003-renderer-backend-switch.md). Owner: `gpu-renderer-engineer`, with `settings-ux-engineer` (menu, persistence, skill `settings-system`) and `perf-engineer` (measurement, skill `switch-perf-profiling`).

**Every cost below is an estimate. Nothing here has been measured by this project.** Section 1 gives the model behind them and section 4 the plan that replaces them with measurements. Scene IDs (S01 to S18) refer to the synthetic test scenes in [RENDERER.md §16.2](RENDERER.md#162-scene-catalog-first-set).

## 1. Cost model behind the estimates

**Measured anchors.** These are the `ngbrecomp-nx` fork's own numbers on NG Black, at the clocks given (see RENDERER.md §3):

| Measurement | GPU MHz | GPU ms per frame |
|---|---|---|
| Opening, 0.52.3 | 307.2 | 4.07 |
| Same opening | 921.6 (overclocked) | 1.78 |
| Attract demo, 0.57.6, render scale 2x | 921.6 | 6.20 |

The render scale of the 0.52.3 run is not stated.

**nfsmw-nx anchors** (a different game, heavier per pixel):
- 8x anisotropic filtering costs about 2 ms.
- ZCULL saves 2.12 ms.
- Splitting the frame into two submits left the GPU idle for 3.6 ms.

**Model.**
- GPU time ≈ fixed part + per-pixel part × (scene pixels ÷ 307,200), then scaled by 307.2 ÷ clock.
- The per-pixel share is taken as **50-70 %**, which is an assumption.
- Scaling with clock is optimistic. The memory clock does not rise with the GPU clock in handheld mode (1331 MHz), so bandwidth-bound passes speed up less than the clock ratio.

**Budget.** A frame is 16.7 ms at 60 fps. The CPU and GPU overlap, so a GPU time under about 12 ms is "free" while the CPU stays the limit. Above that it starts to cost frames.

**The CPU is the bottleneck.** At stock CPU clocks the game thread and the render thread decide the frame rate, not the GPU. That is the fork's measurement: render thread 17.3 ms at 1020 MHz CPU. A setting marked "GPU only" therefore does not improve the frame rate at stock clocks. It only spends headroom that already exists.

**Pixel counts used in the tables:**

| Resolution | Pixels | Multiple of 640×480 |
|---|---|---|
| 640×480 | 0.31 M | 1.0× |
| 960×720 | 0.69 M | 2.25× |
| 1280×720 | 0.92 M | 3.0× |
| 1440×1080 | 1.56 M | 5.06× |
| 1920×1080 | 2.07 M | 6.75× |
| 2560×1440 | 3.69 M | 12× |

## 2. Settings

Column guide:
- **Applies:** *live* means the next frame; *scene* means at the next loading screen or menu return; *restart* means the next launch.
- **Risk:** the risk to correct rendering. L = low, M = medium, H = high.

### 2.1 Resolution and output

| Setting | Values (default H / D) | Cost on Tegra X1 (estimate) | Risk | How to implement | Applies | Test plan |
|---|---|---|---|---|---|---|
| **Render scale / internal resolution** | Original 1x; 540p; **720p (H)**; **1080p (D)**; 1440p (D only); custom 0.5-3.0 | Handheld at 307.2 MHz: 1x ≈ 3-4 ms; 720p (16:9) ≈ 7-10 ms; 2x (4:3) ≈ 9-13 ms. Handheld at 460.8 MHz: about ×0.7-0.8. Docked at 768 MHz: 1080p ≈ 6-9 ms; 1440p ≈ 11-16 ms, which is over budget in heavy scenes | **H**. Breakage list in RENDERER.md §10 | Classify targets by guest size (RENDERER.md §9); scale viewport, scissor, slope bias, point and line sizes and copy rectangles; snap XYZRHW quads; resample between scaled and unscaled targets | scene | S01, S07, S08, S09, S10, S11, S12 at 1x / 1.5x / 2x / 3x. Compare against a box-downscaled 1x golden; structural edge check |
| **Output resolution** (swapchain) | Auto: 1280×720 (H) / 1920×1080 (D); fixed values | 1080p present blit plus 3 swapchain images ≈ 0.3-0.6 ms at 768 MHz and 25 MB | L | Recreate the NWindow and swapchain on a mode change between frames. `ngbnx` fixes it at 720p; we add the 1080p docked path | scene | S16 (mode flip mid-trace): no crash, no crop, no leak |
| **Upscale filter** (scene smaller than output) | Bilinear; Sharp bilinear (default at 1x); FSR 1 | Bilinear ≈ 0.2 ms; sharp bilinear ≈ 0.3 ms; FSR 1 ≈ 1-2 ms at 1080p, 768 MHz | L | Final blit shader. FSR 1 EASU+RCAS is MIT: record it in ATTRIBUTION.md if vendored | live | S09, S12: text-like strips stay legible; no ringing above the threshold |
| **Downscale filter** (scene larger than output) | 2:1 box chain then area filter (fixed) | ≈ 0.3-0.8 ms | L | As in `ngb` TECHNICAL.md | live | S14: no moiré increase compared with 1x |
| **Dynamic resolution** (proposal, later) | Off (default); target 16.7 ms | Saves GPU only | M. Scale changes between frames re-blit the targets | Per-scene scale step driven by GPU timestamps, with hysteresis; changes only at pass boundaries | live | S15 with an artificial GPU load ramp: scale follows load without oscillating |

### 2.2 Texture quality

| Setting | Values (default H / D) | Cost (estimate) | Risk | How to implement | Applies | Test plan |
|---|---|---|---|---|---|---|
| **Anisotropic filtering** | Original (game sampler), 2x, **4x (H)**, **8x (D)**, 16x | 0.3-2 ms; nfsmw measured about 2 ms at 8x in a heavier game | M. UI, font and shadow samplers must be excluded; the generated mips may change the look | Sampler override on linear-mipmapped, non-compare, non-UI samplers. Generate mips for single-level power-of-two opaque textures | live (sampler cache flush) | S14 (AF plane: sharper bands at the oblique angle); S09 (HUD unchanged bit for bit); S10 (shadow unchanged) |
| **Texture LOD bias at scale** | Off (default); auto −log2(scale) | ≈ 0-0.5 ms (more texture bandwidth) | M. Shimmer | Add to the sampler bias; clamp to `maxSamplerLodBias` | live | S14 temporal: shimmer metric over 60 frames under 1 % pixel flicker |
| **Texture cache size** | 128 / **256** / 512 MB | Memory only; a smaller cache causes re-upload hitches | L | LRU with 120-frame idle and 75 % high water; sub-allocated slabs | restart | S16: no OOM, no hitch over 5 ms from eviction, NvMap handles under the limit |
| **Renderer memory budget** (render targets; rings) | Render targets: **192 MiB** (fixed for now; a setting later). Rings: start at 10 MiB per submit context (vertex 4, index 1, combiner state 1, texture staging 4), each doubles on demand up to 64 / 16 / 8 / 64 MiB | Memory only. Targets: at 2.25x a 1440×1080 colour + D24S8 pair is about 12 MB, ×4 with MSAA 4x; the effect chain adds small targets. Eviction waits for the GPU once (hitch, measured locally only) | M. An evicted target the title still expected to keep comes back black until it is redrawn | `VkNvRenderer`: LRU over targets unused for two flips while over budget, and any target unused for 1800 flips; rings grow after the submit that a full ring forces (ADR 0025 amendment 10) | live (next flip) | `tests/pgraph/test_vk_renderer.cpp` memory case: a draw larger than the ring grows it and matches the CPU reference; a 1-byte budget evicts an unused target and keeps the presented one. Harness: `pgraph: memory` line. Console: **unmeasured** |
| **Keep 16-bit and BC formats native** | On (fixed) | Saves memory and bandwidth | M. Component swizzle mistakes | Format table with Vulkan/deko3d component swizzles | n/a | S02, S03 against the generator round-trip |

### 2.3 Anti-aliasing

| Setting | Values (default H / D) | Cost (estimate) | Risk | How to implement | Applies | Test plan |
|---|---|---|---|---|---|---|
| **MSAA** | **Off (H, D)**; 2x; 4x | 2x: +1.5-4 ms at 720p, 307.2 MHz; 4x: +3-8 ms, which is bandwidth-bound. Docked 1080p 4x: +4-8 ms. Memory: RENDERER.md §11 table | **H**. Resolve rules; MSAA targets sampled after a copy; point sprites; pipeline re-warm stutter on change | Display-class targets only; resolve in the pass; refill after a copy (`ngb` FillMs); re-warm pipelines for the sample count in the background with uber fallback | live (next frame since F2, §5; hitch on change) | S13 (edges, resolve, sample after copy), S11 (sprites), S15 (re-warm causes no stutter over 5 ms) |
| **FXAA** | Off; **On (H, D)** | 0.6-1.2 ms at 720p, 307.2 MHz; 0.8-1.5 ms at 1080p, 768 MHz | M. Must run before the HUD; HUD/scene boundary detection can fail | Post pass at the scene/HUD boundary (first back-buffer 2D draw after the last 3D draw); whole-frame fallback | live | S09 + S13 composite: HUD strips unchanged when the boundary is found; edges smoothed |
| **SMAA 1x** (later) | Off | 1.5-3 ms at 720p | M | Three passes plus area/search textures, which are ours or MIT | live | Same as FXAA |

### 2.4 Effects

| Setting | Values | Cost (estimate) | Risk | How to implement | Applies | Test plan |
|---|---|---|---|---|---|---|
| **Shadow resolution** | **1x (H)**, **2x (D)**, 4x | 2x: about ×4 shadow-pass pixels, +0.5-2 ms; 4x: +2-6 ms | M. Acne, bias, PCF offsets | Separate `shadow_scale`; PCF offsets from `1/texsize`; scale slope bias only | scene | S10 at 1/2/4x: acne metric (self-shadow speckle count) under the threshold; edge position stable |
| **Bloom / glow** | Original; **Corrected (default)**; High (scaled glow target); Off | Corrected ≈ 0.3-0.8 ms; High +0.5-1.5 ms; Off saves that | M. Energy changes with scale | `ngb` model: bright pass downsampled to a fixed 256×256, Gaussian soften; Off skips the additive draw | live | S08: average luminance of the bloom-add stays within 3 % of 1x at every scale |
| **Lower detail under load** (from `ngb`) | **On** | Saves GPU in heavy scenes | M. Visible popping | Keep the upstream behaviour; log when it triggers | live | Game only (needs the dump); synthetic GPU load ramp to check the trigger logic |
| **Post-process colour presets** (nfsmw-style) | Off (default) | ≈ 0.3 ms | L | One LUT-free colour pass at the end | live | S01 colour bars against analytic values |
| **Gamma / brightness** | 1.0 default | Included in the final pass | L | Final pass; the game's gamma ramp keeps priority | live | S01 colour bars |

### 2.5 Aspect and HUD

| Setting | Values | Cost (estimate) | Risk | How to implement | Applies | Test plan |
|---|---|---|---|---|---|---|
| **Aspect ratio** | **Original 4:3**; 16:9; 16:10 | GPU +0-33 % pixels. **CPU: more draws on the game thread**, the bottleneck (estimate +5-15 % draws) | **H**. Edge culling, full-screen overlay vs HUD classification, 4:3 movies, shadow coverage (RENDERER.md §14) | Game projection constants patched through a local per-edition descriptor; HUD element grouping and anchoring; pillarboxed movies | scene | S09 (anchoring), S08 (screen-space UVs in 16:9). Game-only checks listed in §4 |
| **HUD aspect** | Stretch; **Anchor to sides**; Keep 4:3 centred | ≈ 0 | M | Per-element anchoring (`ngb` HudPlace/HudGroup) | live | S09 |
| **HUD scale** (later) | 100 % | ≈ 0 | M | Scale anchored groups around their anchor | live | S09 |

### 2.6 Frame rate and presentation

| Setting | Values | Cost (estimate) | Risk | How to implement | Applies | Test plan |
|---|---|---|---|---|---|---|
| **Frame-rate cap (present cap)** | **60**; 30 (presents every other guest frame) | 30 halves GPU work; **no CPU saving**, because game logic and recording stay at 60 Hz | M. Must not change game speed; pacing | The pacer shows every second guest frame; the vblank clock is untouched. **Done (ADR 0031):** FIFO swap interval 2 on NXVK and the framebuffer | live | S15 pacing: 30 mode shows 33.3 ms ± 1 ms for P95 with no 50 ms frames under a steady load |
| **30 fps full speed** (ADR 0004 MVP; owned by `perf-engineer`) | Off / On | Saves render-thread and draw-preparation CPU (the game draws once per 2 ticks). Size of the saving: see ADR 0004 | M. Game-side mode switch | The game's own 2-tick mode is forced; the renderer only paces at 33.3 ms (swap interval 2 vs Immediate + pacer, decided by S15) | scene | S15 cadence; game check under ADR 0004 |
| **Present mode** | **Immediate + own pacer**; FIFO | Immediate removes the 6-8 ms GPU gap nfsmw measured with FIFO | M. Pacing jitter | `nwindowSetSwapInterval(0)`; the pacer never shows a frame before last flip + N × 16.67 ms; never drops rendered frames | restart | S15 frame-time histogram on the console: Immediate vs FIFO at 50/80/100 % GPU load |
| **Keep 60 FPS** (upstream) | **Off** | Doubles CPU and GPU in the game's 30 fps scenes | M (upstream-proven on PC) | Upstream hook | scene | Game only |
| **Frame interpolation** (upstream, PC) | Not offered | n/a | n/a | The Switch screen is 60 Hz; not useful | n/a | n/a |

### 2.7 Performance and system

| Setting | Values | Cost / effect (estimate) | Risk | How to implement | Applies | Test plan |
|---|---|---|---|---|---|---|
| **Shader mode** | **Hybrid (uber fallback)**; Sync (block); Async-skip | Hybrid: no stutter, but uber frames cost 1.5-3× pixel time until the specialized shader arrives | M. Uber shaders must match the specialized output | RENDERER.md §6.3 | restart | S04/S05/S17 run in uber and specialized modes; images match within 1/255; S07 shows no depth difference across the switch; S15 histograms |
| **Pipeline prewarm** | **On**; off | Boot +0.3-1.2 s (ngbnx: 330 ms warm, 1.175 s cold at an overclock; about 2-3× at stock, estimate) | L | Background worker, first-seen order, stale-blob guard | restart | S15 cold then warm: warm run creates 0 pipelines over 1 ms on the render thread |
| **Multithreaded renderer** | **On** | Moves recording off the game thread (the main CPU win) | M. Ordering and races | Delta batches as in `ngb` threaded.cpp; render thread pinned to core 2 | restart | All scenes in both modes give identical images; ThreadSanitizer on the host build |
| **Handheld GPU clock** | 307.2; **460.8 (official mode)** | ≈ 1.5× handheld GPU throughput; more battery draw | L | `apmSetPerformanceConfiguration(0x92220008)`; read back after it applies (the call returns before the clocks change) | live | Read the clocks back through pcv; S15 GPU ms ratio |
| **Overclock** | Not offered by us | n/a | n/a | Out of scope (third-party tools) | n/a | n/a |
| **Clock-aware presets** | Handheld / Handheld battery / Docked / Docked quality / Original | See RENDERER.md §13 | L | Presets are bundles of the settings above; one "Custom" state after any change | live / scene | Every preset runs S01-S18 on lavapipe in CI; console smoke run |

## 3. Interactions and illegal combinations

| Combination | Rule |
|---|---|
| MSAA with FXAA | Allowed, but FXAA is turned off automatically, with a note shown in the menu |
| MSAA with render scale ≥ 2 | Allowed only docked; warn about its cost |
| Render scale above output | Downscale chain (supersampling); allowed |
| 30 fps cap with Keep 60 FPS | Mutually exclusive |
| Aspect 16:9 with original HUD stretch | Allowed (user choice) |
| Shader mode Async-skip | Debug only; hidden in release menus |
| Settings that change pipeline keys (MSAA, depth format) | Trigger a background re-warm, and stay on the uber shaders until it is done |

## 4. Measurement plan for this matrix

1. **Synthetic, no game, available now.**
   - Run S08, S09, S13, S14 and S15 on the console at stock clocks (handheld 1020/307.2/1331.2 and 1020/460.8/1331.2; docked 1020/768/1600) for every value in the tables above.
   - Record: GPU ms per pass (timestamps × 1.627 ns per tick on NVK), render-thread ms, and the frame-time histogram.
   - Replace each estimate with a "synthetic" figure.
2. **Game, local, once the founder's dump is available.**
   - Use fixed replay points: opening, the first boss, a heavy combat area, a water scene, a menu.
   - Run 3 sessions of at least 60 s each, per preset, on Mariko and if possible Erista.
   - Publish the numbers with clocks in `docs/perf/` (owned by `perf-engineer`).
   - Logs, captures and screenshots of the game stay outside the repo.
3. A setting's default changes only when there is a measured number, never from an estimate alone.

## 5. Implementation status (2026-12-16)

Implemented in the method renderer (ADR 0025 amendment 7), host-tested with synthetic streams, costs on the Switch
**unmeasured**:
- Render scale / internal resolution: the active profile's render height over 480 (720p handheld = 1.5, 1080p
  docked = 2.25, higher where the profile asks). LIVE, next frame.
- Anisotropic filtering 2x-16x on mipmapped linear samplers (the game uses LINEAR_MIPMAP_NEAREST; it never uses trilinear). LIVE, next frame.
- MSAA 2x/4x, resolved at the flip. LIVE, next frame (targets and pipelines re-created; expect a hitch on change).
- Output and upscale: the zero-copy present blits the scene to the swapchain with a linear filter (amendment 6).
- Frame-rate target (ADR 0031, presenter): 60 = FIFO swap interval 1; both 30 modes = the 30 lock, swap interval 2 with the
  guest's vblank at 60 (the "present cap" row; the "30 fps full speed" row is not forceable yet, PACE-Q1). LIVE, next
  frame; re-applied after a dock switch. `vsync = false` is not honoured (FIFO always, PACE-Q2).

Not yet: FXAA/SMAA, sharp bilinear/FSR upscale, LOD bias at scale, shadow resolution, bloom modes, aspect/HUD
options, and dynamic resolution. These need the D3D-capture renderer or game-side hooks.
