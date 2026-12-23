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
| `anisotropic` (1, 2, 4, 8, 16) | `NvQuality::anisotropy` | A different `VkSampler` (anisotropy enabled, up to the device max) on samplers with a linear min filter and several mip levels (nearest or linear between levels: the game uses nearest, min filter 4). HUD, fonts, point-sampled and single-level textures keep the game's sampler | Small to moderate, rises with the angle of the surfaces; 8x was about 2 ms in a heavier game on the console (E, SETTINGS_GFX_MATRIX.md); the synthetic host scenes are too flat to show it (H) | "knobs change state" (sampler count rises), "anisotropy 16" |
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
| Performance (rc10.1) | 0.75 (360 lines), 1x, off; shadows Low | 1.0 (480p), 1x, off; shadows Low | 30 (2-tick when the build can, else the present lock) |
| Balanced | 1.5, 4x (2x before settings v15), off | 2.25 (1080p), 4x, off | 60 |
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

## 4. Console GPU time per preset, and dynamic resolution (opt-in)

**What the rc6 console log says.** Balanced handheld (scale 1.5, AF 2x, no MSAA) spends 21.3 GPU ms per flip (the
`RENDER_PHASES gpu_ms` timestamp sum) against a 16.7 ms frame at 60: the console is GPU-bound there, before any preset
goes higher. Projected from the host ratios of section 3 (the only per-preset measurements; ratios, not milliseconds):

| Handheld preset | Host ratio vs Balanced | Projected console GPU ms | Frame budget | Fits |
|---|---|---|---|---|
| Performance (1.0, 1x, off, 30 2-tick) | 0.76 | about 16 | 33.3 | yes, about half |
| Balanced (1.5, 2x, off, 60) | 1.00 | 21.3 (measured) | 16.7 | no, 1.3x over |
| Quality (2.25, 8x, 2x MSAA, 60) | 1.84 | about 39 | 16.7 | no, 2.3x over |
| Enhanced (2.5, 16x, 2x MSAA, 60) | 2.32 | about 49 | 16.7 | no, 3x over |

Quality being the most unstable preset on the console matches this: it asks for more than twice the GPU the frame has. The
host split between a fixed part and the part that grows with the pixel count (Performance is 0.76 of Balanced for 0.44 of
the pixels) says a large share of the GPU time does not scale with resolution (the vertex-program uber shader, about 190 of
the 390 draws per flip); the Tegra share is unknown until the console runs the steps below.

