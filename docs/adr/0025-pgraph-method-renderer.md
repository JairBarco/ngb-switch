# ADR 0025: First renderer slice: a PGRAPH (Kelvin) method decoder on the NV2A puller, rendered off the MMIO path

- Status: Accepted (2026-12-15, standing policy)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by gpu-renderer-engineer
- Related: [ADR 0003](0003-renderer-backend-switch.md) (Vulkan, RHI seam), [ADR 0011](0011-gfx-module-boundaries.md)
  (`src/gfx` portable), [ADR 0019](0019-mac-pre-hardware-test-runs.md) option (b) (macOS host on MoltenVK),
  [ADR 0024](0024-switch-presenter-backend.md) (`present::Backend`), [RENDERER.md](../architecture/RENDERER.md) §4 and §18.3

## Context
The lifted title runs on the local host harness (ADR 0023) and reaches a 60 Hz present loop. The NV2A model (RENDERER.md
§18.3) consumes its pushbuffer and hands every method to a `MethodSink` that only counts. Nothing is drawn, so nobody can
see what the title presents. RENDERER.md §4 plans the end state as D3D-hook capture; those hooks need per-title addresses
generated from the player's XBE and do not exist yet. The methods themselves are already flowing: about 194 per frame on
the host run (local counts only).

The puller runs **inside the MMIO write handler**, in fault-handler context on the guest thread (RENDERER.md §18.3).
Vulkan calls, allocation and locks are not allowed there.

## Options considered
1. **Wait for the D3D hooks.** Nothing visible until recomp-side capture exists.
2. **Decode and render inside the sink.** Simple, but it runs Vulkan and allocates in fault-handler context. Rejected.
3. **Record in the handler, decode and render elsewhere (chosen).** The sink copies each method into a preallocated
   lock-free single-producer ring; a render thread pops methods, keeps the Kelvin state, runs the vertex program on the
   CPU and draws through a renderer interface.

## Decision
Option 3, as a bring-up path that lives next to the planned D3D capture (both feed the same `src/gfx` translation:
`CombinerConfig`, the uber combiner shader and the image tools).

- `src/gfx/kelvin.*` (portable, no Vulkan, ADR 0011): Kelvin (class 0x97) state from methods: surface format, pitch,
  offsets and clip; clears and clear rects; vertex attribute formats and offsets; inline arrays, `DRAW_ARRAYS`,
  `ARRAY_ELEMENT16/32` and the immediate `SET_VERTEX_DATA*` paths; transform programs and constants; texture stages;
  register combiners (decoded into `CombinerConfig`); blend, cull and colour mask; flips. Guest memory comes in through
  an `NvMemory` seam (DMA object instance, offset, length). Methods it does not handle are counted per method and
  logged once each.
- Vertex processing runs on the CPU (`src/gfx/nv_vertex_program.*`): an interpreter of the NV2A transform program
  (MAC + ILU, 192 constants, A0, R12 = oPos) and the fixed-function composite-matrix path without lighting. Output is
  in screen space (as the hardware leaves it) and converted to clip space for the renderer. Moving this to a vertex
  shader is a later step; the CPU form is the reference.
- `gfx::NvRenderer` is the renderer interface; `NvCpuRenderer` is the reference used for goldens; `src/pgraph/vk_renderer.*`
  implements it on Vulkan. The Vulkan device can be created by the renderer (host: Khronos loader + MoltenVK with
  portability enumeration) or handed in (Switch: the device `VkBackend` opened on NXVK), so the same code serves both.
  A flip reads the presented colour surface back and hands it to a `present::Backend` (the interface the Switch
  `VkBackend` implements). On the host that backend writes PNGs; a readback-free path into the swapchain is a follow-up.
