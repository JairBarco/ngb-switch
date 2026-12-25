# deko3d backend: status, plan, gaps (RC12 spec 7.4)

Date: 2026-12-23. Lane D3. Vulkan on NXVK stays the default; deko3d is opt-in and falls back.

Every claim below carries one of three tags:

- **measured-on-console**: seen on a Switch. *Nothing in this document has this tag yet.*
- **measured-on-Mac**: seen on the Mac host (unit tests, the deterministic harness, or a tool run in the
  devkitA64 container). For deko3d this only ever means "compiles", "links" or "the tool accepted it".
- **untested**: written from the deko3d headers and documentation, never executed.

No performance claim is made. deko3d has not drawn a single pixel for this project yet.

## 1. What exists

### 1.1 The seam (PR 1, mergeable on its own)

`src/pgraph/gpu_backend.hpp`: `pgraph::GpuBackend`, an abstract class above `gfx::NvRenderer`.

```text
NV2A methods -> PgraphTap -> Kelvin (state, draw decoding)      backend-independent
                              |  gfx::NvRenderer: clear, draw, draw_ff, draw_vp, read, upload ring
                              v
              RenderSplit (optional record thread)             backend-independent
                              v
                     pgraph::GpuBackend                         the seam
        pipeline cache + prewarm, budgets, counters, per-pass timing, snapshot of the presented frame
              |                                   |
     VkNvRenderer (NXVK / MoltenVK)        sw::DkNvRenderer (deko3d, opt-in)
```

- `gfx::NvRenderer` already carried the draws. What was Vulkan-only was everything around them: `boot::GameFrames`
  cast its renderer to `VkNvRenderer` wherever it needed them. Those calls now go through `GpuBackend`; the Vulkan-specific
  part of a start is the device hand-over (`start_vulkan`), the rest is shared (`attach_gpu`).
- No graphics-API type crosses the seam. Presented frames cross as integers (`GpuFrameHandle`).
- `choose_gpu_backend()` is the one place that reads the switch: `NGB_GFX_BACKEND` unset, empty or `vulkan` is
  Vulkan; `deko3d` is deko3d only when the build has it; anything else is Vulkan with a note for the log.
- Behaviour: unchanged. **measured-on-Mac**: unit tests (pgraph, Vulkan renderer goldens, present, boot), TSan on the
  render split and tap, and the deterministic harness base vs head (results in the PR).

Not behind the seam yet (still Vulkan-only): the presenter (`sw::VkBackend`), the compositor (`VkCompositor`: overlay,
scaling, FSR) and the host harness (`host_frames.cpp` owns a `VkNvRenderer` by value). See 3.2.

### 1.2 The deko3d path (PR 2, draft)

| Piece | State | Tag |
|---|---|---|
| Shader path: our GLSL -> `scripts/glsl_vk_to_dk.py` -> `uam` -> DKSH | All 15 renderer shaders compile with uam 1.1.0 after the rewrite (table in 2.2) | measured-on-Mac (compiles) |
| `scripts/gen-pgraph-dksh.sh`: DKSH as C headers for the build | Runs in the plain devkitA64 image | measured-on-Mac |
| Build: `make ngb-dkprobe NGB_DKSH_DIR=<dir>`; game build with `NGB_DKSH_DIR` adds the backend, `-DNGB_HAVE_DEKO3D=1`, `-ldeko3d` | Both link against libdeko3d 0.5.0 (image `devkitpro/devkita64:20260219`); CI job added | measured-on-Mac (links) |
| `sw::DkNvRenderer` (`src/switch/gfx_dk`): device, queue, memory, shaders, targets, clears, pre-transformed draws with the uber combiner, RGBA8 textures with mips, samplers, render-to-texture, blend / depth / stencil / cull / colour mask / scissor, readback | Compiles, no warnings | **untested** |
| `ngb-dkprobe.nro`: clear, depth clear, a coloured triangle, a textured indexed quad, readback of four pixels, present; writes `PASS`/`FAIL` lines to `sdmc:/switch/ngb-dkprobe.log` | Links (432 KB) | **untested** |
| Game wiring: `NGB_GFX_BACKEND=deko3d` in `ngb-env.txt` opens deko3d first; on failure it is closed and the game starts on NXVK exactly as without the variable (`GFX_BACKEND` diag line). On success the display uses the framebuffer presenter and frames reach it through `read()` | Host test with a fake native backend passes (`native_backend_renders_through_the_interface`); the real path is | host logic measured-on-Mac; on console **untested** |
| Specialised combiners: `scripts/gen-combiner-dksh-pack.py` (one DKSH per recipe constant set), loader and per-draw selection in `DkNvRenderer` | Pack builds from the rc11b list (66 programs, 450 KB); CI test on a synthetic list | builder measured-on-Mac; drawing **untested** |
| Mid-run fallback: a deko3d error sets `fatal()`, `GameFrames` switches to the CPU reference renderer (the existing R-06 path) | Shared code, tested with a fake renderer | host logic measured-on-Mac; deko3d error callback **untested** |

