# ADR 0028: Fixed-function transform on the GPU, and a combiner fragment path without dynamic register indexing

- Status: Accepted (2026-12-16, standing policy; ADR number assigned by the orchestrator, 0027 is audio)
- Date: 2026-12-16
- Deciders: founder (standing policy: recommended option taken); proposed by gpu-renderer-engineer
- Related: [ADR 0025](0025-pgraph-method-renderer.md) amendments 2 (GFX-12), 8 and 9, [RENDERER.md](../architecture/RENDERER.md)
  §6.3, [SETTINGS_GFX_MATRIX.md](../architecture/SETTINGS_GFX_MATRIX.md) §4

## Context
With render to texture, lighting and skinning in place (ADR 0025 amendment 8) the Chapter 1 gameplay scene renders
correctly on the local host harness, but slowly. Measured locally (counts and host timings only):
- **CPU:** in a 33 s gameplay window about 750k of 840k draws were fixed function (a third lit and skinned) and the
  CPU transform (fetch, skinning, lighting) took about 20 ms per presented frame on the render thread. Vertex
  programs were about 10% of the draws. The perf agent's profile of #87 agrees on the render thread being the largest
  M5 cost (projected about 10x on the console, unverified).
- **GPU:** `bench_vk_draws` (synthetic, 430 draws x 430 triangles, Apple M1) takes 35-42 ms per frame at 1x and about
  90 ms at 1.5x: time scales with the pixel count, so the uber combiner fragment shader dominates. It interprets the
  combiner from a UBO with a dynamically indexed register file (`R[15]`), which tile-based GPUs keep in thread
  memory. Rewriting the indexing as fixed-count select loops made the Metal compiler stall (minutes per pipeline,
  tried locally and reverted).

## Options considered
1. **Keep the CPU transform, optimise it** (SIMD, threads). Bounded gain; the per-vertex upload (116 bytes) stays.
2. **Fixed-function uber vertex shader (chosen for the transform).** A game-independent vertex shader that takes the
   raw attributes and the FF state (matrices, lights, material, texgen, fog) from a UBO and does what
   `Kelvin::ff_transform` does. No runtime shader compilation; it can ship like the uber combiner (RENDERER.md §6.4).
   Attribute decode (D3DCOLOR, normalised shorts, CMP 11:11:10) moves to vertex input formats where Vulkan has one
   and to the shader where it does not. Vertex programs stay on the CPU until a measured scene needs them (GFX-12).
3. **Translate everything at runtime to GLSL and compile** (glslang in the game). Largest gain, but a runtime compiler
   on the Switch, per-state compile hitches and a dependency: rejected for now.
4. **Combiner: specialisation constants (chosen for the fragment path).** The uber combiner reads its stage
   configuration from specialisation constants instead of the UBO (per-draw constants such as c0/c1 stay in the UBO),
   so the driver folds the register indices and the interpreter disappears per pipeline. Pipelines are keyed by the
   combiner configuration hash and cached (VkPipelineCache on disk, RENDERER.md §7). Same SPIR-V for every title.
   Cost: one pipeline compile per distinct combiner configuration (a few hundred in a title, unmeasured), hidden by
   the cache and a warm-up, with the UBO interpreter as the fallback while a pipeline compiles.

## Decision
Options 2 and 4, in that order: the FF vertex shader first (CPU time is the measured bottleneck on the render thread),
then the specialised combiner pipelines with the interpreter as fallback. Both keep the CPU reference renderer and the
synthetic goldens as the oracle; every Kelvin stream runs on both paths in the Vulkan test.

## Consequences
- Good: the render thread stops transforming and expanding fixed-function vertices (upload shrinks to the guest's
  attribute bytes); fragment cost no longer pays for the interpreter; no runtime compiler.
- Bad: two code paths for the FF transform (CPU reference and GPU) must agree (tests); more pipelines (memory, first-use
  compiles) on the combiner side; NXVK must support the specialisation constants and vertex formats used (to verify on
  the console).
- Not decided here: moving vertex programs to the GPU (GFX-12 stays), PERF-10 (push-buffer parse on the render thread).

## Amendment 1: item 1 implemented, the FF uber vertex shader (2026-12-16, standing policy)

- **Shader:** `src/pgraph/shaders/pgraph_ff.vert` (ours, game-independent, shippable like the uber combiner). It reads
  the guest's raw attributes from the vertex ring bound as a storage buffer (byte-addressed, so unaligned layouts and
  every decoded type work: float, D3DCOLOR, normalised and plain shorts, unsigned bytes, CMP 11:11:10) and does the
  composite transform, 2-4 matrix skinning (own weights or last = 1 - the others), lighting (infinite, local, spot,
  local eye, separate or folded specular, colour-material sources), texgen (eye/object linear, sphere, reflection,
  normal map, view model), texture matrices, fog (every mode and gen mode) and the clip-space epilogue, mirroring
  `Kelvin::ff_transform`/`ff_lighting`/`transform`.