- **Threading (reviewer note, recorded here):** the handler side (`pgraph::PgraphTap::method`) only writes 12-byte
  records into a preallocated ring (power-of-two size, atomics, no allocation, no Vulkan, no locks). If the ring is full
  it waits briefly for the render thread and then drops and counts; after a timed-out wait it drops without waiting until the ring has room again, so a stalled render thread costs the guest one bounded wait. At a flip it waits (bounded, 50 ms default) until the
  render thread has consumed the frame, so vertex and texture data the render thread reads from guest RAM are at most one
  frame old. The render thread does all decoding, allocation and Vulkan work.
- Host harness (local only): `--frames N` writes every Nth presented frame as PNG under `~/ngb-local/host-boot/frames/`
  (`--frames-dir` must stay under `~/ngb-local` after resolving symlinks and outside any git checkout; anything else is refused, `src/pgraph/frame_dir.*`). Frames, traces and textures from the title never enter the repository.
- Tests use synthetic method streams only; goldens are PAM (GFX-6).

## Consequences
- Good: the title's frames become visible on the Mac now; the Kelvin decoder doubles as a check of the D3D capture later;
  goldens cover the clear, triangle and textured-quad paths on the CPU reference, MoltenVK and lavapipe.
- Bad: CPU vertex processing and a synchronous readback per flip are slow paths, fine for bring-up only. Guest-RAM reads
  from the render thread can see data the title has already rewritten within a frame (bounded by the flip wait).
- Not covered yet (counted as unimplemented when used): fog, lighting and texgen in fixed function (depth/stencil and
  alpha test: amendment 1), texture shader modes other than none/2D projection/pass-through, cube and 3D textures,
  anti-aliased surface scaling, swizzled render targets and surface readback into guest memory.

## Amendment 1: slice 2 (2026-12-15, standing policy)

Same architecture; the Kelvin decoder and both renderers gain (synthetic goldens `tests/gfx/golden/nv_*.pam`, CPU
reference and Vulkan):
- **Depth/stencil:** the zeta surface (`SET_SURFACE_FORMAT` bits 4-7: Z16, Z24S8; `SET_SURFACE_ZETA_OFFSET`), depth
  test/function/mask, stencil test/function/reference/masks/operations, depth and stencil clears from
  `SET_ZSTENCIL_CLEAR_VALUE`. Vulkan uses D16 for Z16 and D24S8 for Z24S8, or D32S8 where D24S8 is not renderable
  (Apple GPUs) (GFX-8). The CPU reference quantises depth to the zeta format.
- **Culling and front face:** mapped straight to `VkCullModeFlags`/`VkFrontFace`, as xemu's Vulkan renderer does.
- **Alpha test:** `round(alpha * 255)` against the 8-bit reference after the combiners (xemu psh.c), appended to the
  uber combiner shader by `make_pgraph_frag.sh`.
- **Near-plane clipping:** the CPU reference clips against w > 0, z >= 0 and z <= w like a Vulkan rasteriser; depth is
  still clamped to [0, 1] per vertex before clipping (GFX-11).
- **Palettised textures** (`SZ_I8_A8R8G8B8` with `SET_TEXTURE_PALETTE`), the **window clip** (one inclusive
  rectangle narrows the scissor; other shapes are counted, GFX-10) and a **decoded-texture cache** that re-hashes a
  texture's source bytes at most once per frame (GFX-9).

Measured on the local host harness (counts only; frames stay under `~/ngb-local`): see the PR for the numbers.

## Amendment 2: slice 2b (2026-12-15, standing policy)

- **Fixed-function transform without lighting:** eye-space position and normal from model-view 0 and its inverse,
  texgen (eye linear, object linear, sphere map, reflection map, normal map), texture matrices, fog distance by
  `SET_FOG_GEN_MODE` (specular alpha, radial, planar, abs planar, fog coordinate) and the fog factor by `SET_FOG_MODE`
  (linear, exp, exp2 and their _ABS forms), per vertex as xemu's vsh.c does. With a transform program the program's
  `oFog.x` is the fog distance. Fog disabled gives a factor of 1. `SET_FOG_COLOR` is read as ABGR.
