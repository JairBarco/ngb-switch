# rc12: fewer pipelines by moving state out of the pipeline key

Status: design note for rc12 (supervisor decision 2026-12-21, R4 remainder). Nothing here is in rc11.

## Why

rc11 never draws with a wrong pipeline: a draw whose specialised pipeline is not built uses its uber twin, and a draw
whose twin is not built waits (2D, up to 400 ms) or is skipped. After GFX-RC11-2 (urgent compile lane, twins queued at
load, promotion on demand) the skips that remain are twins no recipe list names: each is a compile on demand (0.3 to
2.7 s on the console) with nothing exact to draw with meanwhile. A nearest-state fallback was rejected (it changes the
image). The remaining lever is to have fewer distinct pipelines, so that fewer of them are new.

Harness, console compile model (500 ms mean, 2.7 s cap), 420 s:

| case | skipped draws | draw waits |
|---|---|---|
| recipe list covers the route | 4 | 1.0 s |
| route with states the list lacks | 674 | 10.5 s |
| no list at all | 6483 | 20.5 s |

## Where the keys go

The pipeline key (`VkNvRenderer::PipeKey`) is: blend enable, source and destination factor, equation, colour mask, a
64-bit depth/stencil/raster word, zeta format class, sample count, vertex stage, combiner id. An uber twin is the key
with combiner id 0. Most of the variety is in the depth/stencil/raster word:

| bits | state |
|---|---|
| 0-4 | depth test, depth write, depth function |
| 5-8 | stencil test, stencil function |
| 9-16, 17-24, 25-32 | stencil reference, read mask, write mask |
| 33-41 | stencil fail / depth-fail / pass operations |
| 42-45 | cull enable, front, back, front face |
| 46 | depth bias (already dynamic; the bit only enables it) |
| 47 | bump twin fragment shader |

Counted on the rc11 shipped list (312 recipes, counts only):

| pipeline state baked | specialised pipelines | uber twins |
|---|---|---|
| all of it (rc11) | 312 | 142 |
| stencil reference and masks dynamic | 274 | 116 |
| the above plus extended dynamic state 1 | 177 | 56 |

## Proposal

Two steps, each behind its own switch until a console run confirms it.

1. **Stencil reference, compare mask and write mask as dynamic state.** These are dynamic state in core Vulkan 1.0
   (`VK_DYNAMIC_STATE_STENCIL_REFERENCE`, `_COMPARE_MASK`, `_WRITE_MASK`): no extension, no driver question. The key
   drops bits 9-32; `draw_internal` sets the three values per draw when the stencil test is on (cached against the
   previous draw, as the depth bias is). Expected: 12 % fewer specialised pipelines, 18 % fewer twins.
2. **Extended dynamic state 1 where the driver has it.** `NGB_PGRAPH_DYNSTATE=1` exists since #312 (off): depth test,
   write and function, stencil test and operations, cull mode and front face become dynamic, and the key keeps only
   `kDynKeep`. The boot probe of #311 (`VK_FEATURES`) says whether the console driver exposes it. Expected with step 1:
   43 % fewer specialised pipelines, 61 % fewer twins. Without the extension step 1 still applies.

Not proposed: blend state or colour mask as dynamic (extended dynamic state 3; not assumed on the console), and vertex
stage or sample count (they select shaders and render passes).

## What changes for the caches

- **Fragment and vertex SPIR-V: unchanged.** Only pipeline state moves. The pin test
  (`tools/tests/test_pgraph_frag_pinned.py`) stays as it is.
- **Recipe lists stay valid.** A recipe names the full state it was drawn with. The renderer already masks the
  depth/stencil/raster word when it turns a recipe into a key (`release_prewarm`, `request_twins`); step 1 adds bits
  9-32 to that mask. Several recipes then map to one key: the first builds it, the rest are already requested.
  No format change, no version bump; an rc11 build reading an rc12 list sees ordinary recipes.
- **The pipeline seed is invalidated.** The seed is the console driver's pipeline cache, keyed by the whole pipeline
  description. Every pipeline changes (its dynamic-state list differs), so the rc11 seed gives no hits. It can only be
  regenerated on a console:
  1. build rc12 with the step(s) on, the shipped recipe list and no seed;
  2. on the console, first launch: let the prewarm screen finish (it builds every listed pipeline at the preset's
     sample count), then stay in the menu until `prewarm_left=0` for the other sample count;
  3. quit from the HOME menu (the cache is saved on the worker), copy `pipelines/<epoch>/pipelines.bin` from the
     SD card;
  4. pass the copy to the build as `--pipeline-seed` (the build checks it, `ngbtool.recipes.check_seed`) with the same list.
  Until that run exists an rc12 build must ship without a seed (first launch pays the full prewarm: about 0.5 s per
  pipeline over three threads, so fewer pipelines also shorten it).
- **Cache epoch.** The epoch directory is keyed by the shaders' SPIR-V and the recipe format, neither of which changes,
  so an rc11 cache directory on a card would be reused and filled with entries that never hit. The epoch name must
  take a "key layout" number so rc12 starts a clean directory.

## Risks and how to check them

- Dynamic state is set per draw. The draw cache must treat the dynamic values like the depth bias (compare with the
  previous draw, set only on change); the render-thread cost is measured with the frame log before and after.
- Driver behaviour with extended dynamic state on the console is unknown: step 2 stays opt-in until a console run
  with `NGB_PGRAPH_DYNSTATE=1` shows identical frames and no validation or device-loss reports.
- Identity gate for each step: flag off against on, 0 of 840 frames differing on the two harness routes, and the
  synthetic scenes on lavapipe in CI (stencil scenes included).
- Pipeline counts: the PIPELINES line (`stage_pipelines`, `uber_built`, `built`) before and after on the same route;
  the harness run with the compile model repeated for the three cases in the table above.

## Order of work

1. Step 1 behind `NGB_PGRAPH_DYNSTENCIL` (off), tests, identity gate, counts.
2. Epoch key layout number.
3. Console run A: rc12 build, step 1 on, no seed: frames, `HITCHES`, prewarm time, new seed copied back.
4. Console run B: the same with `NGB_PGRAPH_DYNSTATE=1` if `VK_FEATURES` reports the extension.
5. Supervisor decides the defaults from runs A and B; the seed shipped is the one recorded with those defaults.