- **State:** `gfx::NvFfDraw` (layout in `src/gfx/nv_renderer.hpp`): a 2.7 KB FF state block (dynamic UBO, written once
  per distinct state per submit context) and a 128-byte per-draw attribute layout (dynamic UBO). Interleaved attribute
  streams are merged and copied once; the upload is the guest's attribute bytes, not 116-byte transformed vertices.
  The ADR's "push constants" are not used: the 128 bytes every device guarantees are taken by the fragment stage's
  texture info, so per-draw data goes through the dynamic UBO (recorded deviation).
- **Variants:** specialisation constants lighting, skin mode, texgen/texture matrix, fog select the minimal path; the
  unspecialised module (every constant -1) reads the flags from the UBO and is the uber FF shader.
- **CPU reference kept:** the CPU renderer, immediate-mode vertices, traced draws, vertex programs (GFX-12) and draws
  whose attributes cannot be read in place (undecoded type, unmapped memory, indices too sparse) use the CPU transform.
  `VkNvRenderer::set_gpu_ff(false)` / `NGB_PGRAPH_CPU_FF=1` force it.
- **Tests (synthetic):** every Kelvin stream on the specialised FF shader, the uber FF shader and the CPU transform
  against the CPU goldens (max delta 0-1 on Apple M1); new goldens `nv_ff_gpu_light` and `nv_ff_gpu_texgen`.
- **Measured:** see the PR (local harness, Chapter 1 gameplay, counts and timings only).
- Console: **not run** (unverified); NXVK must accept a storage buffer read in the vertex stage (core Vulkan 1.0, no
  feature needed) and the specialisation constants.

## Amendment 2: item 2 implemented, specialised combiner pipelines (2026-12-16, standing policy)

- **Shader:** `src/pgraph/shaders/make_spec_combiner.sh` derives the specialised fragment shader from the uber combiner
  at build time: stage count, mux select, final flags, every stage's input/output words and the final combiner's
  inputs (138 constants) become specialisation constants, and the stage loop becomes a function called once per stage
  with constant arguments, so the driver folds the register indices and drops inactive stages. Per-draw constants
  (c0/c1, final c0/c1, fog colour) stay in the same UBO: one descriptor layout and one packing for both shaders.
- **Selection:** pipelines are keyed by the render state, the FF vertex variant and the combiner's constants (stages
  beyond the count zeroed). `SpecPipelines::Async` (default): a miss draws with the uber pipeline and queues the compile
  on a worker thread; the next draw after it is built switches, so a new state never blocks the render thread. `Sync`
  (tests) and `Off` (uber only) exist for comparison; they map to RENDERER.md §6.3's `shader_mode` hybrid/sync (the
  settings wiring belongs to the settings owner: knob listed, not added here; async-skip is not implemented).
- **Disk cache:** `<root>/<epoch>/pipelines.bin` (VkPipelineCache blob, used only when its header matches the driver)
  and `recipes.bin` (the specialised pipelines a run needed, first-seen order), with the epoch over our shaders' SPIR-V
  and the driver identity (RENDERER.md §7.2) and older epochs pruned. Root: host `NGB_PGRAPH_CACHE_DIR`, else
  `~/Library/Caches/ngb-switch/pipelines` or `$XDG_CACHE_HOME`/`~/.cache`; Switch `sdmc:/switch/ngb-switch/cache/pipelines`.
  Runtime, game-derived files: never committed or shipped. Saved by the worker every 64 new pipelines or 60 s and at
  close. Opening the cache prewarms every recipe on the worker.
- **Hook for ADR 0030 item (i):** `VkNvRenderer::prewarm_recipes()` plus `wait_pipelines()` build every recorded
  pipeline before first use; an install-time or first-run prebuild calls them.
- **Tests (synthetic):** golden `nv_combiner_grid` (48 random 1-8 stage configurations, CPU reference) drawn with the
  specialised pipelines and with the uber combiner (max delta 1), every stream on both, the async fallback, and a disk
  round trip on an in-memory file system that prewarms every recipe before the first draw.
- **Measured:** see the PR. Cache hits come from VK_EXT_pipeline_creation_feedback where the driver reports them
  (MoltenVK reports none; its warm compiles are about 2.6x faster).