- Still counted as unsupported: FF lighting, skinning, flat shading (drawn smooth), polygon offset, point/line polygon
  modes, logic op, multisample anti-aliasing. Accepted without a visible effect at 1x: dither, smoothing hints, point
  and line sizes, provoking vertex, z-min/max control, light enable mask.
- **Vertex programs stay on the CPU for now (GFX-12):** the host summary times the render thread; on the local run the
  transform (vertex fetch + interpreter) was about 20% of the draw path, behind draw-state building. Revisit when a
  3D scene shows the transform dominating.

## Amendment 3: slice 2c (2026-12-15, standing policy)

- **Mipmaps and filtering:** the level count in `SET_TEXTURE_FORMAT` bits 16-19 decodes the whole chain (levels follow
  level 0, each half the size); the min filter's mip modes (nearest level, linear between levels) and the separate
  min/mag filters reach the Vulkan sampler. The CPU reference computes the LOD from the texel footprint of one-pixel
  steps and selects levels as Vulkan does (lod <= 0 magnifies). LOD bias and the LOD clamps are not applied yet.
- **YUV:** linear `CR8YB8CB8YA8` and `YB8CR8YA8CB8` decode as YUY2 and UYVY with BT.601 limited-range maths
  (unverified against the hardware).
- Still unsupported and counted: cube maps, 3D textures, G8B8/R8B8/R6G5B5, depth and 16-bit luminance textures,
  custom border colours (Vulkan border is transparent black), the convolution filter, FF lighting.

## Amendment 4: readback-free present, renderer side (2026-12-15, standing policy)

`VkNvRenderer::snapshot()` copies the presented colour surface into one of two renderer-owned present images on the
GPU (no image-to-buffer copy, no CPU pixel copy) and returns it (`GpuFrame`) in `TRANSFER_SRC_OPTIMAL` with its work
complete, for a consumer on the same device and queue to blit into the swapchain under the shared queue lock (GN-1).
The consumer side is owned by the presenter integration of #66 and is a follow-up there (GFX-13):
`src/switch/boot/game_frames.cpp` calls `snapshot()` instead of `read()` while the overlay is closed, and
`VkBackend` gains a submit that blits a `GpuFrame` (scaling to the swapchain) instead of uploading CPU pixels. With the
overlay open the CPU path stays until the overlay composites on the GPU (M6-4). The renderer still waits for its work
at a flip; a semaphore hand-off can replace that wait later.

## Amendment 5: render-thread throughput, backpressure and R-06 (2026-12-15, standing policy)

In Chapter 1 the title pushes about 1.7 M methods per guest second on the local harness (mostly inline vertex data),
and the render thread fell behind: the ring overflowed and the tap dropped about 7e8 methods over a 420 s run, so
the level rendered garbled. A sample of the render thread (local, macOS `sample`) put about half its time in texture
validation (a byte-wise FNV hash of every bound texture's source bytes once per frame, plus a second hash of the
decoded pixels) and about 40 % in the synchronous readback at each flip. Method decoding itself was negligible.
Changes (standing policy: take the recommended option):
- **No silent drops during gameplay: backpressure.** When the ring is full the producer waits for as long as the
  render thread makes progress, so the guest runs at the renderer's speed, as a console's pusher stalls on a full
  FIFO. It drops (counted) only when the render thread made no progress for `stall_ms` (2 s default: hung), then
  drops without waiting until the ring has room again. The ring stays at 1 Mi records; growing it would only delay
  the same stall. Counters: `full_waits`, `full_wait_ms`.
- **Batched pops.** The render thread copies up to 1024 records out of the ring, releases their slots and decodes
  them as one batch (`Consumer::batch`); a flip ends its batch and is released only after it was processed. Consumers
  take their locks once per batch.
- **Texture validation:** `hash64_fast` (four 64-bit lanes over 32-byte blocks) replaces FNV-1a for the per-frame
  source check, and the GPU texture identity is derived from the source hash plus format, size, pitch and level
  count (same bytes, same decode), so decoded pixels are no longer hashed. `Kelvin::feature()` no longer builds a
  `std::string` per call.
