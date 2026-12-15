# ADR 0002: What "native, user-adjustable settings" means, and where each one hooks in

- Status: **Accepted** 2026-12-15 (founder, chat)
- Date: 2026-12-15
- Owners after acceptance: settings-ux-engineer (schema, store, menu), gpu-renderer-engineer (renderer inputs),
  perf-engineer (frame pacing, clocks), recomp-engineer (game-side hooks)
- Depends on: [ADR 0001](0001-base-strategy.md) (upstream is fetched, so game-side hooks are made by link-time
  wrapping, not by editing upstream game-derived files)

Symbol and path references use the pins and prefixes from [OVERVIEW §0](../architecture/OVERVIEW.md#0-sources-and-pins).

## Context

The goal is a port "like nfsmw-nx and defjam-sw" with user-adjustable resolution, graphics and frame rate. Those
ports do it in different ways (earlier research, `switch-ports-whats-left` §4):

| Port | How settings are exposed |
|---|---|
| nfsmw-nx | A commented `nfsmw.toml` plus an overlay Debug Menu. It colour-codes whether a change applies now or after a restart |
| defjam-sw | An env-style `defjamx_env.txt` only, e.g. `RECOMP_GL_SCALE`. No in-game menu |
| nfsu2-sw | Options injected into the game's own menus |
| ngbrecomp | RECOMP SETTINGS inside the game's menus (`ngb:src/pc_menu.c`), saved to `settings.ini` |
| ngbrecomp-nx | A trimmed catalogue for Switch (`nx:packaging/switch/runtime/settings_catalog.h`) in `recomp-settings.ini` |

For NG Black the graphics work happens in ngbrecomp's D3D8-on-Vulkan renderer, not in an emulated NV2A. That means
most graphics settings are **parameters of our own native renderer**, not emulator hacks.

## Decision (proposed)

### 1. Definition

A setting is **native and user-adjustable** when all of the following hold:

1. **On console.** It can be changed on the console, without a PC, from an in-app menu. It can also be changed in a
   commented text file on the SD card.
2. **Real effect.** It changes what our native code does: renderer parameters, presentation, the scheduler or clocks,
   or a documented game-side hook. It is not a post-processing filter over an emulated picture.
3. **Defined apply class.** Each setting has one of:
   - **LIVE**: applied at the next frame boundary;
   - **RESTART**: applied at the next launch; the menu says so;
   - **FIXED**: shown for information, not editable.
4. **Two default sets.** Defaults exist for **handheld** and for **docked**, and the active set follows the console's
   operation mode.
5. **Persisted and failure-safe.** It is written atomically. Unknown keys are preserved. A corrupt file falls back to
   defaults and the log says why.
6. **Measured and honest.** Its cost on Switch is measured at stock clocks before it ships, and the menu never
   promises more than the measurement shows (§4).

### 2. Store and schema

- **File:** `sdmc:/switch/ngb-switch/settings.toml`. It has sections `[common]`, `[handheld]` and `[docked]`, and
  every key is commented.
  - Written with tmp + rename.
  - The format follows nfsmw-nx's commented TOML: `nfs:app/nfsmw.toml`.
- **Schema:** `settings/schema.toml` in our repo is the single source of truth. A generator turns it into a C table
  like `nx:.../settings_catalog.h`'s `Preference {page, id, initial, flags, key, label, choices}`, extended with
  `apply_class`, `per_mode` and `consumer`.
- **API:** `ngbs_settings_get(key)`, `ngbs_settings_set(key, value)` and `ngbs_settings_apply_pending()`. The last
  one is called by the presenter once per frame, between frames, and dispatches LIVE changes to their consumers.
- **Mode tracking:**
  - The initial mode comes from `appletGetOperationMode()`.
  - Changes come from `AppletMessage_OperationModeChanged` and `AppletMessage_PerformanceModeChanged`, read from
    libnx's applet message loop.
  - On a change, the other mode's set becomes active and goes through the same apply path. The exact message
    handling should follow libnx's documentation (**unverified here**).
- **Upstream menus:** when a build includes upstream's in-game RECOMP SETTINGS (fetched code), that menu and ours
  must not disagree. Our store is the truth. A small bridge feeds upstream's setters (`nv2a_set_quality`, upstream's
  settings fields), and upstream's `settings.ini` is not the source of truth on Switch.

### 3. The menu

- **Overlay.** Our own overlay is drawn by our presenter (`platform/display/`) after the game's frame, with our own
  font and draw pass. It does not inject rows into the game's menus, because the injection code in ngbrecomp
  (`ngb:src/pc_menu.c`, `pause_tab.c`) is game-derived and stays upstream.
- **Opening it.** A reserved combo opens the overlay: proposed **hold Minus + press R**, to be confirmed against the
  game's bindings (ngbrecomp-nx already uses Minus combos in `nx:.../main.c` `sample_pad`).
