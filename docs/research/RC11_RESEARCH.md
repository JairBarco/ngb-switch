# rc11 research: techniques and libraries worth reusing

Status: research only, no code change. Date: 2026-12-21. Licence of this repo: GPL.

## How to read this

- Sources are public pages (GitHub READMEs, Vulkan docs, NVIDIA developer blogs, switchbrew wiki). Nothing here uses game data or keys.
- Evidence labels: **opened** means a researcher read the page; **snippet** means only a search result excerpt; **memory** means from general knowledge and must be verified before use.
- Almost no source gives a measurement on a Cortex-A57 or on Switch. Every speed number from the projects is from desktop x86 or an AMD/NVIDIA desktop GPU, so it shows relative size only. "Estimated gain" in the table is our own estimate, not project data.
- "Mac" means the existing host harness can prove it. "Console" means only a Switch run can prove it.
- Licence flags: xemu is GPLv2 "as a whole"; our port is GPLv3, so do not copy xemu code (reading it for design is fine, as already recorded in `docs/ATTRIBUTION.md`). The OpenAL Soft HRTF dataset is Apache-2.0 (fine for GPLv3, not for GPLv2-only).

## Where we already are (so we do not re-propose it)

From the repo: a persistent pipeline cache with recipe book and prewarm scheduler exists (`src/gfx/pipeline_cache.*`, header check `vk_pipeline_cache_header_matches`); uber and specialised pipeline twins exist; zstd is already used by zpack; only three dynamic states are set on the graphics pipeline (viewport, scissor, blend constants; `src/pgraph/vk_renderer.cpp` around line 1493); staging buffers and a texture budget exist. So the research below targets what is not there yet.

## Ranked table (top 18)

Goal tags: P = performance, A = audio, S = scene-change/loading stalls.

