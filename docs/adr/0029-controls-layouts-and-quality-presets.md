# ADR 0029: Controls layouts, quality presets and the frame-time readout

- Status: Accepted (2026-12-16, standing policy)
- Date: 2026-12-16
- Deciders: founder (accepts); proposed by settings-ux-engineer

## Context
Founder request (M6/M7): player-facing controller layouts and graphics quality presets in the overlay, persisted in
`settings.toml`, applied live, plus an optional frame-time readout. Standing inputs: ADR 0002 Q7 (reserved overlay combo
Minus+R, configurable), SETTINGS-Q1 (default layout `xbox_position`), PLATFORM-Q1 (Black/White on L/R), ADR4-Q3 (no
automatic switching), [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md) (proxy numbers, console unconfirmed) and
[SETTINGS_GFX_MATRIX.md](../architecture/SETTINGS_GFX_MATRIX.md) (GPU cost estimates, unmeasured).

## Options considered
1. Keep the two-way `layout` key and add presets only in the menu: nothing persisted, no custom remap.
2. A free-form remap (any Switch button to any number of Xbox inputs, "none" allowed): flexible, but easy to build a pad that
   cannot press Start or A, which then needs repair logic.
3. **A preset enum plus a permutation table** (chosen): twelve Xbox inputs, twelve Switch buttons, every button used exactly
   once, edited by swapping. Cannot produce an unusable map by construction; a hand-edited file that breaks it is rejected.
4. Quality presets as a stored key: can disagree with the keys. Chosen instead: derived by comparing the keys with each bundle.

