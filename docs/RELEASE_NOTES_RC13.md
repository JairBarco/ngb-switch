# 0.9.0-rc13: release notes

Build: @BUILD_ID@. Replaces rc12 (same title ID, same install). Vulkan stays the default renderer. The delivered RC12 package is
unchanged; nothing here includes game data, keys or addresses. Result tags in the PRs say what is [console] tested; deko3d has not
run on a console yet unless a PR says so.

## In this build (merged into main)

Renderer and graphics
- #434: Settings > Graphics > Renderer row: Vulkan (default) or deko3d (experimental), with automatic fallback to Vulkan
- #435: Renderer row: Save and restart now
- #436: pgraph: host deko3d stand-in on Vulkan (shim core); DkNvRenderer runs unchanged on MoltenVK/lavapipe
- #439: deko3d: GPU vertex programs and fixed-function transform; raw-draw policy shared with Vulkan
- #441: deko3d: BC1-3 textures sampled natively; BC switch and level bytes shared with Vulkan
- #442: deko3d: movie frames in a ring per stream; slot policy shared with Vulkan
- #443: deko3d: shadow maps (zeta as a compared texture, 2x2 PCF); stage info shared with Vulkan
- #444: deko3d: bump-env twin for BUMPENVMAP stages; bump block packing shared with Vulkan
- #445: deko3d: GPU time per command list (gpu_ms), published pipeline stats
- #446: deko3d: command memory in slices on demand; flush before a list outgrows it
- #457: deko3d: count blended draws (GPU_SPIKES attribution)
- #464: deko3d: internal resolution, MSAA with resolve, polygon offset; scale rules shared with Vulkan
- #465: deko3d: movie upscaling with FSR1 (EASU + RCAS); the decision and parameters shared with Vulkan
- #466: deko3d: frames in flight (3 command contexts with fences); context count shared with Vulkan
- #467: deko3d: a shadow map drawn by the previous draw's depth target is sampled, not read lit
- #471: deko3d: zero-copy present (DkBackend, DkCompositor, snapshot_frame)
- #472: deko3d: targets follow a scale change one by one (dyn-res), target budget, deferred frees
- #473: deko3d compositor: FSR1 (EASU + RCAS) for Filter::Fsr upscales
- #477: deko3d anisotropic filtering
- #478: install builds the deko3d combiner pack
- #479: deko3d texture eviction
- #480: deko3d GPU pass times
- #482: deko3d overlay as GPU quads
- #483: one scale rule for both compositors
- #488: deko3d upload ring

Cheats
- #448: cheats engine and [cheats] settings
- #451: Settings > Cheats tab
- #481: cheats wiring: guest memory, save blocking, CHEAT ON badge, ZL+ZR+Minus kill chord; the package ships no cheats

Console test tools
- #438: platform: self-test chain scaffold (modes M0-M5, chain state, checkpoints, watchdog, tile stats); off by default
- #449: host-boot: --renderer dk-shim draws with the console's deko3d backend on the host stand-in
- #450: platform: self-test session (mode env, route input, checkpoints, verdict, chain state); off by default
- #452: scripts: dk_selftest_compare.py, self-test modes against the Vulkan reference mode (export file in, table out)
- #453: self-test hook; Export logs includes its files
- #455: pgraph: ngb-dk-replay, frame captures on the deko3d backend over the host stand-in (--vk per-flip diff)
- #460: switch: ngb-dkreplay NRO, frame captures on the deko3d backend on the console (compile-only)
- #492: dkprobe: console-only checks for gap 8 (winding/origin, depth as texture, no vertex buffers, timestamp unit)

Performance
- #416: perf: CPU-lane measurement kit (M1/M2/M3, interleaved A/B runner)
- #426: pusher runs of plain methods behind NGB_PUSHER_FAST (on by default with #506)

Menu, settings and code structure (no behaviour change)
- #454: DisplayStack: gpu_fatal() / frame_dropped() so the present loop no longer touches the Vulkan backend
- #456: present: title strings in one game_profile.hpp (ADR 0048 step 2, R07)
- #458: scripts: include-direction baseline gets the two edges that moved into pgraph/compositor.hpp (#430)
- #462: devices: RamView in its own ram_view.hpp (ADR 0048 step 2, R08)
- #463: Sonar: backtracking-safe regexes (S8786) in tools/scripts, [[ ]] in deliver-package.sh
- #495: menu field table
- #496: settings key registry
- #497: include-direction seams

CI and docs
- #484: test_dk_shim: scale and MSAA parity, deko3d against Vulkan at the same settings
- #493: deko3d: clang-tidy fixes (assignments out of if conditions, an initialised read counter)
- #494: dkshim: clang-tidy fixes (a moved reflection, no assignment in an if condition)

