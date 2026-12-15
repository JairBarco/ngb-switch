# Attribution

One row per external source this project references or reuses. **Read** means the source was studied for
understanding only, and none of its text is in this repository. **Reused** rows must name the files taken, the
commit and the licence, and the copied files must keep their original notices.

Rules (from AGENTS.md):

- Check the licence before copying.
- No licence means all rights reserved, so do not copy.
- Record every reuse here in the same PR that adds it.

As of 2026-12-15 **no third-party code has been copied into this repository** under a licence that needs a notice.
The one reuse is the public-domain libnx Makefile template (row "switch-examples" below); every other row is "read".

| Source | URL | Commit / version studied | Licence (as read) | Status | What was used | Notes |
|---|---|---|---|---|---|---|
| Ninja Gaiden Black Recompiled (gamboozino) | https://github.com/gamboozino/ngbrecomp | `7f884229d785780dc1ca5bd520352632ffe57b99` (2026-12-14) | GPL-3.0-or-later; `xboxrecomp/` MIT; parts MIT (TGP482), LGPL-2.1-or-later and GPL (xemu); see its `THIRD_PARTY.md` | Read | Architecture, module map, settings and hook points (docs/architecture, ADR 0001/0002) | **Fetched at user-build time, not vendored** (ADR 0001, `deps/recompiler.lock`): `ngb fetch-recompiler` unpacks only `xboxrecomp/` into the user's cache outside the repo, and `ngb build` stages discover and lift run it from there (M3, `tools/ngbtool/toolkit.py`). `tools/ngbtool/hooksplit.py` (stage apply-annotations, PR #44) follows the design of its `tools/take_d3d.py` (move the hooked body to `*_orig_<VA>`, keep the lifted symbol as a wrapper that calls the hook and falls back to the lifted body, `#define RECOMP_GENERATED_CODE` + `recomp_funcs.h` preamble); compared 2026-12-15: no code copied, our parser, manifest, restore and patch logic are written independently. The Switch Makefile's flags for lifted code (`-O2 -fno-strict-aliasing -fwrapv`) follow its `CMakeLists.txt` target `ngb_gen` (fact, ADR 0022); `src/recomp_rt` implements the runtime interface its generated headers declare, written by us, no code copied. Same licence either way (GPL-3.0-or-later); working assumption, not legal advice, lawyer review owed. Contains game-derived files that must never enter this repo (OVERVIEW §3.6) |
| ngbrecomp-nx (aniikiki; commits by "wuke") | https://github.com/aniikiki/ngbrecomp-nx (branch `nx`) | `eb138ef5b0c8c3671a969aa54be69a3836c569b5` (2026-12-03) | GPL-3.0-or-later | Read | Horizon runtime design (cooperative fibers, timers, files, audio, settings catalogue), Switch renderer notes, validation and performance docs | Candidate for selective porting with attribution (REUSE_MAP). `packaging/switch/build-runtime.sh` read for how it builds the lift (CMake + Ninja in the devkitPro image, `-j2`; ADR 0022); nothing copied. Some files transliterate game routines and must not be ported |
| xboxrecomp (sp00nznet) | https://github.com/sp00nznet/xboxrecomp | `e71693bb389e604cefd2f39dc35cc18b1a8ff5c2` (2026-12-06, v0.19.0) | MIT; xemu-derived files LGPL-2.1-or-later (its `NOTICE`) | Read | Pipeline stages, runtime layout, licence boundaries | ngbrecomp's modified copy (base `1409a7d`) is the one we plan to build |
| NFSMW-NX (StevensND) | https://github.com/StevensND/nfsmw-nx | `900e8bdcb73467922da3cb66593d619640de115b` (2026-11-27) | GPL-3.0 (repo); `sdk/` BSD-3-Clause; Mesa/shader changes MIT (its `THIRD_PARTY_NOTICES.md`) | Read | Horizon platform notes (memory mapping, exception stacks, thread priorities, NVK quirks), settings UX (TOML + overlay), clock/perf services | `sdk/` Switch files (BSD-3) are candidates for adaptation with notice |
| MKDA-NX (FOTLabs) | https://github.com/FOTLabs/mkda-nx | `d4ea81514e1045d05336d61f71b89b6ecb0ba5b0` (2026-10-20) | MIT; `sdk/` xemu files LGPL-2.1-or-later | Read | Switch pad input (`sdk/src/input/xinput_nx.c`), cooperative task pattern, frame pacing without catch-up, LGPL relink practice (`docs/legal.md`) | `xinput_nx.c` is a candidate for adaptation (MIT notice) |
| capstone (capstone-engine) | https://github.com/capstone-engine/capstone, https://pypi.org/project/capstone/5.0.9/ | `capstone==5.0.9` (PyPI, uploaded 2026-05-28; tag `5.0.9`) | BSD-3-Clause (`LICENSE.TXT` at tag `5.0.9`; PyPI classifier "BSD License"); the tag also ships `LICENSE_LLVM.TXT` (LLVM Release License, University of Illinois/NCSA) for LLVM-derived parts | Installed at user-build time | Disassembler the toolkit needs; pinned in `tools/ngbtool/toolkit.py` (`REQUIREMENTS`, RECOMP-11) and hash-locked in `deps/toolkit-requirements.txt` (RECOMP-12: the 10 wheel SHA-256s of 5.0.9, checked 2026-12-15 against https://pypi.org/pypi/capstone/5.0.9/json, which lists the same 10 wheels plus the sdist, deliberately not listed) | Not vendored and not in the tree: `ngb build` discover runs `pip install` into a virtualenv under the user's cache (`<cache>/venv/<source>@<commit>/`, default `~/ngb-local/cache`, refused inside a git work tree). Nothing from it is copied into this repository or a release. Licence read 2026-12-15; not legal advice, lawyer review owed |
| xemu | https://github.com/xemu-project/xemu | via ngbrecomp's `xboxrecomp/src/nv2a_vk`, `src/apu` | LGPL-2.1-or-later; shader generators "GPL-2.0 or GPL-3.0" per ngbrecomp `THIRD_PARTY.md` | Read (indirect) | NV2A model role (fences, vblank, flips) | Compatibility of the shader generator grant with GPL-3.0-or-later is open question Q4 (ADR 0001) |
| Xbox XBE Recomp SDK / SCDA-XBERecomp (TGP482) | https://github.com/TGP482/Xbox-XBERecomp, https://github.com/TGP482/SCDA-XBERecomp | `65e959d4`, `0fd0044` (as cited in ngbrecomp `src/d3d/NOTICE`) | MIT | Read (indirect) | Origin of ngbrecomp's shader/vertex/texture translation and render thread | Not opened directly; facts from ngbrecomp's NOTICE |
| NXVK (PalindromicBreadLoaf), a Mesa 26.2.2 subset with NVK ported to Horizon | https://github.com/PalindromicBreadLoaf/nxvk | `c3abea1efde44027b7e3e20b48eb55beeecd5ab4` (2026-10-13, tree `a01c3e22e1c40172cdd521823dcfd55d6982a38b`; same pin as ngbrecomp-nx `packaging/switch/build-nxvk.sh`) | Files new in NXVK: GPL-2.0-or-later (its `switch/README.md` "Licensing", SPDX headers). Mesa code keeps its licences, texts in its `licenses/` (MIT for most; Apache-2.0, BSL-1.0 and SGI-B-2.0 for some files; GPL-2.0 or GPL-1.0-or-later WITH Linux-syscall-note on Linux uapi headers in `include/drm-uapi/` such as `dma-buf.h` and `sync_file.h`; plain GPL-2.0 on headers of drivers the NVK build does not compile, such as `src/gallium/drivers/svga/include/`, `include/drm-uapi/rknpu_ioctl.h` and `src/freedreno/vulkan/msm_kgsl.h`, per-object check unverified) and `docs/license.rst`; read 2026-12-15. GitHub detects no repo licence | **Fetched and built at image-build time, not vendored** | `docker/Dockerfile` fetches it by commit, checks commit and tree, runs its `make`, and installs `libnvk.a`, `libnvk_support.a`, `nxvk.pc` and the Vulkan headers into the image's portlibs. It also compiles its `switch/smoke/nvk_compat.c` (newlib gap fills, GPL-2.0-or-later) into `libnxvk_compat.a`. The licence texts are installed under `portlibs/switch/licenses/nxvk/`. The Dockerfile's build steps follow its `switch/docker/Dockerfile` and `Makefile` (GPL-2.0-or-later) and were rewritten for this repo | Static linking makes a combined work. GPL-2.0-or-later can be taken under GPL-3.0, and MIT, Apache-2.0, BSL-1.0 and SGI-B-2.0 are listed as GPL-3.0-compatible (FSF, https://www.gnu.org/licenses/license-list.html), so this is read as compatible with GPL-3.0-or-later. Working assumption, not legal advice, lawyer review owed. The image and the probe NRO are not published |
| mesa-switch (danfromtico) | https://github.com/danfromtico/mesa-switch | not studied | MIT (per nfsmw-nx notices) | Referenced | Alternative NVK build used by nfsmw-nx | |
| devkitPro devkitA64 / libnx | https://github.com/devkitPro, https://github.com/switchbrew/libnx | image `devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282` (as pinned by ngbrecomp-nx) | libnx ISC; toolchain per component | Referenced | Toolchain | Linked, not copied. The presenter (`src/switch/present`, ADR 0024) calls libnx's framebuffer/`NWindow` API from its public headers (libnx 4.12.0 in the pinned image) |
| deko3d (devkitPro) | https://github.com/devkitPro/deko3d | not studied | **unverified** | Referenced | Possible later renderer backend (M7) | |
| doa3-nx (toniisound) | https://github.com/toniisound/doa3-nx | not cloned (earlier research) | GPL-3.0 | Referenced | "Each user builds it" distribution model | |
| defjam-sw, nfsu2-sw | https://github.com/R-drg/defjam-sw, https://github.com/antoxa2584x/nfsu2-sw | not cloned (earlier research) | defjam-sw MIT (nfsu2-derived files unclear); **nfsu2-sw has no licence** | Referenced | Settings precedents | **Do not copy from nfsu2-sw** |
| switch-examples application template (switchbrew) | https://github.com/switchbrew/switch-examples/blob/d6db1e45c9a577fdfc2cb9304aa51266d7c175dd/templates/application/Makefile | `d6db1e45c9a577fdfc2cb9304aa51266d7c175dd` (2019-04-05, last change to that file) | Creative Commons Public Domain Mark 1.0 (repo README badge; no LICENSE file) | **Reused (public domain)** | Structure and about 21 of the 61 non-trivial lines of the top-level `Makefile` (build-directory re-invocation, `switch_rules` include, NRO/NACP variables, dependency rules); about 4 lines of `bench/switch/Makefile` | No notice is required for public-domain material; recorded here for provenance (review F26, 2026-12-15). Our changes (two-app driver, flags, paths) are GPL-3.0-or-later |
| extract-xiso (XboxDev) | https://github.com/XboxDev/extract-xiso | `3f5b62cfe68f000b0e3c8a30104973f3a297948e` | No licence detected by GitHub (NOASSERTION); treat as all rights reserved | Read for facts | XDVDFS directory-entry layout and full-dump partition offsets, cited in `tools/ngbtool/xiso.py` | No code copied; `xiso.py` is written from the facts |
| xboxdevwiki.net | https://xboxdevwiki.net/XDVDFS, https://xboxdevwiki.net/Xbe and related pages | read 2026-12 | wiki text (no code taken) | Read for facts | XDVDFS sector size, volume descriptor and attribute flags (`tools/ngbtool/xiso.py`); XBE header fields (`tools/ngbtool/xbe.py`); drive letters and partitions (`src/platform/path_map.hpp`) | Facts only |
| nxdk (XboxDev) | https://github.com/XboxDev/nxdk | not pinned (repo `master`, `848bc0e9` at 2026-12-15); the `lib/xid/` path cited in `input_map.hpp` is from memory and unverified | Multiple licences (its `LICENSES/` folder); not checked file by file | Read for facts | `XINPUT_GAMEPAD` button bits and analogue-button order (`src/platform/input_map.hpp`, labelled unverified there) | No code copied |

