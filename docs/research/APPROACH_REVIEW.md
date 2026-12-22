# Approach review: are we on the right track?

Date: 2026-12-21. Type: research only, no code change. Scope: the whole approach. The narrower rc11 technique list
lives on branch `research/rc11` as `docs/research/RC11_RESEARCH.md`; this review does not repeat it.

How to read this document:

- **FACT** means a web page or one of our own docs says so, and the link is next to it.
- **INFERENCE** is our reading of the facts. It can be wrong.
- **Not loaded** means a page failed (HTTP 403, truncated, or not found). We did not guess what it said.
- Some web material (takedown news dated Nov-Dec 2026, an arXiv paper) comes from secondary outlets or was summarised
  by a research helper and was not re-read by the reviewer. Those lines say "reported".
- Nothing here is legal advice.

---

## 1. Verdict

**Right track, with two strategic corrections.**

1. The core choice (lift the game to native code, write our own kernel and device layer, reuse a known-good renderer
   design) is the same choice every successful console recomp project made. Nothing found says it is wrong for this
   game, and the alternative (an emulator CPU core on a 1020 MHz Cortex-A57) would be slower, not faster.
2. But the console numbers say the **bottleneck is the GPU and shader compile, not the recompiler.** The project has
   spent a large share of its effort on guest-CPU micro-gains (ADR 0041: about 4.5 percent fewer instructions) while the
   console spends about 21 ms of GPU time per flip in handheld Balanced
   ([QUALITY_KNOBS.md](../perf/QUALITY_KNOBS.md) section 4; rc6 console findings, kept locally). The next gains are in render cost,
   shader count and scene-change work, and our Mac harness cannot measure those (see section 8).
3. Our Mac harness measures GPU time at 0.74 ms for the same preset that costs 21 ms on the console
   (`docs/perf/QUALITY_KNOBS.md` section 3 versus section 4). That is a gap of about 28x. Any GPU decision proven only on
   the Mac is unproven.

---

## 2. Question 1: static recompilation versus emulation

### Facts

- Comparable projects all work the same way: parse the executable, find functions, lift to C or C++, link against a
  hand-written runtime. xboxrecomp: https://github.com/sp00nznet/xboxrecomp. N64Recomp:
  https://github.com/N64Recomp/N64Recomp. UnleashedRecomp: https://github.com/hedge-dev/UnleashedRecomp.
  Zelda64Recomp: https://github.com/Zelda64Recomp/Zelda64Recomp.
- Recompilation is not automatically faster than emulation. A trade article says graphics, synchronisation, game logic
  and loading still limit speed:
  https://techyorker.com/xbox-game-recompilation-what-pc-players-should-check-before-choosing/.
- UnleashedRecomp says single-thread CPU speed often limits it before the GPU does, and that synchronous original-game
  operations cause hitches of up to about 10 ms: https://github.com/hedge-dev/UnleashedRecomp.
