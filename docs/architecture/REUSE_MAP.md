# Reuse map

For each component: where it comes from, under which licence, and what we do with it. The options are:

- **reuse as-is**: fetched at a pinned commit and built unchanged;
- **adapt**: fetched or ported, with our patch on top;
- **rewrite**: our own code, written after reading the reference.

Each row also has a risk rating, covering both technical and legal risk.

Not legal advice. Licence facts are as read at the commits in [OVERVIEW.md §0](OVERVIEW.md#0-sources-and-pins).
Every reuse that copies text into this repository must first get a row in [../ATTRIBUTION.md](../ATTRIBUTION.md).
That row records the source URL, the commit, the licence and what was taken.

## How to read the columns

- **Where it lives:**
  - **F** = fetched on the user's machine at a pinned commit, never in our tree;
  - **R** = in our repository.
- **Game-derived?** Yes when the file holds lifted game or XDK code, or data recorded from the game. Such files can
  only ever be **F**, and our patches must not quote them (BUILD_MODEL §4).
- **Risk:**
  - **L** = low;
  - **M** = medium: needs work or has a licence condition to track;
  - **H** = high: a technical unknown, or an unresolved legal question.

## Recompiler and generated code

| Component | Source (pinned) | Licence | Game-derived? | Decision | Where | Risk | Notes |
|---|---|---|---|---|---|---|---|
| x86 → C lifter + analysis (`tools/xbe_parser`, `disasm`, `func_id`, `abi_analysis`, `recomp/lifter.py`, `translator.py`) | ngbrecomp's copy `ngb:xboxrecomp/tools/` (upstream `xr:tools/`) | MIT | No | **Reuse as-is** (ngbrecomp's copy: it has the NGB lifter fixes, e.g. `_merge_result_snapshot`) | F | L | The upstream `xr@e71693b` copy lacks those fixes; ngbrecomp ports upstream fixes by hand (`ngb:xboxrecomp/UPSTREAM.md`) |
| Pipeline driver | `ngb:tools/pipeline.sh` | GPL-3.0-or-later | No | **Adapt**: our `tools/lift.sh` with the same steps, writing to `~/ngb-local/build/gen/` and reading the disc from a path argument | R | L | Upstream writes `game_files/` and `src/recomp/gen/` *inside* its repo; ours must not |
| Seeds: `src/icall_targets.json`, `src/manual_functions.json` | `ngb:src/` | GPL-3.0-or-later | Addresses only (no code bytes) | **Reuse as-is** from the fetched tree | F | M | Lists of game addresses are not game code; keeping them fetched-only avoids the question. Open legal question Q3 (ADR 0001) |
| Lifted C (`src/recomp/gen/`) | Generated from the user's XBE | Game: © Koei Tecmo; XDK parts © Microsoft | **Yes** | Generated locally, never committed or published | local only | H (legal if leaked) | `.gitignore` + `scripts/check-no-game-data.sh`; the build dir stays outside the repo |
| Hand-modified lifted functions (`src/main_menu.c`, `pause_tab.c`, `cheats.c`, `hud.c`, `camera.c`, …) | `ngb:src/` | GPL-3.0-or-later by upstream's notice; the content is translated game code | **Yes** | **Reuse as-is, fetched** | F | H | ngbrecomp's statement: `ngb:THIRD_PARTY.md` "The game". We never copy or patch these in-tree |
| Recompiled XDK D3D bodies `src/d3d/d3d_orig.c`, DSound `src/audio/dsound_orig*.c` | `ngb:` | (as above) | **Yes** (Microsoft XDK code, lifted) | **Reuse as-is, fetched**, or regenerate locally with `tools/take_d3d.py` | F | H | ngbrecomp-nx replaces the D3D range entirely (`nx:docs/performance/switch-native-xdk.md`), a path to drop `d3d_orig.c` from Switch builds |

## Xbox runtime (kernel/XDK shim)