| # | Item | Goal | Est. gain | Risk | Effort | Licence | Proof | Key link |
|---|---|---|---|---|---|---|---|---|
| 1 | Keep movie frames out of the texture cache (own ring of 3 YUV planes or a bypass, convert to RGB in the fragment shader) | S,P | removes cache eviction at scene change and CPU colour convert; large for movie scenes | low | S-M | own code | Mac (logic), console (timing) | xemu cache design: https://github.com/xemu-project/xemu/blob/master/hw/xbox/nv2a/pgraph/vk/texture.c (read only) |
| 2 | Background pipeline compile at idle priority on one thread, raise priority when needed soon (NVIDIA guidance) | S | cuts 13 s worst-case hitch; no GPU cost | low | S | doc | console | https://developer.nvidia.com/blog/advanced-api-performance-pipeline-state-objects/ |
| 3 | Record-and-replay pipeline list per scene, replayed behind the loading screen (Fossilize idea, our own file; recipe book already half of this) | S | most of the 342 first-launch compiles move off the draw path | medium (list completeness) | M | Fossilize MIT, idea only | Mac (ordering), console (time) | https://github.com/ValveSoftware/Fossilize |
| 4 | Enumerate pipelines at asset-load time, plus a fixed list for post/2D, compiled on workers (UnleashedRecomp does this) | S | removes most compile-on-first-draw stalls | medium | M | GPL-3.0 (compatible) | Mac (enumeration) | https://github.com/hedge-dev/UnleashedRecomp |
| 5 | Dolphin-style underrun concealment: when the queue is empty replay the last half-queue with short fades instead of silence; if too long, pull the playhead back | A | removes hard dropouts after guest stalls | low | S | Dolphin GPLv2+ (idea; write own code) | Mac (inject stalls) | https://github.com/dolphin-emu/dolphin (Mixer.cpp, opened) |
| 6 | Dynamic rate control with a tight clamp (about +/-0.5 percent) to hold the buffer near 50 percent | A | smooth drift handling, inaudible | low | S | idea | Mac | libretro docs (title only): https://docs.libretro.com/development/cores/dynamic-rate-control/ |
| 7 | Audio thread never waits on the guest: fixed-quantum free-running APU thread, guest writes via SPSC ring drained at block boundaries, stale voices keep playing | A | removes the root cause of stall underruns | medium | M | rigtorp SPSCQueue MIT | Mac | https://github.com/rigtorp/SPSCQueue |
| 8 | Vulkan extended dynamic state (core in Vulkan 1.3): move cull, depth test/write/compare, stencil, topology, front face out of the pipeline key | S,P | fewer pipeline variants (guess 30-60 percent fewer; depends on how many of the 342 differ only in these) | medium (driver support, NXVK exposure) | M | spec | console (support), Mac (count variants by key) | https://docs.vulkan.org/ ; Ryujinx PR https://github.com/Ryujinx/Ryujinx/pull/6831 (snippet) |
| 9 | Dynamic resolution driven by gpu_ms, then FSR1 EASU+RCAS to reach output size | P | render 1.0x-1.25x, upscale to 1.5x: several ms of a 21 ms flip; EASU cost on Maxwell unmeasured (desktop: 0.5 ms at 1440p) | medium (image-changing, upscaler is deferred by policy) | M | FSR1 MIT | Mac (correctness), console (cost) | https://github.com/GPUOpen-Effects/FidelityFX-FSR |
| 10 | Uniform and shader-state change detection by hash, skip lookup and bind when not dirty (xemu `pgraph_vk_bind_shaders`) | P | low single-digit percent of render CPU | low | S | idea only | Mac | https://github.com/xemu-project/xemu/blob/master/hw/xbox/nv2a/pgraph/vk/shaders.c |
| 11 | CPU boost during loading and shader build only; never during play (boost halves-to-quarters GPU clock) | S | up to 1.75x CPU speed during compile/load | low if scoped; high if left on | S | libnx ISC | console only; supervisor-owned clock code | https://switchbrew.org/wiki/APM_services |
| 12 | Per-frame upload budget plus persistent staging ring with a fence per slot; split big textures across frames | S | removes scene-change texture hitches (budget value needs console) | low | M | own code | Mac (scheduler), console (budget) | design; Vulkan spec |
| 13 | Predictive prefetch: log ordered asset reads per scene on a play-through, prefetch the next scene's list on a low-priority worker within a memory cap | S | depends on miss rate; measure first | low | M | own code | Mac | design (no source) |
| 14 | Ubershader fallback only while the specialised pipeline compiles (RT64, Dolphin). We already have uber twins; the work is making the fallback policy complete | S | no stall; GPU cost while active | medium (GPU-bound) | S-M (policy) | RT64 MIT, Dolphin GPLv2+ | Mac | https://github.com/rt64/rt64 ; https://dolphin-emu.org/blog/2017/07/30/ubershaders/ (snippet) |
| 15 | Push-buffer parse cost: batch by state, sort draws by shader, minimise pipeline binds, narrow barriers (NVIDIA Vulkan do/don't) | P | a few percent | low | S-M | doc | Mac (counts), console (time) | https://developer.nvidia.com/blog/vulkan-dos-donts/ |
| 16 | PGO now, then try BOLT on the linked aarch64 ELF (needs relocations kept; check it survives elf2nro) | P | BOLT'd Clang 27 percent on AArch64 in one EuroLLVM talk (compiler workload, not ours); PGO already planned (#213) | medium (toolchain is devkitA64/GCC; BOLT is LLVM-side) | M-L | Apache-2.0 with LLVM exception | Mac (profile), console | https://www.llvm.org/devmtg/2025-04/slides/quick_talk/yakubova_lto_bolt.pdf |
| 17 | Compression choice measured on console: LZ4 (HC for ratio) vs zstd for textures and movies; decode off the game thread | S | LZ4 decodes about 3x faster than zstd -1 on x86 (5060 vs 1570 MB/s), zstd compresses 37 percent smaller; A57 unmeasured | low | S | LZ4 lib BSD-2 (the lz4 CLI is GPL-2.0+); zstd BSD/GPLv2 | ratio on Mac, speed console | https://github.com/lz4/lz4 |
| 18 | Cheap fallback reverb (Freeverb, public domain) when load is high; I3DL2-mapped FDN as the quality path | A | lower audio CPU under stress | low | S / M | Freeverb PD | Mac | https://github.com/sinshu/freeverb |

Rank logic: items 1-4 and 12 hit the measured scene-change stall; 5-7 hit the measured audio failure; 8-10 and 15 hit the render CPU and GPU limits; 9 is the only large GPU saving. Gains are estimates, to be replaced by console numbers.

## What we should NOT do

- Do not adopt VK_EXT_graphics_pipeline_library or VK_EXT_shader_object unless the NXVK layer reports them. The Vulkan proposal says fast-linked pipelines can be up to about 50 percent slower, which hurts a GPU-bound title. The extensions are very unlikely on this stack (not verified; check `vkEnumerateDeviceExtensionProperties` once on console and record the answer).
- Do not leave CPU boost mode on during play. Per switchbrew it pushes the GPU to its minimum clock, and we are GPU-bound.
- Do not copy xemu or Cxbx code (GPLv2 only vs our GPLv3). Reading for design is allowed and recorded.
- Do not swap in a heavier resampler (r8brain, libsamplerate best quality) or Opus/SoundTouch time-stretch for short stalls; rate control and concealment are cheaper. No source showed an audible gain over our sinc SRC.
- Do not ship a prebuilt pipeline-cache blob of someone else's device or driver; the VkPipelineCache header (vendor, device, UUID) plus our own key already invalidates it, and a system update changes the driver.
- Do not add an allocator (mimalloc, rpmalloc) or SIMD wrapper (SIMDe) before a profile shows malloc or missing intrinsics as hot. NEON is already native on both Mac and Switch, so SIMDe adds nothing.
- Do not use libdeflate for zpack (zstd is already the container codec; deflate has no advantage).
- Do not transcode movies to AV1 (dav1d) as a first step; it costs build time and fidelity for an unproven gain.

## Topic 1: Xbox/NV2A and recompilation projects

- **xemu** (opened): two LRU caches (shader state 1024 entries, shader modules 50x1024), GLSL built synchronously on a miss, no ubershader, no async compile, no VkPipelineCache. So xemu pays the same first-use cost we do; it is the baseline, not a model for compile hiding. Its useful ideas: hash-based dirty detection for uniforms and shader state (item 10), a texture cache keyed on VRAM offset, length and shape with page dirty bits (item 1), and compute passes for surface upscale and conversion. Licence GPLv2 as a whole, so read only.
- **UnleashedRecomp** (opened, GPL-3.0): builds pipelines on workers before an asset counts as loaded, with a fixed list for what cannot be predicted. This is the closest match to our problem (item 4).
- **RT64 / Zelda64Recomp** (opened README, MIT): ubershaders so compile cannot cause stutter, plus GPU-side vertex work. The README gives no numbers. We already have uber twins; take the policy, not the code.
- **Dolphin ubershaders** (snippet, page blocked): ubershader only while the specialised variant compiles in the background. Best-documented precedent.
- **Cxbx-Reloaded**: nothing usable retrieved; low priority.

## Topic 2: Switch emulators, Vulkan features, platform

- Ryujinx keeps a per-game disk shader cache rebuilt after driver or emulator updates (snippet). We match this already; the lesson is to key on driver version and treat mismatch as rebuild.
- Extended dynamic state reduces pipeline count (Ryujinx PR, snippet); Eden/yuzu forks report driver-specific bugs with it on some GPUs (snippet), so keep it switchable at runtime. Our pipeline only has 3 dynamic states today, so the headroom is real (item 8). Mac can count how many of our pipeline keys collapse if those fields leave the key.
- VK_KHR_pipeline_binary (opened): store driver binaries in an app cache; likely unavailable here; a plain VkPipelineCache on SD is the fallback and already exists.
- NVIDIA guidance (opened): create PSOs on worker threads at low priority; generic first, specialise later; minimise pipeline binds; few narrow barriers; use UNDEFINED layout when contents are not needed; clear with loadOp; flipping depth compare direction can disable Z-cull. The page has no MSAA or render-pass cost figures for Maxwell, and no Maxwell-specific numbers were found. Worth a console check: do we change depth compare direction mid-frame.
- libnx and deko3d (opened): libnx ISC, deko3d zlib. deko3d is explicit and precompiles shaders offline; switching renderer is out of scope for rc11.
- Clocks (opened, switchbrew): default config is 1020 MHz CPU, 307.2 MHz GPU, 1331.2 MHz memory; boost configs pair 1785 MHz CPU with 76.8 MHz GPU. Clock code is owned by the supervisor's agent; this report only flags the trade-off.
- Not found: core affinity and thread-priority guidance for Switch applications (memory says cores 0-2 are available; verify on console).

## Topic 3: CPU side

- A57 optimisation guide exists (ARM UAN 0015B, via documentation-service.arm.com); the snippets gave no usable numbers. Chips and Cheese describes the A57 as 3-wide out-of-order with small schedulers (https://chipsandcheese.com/p/cortex-a57-nintendo-switchs-cpu), i.e. branchy, pointer-chasing code (our push-buffer parse) suffers; data-oriented per-draw state (flat arrays, fewer indirections) is the right direction. No measured result found; treat as a hypothesis for profile work.
- Lock-free queues: rigtorp SPSCQueue (MIT, opened; header-only, cached indices, padding; Ryzen 91 ns round trip, no ARM numbers). moodycamel ConcurrentQueue (BSD/Boost, opened; MPMC, no cross-producer ordering, so use for asset jobs, never for the audio command stream).
- Allocators: mimalloc (MIT) and rpmalloc (public domain/MIT) are portable but benchmarks are on 16-36 core machines and no page mentions Switch. Only try if a profile shows malloc hot.
- Hashing: xxHash (library BSD-2, CLI GPLv2) has an XXH3 NEON path; no ARM numbers given. We already have our own `hash64_wide`; only use xxHash if a change needs a standard format.
- Compression: see item 17. A decode-speed estimate for the A57 is about 1 GB/s for LZ4 and 300-500 MB/s for zstd (an estimate, not measured). zstd is already linked.
- PGO/BOLT: ARM learning paths describe LTO + IR-PGO + BOLT workflows (https://learn.arm.com/learning-paths/servers-and-cloud-computing/pgo/). One LLVM Discourse thread says CSPGO on AArch64 gave little and context-sensitive profiles are not fully supported there. Propeller on AArch64: no evidence found. Our toolchain is devkitA64 (GCC); BOLT and LLVM PGO need the LLVM path, so confirm the build uses the same compiler as the profile.

## Topic 4: GPU and renderer

- Dynamic resolution plus FSR1 (item 9): FSR1 is MIT; EASU is 12 gathers per pixel, RCAS 5 taps; AMD quotes 1.0 ms or less at 4K and 0.5 ms at 1440p on mainstream desktop cards. No Switch 1 measurement was found. Our guess for EASU at 720p-class output on Tegra X1 is 1-2 ms, to be measured. Mac can prove image correctness and the controller logic only.
- Surface and format conversion on GPU compute: xemu does surface upscale and format conversion as compute passes. For movies, a YUV-to-RGB fragment pass is the simplest win (item 1).
- BCn: Maxwell reads BC1-BC7 natively, and rc4 already fixed `tex_bc=0` (BC-1). No new work.
- Not researched in depth (no sources opened): VMA, spirv-opt, SPIRV-Cross, shadow-map filtering cost. Reasoning only: specialisation constants shrink shader instruction counts but add a pipeline variant per value, which is the wrong trade while compile count is our stall. Follow-up task if wanted.

## Topic 5: Audio

- Concealment and rate control (items 5, 6): Dolphin's mixer (opened) moves the playhead back when the queue is too long and, on empty, replays the last half-queue with fade-out/fade-in constants instead of silence. Dolphin 5.0 also used queue-depth rate control (snippet). libretro documents the +/-0.5 percent dynamic rate control idea (title only). These solve exactly "guest stalled, audio ran dry".
- Jitter buffer recipe (synthesis): target about 3-4 blocks of 5 ms; over target skip; under target rate-control; empty replay with fade; count underruns in the diag so the change is provable.
- Resamplers: r8brain-free-src (MIT; 38 M samples/s per core claimed on a Ryzen; no NEON mention), libsamplerate (reference, 145 dB SNR best mode; licence believed BSD-2, memory), soxr (LGPL-2.1 with NEON, memory), speexdsp (BSD-3, memory). Verdict: keep our sinc SRC; use libsamplerate offline as a test oracle on the Mac.
- Time-stretch: SoundTouch (LGPL-2.1, opened) adds tens of ms of latency; not worth it for short stalls. Opus PLC applies only to Opus streams.
- Xbox ADPCM: FFmpeg `adpcm.c` has an XBOX IMA decoder (LGPL-2.1+), vgmstream lists it (licence believed ISC, memory), xemu `hw/xbox/mcpx/apu/vp/adpcm.h` (GPLv2). Use as bit-exact test oracles on the Mac, do not copy.
- Reverb: Freeverb (public domain) as cheap fallback; an I3DL2-style FDN is custom work (no clean permissive reference found); xemu actually runs the Xbox DSP code via a JIT, which is what we replace, so exact I3DL2 parity is not a goal. We already ship ADR 0047 room reverb; this is only about a load-based fallback.
- HRTF/3D: xemu `vp/hrtf.h` is the closest to the original; OpenAL Soft (LGPL-2+, SADIE II dataset Apache-2.0) is reference only.
- Switch output: RetroArch's audout driver uses 5 buffers (3 otherwise) rounded to 0x1000 bytes (snippet); audren has a rendering time limit of 70-80 percent (switchbrew, units not stated). Nothing found on core affinity or priority. Keep audout; moving to audren would lose custom ADPCM and reverb.

## Topic 6: Scene-change and loading stalls

- Pipeline cache (opened Vulkan docs): the header holds vendor, device and pipelineCacheUUID; mismatch means discard. We already do this. Measured stall data: 342 compiles at about 300 ms is roughly 100 s of single-thread compile, 13 s worst case; warm cache 6 compiles. So the cache itself is not the gap; coverage on first launch is (items 2-4).
- Fossilize (opened, MIT): record pipeline create-infos to a database, replay on workers. Its layer needs the Vulkan loader, so reuse the idea inside our recipe book rather than the code.
- DXVK (opened, zlib): documents stutter from draw-time compile and the GPL-library extension as its mitigation; on our stack the mitigation is item 8 instead.
- Upload hitches: one persistent mapped staging ring (16-32 MB), a per-frame byte budget (start 2-4 MB, tune on console), a fence per slot. On Tegra unified memory the "staging copy" cost is a CPU memcpy, so also test writing straight into host-visible linear images. All design, no source measurement.
- Movie frames: pl_mpeg (opened, MIT, MPEG1 only, claims 4K60 on one desktop core) shows 720x480 is cheap to decode; the problem is cache pollution, not decode (item 1). dav1d (BSD-2, ARMv8 asm) only matters if movies were re-encoded.
- Loading-screen masking: keep the loading screen until the compile and prefetch queue is empty or a time cap hits, then continue in the background. Policy, no source.

## Suggested order for rc11

1. Pipeline stall package: items 2, 3, 4 (one compile thread at idle priority, per-scene record and replay, load-time enumeration). Mac proves ordering and list completeness; console proves the stall is gone.
2. Movie texture path: item 1.
3. Audio package: items 5, 6, 7, with an underrun counter in diag.
4. Pipeline count: item 8 (Mac: count the collapse; console: check extension support).
5. Dynamic resolution and FSR1: item 9 after the console GPU-time measurement; image-changing, supervisor decision.
6. Measure LZ4 vs zstd decode on console (item 17) and the allocator question only if a profile asks for it.

## Open questions needing a console run

- Which of VK_EXT_extended_dynamic_state, graphics_pipeline_library, shader_object, pipeline_binary does NXVK report?
- Measured EASU/RCAS cost at the target output size on Tegra X1 at handheld clocks.
- Actual A57 decode speed of LZ4 vs zstd on our data.
- Thread core and priority placement for the audio thread.
- Does any pass flip the depth compare direction (Z-cull loss)?
