# Settings system

Implementation: `src/settings/` (portable C++17, tests: `make -C src/settings test`). Decision record: [ADR 0007](../adr/0007-settings-architecture.md).
Status: the library is implemented and unit-tested on the host. The overlay menu, renderer hooks and Switch file paths are
design only (nothing runs on a console yet).

## 1. Goals
User-adjustable resolution, graphics and frame rate, separately for docked and handheld, stored in a commented text file
that also works without any in-game UI, safe against hand-edit mistakes, upgradable between versions.

## 2. Reference ports
Facts from prior research (repos read, not run). Items marked unverified were not confirmed against source.

| Port | File | In-game menu | Resolution |
|---|---|---|---|
| nfsmw-nx ([repo](https://github.com/StevensND/nfsmw-nx)) | `nfsmw.toml` next to the NRO, every key commented | Overlay debug menu (L+R+Right), colours show when a change applies; "Save to config" rewrites only non-default keys | `nfsmw_resolucion_interna = "automatico"`: 1280x720 handheld, 1920x1080 docked, decided at launch; fixed values possible |
| defjam-sw ([repo](https://github.com/R-drg/defjam-sw)) | `defjamx_env.txt`, KEY=VALUE (`RECOMP_GL_SCALE` 0.5-2, `RECOMP_WIDESCREEN`, clocks) | none; issue #2 asks for a button-layout option | `RECOMP_GL_SCALE` |
| ngbrecomp ([repo](https://github.com/ngbrecomp)) / ngbrecomp-nx ([fork](https://github.com/aniikiki/ngbrecomp-nx)) | PC: self-managed; Switch fork: `recomp-settings.ini` | RECOMP SETTINGS on main menu and pause menu, applies at once | Switch fork: 1x / native 720p / 2x ([renderer.md](https://github.com/aniikiki/ngbrecomp-nx/blob/nx/docs/renderer.md)) |

What we take: nfsmw-nx's commented TOML and auto docked/handheld resolution; ngbrecomp's menu option list; defjam-sw's
button-layout request. Unverified: that the ngbrecomp Switch fork switches resolution automatically on dock change.

## 3. Schema (config_version = 18)
Global: `config_version`.

`[general]`: `language` (string, "auto" or code), `profile_select` (auto|handheld|docked), `performance_overlay` (bool),
`overlay_large_text` (bool, false), `overlay_high_contrast` (bool, false), optional `overlay_chord` (string, 2-4 distinct button
names from plus minus l r zl zr a b x y lstick rstick up down left right joined by `+`, never `plus` and `minus` together (that pair is the hold-to-quit combo), case and spaces ignored; empty or absent =
the default `minus+r`; written commented out while unset; invalid = default plus a warning), `hud` (bool, true; v4).

v11 adds `[general]` `profile` (bool, false) and `profile_hz` (20-2000, 500): the console self-profiler, not in the menu ([docs/perf/PROFILER.md](../perf/PROFILER.md)). Migration 10 to 11 changes nothing.

v12 adds `[audio]` `room_reverb` (bool, false): the I3DL2 room reverb on the 3D sounds (ADR 0047), the "Room reverb"
toggle on the General page, live; `NGB_APU_REVERB=1` / `=0` in ngb-env.txt overrides it. Migration 11 to 12 changes
nothing. With the reverb on it follows the title's own I3DL2 environment per scene when the local annotation set hooks
the title's listener call (ADR 0047, "Per-scene parameters"); `NGB_APU_REVERB_SCENE=0` keeps the default environment.

v13 adds, per profile, `upscaling` (bool, false): the FSR1 upscaler (AMD FidelityFX EASU + RCAS, MIT, docs/ATTRIBUTION.md)
in the compositor, from the render size to the screen instead of the linear blit. Used only while the profile matches the
Performance preset (`gfx::fsr_active`); Balanced, Quality, Enhanced and Custom never use it. The "Upscaling (FSR 1)"
toggle on the Graphics page, live, greyed out ("Performance preset only") on any other preset; not part of a preset bundle,
so choosing a preset keeps it. `NGB_PGRAPH_FSR=0` / `=1` in ngb-env.txt forces it off / on (still Performance only).
Migration 12 to 13 changes nothing.

v14 adds, per profile, `movie_upscaling` (bool, true): FSR1 (the #313 EASU + RCAS shaders) on movie frames only, on every
preset: each movie frame (#323 movie ring, 720x480 BGRA, at least 320x240) drawn into a render target larger than the frame
is upscaled once by the renderer to that target's size, and the title's draw samples the upscaled image
(`NvQuality::movie_fsr`, `gfx::movie_fsr_active`); every other draw is unchanged. The "Movie upscaling" toggle on the Graphics page, live; not part of a preset bundle.
`NGB_PGRAPH_FSR_MOVIE=0` / `=1` in ngb-env.txt forces it off / on. Migration 13 to 14 changes nothing.

v15 (per-preset texture filtering): the Balanced handheld bundle's `anisotropic` goes from 2 to 4 (Performance 1 = off,
Balanced 4x, Quality 8x, Enhanced 16x in both modes), and the default handheld profile with it. Migration 14 to 15 rewrites
no key; after loading a v14 file, a profile that was exactly a preset under the v14 bundles gets that preset's v15
anisotropy (a stock Balanced handheld profile: 2 -> 4, still Balanced); any other profile keeps its value. The Graphics
row is now "Texture filtering" ("Filtrado de texturas"): Off, 2x, 4x, 8x, 16x, live. Where the title sets its own
per-texture max anisotropy (SET_TEXTURE_CONTROL0 LOG_MAX_ANISO), the renderer filters at least that much on that
texture, as the NV2A did, and the preset may raise it (`NGB_PGRAPH_ANISO_TITLE=0` ignores the title's value).

v18 adds `[general] renderer` ("vulkan" default, or "deko3d"): the GPU backend, a row on the Graphics page tagged EXP. It is read
once at launch (restart to change; the menu says so on change). `NGB_GFX_BACKEND` in ngb-env.txt overrides it and then skips the
guard below. A deko3d chosen from the settings is guarded (`src/platform/renderer_guard.hpp`): a marker file
`settings.toml.renderer-active` exists from just before the backend opens until the first game frame. If the next launch finds it,
the last deko3d launch ended early (crash, kill, power loss): Vulkan is used, the file is rewritten with `renderer = "vulkan"`
(the previous file stays as `settings.toml.bak`) and the menu shows a notice. A deko3d that cannot open (not built in, device or
shader failure) does the same, and the row is hidden in a build without deko3d. Migration 17 to 18 changes nothing.

v17 adds, per profile, `even30` (bool, false): "Even 30 pacing (EXPERIMENTAL)" on the Graphics page, live, on any preset,
not part of a preset bundle. It turns the presentation scheduler on (`present::PresentScheduler`,
[FRAME_PACING.md](../perf/FRAME_PACING.md)): one decision per display vsync, and each frame shown for exactly two
vsyncs while the game itself runs at 30. `NGB_PRESENT_SCHED=1` / `=0` in ngb-env.txt forces it. Never run on a console;
the `PRESENT_SCHED` diag line is what a run with it on should send back. A v16 file has no key and reads as off.

v16 adds, per profile, `stable30` (bool, false): the Stable 30 mode (`gfx::Stable30Controller`,
[QUALITY_KNOBS.md section 5](../perf/QUALITY_KNOBS.md)). While gameplay frames miss the 30 fps slot the renderer steps
its own quality down (scale floor, MSAA off, one-tap shadows, sub-native scale with FSR1, filtering 1x) and back up with
headroom; level 0 is the preset unchanged, so the key alone changes no pixel. The "Stable 30 (adaptive, EXPERIMENTAL)" toggle
on the Graphics page, live, on any preset; not part of a preset bundle. `NGB_STABLE30=1` / `=0` in ngb-env.txt forces it
on / off. Migration 15 to 16 changes nothing.

v10 adds `[general]` `skip_intro` (bool, false): the game NRO presses Start twice at fixed guest times during the notice screens and the intro movie (src/platform/skip_intro.hpp, OPEN_QUESTIONS BOOT-SKIP). Migration 9 to 10 changes nothing (new key has a default).

v5 adds `[general]` `game_language` ("auto" default; see section 9). Migration 4 to 5 changes nothing in the document (new key has a default).

v4 (M6) adds the rows of ADR 0002 section 4 that had no key: `[input]` `camera_sensitivity` (25-200 percent, 100) and `invert_camera_y` (bool),
`[audio]` `master_volume` (0-100 percent, 100) and, per profile, `msaa` ("off", "2x", "4x"; off) and `lower_detail` (bool; true).
Migration 3 to 4 changes nothing in the document (all new keys have defaults).

v6 ([ADR 0029](../adr/0029-controls-layouts-and-quality-presets.md)) adds `[input]` `layout_preset` (switch|xbox|classic|custom; xbox), the `[controls]` table (per Xbox input `a b x y black white start back lt rt lthumb rthumb`, the Switch button `a b x y l r zl zr plus minus lstick rstick` that drives it; must be a permutation, else the table is ignored with a warning) and `[general]` `frame_time_hud` (bool, false). Migration 5 to 6 turns `layout = "nintendo_label"` into `layout_preset = "switch"`; the legacy `layout` key is read but no longer written. Quality presets (Performance, Balanced, Quality, Enhanced) are not keys: the menu bundles existing per-profile keys and detects "Custom"; the file carries the detected name as a comment.

v8 (Q-05) adds the per-profile key `texture_detail` ("standard", "reduced", "low"; standard): a positive mip LOD bias on mipmapped textures (0, +0.5, +1.0 level) that the renderer applies in its fragment shader. No preset sets it (every bundle is standard: the saving is unmeasured on a console) and preset detection includes it, so a hand edit shows as Custom. Migration 7 to 8 changes nothing in the document. What each renderer knob does and costs, and which keys the renderer does not honour yet, is in [docs/perf/QUALITY_KNOBS.md](../perf/QUALITY_KNOBS.md).

v7 (ADR2-Q6, founder 2026-12-16) adds `[overclock]` `remember` (bool, false) and `profile` ("off", "mild", "boosted"; off); see section 10. Migration 6 to 7 changes nothing in the document: a v6 file loads with the overclock Off.

`[input]`: `layout` (legacy, see v6), `deadzone_left`, `deadzone_right` (0.0-0.9), `rumble_strength` (0-100).

`[docked]` and `[handheld]` (identical keys):

| Key | Values | Docked default | Handheld default |
|---|---|---|---|
| `resolution_preset` | auto, 480p, 720p, 1080p, scale | auto (=1080p) | auto (=720p) |
| `resolution_scale` | 0.5-4.5, used with preset `scale`: internal height = 480 x scale | 2.0 | 2.0 |
| `anisotropic` | 1, 2, 4, 8, 16 | 4 | 2 |
| `shadow_quality` | off, low, medium, high | medium | low |
| `bloom` | bool | true | true |
| `post_processing` | bool | true | false |
| `widescreen` | bool (16:9 vs original 4:3) | true | true |
| `fps_mode` | "60", "30_present", "30_2tick" | "60" | "60" |
| `vsync` | bool | true | true |

Internal resolution = height from preset, width = height x (16:9 or 4:3) rounded to even; clamped 240-2160 high. The
presenter scales the internal target to the display surface (1920x1080 docked, 1280x720 handheld). The original game renders
at 480 lines (assumption: 640x480 4:3; unverified for this title), hence "scale 2.0 = 960 lines".

Notes on options:
- **fps_mode** (v3; replaced v2's `fps_cap` 30/60). `"30_2tick"` is ADR 0004's MVP: the game's own 2-tick mode, 30 fps at
  full game speed; it needs a build that can force that mode (needs the game), and the overlay offers it only then.
  `"30_present"` only limits presentation: game logic still runs 60 ticks per second, so it saves GPU/present work but **not**
  game-thread CPU, and ADR 0004 rejects it as a performance mode; the file comment and the menu label ("30 (no CPU saving)")
  say so. No uncapped option: the panel is 60 Hz.
- **widescreen** (v10 wiring, section 11): the profile in use at launch sets the game's XC_VIDEO widescreen bit (0x10000) and decides how the picture is presented for the whole run (full swapchain, or a centred 4:3 pillarbox). Applies after a restart.
- Anisotropic/shadow/bloom/post are requests to the renderer (gpu-renderer-engineer); unsupported values are clamped there and reported back.
- Clocks: the project targets stock clocks and every preset is tuned for them. The only clock setting is the opt-in, off-by-default overclock of section 10 (founder decision 2026-12-16); nfsmw-nx and the ngbrecomp fork publish their numbers at boosted clocks.

## 4. File format and behaviour
Example (generated by `to_toml`): see `ngb-switch.toml` written by the library; every key has a comment line above it.
- TOML subset: comments, `[tables]`, bool/int/float/string. Arrays, inline tables, dotted keys are parse errors.
- Missing file: defaults, a warning, no error. Missing key: default. Integer accepted where float expected.
- Wrong type, unknown choice, disallowed value (e.g. `anisotropic = 3`): default for that key plus a warning with line number.
  Out of range number: clamped plus warning. Unknown key/table: ignored plus warning.
- Syntax error or duplicate key/table: all defaults, `diag.error` set (message begins `line N:`). The app should keep the broken
  file (rename to `.bad`) rather than overwrite it, and show the error in the overlay.
- Warnings go to the log (PLATFORM_LAYER.md section 8) and are visible in the overlay's Info page.
- Save: full rewrite with the sequence of `src/platform/atomic_save.hpp`: write `<file>.tmp`, flush + fsync, read back; move
  the old file to `<file>.bak`; rename the temp file into place. It never renames over an existing file (the Switch SD
  devoptab does not guarantee it). `load_from_file` first recovers an interrupted save (promotes a complete `.tmp`, or
  restores `.bak`) and says so in the warnings. A host test cuts the power after every step. Behaviour on the console's
  FAT/exFAT driver is still unverified (ngb-diag can check it).

### Versioning and migration
`config_version` is an integer. On load, if file version < current, migrations run in order (N to N+1) on the parsed
document, then the normal validated read happens; `diag.migrated` is set. Version 1 (prototype layout, used to exercise the
machinery): single `[graphics]` table with `internal_resolution` (480/720/1080), `aniso`, `shadows` (0-3), `bloom`,
`fps_limit`, `vsync`; migrated by copying it into both `[docked]` and `[handheld]` with renamed keys. Version 2 to 3: per
profile, `fps_cap = 60` becomes `fps_mode = "60"` and `fps_cap = 30` becomes `"30_present"` (same behaviour as before;
2-tick is opt-in); any other value falls back to the default with one warning. A file without `config_version`, or a newer
one, that still carries `fps_cap` is read the same way with a warning. The new `[general]` keys have defaults. If file version >
current: read known keys, set `newer_than_supported`; the app must not overwrite the file (it warns and uses in-memory
changes only until the user confirms). To add a migration: bump `kConfigVersion`, append a function to `kMigrations`, add a test.

## 5. Defaults rationale
Handheld defaults favour battery and the 720p panel; docked favours image quality. All numbers are initial guesses,
**unmeasured** (no build runs on a console yet). Reference datum: ngbrecomp-nx reports a CPU-bound game thread, so graphics
settings will mostly not buy fps (feasibility research, unverified). Re-tune after perf-engineer measurements.

## 6. In-game overlay menu (design)
Implemented in `src/overlay/`: see [OVERLAY_MENU.md](OVERLAY_MENU.md) and [ADR 0016](../adr/0016-overlay-menu.md).
- Opened with a chord (default Minus+R per decision ADR2-Q7; nfsmw-nx uses L+R+Right, which collides with Black/White on
  L/R here; configurable with `[general] overlay_chord`), closed with B or the same chord. Opening needs the chord held for
  0.5 s (`kChordHoldMs`): with the default layouts Minus+R is Back+White, so a brief press stays game input and cannot pause
  the game by accident; closing with the chord is immediate. Quitting is separate and deliberate (`src/platform/quit_policy.hpp`):
  '+' alone is the game's Start and never quits; hold + and - for 3 s (countdown, release cancels); the menu's Save page has
  "Exit to homebrew menu" (second A confirms); during the boot only, '+' held 2 s while the boot is stalled or the details
  view is on and no game frame has been presented. The chord list is in docs/USER_GUIDE.md. While open,
  game input is blocked and the game is paused if the recompiled game exposes a pause hook (otherwise it keeps running).
- Drawn by the platform presenter on top of the finished frame (not through the game renderer), using a bitmap font, so it
  works in menus, videos and loading screens. Touch input supported in handheld. Language: follows `general.language`.
- Pages: Graphics (profile being edited shown at top, with "editing: docked/handheld" switch; defaults to the active mode),
  Input, General, Info (resolved resolution, fps, frame time, warnings from loading).
- Each row shows when a change applies: green = immediately, yellow = after restart or scene change, grey = read-only (adopted
  from nfsmw-nx's colour scheme). Resolution, fps cap, vsync, overlay and layout apply immediately; anisotropic and MSAA apply at the next frame (F2); shadow quality depends on the renderer.
- Edits go to a working copy. "Apply" keeps them for this session; "Save" writes the file. "Reset page" restores defaults.
  Changing resolution shows a 10 s "keep this setting?" confirmation that reverts automatically (prevents black-screen lockouts).
- Operation-mode change while the game runs: re-resolve via `resolve()` and apply; no menu action needed.

## 7. Host test results
`make -C src/settings test` builds with `-Wall -Wextra -Wpedantic -Werror` and AddressSanitizer/UBSan. Covered: defaults, round trip,
validation fallbacks, parser edge cases, syntax errors, version missing/newer, v1 to v2 and v2 to v3 migration, v3 keys, v4 keys (round trip, validation, 3 to 4 migration)
(`fps_mode`, overlay flags, chord validation), per-mode resolution, forced
profile, atomic file save. Not covered: Switch filesystem behaviour, renderer integration, overlay (not written).

## 8. Open questions (founder: empty)
| Question | Default | Founder decision |
|---|---|---|
| Default controller layout: xbox_position or nintendo_label? | xbox_position | |
| Include a stock/boost clock setting? | optional, off by default, user-chosen (decided: founder 2026-12-16, section 10) | founder 2026-12-16 |
| Which languages does the NTSC-U disc actually contain? Needs disc data; until known, every Xbox language is offered and unsupported ones fall back to the game's own default (section 9) | "auto" | |
| Is 30 fps cap worth shipping if CPU-bound? | ship, labelled "presentation cap" | |

## 9. Game language (one all-languages NRO)
The NRO is language-independent. `[general] game_language` (v5) selects the language the *game* runs in; `[general] language`
stays the overlay's own text language (en/es). Choices: `auto` (default), `english`, `japanese`, `german`, `french`,
`spanish`, `italian`, `korean`, `chinese_trad`, `portuguese`. These are the Xbox `XC_LANGUAGE` values 1..9 (nxdk
`xboxkrnl.h`, [xboxdevwiki EEPROM](https://xboxdevwiki.net/EEPROM); the id list is also in KERNEL_SHIM.md).
- Apply class: restart. The game reads the language once at boot through `ExQueryNonVolatileSetting(XC_LANGUAGE)`
  (`XGetLanguage`); the overlay row is yellow and its help line says so.
- Auto maps the Switch system language (libnx `setGetSystemLanguage` + `setMakeLanguage`; `settings::game_language_from_switch`):
  Ja to Japanese, EnUS/EnGB to English, Fr/FrCA to French, De to German, It to Italian, Es/Es419 to Spanish, Ko to Korean,
  Pt/PtBR to Portuguese, every Chinese variant (Zhcn, Zhtw, Zhhans, Zhhant) to Chinese (Trad.) because the Xbox has only that one,
  and Dutch, Russian or anything unknown to English. Off the Switch (host harness) the locale is used: `LC_ALL`, `LC_MESSAGES`,
  `LANG`, language part only, else English.
- Wiring: `src/switch/boot/main.cpp` resolves the id before the boot thread starts and passes it through
  `ngb_boot_set_xbox_language` to `BootOptions::xbox_language`, which sets `kshim::KernelConfig::language`; the host
  harness takes `--xbox-language N`. The kernel shim returns it for `XC_LANGUAGE`. The game reading the EEPROM user-settings block directly is
  not separately emulated (unverified whether the title does that; only the kernel call is observed in the boot log).
- Unsupported choices: the disc may contain only some languages (unknown without the disc, an open question above). The port does not
  check; the game decides what it supports and falls back to its own default for the rest. The overlay row help says exactly that.

## 10. Overclock (optional, off by default)
Founder instruction 2026-12-16 (verbatim in [DECISIONS_LOG.md](../DECISIONS_LOG.md)): an option for the user, not something done when the
game starts. Optimising for a stable 30-60 fps at stock clocks stays the priority; this is extra headroom only.
- **Profiles** (`src/platform/overclock.cpp`, `kOverclockTable`; CPU and GPU only, memory is not touched):

| Profile | Docked CPU / GPU | Handheld CPU / GPU |
|---|---|---|
| Off (default) | stock | stock |
| Mild | 1963 / 844.8 MHz | 1963 / 691.2 MHz |
| Boosted | 2091 / 921.6 MHz | 2091 / 844.8 MHz |
| Max (menu label; file value `high`; "hottest, may crash") | 2295 / 921.6 MHz | 2091 / 921.6 MHz |

  This table is the **fallback** (OC-3). OC-4 (2026-12-21): when the platform lists its possible rates (clkrst / pcv `GetPossibleClockRates`, read once
  at start and logged as `OC_RATES`, SoC from spl as `OC_SOC`) the ladder is built from that list, per domain: the rungs above what the system
  runs now and at or below the ceiling (CPU docked 2295 / handheld 2091, GPU 921.6 both modes, EMC 2131.2 on a Mariko and 1600 on anything else
  or unknown). Mild is the rung a third of the way up, Boosted two thirds, Max the top rung (EMC: Mild untouched, Boosted half way, Max top).
  Only listed rates are ever requested, so a CPU above 1785 MHz is asked for only if the list contains it. Each choice is logged as
  `OC_PLAN profile= dom= source=rates|table stock_mhz= floor_mhz= rungs_above= cap_mhz= target_mhz=`.

  OC-2 (2026-12-18): the first table (handheld Mild GPU 384, Boosted 460.8 MHz) sat at or below the rates the system holds in
  application mode, and the controller never lowers a clock, so on a console (firmware 23.5.0, handheld) selecting a profile changed
  nothing. Every row now lies above the system's own rate for that dock state: stock is about CPU 1020 MHz, GPU 768 MHz docked and up to
  460.8 MHz handheld (unverified; the real values are read at selection time and logged as `stock_*_mhz`). Every value is a step of the
  documented pcv tables ([switchbrew PCV](https://switchbrew.org/wiki/PCV), unverified here). Hard ceilings the controller enforces
  whatever the table says: CPU 1785 MHz (the official boost clock) in both modes, GPU 921.6 MHz docked and 768 MHz handheld (the
  official docked maximum). EMC (memory) is never set. A target below what the system already runs is ignored; a clock is never lowered.
- **OC-3 (2026-12-19, founder console log rc6, firmware 23.5.0 handheld; verbatim lines in `OC_*`):** the system already holds the CPU at
  1785 MHz (its boost clock) and the GPU at 614.4 MHz, so the OC-2 CPU targets (1428, 1785) did nothing and only the GPU moved; the GPU
  then went back to 614.4 within seconds (17+ reasserts). The table above raises BOTH clocks above those rates (CPU 1963 / 2091 / 2295,
  GPU up to 921.6 docked and 844.8 handheld, per-mode ceilings in `overclock.hpp`; hard max CPU 2295, GPU 921.6; the community lists higher
  steps, we stay under). EMC is not touched (SoC variant unknown, no console evidence); an EMC step is a follow-up.
  **Why it reverts: not proven.** The set call succeeds and takes effect at once (`OC_SET moved=1`), so something else rewrites the GPU
  rate. Candidates: apm re-applying its performance configuration, the nvdrv GPU governor, thermal throttle. libnx offers no call that
  overrides apm's rate table, so there is no "proper" persistent path to use; community clock tools poll and re-apply. This build
  therefore (a) reads psm/tc/apm each check and logs the cause on every revert: `OC_REVERT reason=<apm_mode_changed|apm_config_changed|
  thermal|os_unknown> domain= expected_mhz= found_mhz= since_set_ms= count= fights= temp_c= battery_pct= apm_mode= apm_conf= interval_ms=`;
  (b) re-asserts on a back-off cadence, not a fixed hammer: 1 s right after a set or revert, doubling to 5 s while stable; with 8 reverts
  in 60 s the OS is "fighting" and the cadence stays at 10 s and the status says "the OS keeps reverting it". Console reading of the
  `OC_REVERT reason=` field decides the next step.
- **Clamp (OC-4):** rc9 (founder OLED, firmware 23.5.0): `OC_SET dom=cpu requested_hz=2091000000 set_rc=0x0 after_hz=1785000000 moved=0`. The
  call succeeds and the rate is snapped down at once, not reverted later: the 49 `OC_REVERT reason=os_unknown` lines were `verify()` chasing a
  2091 the platform never held. Most likely cause (unproven, the rc9 log has no `OC_RATES`): the stock pcv CPU table ends at 1785 MHz and
  only a patched table (custom firmware) lists more; the ladder above removes the request when the list lacks it. When a domain still reads
  back below the request, the target is capped at what the OS honours and `OC_CLAMP dom= requested_mhz= honoured_mhz= stock_mhz=` is logged
  once per selection; verify() then compares against the capped value (no re-asserts, no revert lines). The Info row and status show achieved
  next to requested: `CPU 1785 MHz (asked 2091, console allows 1785)`. EMC is set only with a readable stock and a list; unknown SoC caps it at 1600.
- **Guards:** skin temperature at or above 48 C, or handheld on battery under 20 %, refuses a selection and, while running, restores stock
  (`OC_REVERT reason=thermal|battery_low action=restore_stock`); no automatic resume (pick it again). Sensors that cannot be read never
  block. **Crash loop:** each unclean session with a profile active adds to `<settings>.oc-crashes`; at 2 in a row Boosted and High are
  refused ("Mild only") until a clean exit with a profile resets it. The OC-1 safe mode (remember cleared after one crash) is unchanged.
- **Effective clocks (OC-2):** after every set the controller reads the clocks back. The Info page `Clocks` row and the footer status show
  `overclock active: CPU 1428 MHz, GPU 614 MHz` from that read-back, `overclock requested but not applied (clocks unchanged: ...)` when the
  call succeeded but the system holds its own value, or `overclock failed rc=0x...(m<module>,d<description>)` when the call is rejected.
  Log lines: `OC_APPLY`, `OC_REASSERT`, `OC_MODE`, `OC_FAIL` (profile, mode, stock, target, effective MHz, reasserts, error), next to
  the backend's `OC_INIT` / `OC_SET` / `OC_CLOCKS`.
- **The OS undoing it:** while a profile is active the session reads CPU and GPU back every 3 s (two get-rate calls, no writes when nothing
  moved). If the OS moved a clock (apm performance-mode or boost change, resume, a dock event we did not see), that value becomes the new
  stock and the target is applied again, never below what the system holds. Stock for the restore is therefore always the OS's latest
  value, not a stale reading. Dock or undock is still handled at once by `Session::set_mode`. Exit, crash and sleep/HOME restore as before
  and a profile is not re-applied after sleep/HOME.
- **When it applies:** when the user selects Mild or Boosted in the Performance page (`Overclock (optional)`), under a visible
  warning (more heat, shorter battery, may be unstable; stock again on exit, crash, sleep), or at the next launch if that choice was
  remembered (below). Never by a preset, the frame-time readout or any other automatic rule; with Off, or a profile chosen without
  Remember, nothing is ever applied.
- **Remember (OC-1, founder 2026-12-17: "Yes let's remember it"):** `[overclock] remember = true` stores the profile in the file
  (`profile` is written, and read, only with `remember`). At the next launch, once the title is up (first game frame; the host
  front end calls `Session::apply_remembered_overclock()`), that profile is applied and the overlay footer says
  `Overclock: <profile> (remembered)` (a strip at the bottom edge with the menu closed, the status row with it open; about 8 s).
  - **Skip once:** hold **L+R+Minus** while the game starts. The profile is not applied, a notice says so, and the file keeps the
    choice for the launch after. Minus+R alone is the menu chord and does not skip.
  - **Safe mode:** while a profile is applied a marker file `<settings file>.oc-active` exists; every clean restore (exit, sleep,
    HOME, failed apply, Off) removes it. If it is still there at launch, the last session crashed or was killed with a profile
    active: nothing is applied, `remember` is cleared and saved (`remember = false`, `profile = "off"`), and the notice
    `Overclock: last session ended unexpectedly, remembered profile cleared` shows. The user can choose and remember again.
  - Sleep/HOME restore stock and do not re-apply (unchanged).
- **Restore to stock:** on a normal exit (the session's destructor), the applet exit request and focus loss (HOME, sleep) through an
  applet hook, the libnx exception handler (crash), and after a failed apply. Dock or undock re-applies the profile with the other
  mode's row (the system moves its own clocks then; the stock reading is taken again and the old one is never written back over it).
- **Code:** `platform::OverclockController` over the `IClockBackend` interface; `sw::LibnxClockBackend` (clkrst on firmware 8.0.0 and
  later, pcv before; `src/switch/backend/clock_backend.cpp`) is not built or run on a console yet (unverified); `FakeClockBackend`
  drives the host tests (`tests/platform/test_overclock.cpp`, `tests/overlay/test_menu.cpp`, `test_session.cpp` with the `oc1_*` cases, goldens
  `overclock-en`, `overclock-es`, `overclock-notice-en`).
- **Not known yet:** whether the clocks stay where we put them while the game runs (apm may reassert its own configuration), the
  temperature and battery cost, and whether Mild is enough. Console test: `docs/CONSOLE_TEST_CHECKLIST.md`, "Overclock (optional) setting".

## 11. Settings audit (rc4: "screen size and overclock change nothing")
Every option, traced from the file or menu row to its consumer. "Live" = takes effect without a restart (the renderer applies a
quality change at the next flip); "restart" = read once at launch. The effective values of the graphics options are one pure function,
`src/gfx/effective_state.hpp` (`effective_display`), logged as `EFFECTIVE ...` in boot-ui.log and the diag file on every apply, dock
change and renderer frame-size change, and shown on the Minus+R overlay's Info page. Status: OK = consumer exists and is tested;
FIXED = was broken, fixed here; HIDDEN = no consumer in this build: the row is not in the overlay (`Capabilities::show_unwired_options`), the key still parses and round-trips so
old files load; see docs/perf/QUALITY_KNOBS.md section 2; UNVERIFIED = host-verified only, the console must confirm.

**Root cause of the screen-size report.** (1) `widescreen` never reached the game: `KernelConfig::video_flags` was always 0, so the
game booted 4:3 while the compositor stretched its 720x480 frame over the whole 16:9 swapchain (a distorted picture that no
Resolution row could improve), and the key itself had no consumer at all. Now the launch profile sets XC_VIDEO and the presenter
draws a 4:3 pillarbox for a 4:3 game and the full swapchain for a widescreen one. (2) The numbers shown were nominal:
`SETTINGS_APPLIED render=1920x1080` is height x aspect, but the renderer's targets are the game surface (720x480) times
scale (1620x1080 at 2.25); the new `internal=` is the real one. (3) `resolution_scale` above 3.0 was accepted by the file and menu
but the renderer clamps at 3.0; it is now reported as `(clamped)`. (4) Preset detection compared the unresolved "auto" with the
resolved 720p/1080p, so a stock Balanced profile logged `preset=custom` in every rc4 diag; fixed.

| Option | Applies | Verified how | Status |
|---|---|---|---|
| `resolution_preset`, `resolution_scale` (docked and handheld) | live | `tests/present/test_effective_state.cpp` (each choice, both modes, clamp), `test_vk_present` "screen_size_settings_reach_the_renderer_and_the_swapchain" (settings -> renderer frame size -> swapchain) | FIXED reporting; renderer path OK; UNVERIFIED on console (read `EFFECTIVE`) |
| `widescreen` | restart (game reads XC_VIDEO at boot; presentation follows the boot value) | `test_effective_state` (flag, picture rectangle, restart marker), `test_vk_present` (pillarbox bars black, 4:3 centred) | FIXED; UNVERIFIED on console |
| aspect: letterbox / stretch | the picture is stretched to the swapchain only for a widescreen game, else 4:3 pillarbox | same | FIXED |
| docked vs handheld | live (applet mode); swapchain 1920x1080 / 1280x720 follows the console, the profile follows `profile_select` | `test_effective_state` "the swapchain follows the console not the profile" | OK |
| `anisotropic` | live | `test_vk_renderer` (sampler variants), `test_quality_map`, `test_effective_state` | OK |
| `msaa` | live (pipelines rebuild once) | `test_vk_renderer`, `test_effective_state` | OK |
| `texture_detail` (file only) | live | `test_vk_renderer` (LOD bias), `test_effective_state` | OK |
| `fps_mode` 60 / 30 present / 30 2-tick | live (swap interval and pacer); 2-tick not offered in this build | `test_render_pacing`, `test_frame_pacing`, `test_effective_state` | OK (30 present saves no CPU) |
| `vsync` | none: the presenter always uses FIFO | `test_quality_map` (no effect); menu test "options_without_a_consumer_are_not_listed..." | HIDDEN |
| `shadow_quality` | `NvQuality::shadow_maps` (off: shadow-map stages lit; any other level: compared with the shadow map, RENDERER.md "Shadow maps"); menu "Shadows" off/on, applies at the next frame | `test_quality_map`, `test_menu` | LIVE |
| `bloom`, `post_processing`, `lower_detail` | none: need game-side pass identification | `test_quality_map`; menu test (not listed) | HIDDEN |
| `hud` (the game's own HUD) | none: switching it off needs a game-logic patch, which the port does not do | menu test (not listed) | HIDDEN |
| Presets Performance / Balanced / Quality / Enhanced | live (bundle of the keys above); detection fixed | `settings_test` "preset_detection_sees_through_resolution_auto", `test_effective_state` "each_preset_reports_its_own_size_and_name" | FIXED (detection) |
| `master_volume` | live: `platform::GainSink` at the output stage, 0..100 % linear, ramped over one block; the console volume still applies after it | `tests/platform/test_audio.cpp` "master_volume_gain_sink_scales_live_and_100_is_exact" | FIXED; UNVERIFIED on console |
| `upscaling` | live: the compositor's next frame (`VkCompositor::Filter::Fsr`, RCAS sharpness 0.25 stops, AMD sample default); Performance preset only | `tests/present/test_quality_map.cpp` "fsr_only_in_performance_and_only_when_asked", `tests/overlay/test_menu.cpp` "upscaling_toggle_only_in_performance", `tests/pgraph/test_vk_present.cpp` "fsr_upscale_*" | FIXED; UNVERIFIED on console (cost from the console's gpu_ms A/B) |
| `movie_upscaling` | live: the renderer's next movie frame (`NvQuality::movie_fsr`: FSR1 EASU + RCAS of each movie frame to the render target's size, once per frame, GPU segment `movie_fsr`); any preset | `tests/present/test_quality_map.cpp` "movie_fsr_on_every_preset_by_default", `tests/overlay/test_menu.cpp` "movie_upscaling_toggle_on_every_preset", `tests/pgraph/test_vk_renderer.cpp` "movie upscaling" | FIXED; UNVERIFIED on console (cost from the console's GPU_PASSES `movie_fsr` row) |
| `stable30` | live: the controller starts at level 0 at the next applied settings (`gfx::stable30_enabled`, `stable30_apply` on top of the preset and dynamic resolution); Info row "Stable 30 (EXPERIMENTAL)", diag `STABLE30` | `tests/gfx/test_stable30.cpp`, `tests/present/test_quality_map.cpp` "stable30_setting_leaves_the_preset_quality_and_levels_follow_the_preset", `tests/overlay/test_menu.cpp` "stable30_toggle_on_every_preset" |
| `even30` | live: `apply_pacing` turns the presentation scheduler on or off at the next applied settings (the display goes to swap interval 1 while it is on); `NGB_PRESENT_SCHED` overrides |
| `room_reverb` | live: `ApuAudio::set_reverb`, applied by the audio thread between frames; the I3DL2 send (mixbin 10) through `I3dl2Reverb` (I3DL2 default environment) | `tests/devices/test_apu_audio.cpp` "room_reverb_*" | FIXED; UNVERIFIED on console |
| `layout_preset`, `[controls]`, `deadzone_*`, `rumble_strength` | live (`input_config_from` on every apply) | `tests/platform`, `tests/overlay/test_session` | OK |
| `camera_sensitivity`, `invert_camera_y` | live: an input-layer transform on the right stick (`platform::apply_camera`: percent scale with magnitude clamped to full travel, Y negated) before the game sees the pad | `tests/platform/test_input.cpp` "camera_sensitivity_and_invert_y_change_the_right_stick_only" | FIXED; UNVERIFIED on console |
| `language` (overlay text), `overlay_large_text`, `overlay_high_contrast`, `overlay_chord`, `performance_overlay`, `frame_time_hud` | live | `tests/overlay` | OK |
| `game_language` | restart | `settings_test`, `tests/kshim/test_hal_misc.cpp` | OK |
| `profile_select` | live | `settings_test` | OK |
| `show_boot_details`, `boot_text_after_s`, `skip_intro` | restart (read at launch) | `tests/present/test_boot_ui.cpp`, `tests/platform` | OK |
| `[overclock]` profile / remember | on selection (menu) or launch (remembered) | `tests/platform/test_overclock.cpp` (logic); console: `OC_INIT`, `OC_SET`, `OC_CLOCKS` lines (diagnostics only, behaviour unchanged) | UNVERIFIED on console; see section 10 |

### Overclock diagnostics (rc5; behaviour unchanged)
`LibnxClockBackend` now logs, to boot-ui.log and the diag file, `OC_INIT` (firmware, API used, result codes of `clkrstInitialize`, the CPU, GPU and
EMC session opens and `apmInitialize`), `OC_SET` for every set-rate call (requested Hz, the rate read before, the set result code, the
rate read straight after, `moved=0/1`), and `OC_CLOCKS` snapshots (CPU, GPU and EMC rate with their result codes, `apmGetPerformanceMode`
and `apmGetPerformanceConfiguration`) at boot, right after a profile change and 2, 10 and 30 s later. The EMC session is read-only. What is known about the APIs:
pcv `SetClockRate` exists up to firmware 7.0.1 and the pcv:imm service is gone from 8.0.0; clkrst sessions (`clkrstOpenSession`,
`SetClockRate` on the session) replace them from 8.0.0, which is what the backend uses from 8.0.0 on
([switchbrew PCV services](https://switchbrew.org/wiki/PCV)). Whether firmware 23.5.0 changed clkrst or pcv is **not documented in
anything the port could read** (unverified): the `OC_INIT` and `OC_SET` result codes on the console are the evidence. A profile
target at or below the rate the system already runs is ignored by design (never lowers a clock), so Mild on a handheld whose GPU
already runs at 460.8 MHz changes nothing; `OC_SET` shows `before_hz` for that reason.