| Component | Source | Licence | Game-derived? | Decision | Where | Risk | Notes |
|---|---|---|---|---|---|---|---|
| Kernel exports, objects, files, paths (`kernel_bridge.c`, `kernel_file.c`, `kernel_path.c`, `kernel_xbox.c`, `kernel_rtl.c`, …) | `ngb:xboxrecomp/src/kernel/` | MIT | No | **Reuse as-is** where host-neutral; **adapt** the host I/O calls behind our `platform/fs` | F (+ our patches) | M | ngbrecomp-nx compiles `kernel_xbox.c`, `kernel_rtl.c` and `kernel_crypto.c` directly into its Switch runtime (`nx:packaging/switch/runtime/CMakeLists.txt`) |
| Virtual CPU / preemption (`platform/vcpu.{h,c}`, `win32_host.c`) | `ngb:xboxrecomp/src/platform/` | MIT | No | **Rewrite** for Horizon (`platform/sched/`) | R | **H** | Relies on signals or thread suspension. Horizon has no signals and a single libnx exception stack (`nfs:docs/platform-notes.md`) |
| Cooperative fiber scheduler, timers at polling points | `nx:packaging/switch/runtime/runtime.c`, `workers.inc`, `timers.c` | GPL-3.0-or-later | No lifted code read in `timers.c` or `vm.c`. `runtime.c` and `workers.inc` mix generic scheduling with NGB-specific hooks keyed to game addresses (e.g. `0x0017a010`, `0x0030c8b0`, calls to `sub_001DB520`/`sub_0032A1AF`) | **Adapt** the generic parts (port with attribution, leaving out the address-keyed hooks) or **rewrite** after reading | R | H | The core unknown of the port; also see `mk:src/coroutines.c` (MIT), which is game-specific (MKDA addresses) but shows the pattern |
| Guest memory arena, contiguous pages | `nx:.../vm.c`, `contiguous.c`; `nfs:sdk/src/core/guest_memory_switch.cpp` | GPL-3.0-or-later; BSD-3-Clause | No | **Adapt** | R | M | Horizon mapping caps (error 2001-0103), permission changes refused on guest pages (`nfs:docs/platform-notes.md` "Guest memory") |
| MMIO fault decode (arm64) | `ngb:xboxrecomp/src/platform/mmio_decode_a64.h` | MIT | No | **Not used**: own decoder written instead (ADR 0018, `src/platform/mem/a64_ldst.*`) | F | M | Needs a Horizon exception entry with a stack pool (`nfs:sdk/src/core/exception_handler_switch.cpp`, BSD-3) |
| Exception handling on Horizon | `nfs:sdk/src/core/exception_handler_switch.cpp`, `seh_switch.cpp` | BSD-3-Clause | No | **Adapt** (BSD-3 is GPL-compatible; keep its notice) | R | M | Pool of 8 stacks/dumps against the single libnx exception stack |

## Renderer

