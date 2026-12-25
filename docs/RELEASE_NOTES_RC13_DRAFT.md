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

## Open, expected in RC13 (PR numbers as of this draft)

- Renderer row with restart, automatic fallback to Vulkan and a menu notice: #434, "Save and restart now": #435.
- Cheats: engine and `[cheats]` settings (config v19) #448, the tab #451, the wiring to guest memory, disc hash, save gate, CHEAT ON badge
  and ZL+ZR+Minus kill chord (branch `lex/cheats-wiring`, PR to follow). The package ships no cheats and no addresses.
- Self-test hook for the deko3d chain: #453. deko3d presenter selection: #469.
- Overlay glyph atlas and quad builder out of the Vulkan compositor: `lex/overlay-draw`. `RamView` header: #462. Title strings: #456.

## For testers

See the "What is new in RC13" blocks in `tools/ngbtool/templates/INSTALL.txt` and `TEST-CHECKLIST.txt` (also DRAFT).