## Decision
**Controls layouts** (`[input] layout_preset`, `[controls]`; settings v6):
| Name | Meaning |
|---|---|
| Switch | Nintendo labels: Switch A/B/X/Y act as the same-named Xbox buttons. |
| Xbox (default) | Original Xbox positions (Switch B = Xbox A at the bottom ...). Same as the old `xbox_position`. |
| Classic | Xbox positions; LT/RT on L/R and Black/White on ZL/ZR (the original pad's trigger-finger positions). **Working assumption**: the original game's own default scheme needs the founder's copy to confirm (OPEN_QUESTIONS CTRL-Q1). |
| Custom | `[controls]`: per Xbox input (a b x y black white start back lt rt lthumb rthumb) the Switch button that drives it. |
Black/White are on L/R in Switch and Xbox (PLATFORM-Q1). The D-pad is fixed. The menu shows a three-line text diagram per layout
(`X=Y Y=X A=B B=A` / `L=Black R=White ZL=LT ZR=RT` / `+=Start -=Back LS=L3 RS=R3`, each pair "Switch button = Xbox input").
Apply is live: `platform::input_config_from` rebuilds the table every frame from the applied settings and `XboxPadBridge::publish`
uses it on the next publish.

**Safety.** The overlay chord is evaluated on raw Switch buttons in `OverlayController` before any mapping, stripped from
`game_buttons`, and menu navigation also reads raw buttons, so no layout can remove or capture it. Custom is validated three
times: the menu edits by swap (always a permutation), the loader replaces a bad `[controls]` table as a whole by the Xbox map
with a warning, and `input_config_from` falls back to the Xbox map. The menu offers "Reset custom layout". A lone Joy-Con keeps
its reduced mapping (face buttons follow the Switch preset only).

**Quality presets** (Graphics page, per edited profile; bundles of existing keys, nothing stored): the keys are resolution,
anisotropic, shadow quality, bloom, post-processing, fps mode, MSAA and lower-detail; vsync and widescreen are never touched.
Detection compares the keys; anything else shows "Custom" (never selectable). The file carries a comment with the detected preset.
| Preset | Docked | Handheld |
|---|---|---|
| Performance | 720p, AF 1x, no MSAA, shadows low, bloom/post off, 30 locked | 480p, AF 1x, no MSAA, shadows off, bloom/post off, 30 locked |
| Balanced (default = `Settings()`) | auto (1080p), AF 4x, shadows medium, bloom/post on, 60 | auto (720p), AF 4x (2x before settings v15), shadows low, bloom on, post off, 60 |
| Quality | 1200p (scale 2.5), AF 8x, MSAA 2x, shadows high | 1080p, AF 8x, MSAA 2x, shadows medium |
| Enhanced (experimental) | 1440p (scale 3.0), AF 16x, MSAA 4x, shadows high | 1200p (scale 2.5), AF 16x, MSAA 2x, shadows high |
"Locked 30" is the 2-tick mode when the build can force it, else the present cap with a row note "no CPU saving" (ADR 0004).
**What the game NRO honours today (review of PR #98, 2026-12-16):** of the bundled keys only the internal resolution
(render height over 480), anisotropic filtering and MSAA reach the renderer (`src/switch/boot/main.cpp`, render-quality
block; SETTINGS_GFX_MATRIX.md section 5). `fps_mode` is stored and shown but nothing in the game NRO paces to it yet (no
2-tick force and no present cap is wired; `src/gfx/frame_pacer` is host-only), so Performance's "30 locked" is not in effect
on the console until perf-engineer wires it. **Update (ADR 0031, 2026-12-16):** `fps_mode` is now honoured: both 30 modes run
the 30 lock (FIFO swap interval 2, the guest's vblank at 60, no CPU saving); the game NRO feeds the readout CPU and GPU
work per frame, so the Enhanced gate can open on the console. Shadows, bloom, post-processing and lower-detail are likewise stored only
(matrix section 5, "Not yet"). The frame-time readout therefore budgets 33.3 ms for a 30 mode the console is not yet running.
Enhanced is labelled "Enhanced (experimental)" with the row note "Experimental: check the frame-time readout". It cannot be
chosen (the Right arrow skips it, a direct choice says it is locked) until `FrameHud::headroom_proven` holds: a full 10 s
window (600 frames) in which every frame had a measured CPU/GPU work time, mean frame time within 3 % of the budget, P99 within
15 %, mean work under 80 % and P99 work under 95 % of the budget. The budget for the gate is always the 60 fps one (16.7 ms),
because Enhanced runs at 60: headroom shown at a 30 fps cadence does not unlock it. The gate reads false while the menu is closed. The gate only gates a choice; nothing ever changes a setting
by itself (ADR4-Q3). Editing the file by hand is not gated. The game NRO feeds frame times and, since ADR 0031, the
busiest thread's CPU time and the GPU busy time (work = the busier, only when both are measured).

**Frame-time readout** (`[general] frame_time_hud`, Performance page "Frame-time readout"): top-right panel with average ms and
fps (last 30 frames), P95/P99 (last 120), a 60-frame graph with the budget line and a verdict line: "! OVER BUDGET" when the
30-frame mean exceeds the budget by more than 5 %, "! SPIKES" when P99 passes twice the budget, else "within budget". Budget =
16.7 ms (fps_mode 60) or 33.3 ms (30 modes). The warning is text, not colour only.

**Expected cost (proxy; nothing here is measured on a console).** CPU side, from FRAME_BUDGET.md: the runtime's allocation is
10.5 ms at 33.3 ms frames (proxy total 0.76 ms, projected stock 7.6 ms) and 5.25 ms at 16.7 ms; lifted game code gets about 11.4 ms
per tick at stock for 30 fps and 11.7 ms for 60 (E). Performance moves to the 30 fps column (one render per two ticks); the others
run the 60 fps column, unchanged by graphics keys. GPU side, from SETTINGS_GFX_MATRIX.md estimates (E, Tegra X1, unmeasured, G2 open):
| Preset | Handheld (307.2 MHz) | Docked (768 MHz) | Against 16.7 ms |
|---|---|---|---|
| Performance | about 3-4 ms | about 3-6 ms | far inside, 33.3 ms target |
| Balanced | about 7-10 ms + AF 0.3-1 | about 6-9 ms + AF 0.3-2 | inside |
| Quality | about 14-20 ms + AF 1-2 + MSAA 1.5-4 | about 8-11 ms + AF 1-2 + MSAA 1.5-4 | handheld over, docked at the edge |
| Enhanced | beyond Quality (1200p, AF 16x) | 11-16 ms (1440p) + AF + MSAA 4x +4-8 | over by the model; hence the gate |
These are sums of matrix estimates, not measurements; a default only changes on a measured number (matrix section 4).

**Not done, for the renderer owner.** Enhanced uses only existing keys. Real "visual enhancements" need renderer knobs that do not
exist yet (matrix section 5): FXAA/SMAA, sharp-bilinear or FSR upscale, shadow resolution 2x/4x, texture LOD bias at scale, the
"High" bloom mode. When they land, Enhanced gets them through new keys.

**Overclock.** Clock options are out of this ADR. A separate opt-in setting, off by default and not tied to any preset, is
planned as a follow-up PR; Enhanced may only mention it as optional.

**Config.** `config_version` 6. Migration 5 to 6: `layout = "nintendo_label"` becomes `layout_preset = "switch"`; `xbox_position`
or an absent key keeps the default. The legacy `layout` key is still read (so old files load without a warning), mirrored in
`Input::layout`, and no longer written. New keys have defaults, so v1-v5 files keep loading.

## Consequences
- Goldens re-blessed (overlay, present); five new overlay scenes; new tests in settings, platform input/bridge and overlay (menu, hud).
- The Input page gets longer for Custom only; the Graphics page gains one row (focus indices in scripted tests shifted by one).
- Classic's exact mapping and Enhanced's thresholds are assumptions: OPEN_QUESTIONS CTRL-Q1, PRESET-Q1.
- Console checks: CONSOLE_TEST_CHECKLIST item 7b.