| Component | Source | Licence | Game-derived? | Decision | Where | Risk | Notes |
|---|---|---|---|---|---|---|---|
| D3D8-on-Vulkan renderer (`src/d3d/hle.cpp`, `vk/backend.cpp`, `gpu/threaded.cpp`) | `ngb:src/d3d/` | GPL-3.0-or-later + MIT parts (TGP482, `ngb:src/d3d/NOTICE`) | Not lifted code, but full of NGB addresses and layouts | **Reuse, fetched**; **adapt** via patches for NXVK (memory types, submit cost, present) | F (+ patches) | M | Upstream already runs arm64 Vulkan (Android); the fork's Switch changes show the deltas |
| Shader/vertex/texture translation (`src/d3d/gpu/shaders.cpp`, `vertex.cpp`, `texture.cpp`) | `ngb:src/d3d/gpu/` ← [TGP482/Xbox-XBERecomp](https://github.com/TGP482/Xbox-XBERecomp) `65e959d4` | MIT | No | **Reuse as-is** | F | L | Combiners → HLSL → SPIR-V via glslang |
| Native XDK graphics boundary (226 XDK bodies removed, 100 native entries) | `nx:src/d3d/native_device.inc`, `native_*.inc` | GPL-3.0-or-later | Partly (some `.inc` transliterate game routines, e.g. `nx:packaging/switch/runtime/direct/native_model.inc`) | **Study**; adopt only through a fetched pin (option in ADR 0001) | F | H | The biggest Switch CPU win so far, but mixed with game-derived code |
| xemu NV2A model (fences, vblank, flips) | `ngb:xboxrecomp/src/nv2a_vk/` | LGPL-2.1-or-later; shader generators "GPL-2.0 or GPL-3.0" (`ngb:THIRD_PARTY.md`) | No | **Reuse as-is** while the D3D renderer needs it for timing | F | M | LGPL: keep notices, allow relinking. The GPL-2.0-or-3.0 wording for `psh.c`/`vsh-prog.c` needs a compatibility check with GPL-3.0-or-later (open question Q4, likely fine) |
| Presenter / swapchain | `ngb:xboxrecomp/src/nv2a_vk/host/present_sdl.c` | LGPL-2.1-or-later (xemu-derived host) / MIT (**unverified per file**) | No | **Rewrite** for nwindow/NXVK in `platform/display/` | R | M | Reference: `nx:packaging/switch/runtime/direct/platform.cpp`, `scanout.c`; `nfs:sdk/src/ui/vulkan/vulkan_presenter.cpp` |
| Vulkan driver on Horizon | [NXVK](https://github.com/PalindromicBreadLoaf/nxvk) `c3abea1e` (as pinned by ngbrecomp-nx); alt. [mesa-switch](https://github.com/danfromtico/mesa-switch) + `nfs:mesa/` patches | MIT (Mesa, per file) | No | **Reuse as-is** (built in Docker, pinned) | F | M-H | Out-of-tree driver; pipeline stalls, allocation-count limit, ZCULL off (`nfs:docs/platform-notes.md`) |
| deko3d backend (later) | [devkitPro/deko3d](https://github.com/devkitPro/deko3d) | Zlib (**unverified**) | No | **Rewrite** (later milestone M7) | R | H | nfsmw-nx's deko3d option removed pipeline stalls (earlier research, PR #27) |
| Shader seeds (`packaging/d3d-seed.bin`, `shader-seed/*.bin`) | `ngb:packaging/` | — | **Yes** (recorded game GPU state; vertex programs stripped to XBE offsets) | **Do not ship.** Caches are built on the console at first run | local only | H | Over the 2 MB guard. Whether stripped seeds are game data is open question Q2 |

## Audio, input, movies, files

| Component | Source | Licence | Game-derived? | Decision | Where | Risk | Notes |
|---|---|---|---|---|---|---|---|
| DirectSound HLE mixer `src/audio/dsound_hle.cpp` | `ngb:` (after SCDA-XBERecomp, MIT) | GPL-3.0-or-later + MIT | No (hooks reference game addresses) | **Reuse, fetched** | F | L | Its SDL2 sink is replaced by ours |
| Audio sink | `nx:.../audio_output.inc`; `nfs:sdk/src/audio/switch/switch_audio_system.cpp` | GPL-3.0-or-later; BSD-3 | No | **Rewrite** (small) in `platform/audio/` | R | L | audout 48 kHz stereo; give the thread the right priority ("robotic audio" in nfsmw-nx) |
| xemu MCPX APU (fallback engine) | `ngb:xboxrecomp/src/apu/` | LGPL-2.1-or-later | No | **Reuse as-is** only if needed | F | L | Not on the default path |
| Pad input | `mk:sdk/src/input/xinput_nx.c`; `nx:.../main.c` | MIT; GPL-3.0-or-later | No | **Adapt** `xinput_nx.c` (MIT, with notice) into `platform/input/` | R | L | Label/position layouts; issue #2 on defjam-sw asked for the same (earlier research) |
| OHCI/USB pad model | `ngb:xboxrecomp/src/usb/` | MIT | No | **Reuse as-is** | F | L | |
| Movie decode (Sofdec `.sfd`, **unverified**) | `nx:.../opening_movie.c` + FFmpeg | GPL-3.0-or-later; FFmpeg LGPL-2.1-or-later (config dependent) | No | **Adapt** | R | M | Check which FFmpeg decoders the movies need; keep FFmpeg LGPL-only |
| SD file mapping | `nx:.../files.c`, `files_bridge.c` | GPL-3.0-or-later | No | **Adapt** | R | M | Disc read-only; `data/` for the HDD partitions and saves |

## Settings, tools, distribution

| Component | Source | Licence | Game-derived? | Decision | Where | Risk | Notes |
|---|---|---|---|---|---|---|---|
| Settings catalogue | `nx:.../settings_catalog.h` | GPL-3.0-or-later | No | **Adapt** the schema idea (page/id/key/choices/flags) | R | L | See ADR 0002 |
| In-game RECOMP SETTINGS menu (`src/pc_menu.c`, `pause_tab.c`) | `ngb:src/` | GPL-3.0-or-later | **Yes** (lifted menu drawers) | **Use only as fetched** (works when the build includes upstream sources); our own menu is an overlay | F | H | ADR 0002 §3 |
| Clock/perf services | `nfs:sdk/src/ui/switch_apm.cpp`, `switch_sysclk.cpp`, `switch_perf.cpp`, `switch_saltynx.cpp` | BSD-3-Clause | No | **Adapt** | R | L | Stock clocks by default; SaltyNX FPS block as an optional add-on |
| Docker toolchain + NXVK build | `nx:packaging/switch/Dockerfile.nxvk`, `build-nxvk.sh`; `devkitpro/devkita64` image pinned by digest `sha256:1fc388c3…c00282` | GPL-3.0-or-later (scripts) | No | **Rewrite** our own Dockerfile using the same pins | R | L | build-ci-engineer |
| Browser installer pattern | [StevensND/nfsmw-nx-installer](https://github.com/StevensND/nfsmw-nx-installer); `mk:installer/` | GPL-3.0; MIT | No | **Not used**: it downloads a prebuilt NRO with game code. Only the XBE hash-check idea is reused, in `tools/identify.py` | — | — | BUILD_MODEL §3 |
| nfsu2-sw, BLACK-NX-PORT | [antoxa2584x/nfsu2-sw](https://github.com/antoxa2584x/nfsu2-sw), [gerisson1996/BLACK-NX-PORT](https://github.com/gerisson1996/BLACK-NX-PORT) | **No licence** (all rights reserved) | — | **Do not copy.** Ideas only | — | H if copied | Earlier research |

## Summary

- **Reuse as-is (fetched):** the xboxrecomp lifter and runtime, the ngbrecomp game layer, the D3D renderer, the
  DSound mixer, the xemu NV2A model, and NXVK.
- **Adapt into our tree, with attribution:** Horizon pieces from ngbrecomp-nx (scheduler, memory, files, audio,
  settings schema), nfsmw-nx's BSD-3 `sdk/` Switch layer (exceptions, clocks, perf), and mkda-nx's MIT pad input.
- **Rewrite:** the scheduler/preemption on Horizon, the presenter, the settings overlay, build and identify tooling,
  and later deko3d.
- **Never in our tree:** lifted code, hand-modified lifted functions, recompiled XDK bodies, shader seeds, and
  anything from no-licence repos.

## Status refresh (2026-12-24, Lex audit R29)

The rows above are the original plan (rows keep their wording and risk ratings; licence facts are unchanged and legal
review is not part of this refresh). What changed since:

- **Layers.** Components now also belong to a Lex layer (lex-core, lex-platform-switch, lex-xbox-hw, game-ngb), see
  [ADR 0048](../adr/0048-lex-project-layering-and-boundaries.md). Reuse decisions stay per component; the layer decides
  where our own code for it may live and what it may include (checked by `scripts/check_include_direction.py`).
- **Rewrites that landed in our tree.** The scheduler (`src/sched`), kernel shim (`src/kshim`), device bus and NV2A/APU
  models (`src/devices`), the Vulkan renderer (`src/pgraph`, `src/gfx`), the overlay and presenters (`src/overlay`,
  `src/present`, `src/switch`). The deko3d row ("later") is under way in `src/switch/gfx_dk`; its licence note stays
  unverified until checked at the pinned commit.
- **Interfaces to copy for new components.** `GpuBackend` (#404), `ISched`, `IVfs`, `AudioSink`, `IPerfBackend`.
- **Settings.** The settings engine lives in `src/settings` ([ADR 0007](../adr/0007-settings-architecture.md)); the catalogue row above is the origin of the schema idea only.
- **Open.** Per-row re-verification of licences and pins against today's `deps/recompiler.lock` is not done here;
  the ADR backlog is in [../adr/BACKLOG.md](../adr/BACKLOG.md).