**Dynamic resolution** (`src/gfx/dyn_res.hpp`, `tests/gfx/test_dyn_res.cpp`; console only, on by default since rc7
(DECISIONS_LOG GFX-RC7-1; `NGB_DYN_RES=0` in `ngb-env.txt` keeps the preset's scale fixed), hard floor 1.0, the scale in
force on the HUD's CPU/GPU line and in a `RENDER_SCALE` diag line per block). The preset's scale is the ceiling. Every 0.5 s the boot loop feeds the mean
GPU ms per flip of that window; the controller picks one of a few discrete scales at or below the ceiling (the ceiling, then
2.25 / 2.0 / 1.75 / 1.5 / 1.25 / 1.0, never below the title's 480 lines):
- down one step when the GPU is above 95 % of the frame budget (1000 / fps cap) for two windows in a row; two steps when it is
  above 150 % (Quality reaches a fitting step in a few seconds, not a dozen);
- up one step only when the predicted cost at the next scale (GPU time times the pixel ratio) stays under 75 % of the budget for
  eight windows (4 s);
- at most one change per 2 s: a change re-creates the render targets at their next use (contents lost until the title's next
  clear), so changes are rare by design;
- a step up undone within 10 s locks step-ups out for 10 s, doubling up to 120 s each time it happens again (no
  ping-pong at the edge);
- a settings apply or a dock change resets it to the new ceiling. Anisotropy, MSAA and texture detail stay the preset's (an
  MSAA change recompiles every pipeline, so it is never a dynamic knob).

Each change writes `DYN_RES scale=… ceiling=… gpu_ms=… budget_ms=… changes=… lockout_ms=…` to the diag file and the boot log.
The tests drive it with a GPU model fitted to the console's 21.3 ms at 1.5 (fixed part assumed): Balanced settles below 1.5
within seconds and makes no further change over five noisy minutes; Quality (MSAA factor 1.3) settles in at most five changes
and holds for ten minutes; a load that fails every step up makes fewer than 30 changes in 20 minutes instead of about 400.

**Fights (rc8, model, E).** The console budget model puts a fight at about 22 GPU ms per flip at Balanced 1.5 (render
thread about 40 ms, the critical path). The host fight window measures 0.775 of the 1.5 GPU time at 1.0 (the fixed share
is about 60 % there; the tests above assume 19 %), so 1.0 gives 12-17 ms on the console. Driven by the real controller:
a step from exploration into a 22 ms fight goes 1.5 -> 1.25 after two windows (1.0 s) and -> 1.0 at about 3 s (cooldown);
22 ms never passes the 33.3 ms frame, so the onset costs no frame on the GPU. A 35 ms onset spike is over 33.3 ms for up to
1 s (20-30 frames) before a two-step jump to 1.0 (19-27 ms). The floor was `kDynResHardFloor` = 1.0 whatever the config until rc10.1 (now per preset, hard floor 0.5; see below).

**A 30 fps budget (28 ms) when the game runs two ticks a frame: rejected (rc8).** It would keep 1.5 in fights, but the
rc6 console blocks show the render thread's fence wait (in the flip's snapshot) rising once the GPU passes about 20 ms
per flip: 15-16 ms per flip, fence 0.02-0.06 ms; 21.3 ms, 6.5 ms; 22.9 ms, 15.4 ms; 28.1 ms, 14.7 ms. In a fight that
adds 6-15 ms to a 40 ms render thread (game frame p50 40 -> 47-55 ms). The 16.7 ms budget (step at 15.9 ms) sits under
that knee, so it stays for every mode.

**Default preset proposal (not applied; the supervisor decides).** Handheld: Balanced with `NGB_DYN_RES=1` as the first
console A/B (ceiling 1.5, expected to settle at 1.25 or 1.0); if the log shows `gpu_ms` still above 16.7 at 1.0, the
handheld default should be Performance (30 fps at full game speed with the 2-tick mode, about half its GPU budget), which is
the only handheld preset that fits today without dynamic resolution. Docked: unchanged until a docked console log exists.


### rc10.1: presets that really differ (supervisor decides; image-changing)

The rc10 console logs (founder, `preset quality`, handheld) show `RENDER_SCALE scale=1.000 ceiling=2.250` after a few
minutes in every preset: the controller started at the ceiling, stepped down to its hard floor of 1.0 within seconds and
never found headroom again, so Performance, Balanced and Quality all ran at native 480 lines and the presets did not change
performance. rc10.1 (`gfx::dyn_res_plan_for`, `src/gfx/quality_map.hpp`):

| Ceiling (preset scale) | Start | Floor | Presets |
|---|---|---|---|
| below 1.0 | the ceiling | 0.6 | Performance handheld (0.75) |
| 1.0 to 1.5 | 1.0 | 0.75 | Balanced handheld (1.5), Performance docked (1.0) |
| above 1.5 | 1.0 | 1.0 | Quality, Balanced docked, Enhanced: supersample only while the GPU has headroom |

- The ladder continues below native (0.875, 0.75, 0.6); the hard floor is the renderer's 0.5.
- Budget = the lock's frame time capped by the GPU knee (`dyn_res_budget_ms`, 20 ms): 16.7 ms at 60, 20 ms at 30 (the
  rc6/rc10 fence wait grows past about 20 GPU ms per flip). `NGB_DYN_RES_KNEE_MS` moves the knee, `NGB_DYN_RES_LEGACY=1`
  restores the rc10 controller (start at the ceiling, floor 1.0, 1000 / fps).
