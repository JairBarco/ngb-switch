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
- Not covered yet (counted as unimplemented when used): depth/stencil testing, alpha test, fog, lighting and texgen in
  fixed function, texture shader modes other than none/2D projection/pass-through, cube and 3D textures, palettes,
  anti-aliased surface scaling, swizzled render targets and surface readback into guest memory.