## Task PLATFORM (feat/platform-settings): settings library and platform design
- `src/settings/` (settings library, `toml_lite` TOML-subset parser, tests): original code written for this project, GPL-3.0-or-later. No third-party source copied.
- Design ideas (not code) were taken from reading, under their licences: nfsmw-nx (GPL-3.0, https://github.com/StevensND/nfsmw-nx: TOML config and docked/handheld auto resolution, overlay colour scheme, audio output parameters, memory notes); defjam-sw (MIT, https://github.com/R-drg/defjam-sw: settings keys, button-layout issue #2); ngbrecomp / ngbrecomp-nx (https://github.com/aniikiki/ngbrecomp-nx: settings menu options). No files copied.

## Task GFX (feat/renderer-harness): `src/gfx`, `tests/gfx`, `.github/workflows/gfx.yml`
All code in `src/gfx/`, `src/gfx/shaders/` and `tests/gfx/` is original, written for this project, GPL-3.0-or-later.
**No third-party code was copied.** The sources below were read for facts only (formulas, enum semantics, file
layouts); no text or code from them is in the tree.

| Source | URL | Version read | Licence (as read) | Status | Facts used |
|---|---|---|---|---|---|
| NV_register_combiners spec (Khronos OpenGL registry) | https://registry.khronos.org/OpenGL/extensions/NV/NV_register_combiners.txt | v1.7 (2007-02-01), read 2026-12-15 | Khronos registry document, NVIDIA copyright; "IP Status: NVIDIA Proprietary" refers to the hardware technique, not a code licence | Read | Input mappings (table .4), general stage computations and [-1,1] clamps, mux selection and its 2000-08-11 correction, final combiner formula, E*F and spare0+secondary pseudo-registers, register table and initial values, default stage state |
| NV_register_combiners2 spec | https://registry.khronos.org/OpenGL/extensions/NV/NV_register_combiners2.txt | read 2026-12-15 | as above | Read | Per-stage constants |
| xemu NV2A pixel-shader translator | https://github.com/xemu-project/xemu/blob/9896f073e739a46102d8f4b97c7eaa3bac54c1aa/hw/xbox/nv2a/pgraph/glsl/psh.c | `9896f073e739` | GPL-2.0-or-later (file header: "version 2 or (at your option) version 3"); repo licence field NOASSERTION | Read | NV2A-specific combiner behaviour: output mappings (bias, shift left 1/2, shift-left-1-with-bias, shift right 1), mux on MSB/LSB of r0.a, AB/CD blue-to-alpha, complement flags of v1/r0 in the final sum. Our code was written independently from these facts |
| envytools documentation | https://github.com/envytools/envytools (tree `docs/hw/graph/kelvin`) | `f102b82381f3` | MIT (repo) | Listed, not needed | Checked for NV2A ("Kelvin") combiner documentation; nothing used |
| Microsoft D3DTEXTUREOP documentation | https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dtextureop | page updated 2021-03-15, read 2026-12-15 | Microsoft documentation (no code taken) | Read | Formulas of the fixed-function texture-stage operations (our readings of ambiguous ones are listed in `src/gfx/ff_combiner.hpp`) |
| nfsmw-nx presentation notes | https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/app/src/nfsmw_ajustes_graficos.cpp and `sdk/src/ui/vulkan/vulkan_presenter.cpp` | `900e8bdcb734` | GPL-3.0 | Read | Swap-interval-2 problems (beating clocks, WSI resetting the interval on swapchain creation, FIFO quantisation and producer blocking measurements) modelled in `pacer_sim` |
| FIPS 180-4 (SHA-256), RFC 1950/1951 (zlib/deflate stored blocks), W3C PNG spec, netpbm PAM format, Vulkan spec (`VkPipelineCacheHeaderVersionOne`) | public standards | n/a | standards | Read | Algorithms and file layouts implemented from the specifications |
| Vulkan-Headers (Khronos) | https://github.com/KhronosGroup/Vulkan-Headers | shallow clone in a scratch dir, not in the tree | Apache-2.0 / MIT | Build-time only (CI installs `libvulkan-dev` from apt) | Compile check of the Vulkan scene runner |

## Task R-02 (feat/devices-on-bus): `src/devices`, `tests/devices`, `.github/workflows/devices.yml`
All code is original, written for this project, GPL-3.0-or-later. **No third-party code was copied.** The sources
below were read for facts only (addresses, register offsets, bit positions, reset and acknowledge behaviour); each is
cited in [RENDERER.md](architecture/RENDERER.md) section 18 and in the headers.

| Source | URL | Version read | Licence (as read) | Status | Facts used |
|---|---|---|---|---|---|
| xemu NV2A model | https://github.com/xemu-project/xemu/tree/9896f073e739a46102d8f4b97c7eaa3bac54c1aa/hw/xbox/nv2a (`nv2a_regs.h`, `nv2a.c`, `pmc.c`, `pfifo.c`, `user.c`) | `9896f073e739` | LGPL-2.1-or-later (xemu `hw/xbox`); not copied | Read | Block offsets and sizes, BAR0 size, register offsets (PMC/PFIFO/PGRAPH/PCRTC interrupt pairs, CACHE1 and USER DMA put/get), PMC bit positions, `PMC_BOOT_0` value, write-1-to-clear status, how the IRQ line is derived, USER channel decoding |
| xboxdevwiki.net Memory | https://xboxdevwiki.net/Memory | read 2026-12-15 | wiki text (no code taken) | Read for facts | Physical windows of the NV2A, APU and AC97 (ACI) registers |

## Task KSHIM (feat/kernel-shim): `src/kshim`, `tests/kshim`, `tools/ngbtool/bind_imports.py`, `.github/workflows/kshim.yml`
All code is original, written for this project, GPL-3.0-or-later. **No third-party code or text was copied.** The
sources below were read for facts only (export names and ordinals, prototypes, structure layouts, constant values,
emulator behaviour); each fact is cited with its path in `docs/architecture/KERNEL_SHIM.md`. ADR 0015 has the
licensing notes.

| Source | URL | Version read | Licence (as read) | Status | Facts used |
|---|---|---|---|---|---|
| nxdk `lib/xboxkrnl/` (`xboxkrnl.exe.def`, `xboxkrnl.h`, `xboxdef.h`) | https://github.com/XboxDev/nxdk/tree/848bc0e9b4cf/lib/xboxkrnl | `848bc0e9b4cf` | CC0-1.0 (SPDX line 1 of each file); repo per-file SPDX | Read | Export names/ordinals 1..366, calling conventions and argument sizes (all 363 prototypes cross-checked against our table), structure layouts (DISPATCHER_HEADER, KTIMER, KDPC, KINTERRUPT, KMUTANT, KSEMAPHORE, RTL_CRITICAL_SECTION, OBJECT_ATTRIBUTES, FILE_* classes, MM_STATISTICS, MEMORY_BASIC_INFORMATION, XBOX_HARDWARE_INFO, XBOX_KRNL_VERSION, LAUNCH_DATA_PAGE), EEPROM indices, PAGE_* values |
| xboxdevwiki (Kernel, Hard Drive, XBE pages) | https://xboxdevwiki.net/Kernel, https://xboxdevwiki.net/Hard_Drive, https://xboxdevwiki.net/Xbe | read 2026-12-15 | wiki content | Read | Retail ordinal range, devkit/profiling-only ordinals, partition/drive table, XBE section header layout |
| xboxrecomp (sp00nznet) `src/kernel/`, `docs/formats/kernel-exports.md`, `tools/kernel_audit/` | https://github.com/sp00nznet/xboxrecomp/tree/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2 | `e71693bb389e` | MIT | Read | Shim architecture (thunk patching, ICALL routing, argument-size table, data area), its stub policy and known pitfalls; "~147 typical imports" figure |
| ngbrecomp (gamboozino), vendored `xboxrecomp/` | https://github.com/gamboozino/ngbrecomp/tree/7f884229d785780dc1ca5bd520352632ffe57b99 | `7f884229d785` | GPL-3.0-or-later; `xboxrecomp/` MIT | Read | Which kernel copy it builds and where it initialises it (`src/main.c`) |
| Cxbx-Reloaded | https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/tree/585c49a50af1 | `585c49a50af1` | GPL-2.0-or-later (file headers); repo GPL-2.0 | Read | KeQueryPerformanceFrequency value, KeTimeIncrement, tray-state values, EEPROM defaults and enumerations, 64 KB granularity, top-down contiguous search, 0x80000000 contiguous window, MmMapIoSpace and MmClaimGpuInstanceMemory behaviour, one-entry NtQueryDirectoryFile, interrupt facts (bus level = vector - 0x30, IRQL = 27 - level, one KINTERRUPT per level, IRQ names: GPU 3, APU 5, ACI 6) |
| xemu `hw/xbox/smbus_xbox_smc.c` | https://github.com/xemu-project/xemu/blob/9896f073e739/hw/xbox/smbus_xbox_smc.c | `9896f073e739` | MIT-style notice in that file (repo GPL-2.0) | Read | SMC tray-state values (second source) |
| FIPS 180-4 (SHA-1), RFC 2104 (HMAC), RFC 2202 test vectors, RC4 (public description) | public standards | n/a | standards | Read | Algorithms and test vectors implemented from the specifications |

## ADR 0019 (docs/adr-0019-mac-testrun): pre-hardware test runs on macOS
No third-party code was copied. The host-shell libraries are planned **dynamic-link dependencies installed by the
user** (Homebrew or the LunarG SDK), never vendored and never distributed by this project, so no NOTICE file is needed.
If a host binary is ever distributed (not planned), Apache-2.0 §4 requires shipping the licence texts and the NOTICE
content of MoltenVK and the Vulkan loader with it. Licence compatibility with GPL-3.0-or-later: FSF licence list,
<https://www.gnu.org/licenses/license-list.html>. Working assumption, not legal advice, lawyer review owed.

| Source | URL | Version read | Licence (as read) | Status | What was used |
|---|---|---|---|---|---|
| MoltenVK (Khronos) | https://github.com/KhronosGroup/MoltenVK | not pinned | Apache-2.0 | Planned dependency (user-installed, dynamic link) | Vulkan-on-Metal driver for the host shell (ADR 0019 (b)) |
| Vulkan loader (Khronos) | https://github.com/KhronosGroup/Vulkan-Loader | not pinned | Apache-2.0 | Planned dependency (user-installed, dynamic link) | Vulkan loader for the host shell |
| SDL2 (libsdl.org) or GLFW | https://github.com/libsdl-org/SDL, https://github.com/glfw/glfw | not pinned | zlib | Planned dependency, one of the two (user-installed, dynamic link) | Window, surface, input and audio for the host shell |
| Ryubing (Ryujinx fork) | https://git.ryujinx.app/ryubing/ryujinx; read on the GitHub copy `Leuconoe/Ryubing` | `69f2c09` (copy, **unverified** against canonical) | MIT | Read for facts | Homebrew launch behaviour without firmware or keys, command-line flags (ADR 0019 (a)). Nothing from the emulator enters the repo or CI |

## ADR 0023 (feat/m4-boot): boot sequence, guest space, kernel header stand-in, TLS, USB stubs
All code is original, written for this project, GPL-3.0-or-later. **No third-party code was copied.** The facts below
are public format and hardware facts, read for understanding; no game-derived address, symbol or string is in the
tree (the harness's detailed log stays under `~/ngb-local`). Working assumption, not legal advice, lawyer review owed.

| Source | URL | Version read | Licence (as read) | Status | Facts used |
|---|---|---|---|---|---|
| Microsoft PE format specification | https://learn.microsoft.com/en-us/windows/win32/debug/pe-format | read 2026-12-15 | Microsoft documentation (no code taken) | Read for facts | Minimal PE header stand-in at 0x80010000 (`rt_boot.cpp`): `MZ`, `e_lfanew` at 0x3C, `PE\0\0`, machine 0x014C (i386), optional-header magic 0x010B, section-name field |
| xboxdevwiki.net Memory, Kernel, Hard Drive | https://xboxdevwiki.net/Memory, https://xboxdevwiki.net/Kernel, https://xboxdevwiki.net/Hard_Drive | read 2026-12-15 | wiki text (no code taken) | Read for facts | Kernel image at 0x80010000; USB (OHCI) controller windows 0xFED00000 and 0xFED08000 (unverified); partition table Partition0..5 (config area, E, C, X, Y, Z) and the 512 KiB config-area size (unverified) |
| nxdk `lib/xboxkrnl/xboxkrnl.h` | https://github.com/XboxDev/nxdk/tree/848bc0e9b4cf/lib/xboxkrnl | `848bc0e9b4cf` | CC0-1.0 | Read for facts | `KTHREAD.TlsData` offset 0x28 (`sched_adapter.cpp`); `LAUNCH_DATA_PAGE` field offsets (`rt_boot.cpp`) |
| Intel 64 and IA-32 SDM, vol. 1, 8.1.5 | https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html | read 2026-12-15 | Intel documentation | Read for facts | x87 control word reset value 0x037F (`rt_gen_bridge.c`) |
| Cxbx-Reloaded | https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/tree/585c49a50af1 | `585c49a50af1` | GPL-2.0-or-later | Read for facts | Second source for the Harddisk0 partition-to-drive mapping (`path_map.cpp`; unverified) |

The TLS-slot behaviour (negative TLS index, `[TlsData] = TlsData + 4`) and the start-up opens of `Partition1` and
`Partition5` were observed on the local host boot harness (ADR 0023). They are described in prose only, as generic
XAPI/compiler behaviour; no game code, address or string from those runs is committed. Working assumption, not legal
advice, lawyer review owed.

## M4 I/O (feat/m4-io): Io manager, KPCR block, NV2A sub-word access
All code is original, written for this project, GPL-3.0-or-later. **No third-party code was copied.** The sources below
were read for facts only (structure layouts and documented I/O-manager semantics). No ReactOS source is cited by the change (if ReactOS is ever read: GPL-2.0-or-later, facts only, no code). Structure
offsets were also checked against the title's lifted code on the local host boot harness; only kernel-structure offsets
(public ABI facts) are in the tree, never game code, addresses or strings. Working assumption, not legal advice, lawyer
review owed.

| Source | URL | Version read | Licence (as read) | Status | Facts used |
|---|---|---|---|---|---|
| nxdk `lib/xboxkrnl/xboxkrnl.h` | https://github.com/XboxDev/nxdk/blob/848bc0e9b4cf/lib/xboxkrnl/xboxkrnl.h | `848bc0e9b4cf` | CC0-1.0 | Read for facts | `IRP`, `DRIVER_OBJECT`, `DEVICE_OBJECT`, `KDEVICE_QUEUE` layouts, `IRP_MJ_*` values (`src/kshim/io.cpp`) |
| Cxbx-Reloaded `src/core/kernel/common/types.h` | https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/blob/585c49a50af1/src/core/kernel/common/types.h | `585c49a50af1` | GPL-2.0-or-later | Read for facts | `KPCR` (SelfPcr 0x1C, Prcb 0x20, Irql 0x24, PrcbData 0x28) and `KPRCB` size 0x258 (`src/glue/sched_adapter.cpp`); first 0x14 bytes of `IO_STACK_LOCATION` |
| Microsoft Windows driver documentation (IoCallDriver, IoCompleteRequest, IoSetCompletionRoutine, IoStartPacket, IoStartNextPacket, IO_STACK_LOCATION) | https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ | read 2026-12-15 | Microsoft documentation (no code taken) | Read for facts | NT I/O-manager semantics (stack-location walk, SL_INVOKE_ON_* flags, STATUS_MORE_PROCESSING_REQUIRED, StartIo at DISPATCH_LEVEL); Xbox differences are not public, so the NT behaviour is assumed (unverified) |
| xemu NV2A model | https://github.com/xemu-project/xemu/tree/9896f073e739a46102d8f4b97c7eaa3bac54c1aa/hw/xbox/nv2a | `9896f073e739` | LGPL-2.1-or-later; not copied | Already listed (R-02) | Write-1-to-clear interrupt status, kept for byte and halfword writes (`src/devices/nv2a.cpp`) |