- rc11c (default on, supervisor 2026-12-23): three changes to when the scale steps down.
  - Fence wait. The render thread's fence wait per flip is a second "over budget" signal (4 ms; `NGB_DYN_RES_FENCE_MS`
    moves it, `=0` is off). The timestamp queries cover the game's own passes only: in the rc11b console log (diag-007)
    one minute at scale 2.25 has `gpu_ms=10.75` per flip, under 0.95 x 16.7, with `fence_ms=15.12` (55 flips a second),
    and the scale stayed at 2.25 for 86.8 s. A window at or over the threshold counts as over budget (one step per
    cooldown, no jump); a step up needs the wait under half of it. In-level blocks of the same log wait 0.03-1.8 ms.
    `DYN_RES` lines carry `fence_ms= fence_at_ms= fence_downs=`.
  - Headroom. At a 60 fps target the step-down threshold is 85 % of the budget (14.2 ms), not 95 % (15.9 ms, which left
    0.8 ms of the frame for everything the timestamps do not cover). At 30 the 20 ms knee already is the headroom.
  - Panic step. One window over 1.5 x budget steps at once instead of after two (the 2 s cooldown still spaces changes).
  `NGB_DYN_RES_HEADROOM=0` restores the rc11b thresholds; `NGB_DYN_RES_LEGACY=1` turns all three off with the rest.
  Not console-tested: the host harness has no dynamic resolution, so the proof is the next console log.
- rc12 (default on; `NGB_PGRAPH_MOVIE_SCALE_CAP=0` turns it off): no supersampling while a movie plays
  (`gfx::MovieCap`). A movie frame is 720x480; above the panel's size it is rendered large and scaled down again. While
  at least a third of the flips of two half-second windows bring a new movie frame, the render scale is at most the
  panel's (1.5 on the 720-line screen, 2.25 docked); it is lifted after two windows without. The movie upscaler still
  has the whole panel to upscale to, so the cap is at the panel's size and not at 1.0. Dynamic resolution is not fed
  while the cap sets the scale. `MOVIE_SCALE_CAP on|off scale= panel_lines= changes=` in the diag. Each change
  re-creates the render targets once. Not run on a console; the movie-frame counter on the console side is new.
- `RENDER_SCALE` gains `floor=`, `budget_ms=` and `time_s=` (seconds at each scale over the session); `scripts/diag-summary`
  prints them as "render scale ... time at scale".
- Shadows stay on in every preset (the lit fallback looked wrong on the console). Cost per level: Low compares once,
  Medium and High keep the 2x2 PCF (`NvQuality::shadow_pcf`). Performance (both profiles) and Balanced handheld are Low.

Host GPU ms per flip (H, Apple M1, `NGB_PGRAPH_PRESET` + `NGB_PGRAPH_SCALE`, deterministic, warm pipeline cache; walk =
gameplay route 262-420 s, fight = fight route 300-420 s; mean, run-to-run noise about 0.1 ms). Console = host x 13.7, fitted
to the rc10 console Quality handheld blocks at scale 1.0 (about 13.5 GPU ms in gameplay); (E).

| Configuration | Walk host | Fight host | Walk console (E) | Fight console (E) |
|---|---|---|---|---|
| Performance 0.75 (1x, Low) | 0.64 | 1.54 | 8.8 | 21.1 |
| Performance at its floor 0.6 | 0.60 | 1.61 | 8.2 | 22.0 |
| Balanced at 1.0 (2x, Low) | 0.74 | 1.67 | 10.1 | 22.9 |
| Balanced at its ceiling 1.5 | 1.03 | 1.89 | 14.1 | 25.9 |
| Quality at 1.0 (8x, MSAA 2x, PCF) | 0.99 | 1.75 | 13.5 | 23.9 |
| Quality at its ceiling 2.25 | 2.52 | 3.55 | 34.6 | 48.7 |
| rc10 Performance (1.0, shadows lit) | 0.74 | 1.60 | 10.1 | 21.9 |
| Balanced 1.0: shadows lit / map 1 compare / map PCF | 0.74 / 0.74 / 0.74 | 1.56 / 1.67 / 1.59 | | |