- Known correctness traps reported by xboxrecomp and a sibling project (hl2-recomp,
  https://raw.githubusercontent.com/sp00nznet/hl2-recomp/HEAD/README.md): indirect calls (vtables, function pointers);
  jump tables with null slots, a non-zero base or inline placement; x87 stack, flags, rounding mode and MXCSR; critical
  section order and thread-local state; vblank, timer and audio-buffer expectations. hl2-recomp also lists silent
  miscompiles that only showed up late: a forward `rep movs` lowered to `memcpy` that lost 165,448 bytes, `bt` and `bts`
  on memory masking the bit offset, the carry flag read after it was dead, `comiss` emitted as a comment (19 float
  compares wrong), tail calls not ending a function (837 functions hidden), and about 1 run in 10 failing from a
  free-list sentinel and a lock never released.
- N64Recomp resolves `jalr` at run time through a lookup and does not mention self-modifying code. A 2026 arXiv paper
  (reported, not re-read) argues fully static lifting cannot handle self-modifying code: https://arxiv.org/pdf/2609.16423.
- The upstream game port we build on keeps game logic at 60 steps a second and adds optional extra render frames, the
  same split Zelda64Recomp uses: https://github.com/gamboozino/ngbrecomp.
- On Switch, the existing fork claims "mostly 720p/60 on an overclocked Switch": https://github.com/aniikiki/ngbrecomp-nx.
  That is the fork's own claim; we measured 20-25 fps at stock clocks on the same class of hardware.
- Cxbx-Reloaded: the only figure found is "16 percent playable" in a search snippet; the page itself returned 403
  (not loaded). No Ninja Gaiden specific Cxbx issue was found.

### Inference

- Static recompilation is right for this target. An emulator would need a JIT, which Atmosphere title mode allows but
  which would cost more CPU than lifted code, and the game is already render-bound.
- Our pitfalls not yet met, ranked by how late they usually appear:
  1. **Silent miscompiles** (the hl2-recomp list). We have a large host test tree (`tests/`), but we found no
     differential test that runs lifted code against a reference CPU for flags, `rep movs`, `bt`, x87 and SSE. A rare
     wrong flag shows up as "a boss sometimes does not die" months later. See improvement I-9.
  2. **Rare guest deadlocks.** xemu has fixed-point hard freezes in chapters 5, 9 and 14
     (https://github.com/xemu-project/xemu/issues/2542). Our own scheduler (ADR 0014) is a different model, but the
     same game logic can livelock on a timing assumption. Chapter 14 is a good regression milestone.
  3. **Self-modifying or runtime-generated code.** Probably absent in this title, but unchecked in our docs.
- **Divergence from upstream is a real maintenance cost.** Upstream shipped fifteen releases in the last week
  (v1.1.8 on 14 Dec to v1.2.2 on 21 Dec: https://github.com/gamboozino/ngbrecomp/releases), including "slow file reads
  and opens no longer hold the single virtual CPU while the drive works" (v1.2.2). We pinned `7f88422` on 14 Dec
  (ADR 0001) and, since ADR 0025, render from NV2A push-buffer methods, where upstream hooks Direct3D calls and skips
  library bodies (about 8 percent less CPU on desktop, per its
  [renderer notes](https://github.com/gamboozino/ngbrecomp/blob/master/docs/renderer.md)). Both are defensible; the
  push-buffer route is more faithful to hardware but loses the meaning of calls, which is why we need heuristics such as
  `TargetClass::Shadow`. The cost is that every upstream game-specific fix has to be re-derived, not merged.

---

## 3. Question 2: what is known about Ninja Gaiden Black on other projects

All items below come from the xemu tracker unless noted. xemu is GPLv2-only; we may read behaviour and write our own
code, not copy it (our code is GPLv3).

| Topic | What is known | Link | Can we use it |
|---|---|---|---|
| Shadows | Shadow samplers with 16/24-bit depth; comparator sense is swapped between shadow and depth maps; a depth/clip-range hack was needed; Ryu's shadow still flickered | https://github.com/xemu-project/xemu/pull/840 | Yes as a checklist for our `0x2e` shadow path. Upstream ngbrecomp also swaps the compare operand and bias-fixes drawbridge meshes ([renderer.md](https://github.com/gamboozino/ngbrecomp/blob/master/docs/renderer.md)) |
| Signed textures | R-signed and G8B8 two-channel signed filters missing in xemu; NGB water looks rough; samples need [-1,1] | https://github.com/xemu-project/xemu/issues/587, https://github.com/xemu-project/xemu/issues/837 | Yes: check our water. Mac-provable with a synthetic texture |
| Specular and bloom | Skin and armour specular missing; fixed by reconstructing the specular power from `SET_SPECULAR_PARAMS` and handling light control | https://github.com/xemu-project/xemu/pull/2079 | Yes if our fixed-function path is the same gap |
| Vertex output above 1.0 | Intro video black unless position is made invariant or clamped; later not reproducible | https://github.com/xemu-project/xemu/issues/991 | Watch only |
| Frame pacing | An accuracy fix caused an NGB slowdown regression, fixed later | https://github.com/xemu-project/xemu/issues/453 | Lesson: extra sync points cost frame rate |
| Movies | NGB cutscenes stutter about every 2 seconds and audio is out of sync; open since 0.7.131, reproduced on Steam Deck March 2025, no cause found | https://github.com/xemu-project/xemu/issues/1724 | Nothing to adopt. **Nobody published a working Sofdec path**; our native movie kernels (ADR 0037) are ahead of the field, and the open risk is audio/video sync |
| Audio | NGB battle effects too quiet with HRTF on; HRTF off restores them | https://github.com/xemu-project/xemu/issues/2343 | Check our 3D mix default against this |
| Shader stutter | xemu has the same compile stutter; maintainer prefers faster compile and cache pre-warm over async | https://github.com/xemu-project/xemu/issues/2631 | We are already on that path |
| Bump env mapping, point sprites, MSAA, 480p/720p/1080i | No Ninja Gaiden specific evidence found | none | Do not assume they matter; the founder's logs should decide |
| 60 versus 30 fps cadence, save format | No independent source found | none | Our own ADR 0040 notes are the only evidence |

Not loaded: the Emulation General Wiki Cxbx page (403), the Korben and Kotaku pages (403).

Inference: the NV2A model is the weakest part of every project. Plan visible artefacts in shadows, water and specular
and test against synthetic cases, for example the `nxdk_pgraph_tests` suite mentioned in xemu #587.

---

## 4. Question 3: Switch performance reality and the renderer choice

### What NXVK is (facts)

- NXVK is a port of Mesa's NVK driver to Horizon, statically linked, Mesa 26.2.2, Vulkan 1.4, 178 device extensions:
  https://github.com/PalindromicBreadLoaf/nxvk/blob/switch/switch/README.md (re-read by the reviewer).
- Its README lists `VK_EXT_extended_dynamic_state` 1, 2 and 3, `VK_EXT_shader_object`, `VK_EXT_graphics_pipeline_library`,
  `VK_EXT_pipeline_creation_cache_control` and `VK_EXT_pipeline_creation_feedback`, and says swapchain images are
  triple-buffered, block-linear, zero-copy. It does not mention present modes or benchmarks. Listing an extension does
  not prove it is fast.
- **Correction to the rc11 research:** that report said graphics pipeline library and shader objects were "very
  unlikely on this stack". The NXVK README lists both. The rc11 caution about fast-link speed still stands.
- Other Switch Vulkan efforts exist: mesa-switch (MIT, Mesa 26.3.1,
  https://github.com/danfromtico/mesa-switch) and an attempt at a native Horizon backend
  (https://github.com/D3fau4/mesa-nvk-horizon). PPSSPP's Switch community build calls its Vulkan "experimental" and "not
  yet reliably faster than OpenGL" (https://www.gamebrew.org/wiki/PPSSPP_Switch_Community_Build).

### deko3d versus NXVK

- Facts: deko3d takes only precompiled shader binaries built offline with `uam`; it does no runtime compile
  (https://github.com/devkitPro/deko3d/blob/master/Primer.md). No benchmark of deko3d against NXVK was found.
- Inference: our pixel shaders are generated at run time from combiner state, so deko3d would need our own Maxwell code
  generator or a bounded offline set. That is a large cost with no evidence of a gain for a GPU-bound title, because a
  thinner API saves CPU and driver time, not shader or bandwidth time. **Keep the ADR 0003 stance: NXVK now, deko3d
  spike only on a synthetic harness. Do not start the spike unless a profile shows driver CPU time is large.**

### Clocks (facts)

- Official performance configurations (https://switchbrew.org/wiki/APM_services): CPU 1020, GPU 460.8, EMC 1600 for the
  handheld profile we use; GPU 768 is docked-only; CPU boost mode gives 1785 MHz but throttles the GPU to 76.8 MHz.
- sys-clk docs call 460 MHz the maximum handheld GPU clock: https://github.com/retronx-team/sys-clk/.
- 921.6 MHz is not in the retail table.
- Inference: our choices are right. Official profile by default, overclock opt-in, boost only during loading. A
  public default that depends on 921.6 MHz would cost battery and heat and would not survive a bad cooling day. Not
  found: libnx boost-mode docs, any measured thermal or battery table for 460/768/921.

### What other Switch ports achieve (not found)

No frame-rate data was found for Ship of Harkinian, 2Ship, SM64 port or Dolphin NX on Switch. We cannot say what
"typical" is. Dolphin NX reportedly uses an NVK-based renderer
(https://www.generationamiga.com/2026/07/28/standalone-dolphin-nx-emulator-launches-with-direct-nintendo-switch-optimisation/),
with no figures.

### The render cost itself (our own docs, inference on top)

- Fact (ours): handheld Balanced renders at scale 1.5, which is 720p from a 480p game, and the console spent 21.3 ms of
  GPU time per flip with 391 draws; the same run had 304,483 uber draws and 253,779 skipped draws
  (`docs/perf/QUALITY_KNOBS.md` section 4; console findings, rc6).
- Inference: 391 draws costing 21 ms on a 460 MHz Maxwell is a lot for a 2005 game. Part of it may be the uber shader
  fallback (generic combiner code is expensive per pixel), part is pixel count at 1.5x (2.25 times the pixels of 480p),
  part may be shadow-map and post passes. We do not know the split on rc10. **The first job is a per-pass GPU timing
  table on the console with specialised pipelines only.**

---

## 5. Question 4: shader approach

### Facts

- Dolphin's hybrid mode uses a generic shader at once and compiles the specialised one in the background; exclusive
  uber mode is much heavier on the GPU: reported at
  https://www.pcgamer.com/the-dolphin-emulator-developers-spent-two-years-fixing-a-nearly-impossible-to-solve-stuttering-problem
  (the Dolphin blog itself returned 403; not loaded). Dolphin's tracker shows Vulkan hitching persisted until a later
  fix: https://bugs.dolphin-emu.org/issues/12646.
- Upstream ngbrecomp compiles missing shaders inline for up to 4 ms per frame, sends the rest to a background thread,
  skips that draw for a frame or two, ships a seed file for prewarm, and draws a depth-bias pipeline with the plain
  pipeline while its own compiles ([renderer.md](https://github.com/gamboozino/ngbrecomp/blob/master/docs/renderer.md)).
  Our rc6 console log shows the cost of the skip approach: skipped draws match the white "Now Loading" flashes.
- UnleashedRecomp says its async compile removes shader stutter; remaining hitches come from game logic
  (third-party mirror, not the project's own page: https://mintlify.wiki/hedge-dev/UnleashedRecomp/reference/known-issues).
- A Vulkan pipeline-cache header holds vendor, device and a cache UUID, but no driver version field
  (https://registry.khronos.org/VulkanSC/specs/1.0-extensions/man/html/VkPipelineCacheHeaderVersionOne.html);
  engines add their own version and hash (https://corp.roblox.com/newsroom/2021/02/creating-a-robust-pipeline-cache-with-vulkan).
- Our measurement (rc6 console): 377 pipelines built on demand, about 307 ms each on average on the A57, maximum 2.7 s
  (console findings, rc6). With the cache seed and recipes (rc10.1, #298) this is much better but not re-measured on
  the console yet.

### Inference

- **Count the right thing.** NVK, like other desktop-style Nvidia drivers, compiles each shader stage, and the hardware
  pipeline is mostly those stage binaries plus state in the command stream. If that holds, the 307 ms is almost all
  shader-stage compile, and 342 "pipelines" may be far fewer unique vertex and fragment modules. Two consequences: moving
  blend, depth and cull state into dynamic state saves little compile time if the SPIR-V is unchanged, and the real lever
  is the **number of unique SPIR-V modules and their size**. The rc11 item 8 estimate (30-60 percent fewer variants)
  should be re-checked by counting unique modules first. This is cheap and Mac-provable. It is an inference about NVK
  internals that we have not verified.
- The design most likely to give a smooth first launch is the one we already built (specialised plus uber twin plus
  recipe prewarm plus seed), with three changes:
  1. **Never skip a draw while compiling.** Draw with the uber twin (or the nearest compiled sibling) instead. Upstream
     skips; we should not copy that.
  2. **Run a visible on-console "preparing shaders" pass on first launch** from the recipe list, so the compile cost is
     paid once with a progress bar. Our driver build is statically linked, so the cache key is our own build id, which
     removes the usual cross-driver invalidation worry.
  3. **Enumerate recipes from the user's own disc at install time** (static scan of the game's pixel-shader and combiner
     data on the Mac during `tools/ngb install`) instead of relying on a play-through, so the list is complete before
     first launch. Effort L; Mac-provable. See legal note in section 8: the list must stay local and never be shipped.
- Probe `VK_EXT_graphics_pipeline_library` and `VK_EXT_shader_object` once on the console (only the NXVK README says
  they exist). Shader objects remove the pipeline cross product entirely; whether NVK's implementation is cheap is
  unknown.

---

## 6. Question 5: frame pacing and game speed

### Facts

- On Switch, a swap interval of 2 gives 30 fps and 1 gives 60 (FPSLocker, https://github.com/masagrator/FPSLocker).
- Limiting below 60 by delays with vsync on can miss every second swap and give uneven frames; a swap interval of 2 is
  the usual answer (https://forums.libretro.com/t/huge-frame-time-deviation-when-playing-30fps-games/23562, a forum
  report, not a spec).
- NXVK reports triple-buffering (`minImageCount = 3`); present modes are not documented in the README. Our own
  `PresentPacer` already models a 3-image FIFO with swap interval N (`docs/perf/FRAME_PACING.md`).
- Zelda64Recomp and ngbrecomp both keep logic at the original rate.

### Our state and inference

- ADR 0040 (tick count follows wall clock) fixed the rc4 slow-motion bug, and the model tests show the 30 lock holds the
  display two vblanks. This matches what others do. We see no judder source in the design, but the evidence is host
  models, not console frame-time traces.
- A frame that takes 38 ms lands on 3 vblanks (20 fps) under interval 2; our own harness shows 20 versus 25 fps for that
  case, so the controller already drops back to interval 1 for slow frames. That is the right trade for a 20-30 fps
  scene, but it means the cadence changes, which a player can see as a rhythm change. A **fixed 30 lock with dynamic
  resolution as the pressure valve** gives a steadier picture: lower resolution before dropping a frame.
- Console proof owed: a presenter-side frame-time histogram per scene (how many frames at 33.3, 50, 66.7 ms) in the
  next run, not just averages. The overlay "fps" counts presenter frames, not game frames; rc4 already showed this trap
  (~31 guest flips per second while the presenter held 60 Hz).

---

## 7. Question 6: process, packaging, legal, settings

### Facts

- Zelda64Recomp and UnleashedRecomp ship no assets, the user supplies files, the installer accepts only unmodified
  originals, and there is no official website or Discord (reported in the helper's reading of their READMEs).
- Takedowns in Nov-Dec 2026 (reported by secondary outlets, not re-read): Bandai Namco's notices cited game artwork in
  the executable, a recorded shader file in the download and a bundled decryption emulator
  (https://heldgames.com/guides/recomp-takedowns-bandai-namco-take-two). Take-Two said a "bring your own files"
  disclaimer "does not automatically shield" a project (same source). Nintendo took down the Hookshot recomp on 13 Nov
  2026 (https://finalboss.io/ocarina-of-time-remake-on-pc-what-nintendos-dmca-claims-mean). A GitHub notice against an Xbox
  compatibility layer led to about 1,200 forks being removed
  (https://www.invenglobal.com/articles/29596/take-twos-gta-vi-dmca-push-takes-down-xbox-compatibility-layer-xcl-and-1200-forks).
- Ninja Gaiden Black has no official remaster: Koei Tecmo said the surviving data is in pieces
  (https://www.pcgamer.com/ninja-gaiden-black-isnt-being-remastered-because-the-code-was-lost). No Koei Tecmo action
  against ngbrecomp was found; its stance is unverified (as `docs/LEGAL.md` already says).
- The upstream project states it contains no game data and lists no affiliation with Koei Tecmo.

### Inference on our posture

- Our rules (no game data, recipes, profiles or lifted code in the repo; user builds from their own dump; `docs/LEGAL.md`
  and ADR 0008) match what survivors do. The recorded-shader-file point in the Bandai notice is the one that touches us:
  our `recipes.bin` and prewarm lists are derived from the game. **Keep them strictly local, never in a release, a CI
  artefact, an issue attachment or an NSP.** The founder's console cache folder holds `recipes.bin`; make sure it is
  never shared in bug reports. (We saw no sign that it is.)
- The public NSP is a launcher with no game data (ADR 0044). The all-in-one NSP with game data in RomFS (4.7 GB) must
  stay private. Publishing a title-ID NSP that is fake-signed for use with sigpatches is a separate platform-terms
  question from copyright; the lawyer review that is already owed should cover it explicitly.
- The risky pattern to avoid: bundling anything that decrypts, even our own helper (a bundled decryption tool was cited in
  a Bandai notice). We read keys only from the founder's local `prod.keys` for packaging; the docs say they are never
  copied. Keep that.
- Testing: the stability suite (ADR 0038), frame-hash gates and model-based budget are in line with what the better
  projects do. The weakness is that model-based GPU budgets rest on host numbers 28x off the console (section 1), and that
  there is no differential CPU test for lifted code.
- Settings and UX: presets plus an opt-in overclock plus a dyn-res option match what users expect from Switch ports. The
  upstream project goes further with extra frame options; we should not copy those on a GPU-bound console.

---

## 8. Ranked improvements and corrections (question 7)

Goals: **S** stable 30 fps, **A** audio quality, **N** no scene-change stalls. Effort S/M/L. "Mac" says whether the Mac
harness can prove it. Licence notes: GPL means our GPLv3 code; ideas are free, copying xemu (GPLv2-only) is not allowed.
Items already ranked in the rc11 report are not repeated.

| # | Change | Goal | Evidence | Effort | Risk | Licence | Mac proof |
|---|---|---|---|---|---|---|---|
| I-1 | **Get a per-pass GPU timing table on the console** (clear, world, shadow, post, UI, movie) with specialised pipelines only; rank passes by ms. Then act on the top pass first. | S | Our logs: 21.3 ms GPU for 391 draws ([QUALITY_KNOBS.md](../perf/QUALITY_KNOBS.md)); host says 0.74 ms | S | none | own code | No (console only). Mac checks the logging only |
| I-2 | **Handheld Performance preset at internal scale 1.0 (native 480p) with a cheap upscale**, and dynamic resolution on by default in handheld, between 1.0 and 1.5. Pixel count at 1.5 is 2.25 times native. | S | Our scale table (1.5 handheld Balanced); upstream render-scale settings (https://github.com/gamboozino/ngbrecomp) | M | image-changing, supervisor decides | FSR1 is MIT; bilinear is free | Correctness yes, cost no |
| I-3 | **Count unique SPIR-V stage modules versus pipelines; key compile and cache by module**, and measure compile ms per module. Do this before the extended-dynamic-state work in rc11 item 8. | N | Our 307 ms per pipeline; NVK structure is inference | S | none | own code | Yes (counts) |
| I-4 | **Never skip a draw while a pipeline compiles; always fall back to the uber twin or nearest sibling.** Keep a log counter that must read zero skipped draws in gate runs. | N, S | Skipped draws matched the white flashes (console findings rc6); upstream skips and we should not copy ([renderer.md](https://github.com/gamboozino/ngbrecomp/blob/master/docs/renderer.md)) | S | uber cost while active | own code | Yes (policy test) |
| I-5 | **First-launch "preparing shaders" pass on the console**, progress bar, cache keyed by our build id plus a hash of the file, falling back to recipe prewarm on mismatch. | N | Header has no driver version, so own key needed ([Khronos](https://registry.khronos.org/VulkanSC/specs/1.0-extensions/man/html/VkPipelineCacheHeaderVersionOne.html), [Roblox](https://corp.roblox.com/newsroom/2021/02/creating-a-robust-pipeline-cache-with-vulkan)) | M | low | own code, Fossilize idea | Partly |
| I-6 | **Build the recipe list from the user's own disc at install time** (static scan of the game's combiner and pixel-shader data), so first launch is complete without a play-through. Local file only. | N | Our rc10 console recipes were 506 from play; first run recipes=3 (rc6/rc10 console findings, kept locally) | L | list completeness; legal handling (local only) | own code | Yes (enumeration) |
| I-7 | **Probe NXVK once on the console and log `VK_EXT_extended_dynamic_state3`, `VK_EXT_shader_object`, `VK_EXT_graphics_pipeline_library`** support and a cold-compile timing of each path on a few real recipes. The README lists all three. | N | https://github.com/PalindromicBreadLoaf/nxvk/blob/switch/switch/README.md | S | none | own code | No |
| I-8 | **Default handheld 30 to a fixed 30 lock plus dynamic resolution** (resolution falls before frames do); keep the auto controller as an option. Add a per-scene presenter frame-time histogram (33.3 / 50 / 66.7 ms counts) to the diag. | S | FPSLocker interval table; libretro report; our ADR 0040 numbers | S-M | image-changing; supervisor decides | own code | Model yes, console no |
| I-9 | **Differential tests of lifted code against a reference CPU** (flags, `rep movs`, `bt`, x87, SSE, `comiss`) plus a counter of unresolved indirect calls and jump tables in the lift report. | S (correctness) | hl2-recomp's silent miscompile list (https://raw.githubusercontent.com/sp00nznet/hl2-recomp/HEAD/README.md) | M | none | own code | Yes |
| I-10 | **Make sure file reads block only the requesting guest thread, not the whole guest.** Upstream just fixed the same problem. Check that every blocking read in the kernel shim yields to the fiber scheduler; add a test with a slow fake disc. | N | https://github.com/gamboozino/ngbrecomp/releases (v1.2.2) | S-M | low | own code | Yes |
| I-11 | **Check the NV2A fidelity items from xemu against our renderer**: signed-texture water (xemu #587, #837), specular reconstruction (PR #2079), shadow comparator and depth range (PR #840). Use synthetic textures and the `nxdk_pgraph_tests` ideas. | quality | links in section 3 | S-M | low | read xemu, write our own (GPLv2-only) | Yes |
| I-12 | **Review upstream release notes monthly** and port game-specific fixes by idea (shadow flicker, damaged-header movies, pause-menu cost), recording the pinned commit. Resolve the open MIT versus GPL provenance question (RECOMP-5). | S, N | https://github.com/gamboozino/ngbrecomp/releases | S | provenance | GPL-3, check RECOMP-5 | Yes |
| I-13 | **Movie audio-video sync gate**: assert the audio clock leads the video clock by a bounded amount on a long cutscene, because xemu's open bug (#1724) is exactly this and nobody has a reference solution. | A, N | https://github.com/xemu-project/xemu/issues/1724 | S | low | own code | Yes |
| I-14 | **Keep HRTF-style 3D mix default conservative**: xemu users report loud music and quiet effects when HRTF is on (xemu #2343). Our 3D mix default is a supervisor decision; log a listening note with the next audio A/B. | A | https://github.com/xemu-project/xemu/issues/2343 | S | image-changing equivalent | own code | Partly |

Note on I-6 and I-5: both depend on the recipe list never leaving the user's machine (section 7).

### Things in our current direction that look wrong or wasteful

1. **More guest-CPU micro-optimisation (ADR 0041 style) is low value now.** Six items bought 4.5 percent fewer
   instructions; the console is GPU and compile bound (console findings, rc6). Pause that track unless a console
   profile shows guest time returning to the top.
2. **Using the Mac harness as proof for GPU decisions.** 0.74 ms on the host versus 21.3 ms on the console. Treat Mac
   GPU numbers as ratios at best; the preset projections in `QUALITY_KNOBS.md` section 4 are estimates.
3. **The deko3d spike** has no evidence behind it (section 4). Do not start it without a driver-CPU profile.
4. **Chasing 921.6 MHz.** Not an official handheld profile; battery, heat and support cost. Keep it a hidden opt-in.
5. **Skipping draws while compiling** (inherited idea) is the likely cause of the loading-screen flashes; remove it as a
   policy, not as a tuning.

### Top risks

1. **GPU cost at 720p in handheld is unexplained** (I-1, I-2); it may cap the project below 30 fps in heavy scenes.
2. **Silent miscompile or rare deadlock** found late (I-9, chapter 14 regression).
3. **Legal drift**: recipes, shader caches or NSP distribution leaking into a public place; takedowns in the last two
   months show publishers do act on shaders, artwork and decryption helpers.

---

## 9. What this review could not establish

- Frame rates of other Switch ports (nothing found).
- Any NXVK versus deko3d benchmark (none found).
- Whether NXVK's graphics pipeline library and shader objects are fast (listed only).
- Present modes exposed by NXVK (not in the README).
- How any emulator decodes Sofdec (no source found).
- Thermal and battery data for 460, 768 and 921.6 MHz (not found).
- Koei Tecmo's stance (unverified).
- Pages not loaded: Dolphin ubershader blog (403), Emulation General Wiki Cxbx page (403), Korben xboxrecomp (403),
  Kotaku (403), GamesRadar body (truncated; headline only).