Other changes
- #411: docs: RC13 engineering plan (CPU, graphics, deko3d, decided UI items)
- #412: docs: Lex audit and ADR 0048 (layering and boundaries)
- #413: diag: GPU_SPIKES per scene class, SPIKE lines, spike attribution on HITCH, DYN_RES t_s
- #414: scripts: deliver-package.sh uses [[ ]] for conditionals (Sonar shell:S7688)
- #415: scripts: clean-local.sh and its selftest use [[ ]] (Sonar shell:S7688)
- #417: scripts: remaining shell scripts use [[ ]] (Sonar shell:S7688)
- #418: tools: path validation for Sonar BLOCKER and vulnerability findings
- #419: build: advisory .clang-format and .clang-tidy (Lex R02)
- #420: scripts: include-direction check for the Lex layers, report mode (R01)
- #421: docs: generated NGB_* flag registry (Lex R04)
- #422: docs: ADR backlog and REUSE_MAP refresh (Lex R29)
- #423: ci: mirror-devkita64 passes the token through env
- #424: ci: pin actionlint by SHA-256 (Sonar githubactions:S8545)
- #425: tools: title strings and known-hashes path as a profile data file (Lex R05/R06)
- #428: docs: RC13 plan priority update: deko3d target default renderer
- #429: ci: offline DKSH compile gate (every renderer shader and permutation through uam)
- #430: pgraph: Compositor interface; main.cpp presents through it (Lex boundary 2, no image change)
- #431: deko3d: size the queue's per-warp scratch from the DKSH headers
- #432: overlay: test that the help strip fits at both text scales and both resolutions
- #433: deko3d: selector arrays become select chains in the uam rewrite (uber scratch 904,704 -> 7,680 B/warp)
- #437: scripts: frame_diff.py compares two renderers' frame directories (per pixel and per 16x16 tile)
- #440: pgraph: host harness reaches the renderer through GpuBackend (Lex boundary 3, no image change)
- #447: pgraph: HostFrames::Options::open_native injects a GpuBackend (deko3d host stand-in)
- #459: dkshim: counters, BC uploads, cbAddMem, bump/FF/VP stand-ins (for D-render's deko3d stack)
- #461: GpuFrameHandle / GpuFrameRef carry the backend kind and two opaque aux handles
- #468: deko3d: present factory header (dk_present.hpp) for the display stack
- #469: DisplayStack::open_deko3d: deko3d presenter + compositor selection (stacked on #468)
- #474: dkshim: dkCmdBufCopyImage; test_dk_shim drives zero-copy present (snapshot_frame) when the renderer has present slots
- #485: present: overlay_draw.hpp, the overlay atlas and quad builder out of VkCompositor (backend-neutral)

## Not in this build yet (open; moves up when merged)

Renderer and graphics
- #486: Lab: Renderer (test override) row
- #507: Lab: Ryu A/B test row (guard clip, CPU path control)
- #487: GpuBackend::memory_blocks() + gpu_cmd/gpu_data ledger rows (deko3d memory blocks)
- #489: deko3d: memory_blocks() reports the command and data blocks (gpu_cmd / gpu_data ledger rows)
- #503: NGB_PGRAPH_GUARD_CLIP (opt-in test flag)
- #490: deko3d by default where built in (founder's go only; not planned for this build)

Console test tools
- #512: Lab rows that drive the console test from the menu (self-test chain, forced fallback, checks); romfs route; Export logs bundles the dk logs
- #514: deko3d: in-game test actions (replay and probe checks) for the Lab, off unless called
- #515: Lab Replay check and Probe check call the in-game deko3d test actions
- #500: Lab capture also writes a .ref.png and a settings record
- #501: capture record carries preset, dock state, overclock
- #499: replay tools: per-draw probe (--report, --dump-draw N|A-B, --diff-draws A-B) for the Ryu broken-look investigation

Performance
- #506: [on][Mac] Faster GPU command processing (NGB_PUSHER_FAST) is now on by default; kill switch NGB_PUSHER_FAST=0 in ngb-env.txt
- #427: perf: fiber_of record cache behind NGB_SCHED_FAST

Menu, settings and code structure (no behaviour change)
- #475: this release text

CI and docs
- #498: SonarCloud analysis with C++
- #491: deko3d parity table
- #508: docs: raw allocation triage (Lex audit R27 step 1)
- #502: ADR 0049 platform folder split (proposed)
- #470: docs: regenerate FLAG_REGISTRY.md (generator output, no hand edits)
- #476: docs: Lex audit status table (what is done, open, dropped, held)

## deko3d test build

deko3d is the Switch's native graphics API: experimental, expect missing effects. Vulkan is the default and stays so.
- Menu: Settings > Graphics > Renderer > deko3d, then "Save and restart now".
- Test without the menu: `NGB_GFX_BACKEND=deko3d` in `ngb-env.txt` (overrides the setting), or Settings > Lab > Renderer (test override).
- Fallback: if deko3d cannot start, or the game ends before its first picture, the next start uses Vulkan by itself, rewrites
  renderer = "vulkan" in settings.toml (old file kept as settings.toml.bak) and the menu shows a notice. `GFX_BACKEND` in
  boot-ui.log and the diag says which renderer opened.

## Cheats

Off at every start; need your own cheats.toml. While one is applied a CHEAT ON badge shows and the game's saves are blocked
(setting, default on). Hold ZL+ZR+Minus for one second to undo every cheat.

## Faster GPU command processing [on][Mac]

NGB_PUSHER_FAST is now on by default. Mac: smoother frame pacing (flips <= 34 ms 50.9% -> 59.2%), identical image. Kill switch:
`NGB_PUSHER_FAST=0` in ngb-env.txt. The boot log shows the "PUSHER_FAST on/off" state.

## Capture extras

Settings > Lab > Capture next frame also writes `<capture>.ref.png` and `<capture>.settings.txt` next to the capture (the frame as
drawn, quality, surface, counters, preset, dock state, overclock). The capture itself holds game data: copy it by hand, never upload it.

## For testers

"What is new in RC13" in INSTALL.txt and TEST-CHECKLIST.txt (in the package). Send back Settings > Lab > Export logs.
