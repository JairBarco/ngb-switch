# ADR 0003: Renderer backend on Switch: keep ngbrecomp's Vulkan renderer on NVK now; deko3d only if measurements justify it

- Status: **Accepted** 2026-12-15 (founder, chat; ADR3-R1 and R3 are legal working assumptions, lawyer review still owed, uam is not cleared to link; ADR3-R4 is blocked on hardware)
- Date: 2026-12-15
- Deciders: founder accepts. Proposed by `gpu-renderer-engineer` (renderer-design task).
- Consulted: `perf-engineer`, `switch-platform-engineer`, `build-ci-engineer`, `legal-steward` (licence and game-data review)
- Related: ADR 0001 (base strategy: pinned upstream fetched at build time), ADR 0004 (performance gates),
  [RENDERER.md](../architecture/RENDERER.md), [SETTINGS_GFX_MATRIX.md](../architecture/SETTINGS_GFX_MATRIX.md)
- **All performance numbers in this ADR are estimates or other projects' own measurements. None of them were measured by us.**

## Context

1. **The renderer exists and runs NG Black on Switch.**
   - ngbrecomp hooks the XDK's D3D8 calls and draws with Vulkan. Vertex programs, register combiners and fixed function are turned into HLSL, then compiled to SPIR-V with glslang at run time (RENDERER.md §3).
   - ngbrecomp-nx runs that renderer on Horizon through NXVK (NVK) at pin `c3abea1e`. The fork's own measurements at 1785/921.6 MHz: about 55 fps in the attract demo with about 460 draws per frame and 6.2 ms of GPU.
   - At stock 1020/307.2 MHz the fork measured a 17.3 ms render thread and 4.1 ms of GPU in the opening (`ngbnx:docs/performance/switch-opening-120.md:113`).
   - **The limit is the CPU, not the GPU.**
