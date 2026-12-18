# Renderer quality knobs (Q-05)

Which settings reach the Vulkan renderer, what each one does to the GPU, what it costs, and what is left out. Code:
`src/gfx/quality_map.hpp` (the one mapping from a resolved profile to `NvQuality`, used by the console build
`src/switch/boot/main.cpp` and the host harness `src/pgraph/host_frames.cpp`), `src/pgraph/vk_renderer.cpp`
(`set_quality`, `sampler`, the push constants), `src/pgraph/shaders/pgraph_tex.glsl`. Settings side:
[SETTINGS.md section 3](../architecture/SETTINGS.md) (schema v8) and `src/settings` (preset bundles). Number labels as in
[PERFORMANCE.md](../architecture/PERFORMANCE.md): **(H)** host measurement, **(E)** estimate, **(U)** unverified.

## 1. The knobs the renderer honours

| Key (per profile) | Renderer field | What it changes in the renderer | Expected GPU cost | Tests |
|---|---|---|---|---|
| `resolution_preset`, `resolution_scale` | `NvQuality::scale` = render height / 480 | Every render target is the guest size times the scale (re-created at its next use); the target image size, viewport and scissor follow | The big one: GPU time grows about with pixel count. Host (H): section 3 | `test_vk_renderer` "2x" cases; "knobs change state" (image 2x); `test_quality_map` |
| `anisotropic` (1, 2, 4, 8, 16) | `NvQuality::anisotropy` | A different `VkSampler` (anisotropy enabled, up to the device max) on samplers with a linear min filter and linear mip blend over several levels. HUD, fonts, point-sampled and single-level textures keep the game's sampler | Small to moderate, rises with the angle of the surfaces; 8x was about 2 ms in a heavier game on the console (E, SETTINGS_GFX_MATRIX.md); the synthetic host scenes are too flat to show it (H) | "knobs change state" (sampler count rises), "anisotropy 16" |
| `msaa` (off, 2x, 4x) | `NvQuality::msaa` | Multisampled colour/depth twins of each target, resolved at the flip; pipelines rebuilt for the sample count (a hitch at the first change) | Bandwidth heavy: the largest host step after resolution (H, section 3); on the Switch GPU 2x about +1.5-4 ms at 720p (E) | "msaa 4x" scenes, "knobs change state" |
| `texture_detail` (standard, reduced, low), **new in v8** | `NvQuality::lod_bias` = 0, +0.5, +1.0 | A positive mip LOD bias added in the fragment shader (`texture(s, uv, bias)`) on stages whose texture has several mip levels. One level of bias samples a mip with a quarter of the texels. Textures with one level (HUD, fonts, render targets) are never touched; a bias is clamped to 0..2, never negative (a negative bias shimmers) | Less texture fetch traffic and fewer cache misses, so it can help only where the GPU is bandwidth bound. **No measurable change on the M1 host** (H, section 3). On Tegra X1 the saving is **(E, U)**: 0-0.5 ms at most (SETTINGS_GFX_MATRIX.md "Texture LOD bias") | "texture detail" (pixels move one and two levels, unmipmapped quad does not, bias 0 equals the default, clamping), settings round trip |

