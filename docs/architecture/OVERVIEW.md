# Architecture overview

Status: draft for review (owner: ngb-orchestrator; written by the architecture task, 2026-12-15).
Not legal advice. Statements about other projects cite a pinned commit; anything not read in source is marked
**unverified**.

This document covers three things:

1. How the user's own `default.xbe` and disc files become a runnable Switch build.
2. Which steps happen on the user's machine and what this repository publishes.
3. What the studied code base (`ngbrecomp`) is made of, module by module, and where the Switch work goes.

Related: [REUSE_MAP.md](REUSE_MAP.md) (what we take and under which licence), [BUILD_MODEL.md](BUILD_MODEL.md)
(how a user-side build works), [ADR 0001](../adr/0001-base-strategy.md) (base strategy),
[ADR 0002](../adr/0002-native-settings.md) (settings), [ROADMAP](../ROADMAP.md).

## 0. Sources and pins

All reading was done on shallow clones outside the repository. Nothing was copied into this repository.

| Tag used below | Repository | Commit read | Date | Licence |
|---|---|---|---|---|
| `ngb@7f88422` | [gamboozino/ngbrecomp](https://github.com/gamboozino/ngbrecomp) (`master`) | `7f884229d785780dc1ca5bd520352632ffe57b99` | 2026-12-14 | GPL-3.0-or-later; `xboxrecomp/` MIT + LGPL/GPL parts |
| `nx@eb138ef` | [aniikiki/ngbrecomp-nx](https://github.com/aniikiki/ngbrecomp-nx) (`nx`) | `eb138ef5b0c8c3671a969aa54be69a3836c569b5` | 2026-12-03 | GPL-3.0-or-later |
| `xr@e71693b` | [sp00nznet/xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (`main`) | `e71693bb389e604cefd2f39dc35cc18b1a8ff5c2` | 2026-12-06 | MIT; xemu files LGPL-2.1-or-later (`NOTICE`) |
| `nfs@900e8bd` | [StevensND/nfsmw-nx](https://github.com/StevensND/nfsmw-nx) (`main`) | `900e8bdcb73467922da3cb66593d619640de115b` | 2026-11-27 | GPL-3.0; `sdk/` BSD-3-Clause; Mesa changes MIT |
| `mk@d4ea815` | [FOTLabs/mkda-nx](https://github.com/FOTLabs/mkda-nx) (`main`) | `d4ea81514e1045d05336d61f71b89b6ecb0ba5b0` | 2026-10-20 | MIT; `sdk/` xemu files LGPL-2.1-or-later |

A path written `ngb:src/d3d/vk/backend.cpp` means that file at `ngb@7f88422`, i.e.
`https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/src/d3d/vk/backend.cpp`.
The other prefixes work the same way: `nx:` for ngbrecomp-nx, `xr:` for xboxrecomp, `nfs:` for nfsmw-nx and `mk:` for mkda-nx.
`ngb:xboxrecomp/...` is ngbrecomp's own modified copy of xboxrecomp, not upstream `xr:`. Its base is upstream
`1409a7d` plus 71+ port commits (`ngb:xboxrecomp/UPSTREAM.md`).

Background research facts (Switch hardware, other ports, legal context) come from the earlier feasibility study.
They are restated here only where needed, with their original source URLs.

## 1. End-to-end pipeline

```
 USER'S MACHINE (everything game-derived stays here)                         PUBLIC (this repo)
 ───────────────────────────────────────────────────────────────────────      ─────────────────────
 own disc image / extracted folder  (~/ngb-local/disc/, outside the repo)     source code we wrote
        │ 1. identify: SHA-256 of default.xbe vs edition manifest             build scripts + lockfile
        ▼                                                                     docs, ADRs, tests
 default.xbe + game files                                                     (synthetic fixtures only)
        │ 2. fetch pinned upstream sources (ngbrecomp, its xboxrecomp copy,
        │    optional ngbrecomp-nx) into ~/ngb-local/upstream/ at the SHAs in
        │    our lockfile; verify the SHAs
        ▼
 xboxrecomp pipeline (Python): xbe_parser → disasm → func_id → abi_analysis
        → recomp   (as in ngb:tools/pipeline.sh)
        │ 3. output: ~11.5k lifted functions, ~2.2M lines of C (ngb:docs/TECHNICAL.md)
        ▼   in ~/ngb-local/build/gen/   — NEVER committed, never published
 devkitA64 + libnx (Docker, pinned digest) compiles:
   lifted C  +  upstream runtime/renderer (fetched)  +  OUR Switch platform layer (this repo)
        │ 4. link → ngb-switch.nro  (contains the game's recompiled code → stays local)
        ▼
 copy to the user's own SD card: /switch/ngb-switch/{ngb-switch.nro, disc/, data/, settings.toml}
        │ 5. at run time: game files read from SD, saves written to data/, shader/pipeline
        │    caches built on the console (never shipped)
        ▼
 runs as homebrew in application (title-takeover) mode
```

**Published:** only the right-hand column, which is our own code, docs and synthetic tests. We do not publish
prebuilt NROs, because any NRO that runs the game links the lifted game code (see
[BUILD_MODEL.md](BUILD_MODEL.md) §3). doa3-nx follows the same "each user builds it" policy (earlier research:
[toniisound/doa3-nx](https://github.com/toniisound/doa3-nx)).

**Why the upstream sources are fetched, not vendored.** ngbrecomp's own tree contains code taken from the game's
lifted output and from the Xbox SDK's Direct3D library, plus shader seeds recorded from the game. Our guardrails
forbid committing that, so the upstream tree cannot live inside this repository. Details are in §3.6 and
[ADR 0001](../adr/0001-base-strategy.md).

## 2. What runs where at run time (target design)

```
┌───────────────────────────── ngb-switch.nro (one process, application mode) ─────────────────────────────┐
│  RECOMPILED GAME CODE  (lifted C: sub_XXXXXXXX, guest regs g_eax… in a thread-local struct)               │
│     │ kernel imports (ordinals)        │ XDK Direct3D 8 calls (hooked)     │ DirectSound calls (hooked)   │
│     ▼                                  ▼                                    ▼                              │
│  XBOX KERNEL / XAPI SHIM          D3D8 → VULKAN RENDERER               DSOUND HLE MIXER                    │
│  (threads, events, files,         (state model, combiners→HLSL→         (PCM/ADPCM, 48 kHz,                │
│   memory, HDD partitions)          SPIR-V, upload ring, caches)          3D pass, reverb)                  │
│     │                                  │                                    │                              │
│  ═══╪══════════════ boundary: everything below is OUR Switch platform layer (this repo) ═══════════════   │
│     ▼                                  ▼                                    ▼                              │
│  scheduler + timers + guest       Vulkan on NVK/Mesa (NXVK)            audout / audren                    │
│  memory arena + SD file I/O       nwindow swapchain, present           input: libnx HID pad → Xbox pad    │
│  settings store, logging,         docked/handheld mode, clocks (apm)   rumble (HD Rumble)                 │
│  profiler                                                                                                  │
└──────────────────────────────────────────────────────────────────────────────────────────────────────────┘
```

The boundary line is where our repository's code begins. Everything above it comes from pinned upstream
sources, which are fetched and patched on the user's machine, or is generated from the user's disc.

## 3. Module map of ngbrecomp (as read at `ngb@7f88422`)

### 3.1 Recompiled-code boundary

- **Generator:** `ngb:tools/pipeline.sh` runs xboxrecomp's Python tools in order:
  - `tools.xbe_parser`
  - `tools.disasm`, seeded with `src/icall_targets.json`
  - `tools.func_id`
  - `tools.abi_analysis`
  - `tools.recomp --all --split 250 --exclude-manual src/recomp_manual.c --manual-functions src/manual_functions.json`

  The output goes to `src/recomp/gen/`, which is git-ignored, "never committed" (`ngb:AGENTS.md`).
- **Lifted code ABI:**
  - Each guest function becomes `void sub_XXXXXXXX(void)`.
  - Guest registers (`g_eax`… plus x87/SSE/MMX state) live in one thread-local struct,
    `ngb:xboxrecomp/templates/runtime/recomp_regs.h`. The old names are macros of its members.
  - Memory goes through `MEM8/16/32(addr)` macros (`ngb:xboxrecomp/templates/runtime/recomp_types.h`).
- **Replacing a lifted function:**
  - `ngb:tools/take_function.py 0xADDR` moves a function out of `gen/` into a hand-written file and adds its
    address to `src/manual_functions.json`. That file lists 199 addresses at `ngb@7f88422`.
  - A regeneration then skips those functions.
  - **This is the mechanism by which game-derived C ends up in ngbrecomp's tracked sources** (§3.6).
- **Indirect calls:** `ngb:tools/feedback.sh` records indirect-branch targets an instrumented build reaches, reseeds
  function detection and regenerates.
- **Build:** `ngb:CMakeLists.txt` builds `add_library(ngb_gen OBJECT ${RECOMP_GEN_SOURCES})` and the renderer as
  `ngb_d3d`. It pulls xboxrecomp in with `add_subdirectory(${XBOXRECOMP_DIR})`, using the options
  `XBOXRECOMP_NV2A_VK`, `XBOXRECOMP_SDL_BACKENDS` and `XBOXRECOMP_WIN_VCPU`.
- **Arcade:** `NinjaTrilogy.xbe` / `NinjaTomoe.xbe` are lifted separately (`ngb:tools/pipeline_trilogy.sh`) into
  their own program (`ngb:src/trilogy/main.c`). The hand-over uses `XLaunchNewImage` → `ngb:src/launch.c` (exec on
  POSIX).

### 3.2 Kernel / XDK shim layer (xboxrecomp runtime)

| Concern | Where (ngbrecomp's copy) | Notes |
|---|---|---|
| Kernel exports by ordinal | `ngb:xboxrecomp/src/kernel/kernel_bridge.c` (396 KB), `kernel_thunks.c`, `kernel_*.c` | 145 kernel imports at boot for NGB (`nx:docs/switch-validation.md`, 0.13.0) |
| Paths, files, mods | `kernel_path.c`, `kernel_file.c`, `xbox_mod_path()` | HDD partitions as sparse image files; `mods/` override by path |
| Guest memory layout | `ngb:xboxrecomp/src/kernel/xbox_memory_layout.c` | 4 GB guest window on desktop; Android arm64 uses `TLS_SLOT_APP` for the register struct |
| Virtual CPU | `ngb:xboxrecomp/src/platform/vcpu.{h,c}`; Windows `win32_host.c`, `win32_vcpu.h`, `vcpu_win_trampoline` | One token. A higher-priority ready thread preempts the holder: on Linux by **signal**, on Windows by suspend + context redirect. `vcpu_nap_us` handles sub-ms waits |
| MMIO traps | `ngb:xboxrecomp/src/platform/mmio_decode_a64.h` (arm64 load/store decoder), `mmio_decode.h` | GPU/APU register access via fault + decode; arm64 path already exists (Android/macOS) |
| Game-specific defaults | `bringup_defaults()` in `ngb:src/main.c` | "stand in for hardware that isn't modelled yet" |

**Switch delta.** Horizon has no POSIX signals, and libnx has one exception stack per process
(`nfs:docs/platform-notes.md`, "Exceptions"). So the desktop preemption design does not port as-is. ngbrecomp-nx
uses a different design:

- It has its own runtime, `nx:packaging/switch/runtime/`. `runtime.c` describes it as an "Early host-independent
  boot adapter. Unimplemented services stop execution".
- All guest threads run as **cooperative fibers on one host thread**: `guest_worker`, created in
  `nx:packaging/switch/runtime/main.c` with `threadCreate(..., 0x2d, core)` on a core other than the UI core.
- Timers run "at generated-code polling points" (`nx:packaging/switch/runtime/timers.c`).
- Interrupts and DPCs are delivered at those polls (`deliver_irq`, `call_dpc` in `runtime.c`).
- Waits yield to the next fiber (`ngb_graphics_wait_until` → `yield_worker()`).
- Guest memory is a bounded arena that "doesn't yet model the full 4 GiB virtual address space"
  (`nx:packaging/switch/runtime/vm.c`: `ngb_fast_ram`, `ngb_guest_banks`). Contiguous/physical memory is in
  `contiguous.c`.

This cooperative model is the main architectural decision our platform layer inherits or revisits (§4).

### 3.3 D3D8 / NV2A renderer path

There are two layers, and the distinction matters:

1. **xemu's NV2A model**, in `ngb:xboxrecomp/src/nv2a_vk/` (LGPL-2.1-or-later; shader generators
   `pgraph/glsl/psh.c` and `vsh-prog.c` are listed as "GPL-2.0 or GPL-3.0" in `ngb:THIRD_PARTY.md`).
   - It still runs the game's push buffer for **fences, vblanks and flips**. It draws nothing:
     `nv2a_vk_set_draws_off` (`ngb:docs/renderer.md`).
   - Presentation is in `ngb:xboxrecomp/src/nv2a_vk/host/present_sdl.c` (`nv2a_present_set_external`).
   - Quality settings come from `nv2a_set_quality(render_scale, anisotropy, shadow_scale, msaa)`
     (`ngb:xboxrecomp/src/nv2a_vk/host/nv2a_window.h`).
   - The 60 Hz vblank is the game's frame clock. `NV2A_REFRESH_HZ`, in
     `ngb:xboxrecomp/src/nv2a_vk/host/nv2a_host.c`, is for testing only.
2. **The Direct3D-level renderer**, in `ngb:src/d3d/`. It is the default since 2026-10-12.
   - The XDK's D3D8 (XDK 5849, D3D8LTCG) lives in the XBE's `D3D` section, 0x3C5260-0x3D95E0. XbSymbolDatabase
     names 97 functions (`ngb:docs/renderer.md`).
   - Each entry point is moved out of the generated code behind a hook (`ngb:tools/take_d3d.py` →
     `src/d3d/d3d_hooks.c`). The recompiled body is kept in `src/d3d/d3d_orig.c` and is called when the hook does
     not take the call.
   - `d3d_hle_call` / `d3d_hle_after` (`ngb:src/d3d/hle.cpp`) implement the state model.
   - `ngb:src/d3d/gpu/` (from TGP482's Xbox-XBERecomp, MIT) translates vertex programs, fixed function and
     register combiners to HLSL, which glslang compiles to SPIR-V.
   - `ngb:src/d3d/vk/backend.cpp` (341 KB) is the Vulkan backend. It covers dynamic rendering + sync2, the upload
     ring and `ShaderCache` (`recipes.bin`, `spirv.bin`, `pipelines.bin`). It reads the quality settings with
     `nv2a_quality_get` once a frame (around line 1211).
   - `ngb:src/d3d/gpu/threaded.cpp` is the Multithreaded Renderer: it records calls on the title thread and draws
     on a render thread. `nv2a_pfifo_gate` holds the push-buffer reader back.

**Switch delta.** ngbrecomp-nx went further on Switch:

- At 0.57.0-native it **removes the 226 XDK graphics function bodies** in 0x003c5260..0x003d48a0 at build time.
  It replaces them with 100 native entry points (`nx:src/d3d/native_device.inc`), which feed the same async Vulkan
  renderer (`nx:docs/performance/switch-native-xdk.md`).
- The Vulkan driver is NXVK (NVK/Mesa on Horizon), pinned at `c3abea1e` (`nx:docs/switch-validation.md`).
- Device bring-up probes check dynamic rendering, synchronization2, anisotropy and push descriptors on hardware:
  `nx:packaging/switch/probe/vulkan.c`, NXVK smoke tests.
- The Switch resolution choices are 1x / native 720p / 2x (`nx:docs/renderer.md`).

### 3.4 Audio

- The game makes 34 DirectSound calls, named by XbSymbolDatabase in `ngb:tools/dsound_symbols.txt`. They are hooked
  by `ngb:tools/take_dsound.py` → `src/audio/dsound_hooks.c`, with the recompiled bodies in `dsound_orig*.c`.
- A host mixer, `ngb:src/audio/dsound_hle.cpp` (after SCDA-XBERecomp, MIT, `src/audio/NOTICE`), does the rest:
  - reads guest PCM/ADPCM buffers;
  - resamples to 48 kHz (8-tap Lagrange);
  - runs the library's 3D pass, I3DL2 reverb on bin 10, and HRTF;
  - outputs stereo or 5.1.
- Output goes through SDL2. `NGB_AUDIO_ENGINE=apu` falls back to xemu's APU (`ngb:xboxrecomp/src/apu`,
  LGPL-2.1-or-later).
- **Switch:** `nx:packaging/switch/runtime/audio_output.inc` uses `audoutInitialize`, `audoutStartAudioOut` and
  `audoutAppendAudioOutBuffer`, at 48 kHz stereo; `audio_boot.c` handles setup.
- Movies: `nx:packaging/switch/runtime/opening_movie.c` links FFmpeg's libavcodec (`runtime/CMakeLists.txt`).
  The `.sfd` = Sofdec claim is an inference from the file extension (**unverified**).

### 3.5 Input, filesystem, threading/timing

- **Input:** xboxrecomp models the Xbox USB pad through an OHCI controller model (`ngb:xboxrecomp/src/usb/ohci.c`,
  `usb_gamepad.c`). SDL2 controllers feed it. Bindings go through `xbox_pad_remap`
  (`ngb:xboxrecomp/src/input/xinput_device.c`, `ngb:src/bindings.c`).
  - Switch (ngbrecomp-nx): libnx `padConfigureInput` / `padGetStickPos` on a dedicated `input_worker` thread
    (priority 0x2b) in `nx:packaging/switch/runtime/main.c`, plus `ohci_boot.c`.
  - Switch (mkda-nx): `mk:sdk/src/input/xinput_nx.c` maps libnx pads to the Xbox pad, by label or by position
    (`RECOMP_PAD_LAYOUT=position`).
- **Filesystem:**
  - Desktop: `kernel_path.c` and `kernel_file.c`.
  - Switch (ngbrecomp-nx): `nx:packaging/switch/runtime/files.c` maps "Xbox names/32-bit handles above POSIX
    files". Disc files are read-only and data writes are bounded. `files_bridge.c` handles overlapped disc reads.
  - SD layout (ngbrecomp-nx): `/switch/ngb-runtime/{ngb-startup.nro, disc/, data/, recomp-settings.ini}`
    (`nx:README.md`).
- **Threading/timing:**
  - Desktop: one virtual CPU with preemption (§3.2), the NV2A 60 Hz vblank as the frame clock, and the game's logic
    in 1/60 s ticks. `sub_0030C9D0` runs `MEM32(0xD21E70)` ticks a frame, and presentation interval `0x97767C`
    gives the game's own 30 fps scenes (`ngb:src/keep_60fps.c`).
  - Switch (ngbrecomp-nx): cooperative fibers on one host thread, plus separate UI/presenter and input threads.
    Horizon facts that constrain this (`nfs:docs/platform-notes.md`):
    - only priority 0x3B time-slices;
    - the game gets 3 cores;
    - a preferred core does not pin a thread;
    - `std::thread::detach()` can throw.

### 3.6 What in ngbrecomp is game-derived (why it cannot be vendored here)

From ngbrecomp's own statement (`ngb:THIRD_PARTY.md`, "The game") and the files themselves:

| Path at `ngb@7f88422` | What it is | Evidence |
|---|---|---|
| `src/d3d/d3d_orig.c` (547 KB) | The **recompiled bodies of the Xbox SDK's Direct3D functions** (Microsoft code, lifted) | File header: "The recompiled Direct3D functions, moved here by tools/take_d3d.py" |
| `src/audio/dsound_orig.c`, `dsound_orig_trilogy.c`, `dsound_orig_tomoe.c` | Recompiled DirectSound library bodies | `ngb:docs/TECHNICAL.md` "Audio" |
| `src/main_menu.c`, `pause_tab.c`, `menu_mouse.c`, `cheats.c`, `hud.c`, `camera.c`, `intercept.c`, … | Lifted game functions, renamed and modified (199 addresses in `src/manual_functions.json`) | `ngb:THIRD_PARTY.md`: "C translations of some of the game's functions, taken from that generated code and modified" |
| `packaging/d3d-seed.bin` (1.3 MB), `packaging/shader-seed/{states,pipelines}.bin` (4.3 MB, 9.2 MB) | Shader/pipeline caches recorded from play. Vertex programs are replaced by offsets into the player's XBE (`tools/strip_shader_seed.py`) | Still records of the game's GPU state; over our 2 MB guard limit; whether "stripped" seeds are game data is an **open legal question** |

ngbrecomp-nx adds more of the same: for example `nx:packaging/switch/runtime/direct/native_model.inc`, which
transliterates game routines at 0x00307A10/0x003078B0 register by register, and the `.S` wrappers
`__wrap_ngb_reg_sub_*`.

**Consequence:** our repository may *depend on* these upstream files, fetched locally at a pinned commit. It may
not *contain* them, and our patches may not carry their lines either (BUILD_MODEL §4).

## 4. Our Switch platform layer (what this repository builds)

Our code sits below the boundary in §2. Its modules, their owners and the closest reference:

| Module (our repo, proposed path) | Owns | Interface to upstream | Primary reference (read, port with attribution where clean) | Owner agent |
|---|---|---|---|---|
| `platform/sched/` | Guest-thread scheduling on Horizon: cooperative fibers + polling points, priority semantics ("a thread made ready above the running one runs at once") | Replaces `xboxrecomp/src/platform/vcpu.c` on `__SWITCH__` | `nx:packaging/switch/runtime/runtime.c`, `workers.inc`, `timers.c`; `mk:src/coroutines.c` | switch-platform-engineer, recomp-engineer |
| `platform/mem/` | Guest memory arena, contiguous/physical pages, MMIO fault path with a stack pool | Replaces the POSIX parts of `xbox_memory_layout.c` | `nx:.../vm.c`, `contiguous.c`; `nfs:sdk/src/core/guest_memory_switch.cpp`, `exception_handler_switch.cpp` | switch-platform-engineer |
| `platform/fs/` | SD paths, read-only disc, `data/` HDD partitions, saves, mods folder | Implements what `kernel_file.c` / `kernel_path.c` need from the host | `nx:.../files.c`, `files_bridge.c` | switch-platform-engineer |
| `platform/audio/` | audout/audren sink, buffer sizing, thread priority | Sink for `dsound_hle.cpp`'s mixer (SDL2 audio replaced) | `nx:.../audio_output.inc`; `nfs:sdk/src/audio/switch/switch_audio_system.cpp` | switch-platform-engineer |
| `platform/input/` | libnx HID → Xbox pad state, layouts (label/position), rumble | Feeds the OHCI pad model / `xbox_pad_remap` | `mk:sdk/src/input/xinput_nx.c`; `nx:.../main.c` `sample_pad` | switch-platform-engineer |
| `platform/display/` | nwindow, Vulkan instance on NXVK, present, docked/handheld | Takes over `present_sdl.c`'s role; exposes `nv2a_set_quality`-equivalent inputs | `nx:.../direct/platform.cpp`, `scanout.c`; `nfs:sdk/src/ui/window_switch.cpp` | gpu-renderer-engineer |
| `platform/perf/` | clocks (apm/clkrst), sampling profiler, frame timing CSV | Read-only probes; no game hooks | `nx:.../main.c` (clkrst), `nfs:sdk/src/ui/switch_apm.cpp`, `switch_perf.cpp` | perf-engineer |
| `settings/` | Settings schema, store, apply-classes, overlay menu | Calls renderer/presenter quality APIs; see ADR 0002 | `nx:.../settings_catalog.h`; `nfs:` Debug Menu | settings-ux-engineer |
| `tools/` | Disc identification, upstream fetch + SHA check, patch application, lift, Docker build | Wraps `xboxrecomp` tools; never writes into the repo | `ngb:tools/pipeline.sh`, `nx:packaging/switch/build-runtime.sh` | build-ci-engineer, recomp-engineer |

## 5. Key risks (architecture-level)

1. **The CPU-bound game thread.** ngbrecomp-nx's own measurements:
   - heavy combat at 0.51.0-rc1: 44.37 ms/frame, of which the game thread took 43.48 ms and the GPU 5.98 ms
     (`nx:docs/performance/switch-critical-path.md`);
   - its device runs use CPU 1785 / GPU 921.6 / EMC 1600 MHz, which is above stock
     (`nx:docs/performance/switch-native-xdk.md`). Stock CPU is 1020 MHz;
   - the earlier research also cites 18.9 ms/frame for the game thread at 0.56.25, from the fork's
     [release notes](https://github.com/aniikiki/ngbrecomp-nx/releases). That figure was not re-read here
     (**unverified**).

   Graphics settings cannot fix this (ADR 0002 §4).
2. **Scheduler semantics.** A cooperative model must reproduce the Xbox's priority behaviour at polling points.
   Bugs here show up as deadlocks or timing errors that only appear in play.
3. **Upstream churn.** ngbrecomp shipped many releases a week in December 2026. The fork diverged from it at an older
   upstream (**the exact divergence is unverified**). Pinning plus a small patch set keeps rebases cheap
   (ADR 0001).
4. **Driver fragility.** NXVK and mesa-switch are out-of-tree. nfsmw-nx documents pipeline-compile stalls, the
   allocation-count limit and ZCULL being compiled out (`nfs:docs/platform-notes.md` "NVK on Horizon",
   `nfs:docs/mesa.md`).
5. **Legal.** See [BUILD_MODEL.md](BUILD_MODEL.md) and the open questions in ADR 0001.
