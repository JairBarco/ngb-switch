# deko3d on Vulkan: the host stand-in (RC13 deko3d Phase 0, P1)

Status 2026-12-24: shim core, the synthetic-scene test, the harness (`tools/host-boot --renderer dk-shim`) and the
first game-route diffs (below). Frame diff: `scripts/frame_diff.py`.

## What it is

`src/pgraph/dkshim/` is a host-only stand-in for the part of deko3d's C API that `src/switch/gfx_dk/dk_renderer.cpp`
uses (about 70 calls), implemented on Vulkan 1.3 (MoltenVK on the Mac, Mesa lavapipe in CI). The console's
`DkNvRenderer` compiles against it **unchanged** and runs its own logic on the Mac: state translation, command
recording, descriptor sets, the data ring and its GPU-address arithmetic, flushes and fences, texture and target
lifetime, render-to-texture, readback, the combiner pack.

- `deko3d.h`: the API subset with deko3d 0.5.0's names, signatures and default values (docs/ATTRIBUTION.md). Struct
  layouts are the shim's own; nothing is binary compatible. `#error` on `__SWITCH__`.
- `dkshim.cpp`: the implementation. `dkshim.hpp`: program registry, stand-in DKSH, loader, counters.
- `spirv_reflect.hpp`: bindings and push constants read from the SPIR-V (no hand-kept binding tables).
- `pgraph_programs.cpp`: the NV2A renderer's programs (renderer glue; the shim itself knows no renderer).
- `scripts/gen-dkshim-dksh.py`: the stand-in versions of the DKSH headers `scripts/gen-pgraph-dksh.sh` writes for the
  console (`pgraph_vert_dksh.h`, `pgraph_frag_dksh.h`, `pgraph_spec_key.h`, same source key).

Shaders: DKSH is Maxwell code and cannot run off the console. A stand-in DKSH has deko3d's file header, a program
name in the control section and the specialisation constants in the code section; `dkShaderInitialize` reads the
name from the control section and the constants from the code memory block (so a wrong copy into code memory is
caught), and the draw binds the SPIR-V registered under that name, built from the **same GLSL** the console's DKSH is
built from. A real uam DKSH is refused with an error.

Never in a release: no Switch Makefile names `src/pgraph/dkshim`; the header refuses `__SWITCH__`. The build target is
`make -C src/pgraph dk-shim` (and `make -C src/pgraph test`, which runs it when Vulkan and glslang exist).

## What it checks

Each is a report through the device's `cbDebug` (as deko3d reports errors), so `DkNvRenderer` goes fatal exactly as it
would on a console, or a counter in `dkshim::stats()`:

- GPU addresses: every vertex, index, uniform, storage, copy and descriptor address is resolved to a live memory
  block and bounds-checked (blocks sit in separate GPU ranges with gaps).
- Lifetime: an image whose image-block bytes were reused by a newer image, or whose block was destroyed, is dead;
  using it is an error. Destroying a block a submitted, unfinished list references is an error.
- Command lists: submitting a list after `dkCmdBufClear` is an error.
- Descriptors are memory: read when the draw executes, through a modelled descriptor cache that only a
  `DkInvalidateFlags_Descriptors` barrier drops. A descriptor changed after the cache read it, with no barrier, is a
  `descriptor_hazard` (and the draw sees the stale one, as the GPU would).
- `hazards`: a draw samples an image that a draw, clear or blit of the same submit wrote after the last barrier with
  `DkInvalidateFlags_Image`.
- `uninit_descriptors`: texture handles naming a descriptor nothing wrote (legal; harmless while the shader does not
  sample it; the shim binds a 1x1 image there).
- GPU state persists from one command list to the next on the queue, as on the hardware.
- Alignment rules deko3d documents (uniform buffers 256, shader code 256, descriptor sets 32, memory blocks 4096).
- `NGB_DKSHIM_VALIDATION=1`: Vulkan validation layers on; their errors are stand-in errors (macOS:
  `DYLD_LIBRARY_PATH=$(brew --prefix vulkan-validationlayers)/lib`).

## Limits (what a pass does NOT say)

A pass means "the backend's logic is right on Vulkan", never "right on a console".

- No DKSH runs: uam/Maxwell miscompiles, register pressure, local-memory (scratch) needs are invisible here. The DKSH
  gate (`scripts/dksh_gate.py`) and console visits cover those.
- No real driver: deko3d's own validation, its command-memory accounting (the shim reports a rough
  `cmd_bytes_peak` only), queue scratch memory, zcull, compression, tiling and image sizes (the shim's
  `dkImageLayoutGetSize` is tightly packed mips, not Maxwell block-linear), memory limits.