- Console: **not run** (unverified): NXVK spec-constant support and compile times are to be measured there.

## Amendment 3: startup prewarm of the disk recipes (Q-02, 2026-12-16, standing policy)

- **What:** `open_pipeline_cache()` loads `recipes.bin` and hands the recipes to the existing compile worker at startup,
  most used first, a bounded batch per presented frame. Nothing new runs on the guest or the presenter thread: the worker
  is the one from amendment 2, and `snapshot()` (the render thread's per-frame hook) only releases the next batch.
- **Use counter:** each recipe record is the request bytes plus a little-endian `u32` draw count (the record key is still
  the hash of the request bytes only, so the count updates in place). The count is bumped per draw on the specialised path
  (one cached-key compare, a map lookup on a change), saturates, and accumulates across runs. Old records without a count
  read as 0; any other length, or impossible field values, is a corrupt record and is skipped and counted.
- **Order:** uses descending, ties in first-seen order (`gfx::PrewarmScheduler`, pure logic in `src/gfx/pipeline_cache.*`).
- **Bounds (defaults, `gfx::PrewarmLimits`):** 4 recipes released per frame; at most 12 ms of estimated worker compile time
  released per frame (mean prewarm compile ms so far times the batch, at least one when the worker is idle so slow
  drivers still progress); 8 recipes in flight; 8192 recipes kept in memory (the least used are dropped); 120 s wall clock
  from the first frame, after which the remainder is dropped. On-demand compiles use a separate queue the worker always
  serves first, so a draw never waits behind prewarm. `wait_pipelines()` / `prewarm_recipes()` finish everything at once
  (tests, an install-time prebuild).
- **Fresh install:** no cache means no recipes, so prewarm does nothing and the first run compiles on demand as before
  (the uber fallback hides it). Optional input: `--prewarm-from <recipes file>` (host-boot; `NGB_PGRAPH_PREWARM_FROM`; the
  `recipes.bin` format) merges a recipe list into the prewarm list and into the cache's recipe set. A missing or corrupt
  list adds nothing. **Recipes are derived from the game's draw state, so they are game-derived like `recipes.bin` itself:
  never committed to the repository, never in the public package or a release, never uploaded.** A future install step
  would produce the list on the player's own device from their own run; this repository ships no list.
- **Counters (diag log, `logs/diag-NNN.txt`, in each `==` block):** `PIPELINES recipes=<loaded> skipped=<bad>
  prewarmed=<built by prewarm> prewarm_ms=<worker compile ms> ondemand=<specialised pipelines a draw had to request>
  built=<all> spec_draws uber_draws fallback_frames=<frames with at least one draw on the uber fallback>`. `ondemand` and
  `fallback_frames` are what prewarm should drive down. The host summary line carries the same plus the loader status.
- **Tests (synthetic):** `PrewarmScheduler` order, per-frame count, time and in-flight bounds, recipe cap and total-time
  cap; the record format; on the renderer, a recipe list built from the scenes' saved recipes with three bad records
  (prewarm compiles them all, at most 2 per frame, bad ones skipped, no on-demand compile or uber draw afterwards), a
  corrupt list skipped, a cold run versus a warm run (28 vs 0 on-demand compiles, no uber draws), and the existing
  damaged-cache cases.
- **Measured (local host harness, Apple M1/MoltenVK, Chapter 1 menu to gameplay, 285 s guest time, counts only):** cold
  cache vs second and third runs on the same cache directory. Cold: 100 specialised pipelines, **100 on-demand
  compiles**, 837 draws on the uber fallback, 26 frames with a fallback draw. Warm: 100 recipes loaded, 99 prewarmed
  (66 ms of worker compile time, at most 4 released per frame), **1 on-demand compile**, 1 uber draw, 1 fallback frame
  (the third run is the same). Render-thread busy time per flip over 33 ms: 60 cold, 57-58 warm (those frames are not
  pipeline compiles, so the other hitches are untouched). The host exit now saves the cache (`HostFrames::finish()`),
  because `_Exit` skipped the final save and the last recipes were lost between runs.
- Console: **not run** (unverified); the bounds are defaults to tune there.

## Amendment 4: GFX-12, vertex programs on the GPU (design, 2026-12-18, standing policy; rc6 track)

Labels as in ADR 0021: (H) host measurement, (E) estimate, (U) unverified.

### Why now

GFX-12's trigger ("a measured scene where the transform dominates") is met. With the async parse
([ADR 0041](0041-path-to-stable-30-60-fps.md) amendment 2) the title draws its shadow-map pass. That raises
vertex-program vertices from 701 to 3,962 per flip and VP instructions from 8.4k to 69k per flip, and the render
thread's CPU transform from 0.22 to 1.70 ms per flip (H, M1; about +15 ms on the A57, E). rc5 therefore ships sync with
blob shadows. Moving the vertex programs to the GPU is what lets async (and real shadows) back in.

### Decision

1. **A GPU interpreter of the NV2A program, not per-program SPIR-V.** Item 1's reason still holds: the console has no
   runtime shader compiler (NXVK takes SPIR-V; glslang is not shipped). `src/pgraph/shaders/pgraph_vp.vert` is one
   uber vertex shader. It runs the title's program words (up to 136 instructions x 4 words) from a UBO for each vertex,
   with the same field decode, operation semantics and output rules as `gfx::vp_run`, which stays the reference:
   - `mul0`; RCC clamping; EXP/LOG partial precision; LIT; ARL with floor and `a0` indexing (out of range reads 0);
   - paired MAC/ILU writes (a paired ILU writes R1); R12 reads back oPos;
   - constant writes skipped and counted; FINAL or the end of program memory stops.
   The program is uniform across a draw, so there is no divergence: the cost is ALU only.
   Per-program SPIR-V emission (a small direct SPIR-V writer, no compiler) is a later step **only if** the console's
   `gpu_ms` shows the interpreter matters.
2. **Inputs reuse item 1's raw-attribute path.** `Kelvin::ff_gpu_prepare` already copies the guest's attribute bytes
   (every decoded type) into the vertex ring and builds the per-draw layout. The VP shader shares the FF shader's fetch
   code (one GLSL include), so v0-v15 come from the same storage buffer. No 116-byte transformed vertex is built or
   uploaded.
3. **State.** A new `gfx::NvVpDraw`, beside `NvFfDraw`, carries:
   - the program words and start slot, keyed by a 64-bit hash of the loaded program;
   - the 192 constants with a generation, set by a Kelvin dirty bit like the combiner's (#195).
   Both go in dynamic UBO slices of the submit context and are written only when the hash or generation changes. The
   screen-space-to-clip epilogue, the fog factor and the oD/oT varyings match `Kelvin::transform`'s VP branch, so the
   fragment pipelines are unchanged. The pipeline key gets one more vertex-shader variant (VP vs FF vs pre-transformed).
4. **Routing.** Kelvin calls a new `NvRenderer::draw_vp()` when all of these hold:
   - `exec_mode_ == 2` and `r_->gpu_vp()`;
   - the attributes decode in place (the `ff_gpu_prepare` rules);
   - it is not immediate mode and not a traced draw;
   - not two-sided lighting: back colours are chosen per triangle on the CPU, as for FF, so these stay on the CPU.
   Everything else stays on the CPU path, which also remains the CPU reference renderer.
5. **Switches.** `NGB_PGRAPH_GPU_VP=0|1` and `VkNvRenderer::set_gpu_vp()`. Default **off** until the gates pass, then
   on in a one-line PR.

### Gates

- Synthetic: every MAC and ILU op, swizzles, negation, write masks, ARL-indexed constants, paired writes, R12, FINAL
  placement, and a skinned and a lit program. Each runs as a Kelvin stream on the GPU-VP path against the CPU
  transform goldens: max channel delta ≤ 1, as item 1's gate.
- Host: the GPU-vs-CPU-reference image diff (#189) over the gameplay script and the shadow scene, sync and async.
  Deterministic capture is reproducible run to run with GPU VP on, and equal to the CPU path for frames without VP
  draws. VP frames are compared by the image diff, not bit-exact, since GPU float arithmetic is not the CPU's.
- Cost: `RENDER_PHASES transform_ms` for VP draws drops to the attribute copy (target ≤ 0.1 ms/flip on the host in the
  async shadow window); `gpu_ms` rises by ≤ 0.3 ms (E).

### Plan and estimate

Three PRs, about 2 agent-days (E):
- (A) the shader, `NvVpDraw` and synthetic goldens behind the default-off switch;
- (B) Kelvin routing, the constant dirty bit, and the host gates in sync and async;
- (C) the default on, after which async is reconsidered for the game NRO default (ADR 0041).

Gain (E):
- host render thread −0.2 ms/flip in sync and −1.6 ms/flip in async;
- A57 about −2 ms (sync) and −15 ms (async shadow pass) per flip, for about +0.1-0.3 ms of GPU;
- less vertex-ring traffic (raw attributes instead of transformed vertices; `vertex_mb` −30-50 %).

### Implementation status

- **(A) shader and goldens (done).** `src/pgraph/shaders/pgraph_vp.vert` interprets the program per vertex; the raw
  attribute fetch moved to `src/pgraph/shaders/pgraph_attr.glsl`, included by the FF and VP shaders
  (`GL_GOOGLE_include_directive`, so a fourth SPIR-V header `pgraph_vp_vert_spv.h` joins the build scripts). Bindings:
  the program shares binding 7 with the FF state (one 2.7 KB slice), the state block (header, inline attributes, 192
  constants) is a new binding 8; the pipeline key's vertex stage `1 << 29` selects the VP shader. `gfx::NvVpDraw` and
  `NvRenderer::draw_vp()`; Kelvin routes VP draws to it under the rules of point 4 when the renderer's `gpu_vp()` is on
  (`VkNvRenderer::set_gpu_vp()`, default off; nothing else turns it on yet). Numerical choices that keep the GPU equal to
  `vp_run`: C-style `fmin`/`fmax` (a NaN operand gives the other), `mul0` per component, exact `2^floor` and the LOG
  exponent and mantissa from `frexp`, LIT with `y = 0` handled explicitly (`log2(0)` is undefined in GLSL), RSQ of 0 and
  of infinity as on the CPU, RCC's clamp keeping the sign of `-0`.
  Gate: the new stream `nv_vp_ops` (48 tiles: every MAC and ILU op, swizzles, negation, write masks, ARL with in- and
  out-of-range indices, paired MAC/ILU writes including a dropped MAC write to R1, R12 read and write, FINAL placement,
  a program without FINAL at the end of program memory, a start slot other than 0, a skipped constant write, 0 x inf,
  RSQ/RCP/LOG of 0, oD1 with specular on and off, oT0, oFog with linear and exp2 fog, a skinned and a lit program, the
  three vertex sources). Its golden comes from the CPU reference; on Apple M1/MoltenVK every stream drawn with GPU VP is
  within max delta 1 of its golden and **max delta 0** of the same stream drawn from the CPU interpreter's vertices
  (gate: ≤ 1, no pixel over). A mutated shader (DP3 dropping z) fails the gate (max delta 187).
- **(B) wiring (done, #202).** Program hash and constant generation from Kelvin dirty bits (program words; transform
  constants, composite matrix, viewport offset and scale), so the program and state blocks are written once per change
  per submit context; `NGB_PGRAPH_GPU_VP=0|1` (host env, console `ngb-env.txt`) over `VkNvRenderer::kDefaultGpuVp`;
  `RENDER_PHASES ... vp_gpu_draws vp_cpu_verts gpu_ms` and the host summary counters.
- **(C) gates passed, default on (2026-12-18, standing policy).** Host, Apple M1/MoltenVK, `gameplay.txt`, renderer on
  from boot, window 240-320 s (4,796 flips; the same flips with GPU VP on and off), ms per flip (H):

  | pusher | transform_ms off → on | gpu_ms off → on | busy_ms off → on | vertex_mb off → on |
  |---|---|---|---|---|
  | sync | 0.221 → **0.029** | 0.847 → 0.992 (+0.15) | 1.36 → 1.22 | 0.754 → 0.697 |
  | async (shadow pass) | 1.746 → **0.031** | 0.802 → 1.045 (+0.24) | 3.03 → 1.55 | 1.152 → 0.785 |

  With GPU VP on the CPU interpreter runs no vertex in the window (all 175-177 VP draws per flip on the GPU). Both cost
  targets hold (transform ≤ 0.1 ms, GPU ≤ +0.3 ms).
  Image diff (#189, `NGB_PGRAPH_REF_DIFF`) against the CPU reference over 50 flips of the scripted gameplay
  (one every 0.5 s across 240-262 s, the river cave and waterfall included, plus 5 later flips), sync and async: the
  means with GPU VP on equal those with it off on every flip but one (0.264 vs 0.262 of 255); worst flips are the same
  pre-existing ones in both (mean up to 32 of 255 with GPU VP off as well), so GPU VP adds no difference. The async run's frames diff the same
  as sync's in this window: the extra shadow-map draws leave the presented images unchanged here (U, why).
  Deterministic capture (60 s from boot, every second frame, 1,791 frames): GPU VP on twice is bit-identical (1,791 of
  1,791); on vs off, 1,722 frames are identical and 69 (frames with VP draws) differ by at most 1 per channel (mean
  ≤ 0.008).
  `kDefaultGpuVp = true`; `NGB_PGRAPH_GPU_VP=0` brings back the CPU interpreter (host and console). Console: not run
  (U); the A57 transform saving is about 2 ms (sync) and 15 ms (async) per flip by the M1 ratio (E), for the GPU cost
  above scaled to the X1 (U).
