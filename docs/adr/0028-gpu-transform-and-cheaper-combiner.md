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