- **Flip without a fence wait:** the Vulkan renderer submits through two contexts and `snapshot()` returns without
  waiting (amendment 4's "semaphore hand-off later": on the shared queue a pipeline barrier in the consumer is enough,
  no semaphore). The host harness snapshots every flip and reads back only the frames it writes
  (`NGB_PGRAPH_READBACK=1` restores a readback per flip; `non_empty` then counts among the frames read back).
- **R-06, queue lock:** the shared queue's lock moves inside the renderer and `VkBackend` and is held only around
  `vkQueueSubmit`, `vkQueuePresentKHR` and `vkDeviceWaitIdle`; decoding and the presenter's acquire/vsync wait run
  unlocked (before: the render thread took the lock per method while the presenter held it across its vsync wait).
- **R-06, device loss:** a `VkResult` of DEVICE_LOST or OUT_OF_*_MEMORY makes the renderer fatal; the game NRO's
  render thread switches Kelvin to the CPU reference renderer (`GameFrames::gpu_lost`) and the main loop switches the
  display to the libnx framebuffer (`DisplayStack::fallback_to_framebuffer`), destroying the device only after the
  renderer released it. Host-tested with a renderer stand-in; console behaviour is **unverified**.

## Amendment 6: zero-copy present, consumer side, and the overlay on the GPU (2026-12-16, standing policy)

Closes GFX-13 and the F3 part of R-08 (overlay composited on the GPU, M6-4).
- **Seam:** `present::Backend::submit_gpu(GpuRecorder)` / `Presenter::present_gpu()`. The backend acquires an image,
  moves it to TRANSFER_DST, lets the recorder write it (Vulkan handles travel as integers, so `src/present` stays free
  of Vulkan), then transitions from the layout and stage the recorder reports to PRESENT_SRC and presents. The CPU
  `submit()` path is unchanged and remains the fallback.
- **`src/pgraph/vk_compositor.*`:** blits the renderer's `GpuFrame` into the whole target (linear filter when scaled;
  the CPU path's `present_over` stretches the same way), or clears it when there is no game frame yet, then draws the
  overlay `DrawList` on the GPU: one quad per rectangle or glyph, the overlay's 8x16 font in an R8 atlas, and the same
  straight-alpha blend as `raster.cpp`. Per-slot vertex and glyph staging buffers are reused once the backend's slot
  fence is signalled.
- **Hand-off:** same device and same queue, so the snapshot's submit precedes the blit in submission order, and a
  pipeline barrier is enough (no fence wait, no semaphore). The image the presenter holds is passed to `snapshot()`
  as `avoid` and is never overwritten (three present images). A fresh snapshot the presenter has not taken yet is
  withdrawn while the next snapshot is taken (it may be the image rewritten), so `take_gpu()` never hands out an image
  being copied into or destroyed. The queue lock is held only around submit, present and idle (amendment 5).
- **Switch:** `VkBackend::submit_gpu`; the game NRO opens a `VkCompositor` on the shared device when the renderer is
  on Vulkan (`PRESENT_PATH zero-copy`). It falls back to readback and CPU composition if the compositor does not open
  or the compositor fails to record a frame without a device loss (`PRESENT_PATH readback reason=...`). OUT_OF_DATE at
  present and an acquire timeout only drop that frame (`VkBackend::frame_dropped()`); the next frame recreates the
  swapchain and the compositor drops its views of the old images (`GpuTarget::generation`). Device loss follows R-06
  (amendment 5).
- **Host:** `VkOffscreenBackend` stands in for the swapchain (MoltenVK, lavapipe). The host harness presents through
  it at the handheld output size and reads back only the frames it writes as PNG.
- **Goldens (synthetic):** `tests/pgraph/golden/present_overlay.pam` (the overlay over a renderer frame, RGBA and BGRA
  targets) and `present_scaled.pam` (64x48 to 200x150 with a linear blit, plus the overlay). Each golden is the CPU
  reference, and the test checks that reference against the stored file. Apple M1: max delta 0 for the overlay and
  1 for the scaled output.