- The shim interprets semantics deko3d leaves to the hardware: clip conventions (only
  `DepthZeroToOne | OriginUpperLeft`, Vulkan's), front-face winding (taken literally as Vulkan's), clears honour the
  scissor, transfers (copies, blits) are ordered with full barriers (deko3d's real ordering of the copy engine against
  3D work is not modelled), a sampler's border colour is rounded to Vulkan's three fixed colours.
- Push constants: a fragment program's uniform slot 15 is read when the list is replayed (at submit), not when the
  GPU runs it; other uniform and storage buffers are read by the GPU, as on the console.
- No timing, no frames-in-flight timing behaviour: Vulkan runs submissions asynchronously, but a CPU write into ring
  memory still read by an unfinished submission is not detected.
- Subset only: one colour target, single-sample 2D images, RGBA8/BGRA8/Z16/Z24S8/BC1-3, vertex and fragment stages,
  one queue per device. Anything else is reported as `DkResult_NotImplemented`.

## First result (MoltenVK, Apple M1, 2026-12-24)

`test_dk_shim`: the 22 synthetic Kelvin scenes of `tests/gfx/nv_streams.hpp` on `DkNvRenderer` match the CPU goldens
(21; `nv_shadow_map` is a known gap: shadow-map stages are read lit on deko3d) and match `VkNvRenderer` on the same
device frame for frame (max delta 2, 0 pixels over tolerance). The 48-configuration combiner grid draws with 48
specialised programs from a stand-in pack (0 uber draws) and matches its golden. 0 stand-in errors, 0 hazards,
0 descriptor hazards, also with the validation layers on. 4 texture handles name a sampler descriptor nothing wrote
yet (stages without a texture take sampler 0 before any sampler exists): legal, noted for the renderer lane.

## Harness: `--renderer dk-shim` (local, game routes)

`tools/host-boot/build.sh` builds the stand-in into the harness when Vulkan and glslang are there (`NGB_HOST_DKSHIM=0`
leaves it out); `--renderer dk-shim` then hands `HostFrames::Options::open_native` the console's DkNvRenderer on the
stand-in (`tools/host-boot/dk_shim_backend.cpp`). Frames are read back at guest size; the report ends with a
`dkshim:` line (errors, hazards, descriptor hazards, draws, command-memory peak). `NGB_DKSHIM_PACK=<file>` loads a
stand-in combiner pack. A frame diff pairs a Vulkan run with `NGB_PGRAPH_READBACK=1` (the surface at guest size, not
the presenter's output) and a dk-shim run of the same deterministic route (`--pusher sync --deterministic-capture
--console-memory`), then `scripts/frame_diff.py <vk frames> <dk frames>`. Frames are game-derived: local only.

First results (MoltenVK, Apple M1, 2026-12-24; default tolerances: 2 per channel, 8 pixels, tile mean 1.0):

| Route | Frames compared | Pass | Max delta | Stand-in |
|---|---|---|---|---|
| movie (boot, notices, intro FMV; 60 s, every 30th flip) | 120 | 120 | 1 | 846k draws, 0 errors, 0 hazards, 0 descriptor hazards |
| card (title, menu, prologue, chapter card; 200 s, every 60th flip) | 200 | 200 | 1 | 2.1M draws, 0 errors, 0 hazards, 0 descriptor hazards |

Note for the renderer (not an error the stand-in raises): its command-memory estimate peaked at 5.1 MB (movie) and
5.8 MB (card) per submit, against the 4 MB DkNvRenderer gives deko3d with no `cbAddMem`. The estimate is rough;
command-memory use is worth a flush condition, or a `cbAddMem`, before a console run.

## ngb-dk-replay (frame captures on deko3d, host)

`make -C src/pgraph dk-replay` builds `ngb-dk-replay`, the deko3d twin of `ngb-vk-replay`: a frame capture
(`NGB_PGRAPH_CAPTURE_FLIP` on the harness, `src/gfx/nv_capture.hpp`) replayed on DkNvRenderer over the stand-in, one PNG
per flip. `--vk` replays it on the Vulkan renderer too and diffs every flip (PASS/FAIL per flip, diff images), `--ref`
checks the first flip against the harness's `<capture>.ref.pam`; the stand-in's errors and hazards fail the run.
`make -C src/pgraph dk-shim` (and the lavapipe CI job) runs it with `--vk` on a synthetic capture. The console NRO of
the plan's P5 (replaying M1's captures on the real deko3d) reuses the same replay and comparison; it is a later step.
Captures hold game data: local only.