Reading: shadow sampling (lit vs map vs PCF) is inside the noise; the shadow-map pass itself is the title's and scales with
the render scale like every target. Below native saves little in fights (about 60 % of the fight's GPU time does not grow
with pixels), so Performance's win is the 30 lock and the 20 ms budget, not the resolution. Quality at 60 sits at 1.0 in
gameplay (13.5 ms leaves no room for 1.25: predicted 21 ms) and supersamples only in light scenes and menus, which is what
the founder's log should now show as time at scale.

## 5. Stable 30 (opt-in, EXPERIMENTAL, settings v16)

**EXPERIMENTAL.** On the host model below it did not help CPU-bound or judder scenes and lowered the resolution for no
gain (gameplay-long: level 4 for 415 of 457 s, M1 68.0 % -> 64.7 %). The console may differ: GPU-bound scenes are
where it could help. Every number in this section is a host-model number (Apple M1 with the CPU and GPU load models),
not a console measurement. Next step: [docs/research/NEXT.md](../research/NEXT.md) item 1.

`src/gfx/stable30.hpp` (`Stable30Controller`, `stable30_apply`, `stable30_available`), `tests/gfx/test_stable30.cpp`.
Off by default: Settings > Graphics > "Stable 30 (adaptive, EXPERIMENTAL)" (per profile, key `stable30`), or `NGB_STABLE30=1`
in ngb-env.txt (`=0` forces it off). With it off nothing below runs and the renderer gets the preset as before.

The aim is that no gameplay frame is shown later than its 30 fps slot. The controller gets one sample per new game frame
shown (the time since the previous one, the busiest CPU thread's time and the GPU time over it) and decides once a
second. It only moves renderer knobs; game logic, guest timing, the frame-rate lock and the vblank the guest sees are
never touched.

| Level | What changes (cumulative) | Skipped when |
|---|---|---|
| 0 | nothing: the preset, with dynamic resolution as in section 4 | |
| 1 | render scale pinned to the preset's dynamic-resolution floor (dynamic resolution is not fed meanwhile) | the floor is the preset's scale |
| 2 | MSAA off | the preset has none, or the pipelines at 1x are not prewarmed yet |
| 3 | shadows compare once instead of the 2x2 PCF (shadows stay on) | shadows off or already one compare |
| 4 | render scale 0.667 (320 lines) and the compositor upscales with FSR1 (EASU + RCAS) | the scale is already at or under 0.667 |
| 5 | the preset's anisotropy off (the title's trilinear and its own per-texture anisotropy stay) | the preset has none |