Why in the shader and not in the sampler: a sampler `mipLodBias` is not available through MoltenVK (the portability
subset's `samplerMipLodBias` is false on Metal) and would make the knob unusable on the host harness. The shader bias works
on every device and costs one add per fetch. It is carried in two push-constant floats that were free (`alpha.z` = mask of
stages with mips, `alpha.w` = the bias), so no pipeline or descriptor changes.

**`texture_detail` is in no preset.** Every bundle keeps it at `standard`: it softens the image for a saving that is not
measured on a console, and the rule is to add a knob only when it truly changes GPU cost without breaking the image. It
is a file-only key (no menu row), offered for the first console session to try; a hand edit shows as Custom. Console
check: Quality or Balanced handheld with `texture_detail = "low"`, compare `gpu_ms` in the frame-time readout against
`standard` in the same scene. If it saves at least 0.3 ms docked or handheld, a later PR may add it to Performance (Q-05
follow-up; the founder decides, standing policy).

## 2. The keys the renderer does not honour yet (left out, with the reason; none of them is in the overlay menu, the keys still parse)

| Key | Status | What it would need |
|---|---|---|
| `shadow_quality` (off, low, medium, high) | Stored, shown in the menu, **no effect on the renderer** | The renderer must know which guest render target is a shadow map. The classifier exists (`gfx::classify`, `TargetClass::Shadow`: depth-only, square, at most 512, sampled with a depth compare) but the Vulkan renderer neither samples through depth-compare samplers nor tracks which passes are depth-only, and the guess cannot be validated without the real title. Scaling the wrong target breaks the image; "off" would need the draws of the shadow pass skipped, which needs the same identification. Deeper renderer feature: classify targets per pass, scale shadow maps independently of the main scale, validate on the founder's disc. Also the game-side `lower_detail` swap of shadow maps for blob shadows is a recompilation patch, not a renderer setting |
| `bloom` | Stored, **no effect** | Bloom is the game's own pass (bright-pass draws into a small target, then an additive composite). Turning it off means identifying and skipping those draws (`TargetClass::Glow`, `BloomMode`, not wired); same validation need |
| `post_processing` | Stored, **no effect** | The renderer has no post-process chain of its own: what the player sees is the game's draws. A knob needs either the same pass identification or a renderer-side pass (FXAA, colour), which is a separate feature with its own cost |
| `lower_detail` | Stored, **no effect** | Game-side behaviour (needs the recompiled title's hook) |
| `vsync` | Stored, **no effect** | The presenter always uses FIFO (ADR 0031 decision 2): the display waits for the refresh and never tears. An "off" setting would mean IMMEDIATE plus an own pacer against tearing; not built |
| `widescreen` | **Wired for the game and the presenter (restart)**: XC_VIDEO 0x10000 at launch and the picture rectangle (SETTINGS.md section 11); not a renderer field, `NvQuality` is unchanged | Console confirmation that the game draws 16:9 anamorphic with the flag |
| `hud` | Stored, **no effect** | Game-side HUD patch (needs the dump) |

`test_quality_map` asserts that changing `shadow_quality`, `bloom`, `post_processing`, `lower_detail`, `vsync` or `widescreen`
leaves the renderer's quality unchanged (widescreen changes the presented picture, not NvQuality), so nobody believes they do something until a later PR wires them (and changes that test).

## 3. Presets, and what they cost on the host (H)

Preset bundles (`src/settings/settings.cpp`, `kBundles`) and what the renderer receives (`test_quality_map`,
`v8_preset_table_maps_every_renderer_knob`). Scale is the internal height over 480.

| Preset | Handheld: scale, AF, MSAA | Docked: scale, AF, MSAA | fps lock |
|---|---|---|---|
| Performance | 1.0 (480p), 1x, off | 1.5 (720p), 1x, off | 30 (2-tick when the build can, else the present lock) |
| Balanced | 1.5, 2x, off | 2.25 (1080p), 4x, off | 60 |
| Quality | 2.25 (1080p), 8x, 2x | 2.5, 8x, 2x | 60 |
| Enhanced (experimental) | 2.5, 16x, 2x | 3.0, 16x, 4x | 60 |

**Measured host proxy (H).** Apple M1 (MoltenVK, the Vulkan renderer with the readback-free present), 2026-12-16, shared
with other jobs (load average 3-5). Local lift of the founder's disc (toolkit `7f884229`); the gameplay input script (local)
run to 300 s of guest time with the renderer on from 255 s; per presented flip, flips 600 onward (about 1,300-2,000 per run,
the first 600 hold the pipeline compiles). Every flip is 207 draws in this stretch. Only timings are published; frames, logs
and binaries stay local. "GPU ms" is the sum of the timestamp-query time of each flip's command buffers. "Render thread
ms" is the render thread's busy time per flip (CPU side: transform, state, record, submit). The host guest is not paced to
the wall clock (it ran about 8x real time), so there is no host wall frame time: the pacing numbers are in
[FRAME_PACING.md](FRAME_PACING.md). Not a Switch measurement: the M1 GPU has far more bandwidth and no Tegra clock
domains, so read ratios, not milliseconds.

| Preset | GPU ms mean | P95 | P99 | Render thread ms mean | P95 |
|---|---|---|---|---|---|
| Performance, handheld (480p) | 0.56 | 0.73 | 1.03 | 0.84 | 0.94 |
| Balanced, handheld (720p) | 0.74 (4 runs 0.62-0.79) | 0.82-1.06 | 1.0-1.3 | 0.85 | 0.94 |
| Quality, handheld (1080p, 8x, 2x MSAA) | 1.36 | 1.51 | 1.62 | 1.11 | 1.62 |
| Enhanced, handheld (2.5x, 16x, 2x MSAA) | 1.72 | 1.88 | 1.99 | 1.27 | 1.89 |
| Performance, docked (720p) | 0.73 | 0.98 | 1.23 | 0.84 | 0.93 |
| Balanced, docked (1080p, 4x) | 0.87 | 0.95 | 1.13 | 0.86 | 1.10 |
| Quality, docked (2.5x, 8x, 2x MSAA) | 1.72 | 1.85 | 1.98 | 1.25 | 1.74 |
| Enhanced, docked (3.0x, 16x, 4x MSAA) | 6.07 | 6.70 | 6.82 | 9.64 | 10.54 |

Reading:
- GPU time rises with the preset as designed (handheld 0.56, 0.74, 1.36, 1.72 ms; docked 0.73, 0.87, 1.72, 6.07 ms). Docked
  Enhanced is the outlier (3.0x with 4x MSAA is 9x the pixels and 4x the samples): about 7x Balanced docked, and its
  render thread (9.6 ms, mostly resolve and target management) is the cost to watch on the console. This matches why Enhanced is
  gated behind the frame-time readout (ADR 0029).
- Everything at or below Quality stays near 1-2 ms of GPU on the host; the Switch GPU is several times slower, so the console
  budget (16.7 ms frame, CPU bound, PERFORMANCE.md) is decided by the guest and render threads, not by these knobs, below Quality.
- The render-thread time (CPU) barely moves between Performance and Balanced (0.84 vs 0.85 ms): lower presets save GPU, not CPU,
  exactly as the 30 lock does (ADR 0031 decision 1).
- **Texture detail** (isolated, Balanced handheld, `NGB_PGRAPH_LOD`): bias 0 gives 0.62, 0.76, 0.78 ms GPU (mean 0.72), bias 1
  gives 0.82, 0.67, 0.62 (mean 0.70), bias 2 gives 0.81 (one run). Within the run-to-run spread (about 0.1 ms): no
  measurable saving on this GPU, which is why no preset uses it (section 1).

Reproduce locally (never in CI): build `tools/host-boot` with a lift, then
`NGB_PGRAPH_PRESET=balanced [NGB_PGRAPH_DOCKED=1] [NGB_PGRAPH_LOD=1] NGB_PGRAPH_FRAME_LOG=<file> ngb-host-boot --xbe ... --frames 100000 --frames-from-ms 255000 --time-limit-ms 300000 --input-script ...`;
the frame log has one row per flip (cumulative render-thread busy time, GPU ms, draws). `NGB_PGRAPH_SCALE`, `NGB_PGRAPH_ANISO`,
`NGB_PGRAPH_MSAA` and `NGB_PGRAPH_LOD` override single fields of the preset.