- **Pausing.** While the overlay is open, the guest scheduler is held at its next polling point and the last frame is
  re-presented. ngbrecomp's F1 menu likewise holds the render thread on purpose (`ngb:docs/renderer.md`, "The render
  thread"). The vblank clock pauses with it, so no catch-up ticks run on resume. mkda-nx never runs catch-up ticks
  either (`mk:src/frame_pacing.c`: "Never run catch-up ticks after a hitch").
- **Pages and labels.** The pages are Graphics, Display, Performance, Audio and Controls. Every row shows its apply
  class (nfsmw-nx's green/yellow/red idea) and its measured cost class once known.

### 4. Where each setting hooks in

| Setting | Choices (proposal) | Apply | Hook point (consumer) | Notes, cost, risk |
|---|---|---|---|---|
| **Internal resolution** | Auto (handheld 720p / docked 1080p), 480p (Performance), 720p, 900p, 1080p (docked only) | LIVE | Renderer quality input. Upstream: `nv2a_set_quality(render_scale, anisotropy, shadow_scale, msaa)` (`ngb:xboxrecomp/src/nv2a_vk/host/nv2a_window.h`), read once a frame by `nv2a_quality_get(&scale_, &aniso_level_, &shadow_, &msaa)` in `ngb:src/d3d/vk/backend.cpp` (≈ line 1211). Display-sized targets render at the scale; small depth targets use the shadow scale; other small targets stay 1:1 (`ngb:docs/renderer.md` Status) | Upstream's scale is an integer 1-10× of the game's own framebuffer (the game's screen is 720×480 per `ngb:docs/TECHNICAL.md`). Switch needs non-integer targets. ngbrecomp-nx added "native 720p", 1280×720 or 960×720 in 4:3 (`nx:docs/renderer.md`). We generalise it to a target height. A change blits old images into new ones (upstream FillMs path). GPU cost; GPU is not the bottleneck at 720p per the fork's data (5.98 ms GPU vs 43.48 ms game thread in heavy combat, `nx:docs/performance/switch-critical-path.md`). Docked 1080p is **unverified** |
| **Output resolution** | Follows the mode: 1280×720 handheld, 1920×1080 docked | RESTART at first, LIVE later | `platform/display/`: nwindow/swapchain size; upscale or downscale blit at present (upstream: area downscale, bilinear up; `ngb:docs/TECHNICAL.md` "Presentation") | Swapchain recreation on a mode change is to be measured. ngbrecomp-nx fixes 1280×720 ("FIXED" row in `settings_catalog.h`) |
| **Texture filtering** | Original, Trilinear, Anisotropic 2×/4×/8×/16× | LIVE | `anisotropy` argument of the same quality API. The backend builds samplers from it and generates mip chains for single-level textures (DXT decoded to BGRA, `DecodeBC`) | The first use of each texture costs CPU and memory for mip generation. Watch the 3.2 GB budget (earlier research). Default 4× docked, 2× handheld (to measure) |
| **Shadow quality** | 1× (128×128, original), 2×, 4× | LIVE | `shadow_scale` argument of the quality API (Ryu's shadow map) | ngbrecomp-nx offers 1×/2×/4× (`settings_catalog.h`). Small GPU cost |
| **Lower detail under load** | On / Off | LIVE | Game-side: the game measures GPU load with a push-buffer callback (0x30E060) and above 94% swaps the shadow map for a blob shadow (`sub_001D5E30`). Upstream feeds it through `ngb_gpu_frame_reached` (`ngb:src/d3d/d3d.c`, `src/recomp_manual.c`) | Default On in handheld. Our hook: a value the fetched code reads; no in-tree change to game-derived files |
| **Anti-aliasing** | Off, MSAA 2×, 4× | LIVE (recompiles pipelines) | `msaa` argument; pipelines exist per sample count, and the prewarm remakes them on change (`ngb:docs/renderer.md` "Shaders and pipelines…") | Bandwidth-heavy on Tegra. The first change causes compile hitches. Default Off handheld. FXAA as a cheaper later option (M7) |
| **Aspect ratio** | 16:9 (game's own widescreen), 4:3 original | LIVE | Upstream `ngb_settings_aspect_ratio()` (`ngb:src/launcher.c`, `pc_menu.c`), which sets the game's aspect constants 0x414AF4/0x414AF8 (`ngb:docs/TECHNICAL.md`) | ngbrecomp-nx offers 16:9 or 4:3. Ultra-wide ratios are not useful on Switch |
| **Frame-rate mode** | **60** (game default: its own scenes drop to 30); **Keep 60** (upstream feature); **30 locked** (proposal) | LIVE | Game frame loop: `sub_0030C9D0` runs `MEM32(0xD21E70)` logic ticks of 1/60 s per frame. The presentation interval is `MEM32(0x97767C)` (4 = one, 5 = two). Upstream Keep 60 is `keep60_ticks()` in `ngb:src/keep_60fps.c`. Our consumer is a link-time wrapper around the tick function in our own code (ADR 0001, Q5) | **30 locked** asks the game's own half-rate mode everywhere: 2 ticks per frame, interval 2. That is what the game already does in some scenes "at full speed" (`ngb:src/keep_60fps.c` header). It halves draw preparation and render-thread work per second while logic stays at 60 ticks/s. Whether every game system tolerates 2 ticks per frame outside those scenes is **unverified**, and this is the main validation task (perf-engineer + recomp-engineer). **Never** change the vblank rate: `NV2A_REFRESH_HZ` makes the game run at double speed (`ngb:docs/TECHNICAL.md`) |
| **V-Sync / pacing** | System (FIFO), fixed | FIXED (shown) | `platform/display/`: present right after the game's Swap, not at the vblank tick (upstream design, `ngb:docs/TECHNICAL.md` "Presentation") | Mailbox and tearing modes are not offered. ngbrecomp-nx shows "System managed" |
| **Performance profile (clocks)** | Stock (default); Handheld GPU boost (official 460.8 MHz handheld mode) | RESTART | `platform/perf/`: apm/clkrst requests, following `nfs:sdk/src/ui/switch_apm.cpp`. Clocks are read for logs as `nx:.../main.c` does with `clkrstGetClockRate` | Above-stock clocks are **not** offered by default. Whether to offer them at all is a founder decision (open question Q6). ngbrecomp-nx's measurements are at 1785/921.6/1600 MHz |
| **FPS counter / SaltyNX block** | Off / On | LIVE | Presenter overlay; optional NX-FPS shared block (`nfs:sdk/src/ui/switch_saltynx.cpp`, BSD-3) | Diagnostics |
| **HUD** | On / Off | LIVE | Upstream HUD toggle (`settings_catalog.h` key `hud`) | Cosmetic |
| **Controls** | Layout by label / by position, camera sensitivity, axis inversion, bindings | LIVE | `platform/input/` → `xbox_pad_remap` (`ngb:xboxrecomp/src/input/xinput_device.c`) | ngbrecomp-nx already has the rows. mkda-nx has `RECOMP_PAD_LAYOUT=position` |
| **Audio** | Master volume (system); output stereo (FIXED) | LIVE / FIXED | `platform/audio/` sink gain | 5.1 is not available through audout stereo; FIXED like the fork's "System managed" |

### 5. Presets

Presets set several rows at once. The user can still override any row.

| Preset | Handheld | Docked |
|---|---|---|
| Performance | 480p, Original filter, shadow 1×, MSAA Off, Lower detail On | 720p, Trilinear, 1×, Off, On |
| Balanced (default) | 720p, 2× AF, shadow 2×, Off, On | 900p, 4× AF, 2×, Off, On |
| Quality | 720p, 8× AF, shadow 4×, 2×, Off | 1080p, 16× AF, 4×, 2×, Off |

All values are proposals. Each preset is fixed only after M5 measurements at stock clocks.

## The honest limit

The game thread is the bottleneck: ngbrecomp-nx measured 43.48 ms of game thread against 5.98 ms of GPU per frame in
heavy combat (`nx:docs/performance/switch-critical-path.md`). Resolution, filtering, shadows and MSAA move only the
GPU side, so none of them buys a stable 60 fps at stock clocks.

The only settings that change CPU cost are:

- the frame-rate mode (30 locked, if validated);
- "Lower detail under load";
- the clock profile.

The menu must say so; for example, the Performance page header states that frame rate is limited by the CPU.

## Consequences

- settings-ux-engineer builds the schema, store, generator and overlay with synthetic tests first: parse,
  round-trip, unknown-key preservation, corrupt-file fallback, and apply-class dispatch against a fake renderer
  interface. None of this needs the disc.
- gpu-renderer-engineer defines `ngbs_renderer_quality {target_height, anisotropy, shadow_scale, msaa}`. It maps
  this onto upstream's `nv2a_set_quality` (or the fork's equivalent) through a clean patch, and owns the non-integer
  scale work.
- perf-engineer and recomp-engineer own the "30 locked" validation and the tick-function wrapper. Until it is
  validated, the row is hidden.
- docs-steward documents every key in the commented TOML template.

## Open questions

- **Q6.** Should above-stock clock profiles be offered at all, given the stability and thermal risks on Erista
  versus Mariko (earlier research risk 8)? Default: no, stock plus the official handheld boost only.
- **Q7.** Should the reserved overlay combo be configurable, and what is the safe default against the game's
  bindings? Default: Minus + R, configurable in the TOML.