- Console and emulator: **not run** (unverified).

## Amendment 7: settings drive renderer quality (R-08 / F2) (2026-12-16, standing policy)

`gfx::NvRenderer::set_quality(NvQuality)`, implemented by `VkNvRenderer` (the CPU reference renderer stays at 1x):
- **Internal resolution:** every colour and depth target is the guest surface size times `scale` (0.5 to 3, clamped
  to 4096). Scissors and depth clears are scaled edge by edge. Vertices are already in clip space, so the viewport
  follows the target. The game NRO takes the scale from the active profile's render height over the title's 480 lines:
  handheld 720p is 1.5 (960x720), docked 1080p is 2.25 (1440x1080). The presenter scales the result to the output
  (zero-copy blit, linear filter). Limits: render-to-texture and surface readback into guest memory are not
  implemented, so the scaled targets never have to be resampled for the title (RENDERER.md §9-10 still apply when
  they arrive).
- **Anisotropic filtering:** 2 to 16 on samplers the title made trilinear (linear minification, linear between mip
  levels, more than one level), capped at the device limit. Other samplers (UI, point-sampled) keep the title's
  settings. The Switch `VkBackend` enables `samplerAnisotropy` when the device offers it.
- **MSAA 2x/4x** (the highest the device supports for colour and depth up to the request): draws go to a
  multisampled colour and depth pair per target, resolved into the 1x target only at a flip (`snapshot`/`read`), so
  presentation, readback and the zero-copy path are unchanged. Pipelines and render passes are keyed by sample count.
  FXAA (a cheaper post-AA) is not implemented; it stays an M7 item.
