# deko3d parity with the Vulkan renderer (RC13)

Status of every gap the RC13 deko3d plan lists. The plan's inventory (section (a)) and its D-render handoff lists
are summarised here. Background: [DEKO3D.md](DEKO3D.md) (the backend) and [DEKO3D-SHIM.md](DEKO3D-SHIM.md) (the
host stand-in). Updated 2026-12-25.

Evidence tags:
- **[console]**: seen on a real Switch.
- **[Mac model]**: shown on the Mac only (the deko3d stand-in on MoltenVK, the identity harness, the devkitA64
  build). This proves the logic, not the console behaviour.
- **[untested]**: no evidence yet.

**Nothing deko3d has run on a console yet.** Every row below is at most [Mac model]. Vulkan (NXVK) stays the shipped
default. The default flip is draft PR #490 and merges only on the founder's go, after its checklist.

Status words:
- **done**: merged or queued, with its evidence.
- **open PR**: in review.
- **gap**: no work yet.
- **N/A**: does not apply to deko3d.

## Renderer features (plan section (a))

| Feature (game use) | Status | PR | Evidence |
|---|---|---|---|
| Device, queue, memory, clears, error callback to `fatal()` and CPU-reference fallback | done | #404, #405, #431 | [Mac model] shim + probe NRO build |
| Pre-transformed draws, uber combiner | done | #405 | [Mac model] shim scenes match the CPU goldens and Vulkan |
| Blend, depth, stencil, cull, colour mask, scissor, window clip, two-sided | done | #405 | [Mac model] shim. Front-face winding and origin are [untested] (the shim interprets them) |
| RGBA8 textures and mips, samplers, LOD bias, palette/YUV via the Kelvin CPU decode | done | #405 | [Mac model] |
| Render-to-texture (haze, blur, reflections) | done | #405 | [Mac model] `nv_rtt` scene |
| Readback `read()` | done | #405 | [Mac model] |
| Specialised combiners: load and select per draw | done | #405 | [Mac model] 48-program grid matches the golden |
| Specialised combiners: built and placed by `ngb install` (gap 4) | done | #478 | [Mac model] tools tests; the V1b test package carries a 68-program pack (see "Test packages") |
| GPU FF transform `draw_ff` | done | #439 | [Mac model] |
| GPU vertex programs `draw_vp` | done | #439 | [Mac model] |
| Upload ring (`upload_ring`, split bytes bound in place, ring index lists) (gap 2) | open PR | #488 | [Mac model] split with and without the ring bit-identical to direct (42 runs). Perf on a console [untested] |
| Index generation on the GPU side (`index_gen`) | gap | - | Kelvin builds the lists; the ring carries them (#488) |
| BC1-3 sampled natively | open PR | #441 | [Mac model] |
| Movie frame ring | open PR | #442 | [Mac model] |
| Movie FSR (EASU + RCAS) | open PR | #465 | [Mac model] |
| Shadow maps (zeta as a compared texture, 2x2 PCF) | open PR | #443, #467 | [Mac model] |
| Bump-env twin (water, heat haze) | open PR | #444 | [Mac model] |
| Internal resolution scale, dyn-res, polygon offset | done (#472), open PR (#464) | #464, #472 | [Mac model] deko3d = Vulkan at scale 1.5 and 2 (#484); card route at `NGB_PGRAPH_SCALE=2` 200/200 frames identical |
| MSAA and resolve | open PR | #464 | [Mac model] deko3d = Vulkan at 2x and 4x, and 1.5 + 4x (#484); card route at `NGB_PGRAPH_MSAA=4` 200/200 frames identical. Lavapipe (CI) has no 2x: that setting is skipped there and counted. Maxwell resolve [untested] |
| Anisotropic filtering | open PR | #477 | [Mac model] game routes on the shim, deko3d vs Vulkan: card 200/200 and movie 120/120 frames identical; fight 164/210 identical, the other 46 inside the route's clean bound (at most 22 px over tolerance per frame, max delta 23), the known fight class |
| Zero-copy present (`snapshot_frame`, game swapchain) | open PR | #471 | [Mac model] slots rotate under the shim |
| Compositor: frame blit and filter rule | open PR | #483 | [Mac model] 1:1 blit exact; linear up- and downscale = texel-centre bilinear. Maxwell 2D-engine sampling [untested] |
| Compositor: FSR EASU / RCAS | open PR | #473 | [Mac model] |
| Compositor: overlay as GPU quads (was a CPU raster layer) | open PR | #482 (+ Lex/UI overlay_draw) | [Mac model] identical to `overlay::render` |
| Frames in flight (3 contexts, fences, deferred destroy) | open PR | #466 | [Mac model] shim lifetime and hazard detectors clean |
| Command memory in slices | open PR | #446 | [Mac model] |
| Texture eviction: dead first, LRU, idle aging (shared policy) (gap 1) | open PR | #479 | [Mac model] Vulkan identity card/fight/movie identical; deko3d eviction checks on the shim |
| Target eviction, target budget | open PR | #472 | [Mac model] |
| Memory ledger rows (command and data blocks) | open PR | #489 (on #487) | [Mac model] |
| `mem_budget` row and Settings > Lab renderer switch (gap 7) | gap | - | Lex/UI lane |
| Counters, `gpu_ms` from timestamps, pipeline stats | open PR | #445, #457 | [Mac model]. Timestamp unit 625/384 ns [untested] |
| Per-pass GPU time (`GPU_PASSES`) (gap 3) | open PR | #480 | [Mac model] every draw in a segment. Report ordering on Maxwell [untested] |
| Pipeline cache, prewarm, seed | N/A | - | deko3d has no pipeline objects, so no compile hitches |
| Startup and forced fallback to NXVK | done | #405 | [Mac model] host tests. Console proof is the M0 self-test |
| Default flip: deko3d by default, Vulkan fallback | draft | #490 | Founder's go only. Checklist in the PR |

## Test infrastructure (plan phase 0)

| Piece | Status | PR | Evidence |
|---|---|---|---|
| P1 dk-on-Vulkan stand-in (shim) | done | #436 | [Mac model] |
| P1 game routes on the shim (`--renderer dk-shim`) | done (#447), open PR (#449) | #447, #449 | [Mac model] on the #477 tree: card, movie, card at scale 2 and at 4x MSAA identical to Vulkan; fight within its clean bound (see the anisotropic row) |
| P2 DKSH gate (every shader and permutation through uam) | done | #429 | [Mac model] PASS: 193 compiled, 0 rejected on each stack PR |
| P3 Ryujinx evaluation | gap | - | [untested] |
| P4 self-test chain (M0-M5) and front-end hook | open PR | #438, #450, #453 | [untested] on a console |
| P5 dk-replay (host and console NRO) | open PR | #455, #460 | [Mac model] host; the NRO is compile-only |
| P6 export and compare (`dk-selftest-compare`) | open PR | #452 | [Mac model] |

## Console-only checks (handoff gap 8)

All are [untested] until the V1 visit: front-face winding and origin, depth sampling of zeta buffers, zero
vertex-buffer binds on raw draws, the timestamp unit (625/384 ns), Maxwell 2D-engine linear sampling (#483), and MSAA
resolve.

## Ryu broken-look A/B switches (renderer-independent, opt-in)

Both live in Kelvin, so they apply to Vulkan and deko3d alike. Unset, they change nothing: flags-off identity is
card/fight/movie identical with the same WAV [Mac model].
- `NGB_PGRAPH_GUARD_CLIP=<G>` (#503): in-front triangles beyond |xy/w| > G are clipped on the CPU before any renderer
  sees them. It forces the CPU transform for every draw. Local capture: 46 clipped draws, all in band, no changed
  pixel [Mac model]. Console effect [untested].
- `NGB_PGRAPH_CPU_SKIN=1` and `NGB_PGRAPH_W_MIN=<eps>` (#505): skinned fixed-function draws on the CPU transform only,
  and the CPU transform's floor on |w|. Console effect [untested].
For the console A/B, run `NGB_PGRAPH_CPU_FF=1` + `NGB_PGRAPH_GPU_VP=0` without `GUARD_CLIP` as a control: a change
seen with `GUARD_CLIP` may come from the CPU transform alone.

## Test packages

Built locally for the console visits. They are not delivered and live under `~/ngb-local/`. In both, Vulkan stays the
default. deko3d is selected with `NGB_GFX_BACKEND=deko3d` in `ngb-env.txt`.
- V1 (`rc13-dkv1/`, now removed): main, the deko3d stack through #488, the self-test hook (#453). No combiner pack.
- V1b (`rc13-dkv1b/`, build 030f4f41): main (with #478), the deko3d stack through #494, #453, #503, the capture
  extras #500 and #501 (`.ref.png` and settings next to each Lab capture). 68-program combiner pack, smoke PASS, deep
  verify OK. #505 is not in it.
