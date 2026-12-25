# 0.9.0-rc13: release notes (DRAFT)

Status: DRAFT. Nothing here is released; the list is what has merged into `main` since the RC12 build (af2aec9a), plus what is
open and expected in RC13. Vulkan stays the default renderer; the delivered RC12 package is untouched.

## Merged since RC12

Renderer and graphics
- #436, #437, #459: the deko3d backend can run on the host (a stand-in on Vulkan), and two renderers' frames can be compared.
- #433, #429, #468: deko3d shader and presenter groundwork (select chains, an offline DKSH compile gate, the present factory header).
- #430, #440: the present loop and the host harness go through backend-neutral interfaces (`Compositor`, `GpuBackend`); no image change.
- #413: diag lines for GPU time spikes per scene class (GPU_SPIKES, SPIKE, DYN_RES t_s).

Performance
- #426: pusher runs of plain methods behind `NGB_PUSHER_FAST` (off by default).
- #416: measurement kit for the CPU work.

Menu
- #432: test that the help strip fits at both text scales.

Tools, CI, docs
- #412, #411, #428, #419-#422, #425: Lex audit and ADR 0048, RC13 plan, advisory clang-format/tidy, include-direction check (report
  mode), flag registry, ADR backlog, title profile data file.
- #414, #415, #417, #418, #423, #424: Sonar clean-ups (`[[ ]]`, path validation, pinned actionlint).

## Merged since the first draft

- #434: Renderer row (Vulkan / deko3d EXP), restart, automatic fallback to Vulkan. #439, #441, #442, #447, #474: deko3d vertex programs,
  BC textures, movie rings, host stand-in and present-slot work. #437: frame_diff.py. #485: overlay atlas and quad builder out of the
  Vulkan compositor. All Vulkan output unchanged. [Mac model]

## Open, expected in RC13 (PR numbers as of this draft; none has run on a console)

Vulkan stays the default renderer in every item below except the draft #490.

- Cheats: engine and `[cheats]` settings (config v19) #448, the tab #451, the wiring to guest memory, disc hash, save gate, CHEAT ON badge
  and ZL+ZR+Minus kill chord #481. The package ships no cheats and no addresses.
- Renderer row #434/#435 (restart, notice), Lab "Renderer (test override)" row writing NGB_GFX_BACKEND #486.
- deko3d renderer stack (experimental, opt-in): anisotropic filtering #477, combiner pack built at install from the shipped recipes
  #478, texture eviction #479, GPU pass times #480, overlay as GPU quads #482, one scale rule with Vulkan #483, scale/MSAA parity test
  #484, upload ring #488, memory blocks in the ledger #487/#489, console probes #492, clang-tidy fixes #493/#494, presenter selection
  #469, the parity table `docs/research/DEKO3D_PARITY.md` #491. Draft #490 (deko3d by default where built in) merges only on the
  founder's go.
- Console capture extras: every Lab capture also writes `<capture>.ref.png` (the frame as drawn) and `<capture>.settings.txt` (quality,
  surface, counters, plus preset, dock state and overclock profile) #500, #501. #499: replay per-draw probe tool.
- Menu and settings code, no behaviour change: menu field table #495, settings key registry #496, include-direction seams #497.
- Self-test hook for the deko3d chain: #453; Export logs includes selftest/selftest.log and state.txt.
- CI: SonarCloud with C++ #498.
- Perf, default off: #426 `NGB_PUSHER_FAST`, #427 `NGB_SCHED_FAST` (gate running).
- Earlier open: `RamView` header #462, title strings #456, #475 (this draft).

## deko3d test build

deko3d is the Switch's native graphics API. It is experimental: expect missing effects, and nothing deko3d has run on a console yet.
Vulkan is the default and stays the default.
- Opt in from the menu: Settings > Graphics > Renderer > deko3d, then "Save and restart now".
- Opt in for a test without the menu: put `NGB_GFX_BACKEND=deko3d` in `ngb-env.txt`. It overrides the setting.
- Lab (Settings > Experiments): the "Renderer (test override)" row writes that same key (Default / vulkan / deko3d); restart needed.
- Fallback: if deko3d cannot start, or the game ends before its first picture, the next start uses Vulkan by itself, rewrites
  renderer = "vulkan" in settings.toml (the old file is kept as settings.toml.bak) and the menu shows a notice.
- boot-ui.log and the diag carry a GFX_BACKEND line saying which renderer opened or why it fell back.

## For testers

See the "What is new in RC13" blocks in `tools/ngbtool/templates/INSTALL.txt` and `TEST-CHECKLIST.txt` (also DRAFT).