What `DkNvRenderer` does **not** do yet (each is a visible difference from NXVK, so deko3d cannot be the default):

- GPU fixed-function transform and GPU vertex programs (`draw_ff`, `draw_vp`): Kelvin transforms on the CPU for this
  backend. Correct, and every draw path of the title goes through it, but it is the slow path the Vulkan renderer left
  in rc7. The two vertex shaders compile with uam (2.2); the renderer side (raw attribute ring as a storage buffer,
  state blocks) is not written.
- Specialised combiners are selected from a pack (2.3) when one is installed; `tools/ngb install` does not build the
  pack yet, so by default every draw uses the uber combiner (UBO interpreter).
- Shadow-map stages (read as lit), the bump-env twin (stage drawn as a plain lookup), BC textures (Kelvin decodes DXT
  on the CPU), movie frames without the cache, the upload ring.
- Internal resolution scale, MSAA, anisotropy, LOD-bias quality settings (`set_quality` is stored and ignored).
- Zero-copy present, the GPU compositor (overlay, sharp-bilinear and FSR scaling). Present is a CPU readback into the
  framebuffer presenter: one full-frame copy per flip.
- Frames in flight: every flush waits for the queue (`dkQueueWaitIdle`) before the rings are reused.
- Texture eviction is "drop everything over the budget". No target eviction.
- Per-pass GPU timing, pipeline counters for the overlay (they read zero).
- A Lab switch in Settings. The table is full (12 of 12 slots) and a new row changes the menu goldens and all
  languages: its own PR. Today the switch is the `NGB_GFX_BACKEND=deko3d` line in `ngb-env.txt`.

## 2. Shader path

### 2.1 Why not SPIR-V