- **Apply classes (ADR 0002):** all three are LIVE and take effect at the next flip (`GameFrames::set_quality` is
  applied by the render thread after the frame's snapshot), so no frame is drawn half at one setting. A scale or
  sample-count change re-creates each target at its next use; its contents are lost until the title's next clear.
  An anisotropy change only selects other samplers. The game NRO re-applies on every settings apply and on a
  docked/handheld change (`RENDER_QUALITY` milestone). The overlay shows anisotropy and MSAA as "applies now"
  (`overlay::Capabilities::aniso_live`/`msaa_live` default to true; goldens and docs/img/overlay re-blessed).
- **Lower detail under load:** not a renderer setting. It is a game-side hook (ADR 0002 §4) that stays with the
  recompilation work.
- **Tests (synthetic):** every Kelvin stream at 2x, box-downscaled, against the 1x goldens; every stream with MSAA 4x
  against the goldens (only edges differ); anisotropy 16 on the mipmapped stream; the GameFrames quality change
  takes effect at the flip boundary. Host harness: `NGB_PGRAPH_SCALE`, `NGB_PGRAPH_ANISO`, `NGB_PGRAPH_MSAA`, and
  `--overlay-chord-frame K` (holds Minus+R, runs the settings overlay and draws it on the GPU; counts only). Costs on
  the Switch are **unmeasured** (SETTINGS_GFX_MATRIX.md §4).

## Amendment 8: gameplay correctness: render to texture, fixed-function lighting and skinning (2026-12-16, standing policy)

On the local host harness the Chapter 1 gameplay scene drew as a fog-like smear over flat floors with no character
(play agent report). Draw counters (`pgraph: draw_kinds`, counts only) showed why: the characters and most of the
level are fixed-function draws with lighting (about a third of them) and two-matrix skinning, and the frame is
composited from render targets the title samples as textures (a post-processing chain through 256x256 and smaller
targets). Neither was implemented: lighting and skinning were counted, and textures read guest memory, which the
renderer never writes. Changes:
- **Render to texture (GFX-14):** Kelvin remembers every surface it draws or clears by the host address of its first
  byte, with a sparse hash of the guest bytes there (32 bytes per KiB). A texture stage whose first byte is such an
  address, in a format with the surface's colour layout (A8R8G8B8/X8R8G8B8, R5G6B5, 1555 each only with its own
  surface layout; a linear texture over a linear surface also needs the surface's pitch, otherwise refused and
  counted; the channel-reordered 32-bit formats are served unswapped and counted), becomes an `NvRtSource`: the Vulkan renderer binds the target image itself, resolved first under MSAA and
  moved to SHADER_READ_ONLY outside a render pass, with the coordinates scaled to the texture's share of the surface,
  so a target rendered at 1.5x or 2.25x is sampled at that resolution and never goes through guest memory. Formats
  without alpha read alpha 1. If the guest bytes change (the CPU or a DMA engine wrote that memory) the entry is
  dropped and the texture decodes from memory again. Sampling the surface being drawn is refused and counted. A
  write-back for CPU reads (the `guest_dirty` flag) needs a read fault on those pages, which the runtime does not offer
  yet (out of this owner's scope; recorded).
- **Fixed-function lighting (GFX-15)** per vertex on the CPU, after xemu `vsh-ff.c`: colour material sources, scene
  ambient and material emission, infinite, local and spot lights (range, attenuation, the rational spot and specular
  approximations of US6417851B1 as xemu implements them), local eye, separate specular and the specular-alpha rule.
  Back colours of two-sided lighting are produced since Q-06 (back-facing triangles take oB0/oB1; xemu vsh-ff.c and psh.c). **Skinning** blends position and normal over 2 to 4
  model-view matrices and their inverses, with the per-vertex weights or the sum-to-one form; oPos then comes from the
  eye position through the composite (projection) matrix.
- **Texgen eye vector (item 4):** sphere and reflection maps take the viewer from `SET_TEXGEN_VIEW_MODEL` (infinite:
  +z; local: the normalised eye position; the register resets to local, as in xemu), no longer from the lighting
  LOCALEYE bit.
- **Triage support:** `Kelvin::set_state_only` keeps decoding state while drawing nothing, so a harness can start
  drawing late in a run (`HostFrames::Options::draw_from`) without missing state set at boot (the DMA objects: a late
  start before this showed every texture failing). Renderer work counters (`pgraph: gpu_work`: passes, barriers,
  vertex bytes, ring flushes, pipeline creation time, longest fence wait) and `pgraph: rtt` in the host summary.
- **Tests (synthetic):** `nv_rtt` (a 32x16 target sampled 1:1 through a linear texture and magnified through a
  swizzled one; guest memory holds a different colour), the CPU-overwrite fallback, and `nv_ff_light` (two-matrix
  skinning, an infinite and a spot light) with hand-computed values; both on the CPU reference and on Vulkan at 1x, 2x
  and MSAA 4x.

Measured on the local harness (counts only; frames stay under `~/ngb-local`): see the PR.

## Amendment 9: render-thread cost: indexed draws, ring sizes, waits (2026-12-16, standing policy)

Counters from amendment 8 on the local harness (Chapter 1 gameplay, counts only): the render thread uploaded about
61 MB of transformed vertices per presented frame (every strip and fan expanded to a triangle list of 116-byte
vertices) and forced about 8 ring-full submits per frame, each waiting for the other submit context; the guest thread
yield-spun in the flip wait. Changes:
- **Indexed draws:** `NvRenderer::draw_indexed` takes the transformed vertices once plus a 32-bit index list; Kelvin
  emits strips, fans, quads and polygons that way. The Vulkan renderer copies both into per-context rings and draws
  with `vkCmdDrawIndexed`; the CPU reference expands the list (goldens unchanged).
- **Rings:** vertex ring 32 MiB (was 8) plus an 8 MiB index ring per submit context. With the 4 MiB UBO ring and the
  32 MiB staging buffer each context holds 76 MiB, so the two contexts hold **152 MiB of host-visible memory** (was
  88), before render targets and textures. SETTINGS_GFX_MATRIX has no memory budget for this; on the Switch it is
  **unmeasured** and a large share of an application's memory. Follow-up before console runs: size the rings from
  the measured per-frame peak (the counters above) with headroom, or grow them on demand from a smaller start.
- **Stall rule (review):** the producer drops methods only when the render thread is dead, not slow: the consumer
  beats a heartbeat per decoded method and a beat counts as progress like a released ring slot, and `stall_ms` is
  6 s (above the 5 s fence timeout after which a lost device fails fast). A GPU-bound batch of 2.7 s no longer drops
  methods (which produced wrong frames in gameplay); a deadlocked or wedged render thread still costs the guest one
  bounded wait.
- **Waits:** the producer's flip and full-ring waits spin 32 times, then sleep in 100 us steps (no lock, so still
  legal in the MMIO handler).