2. **Vulkan on Horizon is an out-of-tree, patched Mesa.**
   - Pipeline creation costs about 50-60 ms per pipeline when cold (nfsmw: 59 ms; PR #27: 49 ms average over 151 pipelines).
   - NAK has had silent miscompiles on SM50. The `FADD32I` instruction dropped `.SAT`, which turned nfsmw's sea black.
   - There is no FP16 and no ZCULL unless the driver is patched.
   - One queue; only FIFO or IMMEDIATE present.
   - Sources: `nfs:docs/mesa.md`, `nfs:docs/platform-notes.md`.
3. **deko3d** ([devkitPro/deko3d](https://github.com/devkitPro/deko3d), Zlib) is the low-level homebrew API.
   - No pipeline objects; native ZCULL, tiled cache and compressed render targets; much lower CPU per call (its README).
   - Its compiler, uam, is "a PC tool". nfsmw's deko3d branch nevertheless ran uam **on the console** on one worker thread (`app/src/nfsmw_dk_compilador.h`, branch `deko3d-implementation`).
   - nfsmw's PR #27, at stock handheld clocks, same race:

     | Metric | deko3d | NVK |
     |---|---|---|
     | Pipelines created by the render thread | 0 | 151 |
     | Frames ≥ 100 ms per minute | 1.0 | 4.5 |
     | Worst frame | 834 ms | 2,533 ms |
     | Average fps | 27.7 | 26.2 |
     | Average fps, second pair (NVK cache warm) | 32.3 | 29.2 |

   - Per-draw CPU cost was **only at parity** (8-14 µs vs 9-21 µs).
   - GPU time at 720p was **worse** (22.6-29.5 ms vs 19-24 ms).
   - **The deko3d renderer was never merged into nfsmw-nx's `main`**: PR #27's base was a side branch (checked with `gh api`, 2026-12-15).
4. **NVN** is Nintendo's official API. It is under NDA and is not usable in open-source homebrew.
5. **Shaders come from the game.** Whatever backend we use, specialized shaders, pipeline caches and recipe lists are game-derived. They must be built on the player's machine or console and never shipped (AGENTS.md). Upstream ships seeds (`d3d-seed.bin`, `romfs:/.ngb-spirv`); we cannot.
6. **ADR 0001** makes the ngbrecomp renderer a pinned upstream fetched at build time, plus clean patches in our tree. Our own code lives in our layer.

## Options considered

### A. Keep ngbrecomp's Vulkan renderer on NVK (pinned upstream plus clean patches) — **recommended now**

How:
- Use the upstream `src/d3d/gpu/*` and `src/d3d/vk/*` as fetched (ADR 0001).
- Our Switch patches:
  - presenter and pacer;
  - docked/handheld output and presets;
  - cache paths under `sdmc:/switch/ngb-switch/cache/<epoch>/`, with validated headers;
  - prewarm without shipped seeds;
  - a hybrid uber-shader fallback, as a later patch;
  - `MESA_SHADER_CACHE_DISABLE` measured against the cache patch;
  - telemetry.
- Driver: start at ngbrecomp-nx's NXVK pin (known to run NG Black). Port nfsmw-nx's MIT Mesa fixes that matter for correctness and speed: NAK `FADD32I.SAT`, ZCULL enable, latency 200, if-flatten 8, uncached CPU-write memory. Evaluate mesa-switch plus nfsmw's patch as the alternative driver.

Pros:
- It works today on Switch.
- Shader translation for NG Black is already debugged across the game. Its bug list ([#83](https://github.com/gamboozino/ngbrecomp/issues/83) and the others) is small.
- Upstream fixes arrive with a SHA bump.
- Runtime HLSL → SPIR-V compiling fits the "built from the player's game, on the console" rule.
- glslang (BSD-3) and Mesa (MIT) are licence-compatible.

Cons:
- 50-60 ms pipeline stalls on every new state. Prewarm hides them only after a first play, because we cannot ship seeds. The first play-through will stutter unless we add the uber fallback (RENDERER.md §6.3).
- We carry a patched Mesa: a large Rust/C build with NAK miscompile risk on SM50.
- NVK's CPU per draw is higher than deko3d's could be. With about 460 draws per frame that is roughly 4-10 ms of the render thread (estimate from nfsmw's 9-21 µs per draw).
- About 40 % larger NRO (nfsmw: 63.0 vs 39.9 MB).

### B. New deko3d backend behind an RHI seam (ours, clean-room), sharing the translator

How:
- Factor a narrow backend interface (RENDERER.md §4).
- Move shader emission from HLSL to GLSL 4.50 with explicit bindings: the one source uam and glslang both accept.
- Run uam on the console in a worker thread (nfsmw-dk precedent), with a DKSH disk cache.
- Write a `DkBackend` for state, memory blocks, command buffers, presentation via `dkSwapchain`/NWindow, and queries.

Pros:
- No pipeline objects, so no pipeline-creation stalls; a shader miss costs only a uam compile on the worker.
- Lower CPU overhead and a smaller NRO.
- Native ZCULL and compression without carrying a Mesa patch set.

Cons:
- Large clean-room work. Our estimate: 3-5 person-months for parity, plus GLSL emitter changes that diverge from upstream's HLSL, which makes every upstream renderer fix a manual port.
- uam is based on Mesa 19 and is not reentrant (8 MB stack, one thread). Run-time use is **unsupported by devkitPro**. Its licence is per-file Mesa/nouveau (GitHub: NOASSERTION), so it needs `legal-steward` review before it is linked into a GPL NRO.
- nfsmw's own A/B showed **worse GPU time** at 720p and only CPU-per-draw parity.
- A second backend doubles test burden: the harness must run both (RENDERER.md §16).

### C. NVN

- Proprietary, NDA SDK.
- **Rejected:** it cannot be used or redistributed in a GPL open-source project.

### D. OpenGL via switch-mesa (as mkda-nx and defjam-sw do)

- Proven for simpler Xbox titles.
- Highest CPU overhead per call (deko3d README).
- ngbrecomp's renderer is Vulkan-only, so this would be a full rewrite.
- **Rejected.**

### E. Our own Vulkan renderer from scratch

- No benefit over A at the cost of B.
- **Rejected.**

## Decision (proposed)

1. **Adopt A now.** The Switch renderer is ngbrecomp's Vulkan renderer on NVK: pinned upstream, our Switch patches, our presenter, caches and settings. Start at the NXVK pin and import nfsmw-nx's correctness fixes first.
2. **Keep an RHI seam in our code.** Our presenter, caches, telemetry and harness talk to a small backend interface, so that B stays possible without rewriting them.
3. **Run the measurement plan below.** Adopt B only if its gates pass. Until then deko3d is a **spike, limited to the synthetic test harness**, with no game integration.
4. **Fix shader stutter on A first**, with the hybrid uber-shader fallback and our own prewarm. That removes deko3d's main advantage (no stalls) if it works. It is the cheaper experiment.

## Measurement plan

All runs at **stock clocks, read back after setting**:

| Mode | CPU | GPU | Memory |
|---|---|---|---|
| Handheld A | 1020 | 307.2 | 1331.2 |
| Handheld B (official mode) | 1020 | 460.8 | 1331.2 |
| Docked | 1020 | 768 | 1600 |

Use Mariko, plus Erista where one is available. Overclocked numbers are reported separately and never decide anything. This is consistent with ADR 0004.

**Phase M0: harness only, no game. Can start as soon as the harness exists.**
- Inputs: RENDERER.md §16 traces S04, S08, S13, S14, S15, S16, plus a **draw-overhead microbench**:
  - 500 / 1,000 / 2,000 draws per frame;
  - state changes every 1 / 4 / 16 draws;
  - 1-4 textures per draw;
  - UBO deltas per draw.
- Backends:
  1. `VkBackend` on NXVK pin.
  2. `VkBackend` on mesa-switch + nfsmw patch.
  3. A minimal `DkBackend` spike, covering only what the traces need. Estimate 3-5 weeks.
- Metrics:
  - render-thread CPU µs per draw: mean and P95, sampled 1 in 8;
  - submits per frame;
  - GPU ms per frame and per pass (timestamps; NVK tick 1.627 ns);
  - GPU idle gap between submits;
  - frame-time histogram, counting frames over 16.7, 33.3, 50 and 100 ms;
  - shader/pipeline miss cost (cold and warm) and time to first image of a new state;
  - NRO size, RSS and GPU memory budget.
- Sampling: 5 runs × 3,000 frames per configuration; report the median of the runs with min and max.

**Phase M1: game, local, once the founder has the dump.**
- Same metrics at fixed replay points: opening, the attract demo, a heavy combat area, water, a menu.
- A cold-cache first-play session of 10 minutes on each backend.
- All logs stay local; only numbers are published.

**Gates for adopting B (deko3d)**. All must hold in M1, handheld A and docked:
1. Render-thread CPU per frame at least **25 % lower** than A's best driver, at equal draws. That is the bottleneck, and parity is not worth a second backend.
2. GPU ms per frame **no worse than +10 %** at the default preset.
3. Cold first-play stutter (frames ≥ 100 ms per minute) **at least 50 % lower than A with the hybrid fallback**, not A without it.
4. Harness parity: all S-scenes within the same tolerances as `VkBackend`.
5. `legal-steward` clears linking uam into the NRO.

If gate 3 fails only because A's hybrid fallback already removed the stutter, B is **not** adopted.

**Gates for choosing the NVK driver** (NXVK vs mesa-switch + patch): lower render-thread CPU per draw at equal correctness on S04 (combiner matrix, which also catches NAK miscompiles) and S15.

## Consequences

- **Good:** the fastest path to a correct picture; upstream fixes keep flowing; licence-clean (Mesa MIT, glslang BSD-3, deko3d Zlib for the spike).
- **Bad:** we maintain a patched Mesa; first-play stutter remains until the hybrid fallback lands; the NRO is larger.
- **Follow-ups**, in order:
  1. Harness skeleton and lavapipe CI (`test-author` + `build-ci-engineer`).
  2. Driver pin with nfsmw NAK/ZCULL fixes and a correctness run on S04.
  3. Switch presenter and pacer, plus docked/handheld output.
  4. Cache layout and prewarm without seeds.
  5. Hybrid uber fallback.
  6. M0 measurements.
  7. deko3d spike, only after 1-6.
- **Becomes harder:** moving to GLSL emission (needed for B) diverges from upstream's HLSL generator. Do it only if B passes its gates.

**Open questions** (to add to `docs/OPEN_QUESTIONS.md`; agents record, the founder decides):

| ID | Question | Default proposed |
|---|---|---|
| R1 | May uam (Mesa/nouveau-derived, per-file licences) be linked into our GPL NRO? | Only after `legal-steward` review; the spike may use it locally |
| R2 | Must the NXVK/mesa-switch build be reproducible in our CI, or may we pin a prebuilt from a third party? | Build from source in CI; never commit binaries |
| R3 | May a per-edition descriptor with game addresses (aspect constants, hook points) be committed? | No; generate it locally from the player's XBE |
| R4 | Ask for the 460.8 MHz handheld GPU mode by default? | Yes: an official mode, not an overclock |