deko3d takes DKSH: Maxwell (Tegra X1) machine code plus a control block. The only public compiler is devkitPro's
`uam`, a host tool (Mesa's GLSL front end and the nv50 code generator, as of its 1.1.0 build from December 2020). It
takes **GLSL 4.60 with OpenGL semantics**, one stage per invocation. It does not take SPIR-V and it does not run on the
console. Consequences:

- The SPIR-V headers of the Vulkan build and the `VkPipelineCache` blobs (pipelines.bin, the shipped seed) are of no
  use to deko3d. Nothing is shared at the binary level.
- The GLSL sources are shared. `scripts/glsl_vk_to_dk.py` rewrites the Vulkan dialect textually:

  | Vulkan GLSL | uam GLSL |
  |---|---|
  | `#version 450` | `#version 460` |
  | `#include` (GOOGLE directive) | inlined |
  | `layout(set = N, binding = B)` | `layout(binding = B)` |
  | `layout(push_constant) uniform X` | `layout(std140, binding = 15) uniform X` (a small per-draw UBO) |
  | `layout(constant_id = N) const T k = D;` | `const T k = <value>;` (one DKSH per variant) |
  | `gl_VertexIndex`, `gl_InstanceIndex` | `gl_VertexID`, `gl_InstanceID` |

- Clip space needs no rewrite: the device is created with `DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft`
  (Vulkan's convention). Whether front-face winding follows the origin flag the way the Vulkan renderer assumes is
  **untested**; the probe draws with culling off for that reason, and the first culled console frame will tell.

### 2.2 What uam accepts (measured-on-Mac: compiles; not run)

uam 1.1.0 in `devkitpro/devkita64:20260219`, sources at commit of this branch, after the rewrite:

| Shader | DKSH bytes | uam time |
|---|---|---|
| `pgraph.vert` (pre-transformed vertices) | 768 | |
| `pgraph.frag` (uber combiner + texture glue) | 86,528 | 263 ms |
| `pgraph_bump.frag` (bump-env twin) | 99,840 | |
| `pgraph_spec.frag` (specialised combiner, all constants 0) | 1,024 | 33 ms |
| `pgraph_ff.vert` (fixed-function transform; reads the vertex ring as a storage buffer) | 42,752 | |
| `pgraph_vp.vert` (vertex-program interpreter) | 55,808 | 254 ms |
| `overlay.vert` / `overlay.frag` | 768 / 768 | |
| `fsr.vert`, `fsr_easu.frag`, `fsr_rcas.frag` | 768 / 5,120 / 1,792 | |
| `blit_sharp_bilinear.frag`, `fullscreen.vert`, `harness.vert`, `fallback_error.frag` | 1,024 / 768 / 768 / 768 | |

No shader was rejected and uam printed no warning. That is all this table says: "compiles" is not "produces the same
pixels". The uber combiner is a long interpreter (86 KB of Maxwell code from a 2020 code generator); its correctness
and its speed on the console are **untested**. The Vulkan path compiles the same GLSL with Mesa 26's NIR back end
inside NXVK, so the two can differ in both.

**DKSH gate (CI, every PR):** `scripts/dksh_gate.py` compiles every `.vert`/`.frag` in `src/pgraph/shaders` and
`src/gfx/shaders`, the generated `pgraph.frag` / `pgraph_spec.frag` / `pgraph_bump.frag`, the 56 specialised FF
variants plus the unspecialised one, and 120 synthetic combiner constant sets (every stage count, every value of
every field at every constant slot: built from the combiner's encoding, no game data), through the same rewrite and
uam as the build. It fails on any reject or malformed DKSH, and reports GPRs and per-warp scratch per shader
(`dksh-gate-report` artefact of the `switch-nro` job). Local runs add real lists: `--recipes <shipped list>
--recipes <console cache>` (their constant sets and FF vertex keys). `--max-gprs` / `--max-scratch` turn the report
into a budget. `--write-synthetic-recipes` writes the synthetic list that CI feeds to `gen-combiner-dksh-pack.py`.
First run (uam 1.1.0, 193 programs, about 6 s): all compile; max 79 GPRs (`pgraph_ff.vert`). **Per-warp scratch:**
`pgraph.frag` needs 904,704 bytes and `pgraph_bump.frag` 906,240 (`pgraph_vp.vert` 22,528; the specialised combiners
and every other shader 0). deko3d's queue default is 2,048 (`dkQueueMakerDefaults`, 4 x
`DK_PER_WARP_SCRATCH_MEM_ALIGNMENT`), so the backend must size `perWarpScratchMemorySize` from these numbers before
the uber or VP programs run on a console (**untested**: not measured on hardware; the uber shader's local arrays are
the likely source).

Queue scratch (`DkNvRenderer::open()`): deko3d fixes the scratch size when the queue is made and does not check a
program against it, so the backend reads the built-in DKSH headers first (`src/switch/gfx_dk/dksh_info.hpp`) and makes
the queue with the most any of them needs; a combiner-pack program that needs more is not loaded (its draws use the
uber combiner). Since the selector-array rewrite in `glsl_vk_to_dk.py` (#433) the uber combiner needs 7,680 bytes and
the bump twin 9,216, so the maximum is `pgraph_vp.vert`'s 22,528 (its register files). The queue holds per-warp size x
warps per SM x SMs; the backend counts deko3d's allocations and logs the measured size (`GFX_DEKO3D ... scratch_per_warp=
queue_mb= device_mb=`, `DKPROBE open= ... queue_kb= device_kb=`).

### 2.3 Recipes, seeds and prewarm

- A recipe (`recipes.bin`, the shipped `shader-recipes.bin`) is a pipeline key plus the specialisation constants of
  one combiner configuration. It is backend-independent data and stays the Vulkan backend's input unchanged.
- deko3d has **no pipeline objects**. Blend, depth/stencil, raster and vertex layout are command-buffer state. There is
  nothing to create at run time, so there is no pipeline-compile hitch, no prewarm phase and no "Preparing shaders"
  screen on this backend: `begin_prewarm_phase()` returns 0. (**untested** in the sense that matters: whether state
  changes and shader binds are cheap enough on the console is exactly what a console run has to show.)
- deko3d has **no specialisation constants and no run-time compiler**. A specialised combiner is a separate DKSH built
  with uam on the build machine: `scripts/gen-combiner-dksh-pack.py <dksh-dir> <recipes.bin> -o combiner-pack-dk.bin`.
  **measured-on-Mac** (uam in the container, the rc11b shipped list): the list's 442 records hold **66 distinct
  combiner constant sets**; all 66 compile; DKSH sizes 1.3 KB to 18 KB (median 5.6 KB), 450 KB for the pack; 3.2 s of
  uam in total. So the pack is cheap to build with the package and small to ship. Whether the 66 programs draw
  correctly, and what they save over the uber combiner, is **untested**.
- The backend loads the pack from `<root>/cache/combiner-pack-dk.bin` (or `romfs:/ngb/`), keyed by the hash of the
  specialised combiner's source the build was made from; a pack with another key is ignored. Per draw it looks the
  configuration up (the same 138 constants the Vulkan path uses as specialisation constants) and binds that program,
  else the uber combiner. `GFX_BACKEND ... combiner_programs=N` in the diag log says how many loaded. **untested**.
- A combination the recipe list does not have cannot be compiled on the console. It draws with the uber combiner for
  the whole session (the Vulkan backend builds it in the background). So on deko3d the recipe list is a **coverage**
  list, not a warm-up hint: a missed recipe costs frame time, never correctness.
- Cache format and version key: the pack has its own format ("NGBD" v1) and key; it shares nothing with
  `pipelines.bin`. The uam version is not in the key yet (one pinned image builds both sides today).
- The pipeline-cache seed (`pipeline-seed.bin`) is Vulkan-only and ignored by this backend (`pipeline_seed_status()`
  is "none").

## 3. Plan

Order matters: each step is useless until the one before it has run on a console.

### 3.1 First console evidence (blocks everything else)

1. Run `ngb-dkprobe.nro` (CI artefact `ngb-dkprobe-nro`, or `make ngb-dkprobe`). Send back
   `sdmc:/switch/ngb-dkprobe.log`. `result=PASS` means: device, memory, DKSH load, clears, the uber combiner, a texture
   upload, an indexed draw, readback and swapchain present all work. Any `FAIL` line names the stage.
2. Then the game with `NGB_GFX_BACKEND=deko3d`: expect it to be **slow** (CPU transform, readback present, a wait per
   flush). The only question at this step is whether the picture is right. `GFX_BACKEND` and `RENDERER` in the diag
   log say which backend ran and why.

### 3.2 To feature parity (the bulk of the work)

| Step | Work | Estimate |
|---|---|---|
| a | Fix what 3.1 finds (winding, clear scissor semantics, descriptor invalidation, image layout flags) | 1-3 days, console round trips |
| b | Presenter + compositor on deko3d: swapchain, overlay, scaling, FSR passes, zero-copy `snapshot_frame`. Needs a second seam (`present::Backend` exists; the compositor is Vulkan-typed today) | 4-6 days |
| c | Frames in flight: per-frame command memory and rings, fences instead of `dkQueueWaitIdle`, deferred destruction | 2-3 days |
| d | `draw_ff` / `draw_vp` on the GPU, the upload ring, index generation | 3-5 days |
| e | Shadow maps (depth image as texture), bump twin, BC textures, movie frames | 3-4 days |
| f | Quality: scale, MSAA + resolve, anisotropy, dynamic resolution hooks | 2-3 days |
| g | Specialised combiner pack: built by `ngb install` and placed in the package (builder, key, loading and selection exist, untested) | 1-2 days |
| h | Target and texture eviction within the memory budget, counters, GPU pass timing, overlay lines | 2-3 days |
| i | Lab switch, docs, the same acceptance routes as NXVK, A/B on the console | 2-3 days |

Total: about 20-32 working days, with a console in the loop for a, b and i at least. Without console turnarounds the
calendar time is unknown. This is the honest size of "deko3d at parity"; the first slice in PR 2 is a small part of it and has
not run.

### 3.3 The decision (spec 7.4 step 8)

deko3d becomes the default only when it is complete, matches NXVK's pictures on the acceptance routes, and console
telemetry shows a material gain. None of the three holds today. A plausible outcome is that it never does: NXVK's
remaining cost on the console is reported as GPU-bound in combat (11-14 ms GPU at 614 MHz), which a different API does
not change; deko3d can only help the CPU-side submission cost and compile hitches.

### 3.4 Cost of carrying it

**measured-on-Mac** (devkitA64 container, game NRO on the synthetic lift, `NGB_LTO=0`): 2,996,094 bytes without the
backend, 3,164,030 with it: **+167,936 bytes**, of which 87,296 are the two embedded DKSH programs. The real game NRO
is an order of magnitude larger, so the relative cost there is smaller; not measured on the real lift. At run time
nothing of the backend executes unless `NGB_GFX_BACKEND=deko3d` is set: one `getenv` at start.

## 4. Risks and open questions

- **No way to run it here.** There is no emulator on this Mac and no console in the loop. Every runtime statement about
  the backend is untested. An emulator run would be weaker evidence than a console but far better than none.
- **NXVK and deko3d in one process.** The design never has both open: deko3d is opened first and alone, NXVK only after
  deko3d is closed. Whether `dkDeviceDestroy` leaves the GPU channel in a state NXVK then opens cleanly is **untested**;
  if it does not, the fallback after a failed deko3d open would have to be a relaunch.
- **Framebuffer presenter next to a deko3d device.** The first slice presents through libnx's framebuffer while deko3d
  renders offscreen. Expected to work (separate layers of the display stack), **untested**.
- **uam is old.** 2020 Mesa code generator, no updates. A miscompile in the 86 KB uber combiner would be ours to work
  around in GLSL; there is no second compiler.
- **Memory.** Images come from 32 MiB blocks; the code block is 4 MiB (uber shaders plus the pack). The memory
  budget plan (`mem_budget.hpp`) does not know this backend yet.
- **Licence.** deko3d is linked statically into builds made with `NGB_DEKO3D=1`. Its `LICENSE` is the zlib licence
  (read 2026-12-23 at upstream commit 373bfd43d8b2; GitHub reports Zlib): free use and redistribution, no notice
  required in a binary. Working assumption, not legal advice (`docs/ATTRIBUTION.md`). uam (ISC, with Mesa code) is a
  build tool and is not shipped.

## 5. How to build and switch

```sh
# in the devkitpro/devkita64 image (uam, libdeko3d, python3 are there)
sh scripts/gen-pgraph-dksh.sh "$PWD/build-dksh" "$PWD"
make ngb-dkprobe NGB_DKSH_DIR=build-dksh                 # ngb-dkprobe.nro
make ngb-dkreplay NGB_DKSH_DIR=build-dksh                # ngb-dkreplay.nro: <root>/captures/*.ngbcap on deko3d
make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_DKSH_DIR=build-dksh [NGB_VULKAN=1 NGB_SPV_DIR=<spv>]
```

`ngb-dkreplay` (Phase 0 P5, compile-only until a console visit) replays every `<root>/captures/*.ngbcap` through
DkNvRenderer and judges the first flip against `<capture>.ngbcap.ref.pam` (as the harness writes it) or `<capture>.ref.pam` beside it by the rule the Mac's `ngb-dk-replay` uses
(`src/gfx/capture_check.hpp`); `DKREPLAY` lines go to `<root>/logs/dkreplay.log`. Captures hold game data: they never
leave the SD card.

On the console: add `NGB_GFX_BACKEND=deko3d` to `<root>/ngb-env.txt`. Remove the line to go back. A build without
`NGB_DKSH_DIR` ignores the line and logs `GFX_BACKEND ... note="deko3d not built in: using vulkan"`.

**Build flag: `NGB_DEKO3D=1`.** Release builds (RC12 onward) set it, so the released NRO carries the backend; the
renderer in use is still NXVK unless `ngb-env.txt` says otherwise. CI compiles this configuration on every PR that
touches the renderer (`nxvk.yml`, "Release configuration").

`tools/ngb install` builds the backend in only when asked: `NGB_DEKO3D=1 tools/ngb install ...` generates the DKSH
headers in the toolchain image and passes `NGB_DKSH_DIR` (the manifest records `"deko3d": true`). If that step fails the
package is built without the backend and says so. Without `NGB_DEKO3D=1` the build is what it was. With the backend
built in and shader recipes shipped, `ngb install` also builds the specialised-combiner pack from those recipes
(`tools/ngbtool/dkpack.py`: `scripts/gen-combiner-dksh-pack.py` with uam on the host, or in the toolchain's Docker image, inputs staged under `$HOME/.cache/ngb/dkpack` because Docker cannot mount temp folders)
and places it as `cache/combiner-pack-dk.bin`, where the game loads it; without uam or recipes it logs one line and the
backend draws every combiner with the uber shader. The pack is game-derived: package only, never committed.

Proving the fallback on a console: with the backend built in, `NGB_GFX_BACKEND=deko3d` plus `NGB_GFX_DEKO3D_FAIL=1`
fails the deko3d open on purpose (it is never called); the game must start on NXVK and log
`GFX_BACKEND requested=deko3d open=fail error="forced by NGB_GFX_DEKO3D_FAIL" fallback=vulkan active=vulkan`. The same
function is covered on the host (`tests/pgraph/test_gpu_backend.cpp`).