Rules (defaults in `Stable30Config`):
- a frame is late when it took more than 36 ms (33.3 ms plus jitter; under the vsync lock the next value is 50 ms); a
  late frame followed at once by one under 25 ms is a judder pair (3 vblanks then 1, two frames in two slots: the
  game's limiter, [FRAME_PACING.md](FRAME_PACING.md)) and does not count (`judder=`);
- down one level when at least 10 % of a window's frames are late in two windows in a row, or at once when half of one
  window is late; never two levels in one decision, and no change sooner than 2 s after the previous one;
- the knobs only buy GPU time, so a late window whose GPU time per flip is under 18 ms (just under the 20 ms knee of
  section 4, where the render thread starts to wait on fences) is counted as CPU bound (`cpu_bound=` in the diag line)
  and does not step;
- up one level after ten windows in a row without a late frame and with the busiest stage under 25 ms;
- a step up undone within 20 s locks step-ups out for 20 s, doubling each time up to 10 min (no oscillation at an edge);
- steps that bought nothing are undone: six windows after the last step of a run of steps down, the run must have cut
  the late share by a third or the mean frame time by a tenth; if not (the frames are late for a reason no renderer
  knob reaches: guest or render-thread CPU, the game's own limiter), the level the run began at comes back
  (`step=revert`, `reverts=`) and steps down wait 1 min, doubling up to 10 min each time in a row;
- windows with fewer than five game frames (loading, a paused or parked game, the menu) decide nothing;
- a settings apply or a dock change starts again at level 0.

No pipeline is compiled at a step. The MSAA level is offered only after the background prewarm has built every known
recipe at the other preset sample count (#298 `set_prewarm_also_samples({1, 2})`, milestone `STABLE30_MSAA_READY`); the
FSR objects of level 4 are created on the first composited frame after the mode is turned on
(`VkCompositor::set_fsr_prewarm`), not at the step; scale, shadow filter and anisotropy are not part of a pipeline key.
A scale or MSAA step re-creates the render targets at their next use, as a dynamic-resolution change does.

Shadow-map resolution is not a level: the shadow maps are the title's own render targets and already follow the render
scale (levels 1 and 4).

rc11c controller changes (the mode is still opt-in and EXPERIMENTAL; nothing changes while it is off):

- GPU spikes pass the gate. The gate compared the window's mean GPU time with 18 ms; the rc11b console log (diag-007)
  has late windows at a mean of 11-14 ms per flip whose late frames carried 42-75 ms of GPU work, so 57 of 60 late
  windows were counted CPU bound and the mode never left level 0. A late frame whose own GPU time is at least
  `late_gpu_ms` (25 ms) now passes the gate for its window (`spike=` counts those windows). Two such windows in a row are
  still needed, so one burst of two or three long frames does not step.
- A level keeps earning its place (NEXT.md item 1). After the first check of a run of steps down, the same test (late
  share at most 0.67 of what it was, or mean frame time at most 0.90) runs again every `hold_windows` (10) windows; when
  it fails the mode goes back up one level and steps down wait (the doubling lockout). `hold_reverts=` counts them.
- A step up no longer needs ten windows without a single late frame: a window with a late share of at most `up_share`
  (0.04, one frame in thirty) counts as clean.

Diagnostics: `STABLE30_MODE on|off avail=0x.. floor=..` when the mode changes; one `STABLE30 step=down|up level=N (name)
from=M scale= msaa= pcf= aniso= fsr=` line per step (`step=revert` for an undone run); in every diag block `STABLE30
on|off level=N time_s=0:s,1:s,2:s,3:s,4:s,5:s down=N up=N reverts=N windows=N late_windows=N cpu_bound=N frames=N
late_frames=N judder=N lockout_ms=N down_lockout_ms=N avail=0x.. spike=N hold_reverts=N`. The level in force is published to the UNDER30 lines (`gfx::stable30_publish_level`, `src/gfx/stable30_under30.hpp`;
-1 while the mode is off), which print the frame time at each level per scene class ([UNDER30.md](UNDER30.md)). The overlay's
Info page shows "Stable 30 (EXPERIMENTAL): off" or "level N (name)".

Harness (local): `NGB_STABLE30=1` runs the same controller in `src/pgraph/host_frames.cpp` (`NGB_STABLE30_FLOOR`,
`NGB_STABLE30_GPU_GATE_MS`; `NGB_STABLE30_LEVEL=n` pins a level without the controller). The load model
`--load gpu-scale:F:M` gives each frame F times the GPU time the host measured for a recent flip (at least M ms), so the
modelled console GPU follows the quality in force; with `--realtime-from-ms` the `--cpu-slow` model now starts with the
real-time window.

**Host results (H, host-model numbers, not console; 2026-12-22, Apple M1).** Quality handheld knobs at scale 1.0 (MSAA 2x, PCF, 8x), warm
pipeline cache holding both MSAA counts, `--realtime-from-ms`, `--cpu-slow 12`, `--load gpu-scale:12`,
`NGB_IO_SLOW_US=2000`, `NGB_PGRAPH_COMPILE_DELAY_MS=500:2700:miss`. The harness has no vsync presenter: a frame's time is
when the render thread finished it, so M1 and M3 here are render-finish jitter under the CPU model, an upper bound on
misses and not presented frames. Read them as before/after on one model, not as console numbers.

Host-model GPU ms per flip by pinned level (deterministic fight route, last quarter of the run, `NGB_STABLE30_LEVEL`):

| Level | 0 | 2 MSAA off | 3 one-tap shadows | 4 sub-native + FSR1 | 5 filtering 1x |
|---|---|---|---|---|---|
| host ms per flip | 1.95 | 1.80 | 1.72 | 1.52 | 1.52 |
| against level 0 | | -8 % | -12 % | -22 % | -22 % |

Level 5 changed nothing in these runs: they were taken before #349, when the preset's anisotropy did not reach this
title's samplers (min-linear with mip nearest). With #349 the level is a real step; its cost is not measured here. Walking, the real-time run went from 2.03 to 1.35 ms per flip (-33 %)
at level 4.

M1 (frames within 34.0 ms), M2 (10 s windows under 29.5 fps), M3 (judder pairs per minute), host-model numbers from
the harness flip log with the UNDER30 definitions ([UNDER30.md](UNDER30.md), `scripts/under30-from-fliplog`; the
console diag has the same UNDER30 lines since #346).
Two routes, one run each, mode off and on: the fight route (`fight.txt`), and ONE `gameplay-long.txt` run whose flip
log is cut into three guest-time windows. walk, mission and gameplay-long below are those windows of the same run, not
separate routes, so they overlap and are not independent samples:

| Scene (guest time) | Off: M1 / M2 / M3 | Stable 30: M1 / M2 / M3 | What the controller did |
|---|---|---|---|
| fight (fight route 300-420 s) | 52.1 % / 16 of 18 / 25 | 55.0 % / 14 of 16 / 30 | two runs of steps (to level 3, then to level 5), both undone as not helping; 146 of 166 s at level 0 |
| walk window (gameplay-long.txt run, 262-342 s) | 67.3 % / 0 of 7 / 116 | 65.0 % / 0 of 7 / 125 | levels 2 and 3 in the first 6 s, level 4 at 36 s |
| mission window (same run, 262-420 s) | 67.3 % / 0 of 15 / 108 | 66.9 % / 0 of 15 / 121 | stays at level 4 |
| whole gameplay-long window (same run, 262-713 s) | 68.0 % / 0 of 45 / 97 | 64.7 % / 0 of 45 / 130 | stays at level 4 (415 of 457 s), no step up, no revert |

Reading:
- In this model the frames that miss are not the GPU's: the fight is CPU bound at 1/12 speed (it takes 182 s of wall
  time for 120 s of game), and the walk's misses are the limiter's 3-vblank / 1-vblank pairs. Stable 30 moves M1 by a few
  points either way, inside what one run can resolve. It does not reach the goal on its own in this model.
- Known weakness seen here: on the walk the check judged the steps as helping on noise and the level then stayed at 4,
  because a step up needs ten windows in a row without a single late frame and the limiter's judder keeps a few. The
  image was lower for no gain. A step-up rule on a small late share instead of none is the fix to try once console
  `STABLE30` lines exist.
- Steps and pipelines: 11 steps in these two Stable 30 runs and 17 in two earlier ones. No on-demand compile, uber build
  or draw wait in the 90 flips after any step, except three on-demand compiles 55 to 64 flips after one revert in the
  fight (no frame over 102 ms there; the fight compiles five in the run without the mode too, so most likely new fight
  content, not proven). No oscillation: at most two runs of steps per fight, back-off 1 min then 2 min.
- Mode off: deterministic fight and gameplay-long routes (420 s, every 30th frame, 840 frames each) and their WAV are
  identical to main.

Not run: the same pairs at 14.5x and a GPU-bound case (lock time went to the integration gate). The console answer is
the `STABLE30` line of a run with `NGB_STABLE30=1` plus `UNDER30` (`cls=gameplay` and `cls=all`), `GFRAME_VBL`, `FRAMES`,
`WORST` and `HITCH` from that run and from one with it off (Export logs after each, TEST-CHECKLIST.txt).