- **Render targets keyed by offset and size:** the title reuses one offset at several sizes within a frame; each size
  change destroyed and re-created the image after waiting for the GPU. Zeta buffers likewise.
- **Render-to-texture regions (review follow-up a):** a texture smaller than its target now wraps, mirrors or clamps
  within its own region (shader-side, the sampler clamps; the filter stays half a texel inside); `nv_rtt` gains a
  repeated corner.
- **Counters:** longest render-thread batch, batches over 500 ms, and the batch count at the first dropped method.
- Measured (local, Apple M1, synthetic `bench_vk_draws` 430 draws x 430 strip triangles): submits per frame halved;
  frame time unchanged within noise (35-42 ms at 1x, about 90 ms at 1.5x): the frame is bound by the uber combiner
  fragment shader, whose time scales with the pixel count. A cheaper fragment path (specialisation constants or
  specialised shaders, RENDERER.md §6.3) and moving the fixed-function transform to the GPU are the next steps
  (ADR 0028).

## Amendment 10: renderer memory on the console budget (2026-12-16, standing policy)

Review of amendment 9: the rings reserved 152 MiB of host-visible memory (two contexts x 76 MiB) and render targets
keyed by offset and size were never freed, so scaling and MSAA could grow them without bound. Changes:
- **Rings grow on demand:** each context starts at 10 MiB (vertex 4, index 1, combiner state 1, texture staging 4) and
  a ring that fills within a frame doubles after the submit it forces, when that context is idle, up to 64 / 16 / 8 /
  64 MiB. Growing the combiner-state ring drops that context's descriptor sets (they name the buffer).
- **Render-target budget (SETTINGS_GFX_MATRIX §2.2 row):** colour, multisampled and zeta images carry the flip at
  which they were last drawn or sampled. At each flip, while the total is over the budget (192 MiB by default,
  `VkNvRenderer::set_target_budget`), images unused for two flips are evicted, least recently used first, after one
  wait for the GPU; images unused for 1800 flips go regardless. The presented surface is always kept.
- **Counters:** `pgraph: memory` (ring MiB, grows, target MiB and peak, evictions).
- **Test (synthetic):** the Vulkan test grows the vertex ring with a 48k-vertex draw (compared with the CPU reference)
  and evicts with a 1-byte budget. Console figures are **unmeasured**.
- **Overshoot and total budget:** the 192 MiB target budget is soft. Targets used in this or the previous flip are never
  evicted (they may be referenced by pending GPU work or a render-to-texture alias, which sets `last_use` when sampled),
  so the working set can exceed it (local peak 225 MiB; settles at 160 after evictions). Eviction runs after a full
  GPU wait (`wait_idle`), which also clears descriptor sets. Ring growth happens only on an idle context after
  `flush()`, so no in-flight work references the replaced buffer; a failed grow keeps the old ring and, on OOM, is fatal
  (CPU-renderer fallback). Switch application memory (about 3.2 GB, shared with the 128 MiB guest window, texture
  cache 256 MB, and code/heap) leaves room for rings (at most 2 x 152 MiB) plus targets (about 225 MiB peak); this is
  an estimate, **unmeasured on console**.
