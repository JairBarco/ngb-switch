---
name: nv2a-to-vulkan
description: "Method for translating Xbox NV2A rendering to Vulkan on Switch: push-buffer and method decoding, register-combiner and vertex-program translation, render targets, textures, shader caching, resolution scaling. Use for 'NV2A', 'register combiners', 'push buffer', 'vertex shader translation', 'Vulkan renderer', 'NVK', 'shader cache', 'render scale'."
---
# nv2a-to-vulkan

Owner: `gpu-renderer-engineer` (opus). Backend choice (Vulkan via Mesa NVK, deko3d, or OpenGL) is an ADR decision; check `docs/adr/` first.

## Precedents (read-only; copy nothing without a licence record)
- xboxrecomp: NV2A push-buffer executor and D3D8 layers. https://github.com/sp00nznet/xboxrecomp
- ngbrecomp and its Switch fork use xemu's NV2A model for fences/vblanks/flips plus a Vulkan renderer on NXVK. https://github.com/aniikiki/ngbrecomp-nx/blob/nx/docs/TECHNICAL.md
- nfsmw-nx: native renderer on NVK via patched Mesa, replacing a 1-3 fps emulated GPU; draw-path cost matters. https://github.com/StevensND/nfsmw-nx/blob/main/docs/performance-history.md and mesa.md
- NV2A is a GeForce 3 variant: fixed-function register combiners plus programmable vertex shaders. https://en.wikipedia.org/wiki/Xbox_technical_specifications

## Method
1. Decide layer: high-level (replace D3D8 calls) vs low-level (decode push buffer). Record in an ADR.
2. Build a command decoder that logs methods from a synthetic stream; test with hand-made buffers.
3. Translate vertex programs to SPIR-V or GLSL; translate register-combiner state to generated fragment shaders (cache by state hash).
4. Render at an internal scale set by settings; present at display resolution (`settings-system`).
5. Add a shader cache keyed by state; the cache is a runtime artifact in a git-ignored dir, never committed.
6. Validate Vulkan features on hardware before relying on them (dynamic rendering, synchronization2, push descriptors were probed by the Switch fork: https://github.com/aniikiki/ngbrecomp-nx/blob/nx/docs/switch-validation.md). Unverified for this repo.

## Pitfalls
- Shader compile stutter: precompile or async compile; measure with `switch-perf-profiling`.
- Fixed-function state explosion: normalise state before hashing.
- Depth/stencil and Z-buffer format differences; render-target to texture feedback.
- Resolution scaling breaking screen-space effects; make effects scale-aware.
- Driver bugs on Horizon Mesa builds: keep a small regression scene test that runs on hardware only (mark as such).
- Never commit captured frames, shaders or textures from the game.

Links: `xbox-hardware-and-xbe`, `settings-system`, `switch-perf-profiling`, `legal-guardrails`.
