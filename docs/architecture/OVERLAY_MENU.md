# Overlay menu

Implementation: `src/overlay/` (portable C++17), tests: `tests/overlay/` (`make -C src/overlay test`), review images:
[docs/img/overlay](../img/overlay/index.md), preview tool: `tools/ngb-menu-preview` (`make -C src/overlay preview`).
Decision record: [ADR 0016](../adr/0016-overlay-menu.md). Design source: [SETTINGS.md](SETTINGS.md) section 6.
Status: library, software rasteriser and tests exist and pass on the host. The Switch presenter ([PRESENTER.md](PRESENTER.md),
ADR 0024) replays the draw list in the hello NRO; console unconfirmed. Every number in the images is synthetic.

## 1. What it is
The in-game settings menu in the style of nfsmw-nx's overlay ([repo](https://github.com/StevensND/nfsmw-nx), read, not run):
opened with a pad chord, resolution scale, filtering, shadows, bloom, widescreen, frame-rate mode, vsync, controller layout,
language, a performance overlay with frame-time graph and CPU/GPU milliseconds, separate docked and handheld profiles, a flag on
every row telling when a change takes effect, reset to defaults, save. Risky changes ask "keep this setting?" and revert on
their own after 10 s so nobody is locked out by a black screen.

It is split so that nothing in it depends on the console, the renderer or the game:

| File | Role |
|---|---|
| `font.*` | 8x16 bitmap font, authored here (section 5) |
| `drawlist.*` | renderer-agnostic output: filled rectangles and text, painter's order |
| `loc.*` | English and Spanish tables (one X-macro list, both languages side by side) |
| `menu.*` | retained-mode model: pages, items, focus, editing, change tracking, apply policy, confirmation timer |
| `menu_view.*` | layout and drawing into a draw list, touch hit-testing, themes |
| `perf_overlay.*` | frame-time graph, CPU/GPU meters, percentiles; fed by `src/gfx` stats |
| `overlay.*` | glue: chord, pad to events with hold-to-repeat, input blocking |
| `raster.*`, `png.*` | software rasteriser and our own PNG codec (tests and preview only) |
| `scenes.*` | the demo scenes shared by the goldens and the preview tool |

Dependencies: `src/settings` (schema, `resolve()`), `src/platform/input_map.hpp` (`SwBtn`, `kOverlayChord`, `overlay_chord_mask`,
`strip_overlay_chord`), `src/gfx/frame_stats.hpp` and `frame_pacer.hpp` (read only, not modified).

## 2. Pages and items
Six pages, switched with ZL / ZR (or touch). `[P]` marks a per-profile field (docked and handheld hold separate values).

| Page | Rows |
|---|---|
| Graphics | Editing profile (selector, Y), Resolution `[P]` (auto, 480p, 720p, 1080p, custom scale), Resolution scale `[P]` (0.50-4.50 step 0.25, greyed unless custom), Anisotropic filtering `[P]` (1-16x), Shadows `[P]`, Bloom `[P]`, Post-processing `[P]`, Widescreen 16:9 `[P]` |
| Performance | Editing profile, Frame-rate mode `[P]` (60 / 30 present cap, labelled "no CPU saving" / 30 2-tick), V-Sync `[P]`, Performance overlay |
| Input | Controller layout, left and right stick dead zone (0-90 % step 5), Rumble strength (0-100 step 10) |
| General | Language, Profile in use (auto, handheld, docked), Large text, High contrast |
| Info | Console mode, render and output resolution (from `resolve()`), changes waiting for restart, unsaved changes, config error, warnings from loading |
| Save | Save to file, [Overwrite file from newer version, only when `newer_than_supported`], Apply pending changes, Discard unsaved changes, Reset last edited page, Reset everything |

Limits and steps come from the schema in SETTINGS.md section 3 (`meta_of()` in `menu.cpp` repeats them as constants; a unit test
writes edited values through `to_toml` and loads them again, so an out-of-range edit would show up as a warning). Values that are
off-grid because the file was hand-edited snap to the next grid point on the first step.

### Frame-rate mode
The menu edits the schema's per-profile `fps_mode` (settings v3, 2026-12-15), matching ADR 0004 and `gfx::RateMode`:
`60 fps` = `fps_mode = "60"` = `Fps60`; `30 (no CPU saving)` = `"30_present"` = `PresentCap30`; `30 fps (2-tick)` =
`"30_2tick"` = `FullSpeed30`. The present cap is labelled so it is never mistaken for a CPU-saving mode: the game still runs
60 ticks per second and ADR 0004 rejects it as a performance lever. The 2-tick choice is skipped unless
`Capabilities::two_tick` is true (`TickModeController::supports_forced_two_tick()`).

### Apply policy (the colour flags)
Each row carries one marker, shown as a coloured character so colour is not the only cue:

| Marker | Colour | Meaning | Rows (defaults) |
|---|---|---|---|
| `+` | green | applies now | resolution, scale, fps mode, vsync, bloom, post-processing, perf overlay, layout, dead zones, rumble, profile in use |
| `!` | yellow | needs a scene change or restart | anisotropic, shadows, widescreen, language (the game's text; the overlay's own text switches at once) |
| `~` | yellow | the edited profile is not the one in use; takes effect when that mode becomes active | any per-profile row while editing the other profile |
| `-` | grey | read-only or unavailable | Info rows, scale when the preset is not "custom" |

`Capabilities::{shadows_live, aniso_live, widescreen_live}` let the renderer promote a row to green when it can really change it
live. Which rows the renderer can apply live is not decided yet (renderer work), so the defaults are the cautious ones.

### Three copies of the settings
`saved` (what is on disk), `working` (what the user is editing) and `applied` (what the game is using). An edit changes
`working`; if the row's policy is green (or `~`) it is copied to `applied` at once and `Hooks::apply(applied, extras)` runs.
Yellow rows stay different until the user chooses "Apply pending changes" (or the runtime restarts and loads the file).
`dirty()` = working differs from saved (rows show `*`, tabs show `*`); `pending_count()` = working differs from applied.
Save writes `working` through `Hooks::save` (the host passes `ngb::settings::save_to_file`, which already writes a temp file and
renames). If the loaded file came from a newer version the Save row refuses, as SETTINGS.md requires, and an explicit
"Overwrite" row appears.

### Confirmation with automatic revert
Changing resolution preset, frame-rate mode or vsync (when it applies live to the profile in use), or raising the custom scale above
1080 lines, opens a modal dialog: A keeps, B or 10 s without an answer reverts both `working` and `applied` to the state before
the change (`Hooks::apply` runs again), then the status line says "Reverted". The menu cannot be closed while the dialog is up.
Another risky edit during the dialog restarts the timer but keeps the first snapshot. Edits to the profile not in use never ask
(they cannot blank the screen). The 10 s timer is `Menu::confirm_ms`.

## 3. Input
The platform layer already reserves the chord and strips it from the game (`kOverlayChord` = Minus+R, decision ADR2-Q7; `[general]
overlay_chord` rebinds it and `OverlayController::chord_mask()` follows the applied settings; an invalid value falls back to the
default;
`strip_overlay_chord`). `OverlayController::update(dt_ms, PadFrame)`:

- chord rising edge opens or closes the menu (closing is refused during the confirmation dialog);
- while open, `OverlayOutput::block_game_input` is true, `game_buttons` is 0 and `want_pause` is true (the runtime pauses if the
  recompiled game exposes a pause hook, SETTINGS.md section 6);
- buttons held when the menu opens or closes are swallowed until released, so the Right of the chord does not step a row and
  the B that closes the menu does not reach the game as a fresh press;
- navigation: D-pad or left stick (threshold 16000 of 32767) move and change values with hold-to-repeat (400 ms, then every 90 ms),
  A select/toggle/cycle, B back/close, X reset the row to its default, Y switch the profile being edited, ZL/ZR change page. L and R are
  not used because they are part of the chord;
- touch: a tap on a tab changes page; a tap on a row focuses it, on the left/right half of a number or choice value steps it, elsewhere
  activates it. Only the press edge counts.

UI buttons are Switch labels; the face-button layout setting (`xbox_position` / `nintendo_label`) only changes the game's mapping.

## 4. Layout and themes
Pixel based, any surface size. Text scale is 2 from 600 px height (16x32 pixel cells, 80 characters across 1280 px), 1 below, +1 for
large text. The panel is centred (72 characters wide, full width in large text). A footer holds the colour legend (only when at
least six rows still fit), the key hints (wrapped at word boundaries) and a status line that shows the last action, else the
pending-changes banner, else "Unsaved changes". Rows scroll to keep focus visible. Tabs fall back to a `< Page 1/6 >` header when
they do not fit (large text, Spanish). Limitation: large text at 1280x720 leaves four rows visible and shortens long labels with `...`;
a two-line row layout would fix that if it proves a problem on hardware.

Themes: default (dark blue panel, blue focus bar) and high contrast (opaque black, white frame, yellow focus bar with black text,
saturated markers). Large text and high contrast are the schema's `[general] overlay_large_text` and `overlay_high_contrast` (settings v3), take
effect at once and are saved with the file.

## 5. The font
`font.cpp` is an original design: each glyph is 5 columns by 7 design rows (hex values, five bits per row), each design row drawn two
pixels tall inside an 8x16 cell, plus a reserved accent band. Accents are placed at pixel level (acute, diaeresis, tilde) and
inverted marks are vertical flips, so the Spanish set costs almost no data. Coverage: ASCII 0x20-0x7E, a e i o u with acute,
u with diaeresis, n with tilde, the upper-case forms, `¿` and `¡`. No third-party font, glyph table or font file was consulted or
copied; tests check that every code point used by any string has a glyph and that all glyph shapes are distinct. Missing code points
draw a box (and `has_glyph` reports false). Adding Japanese or other scripts is out of scope.

## 6. Draw list, rasteriser, PNG
`DrawList` has two command types, `Rect` (x, y, w, h, RGBA) and `Text` (x, y, integer scale, RGBA, UTF-8 string), in pixels of the
target surface. A Switch backend replays them on top of the finished frame (for example as quads from a font atlas built from
`glyph_rows()`), which is what SETTINGS.md section 6 asks for. The software backend (`raster.cpp`) uses integer maths only, so its
output is bit-identical on every host.

`png.cpp` is a small encoder and decoder written from the PNG and DEFLATE specifications (W3C PNG, RFC 1950, RFC 1951): the encoder
does adaptive row filtering and LZ77 with fixed Huffman codes; the decoder also reads stored and dynamic-Huffman streams, which two
binary fixtures made by a general zlib exercise (`tests/overlay/fixtures`). Typical output is 30 KB per 1280x720 scene.

### Golden images
`tests/overlay/golden/*.png` hold the 15 demo scenes (all under 70 KB; the guard `scripts/check-no-game-data.sh` accepts them). The
golden test decodes each file and compares pixels with a fresh render; on a difference it writes the actual image to
`src/overlay/build/golden-actual/`. `make -C src/overlay bless` rewrites them; do that only in a PR that explains the visual change.
The same scenes are committed under `docs/img/overlay/` for people to look at, and CI fails if they drift from what the tool renders.

## 7. Performance overlay
`PerfOverlay` shows FPS (mean of the last 30 frames), the last frame time, CPU and GPU milliseconds (mean of the last 30), P95 and P99 and
the over-budget counts from `gfx::FrameTimeHistory::stats()`, the pacer's late-frame counter and rate mode
(`FramePacer::late_frames()`, `rate_mode()`), a 120-sample bar graph (green up to 17.5 ms, yellow up to 34.5 ms, red above; guide lines at
16.7 and 33.3 ms) and two meters scaled to 33.3 ms. Feed it once per presented frame with `push(PerfSample{frame_ms, cpu_ms,
gpu_ms})` and `set_pacer(pacer)`; `gpu_ms` may be 0 if timestamp queries are not available. It is drawn when
`general.performance_overlay` is on, with or without the menu.

## 8. Localisation
`loc.cpp` has 90+ strings in English and Spanish in one table, so a missing translation does not compile. Tests check that no string
is empty, that `{0}` placeholders match across languages, that every code point has a glyph and that most strings really differ. The
language follows `general.language`; `auto` uses the language the caller passes (the runtime's system language), unknown codes fall back
to English. The list of choices is `Capabilities::languages` (default auto, en, es); the game's own language list needs the disc
(SETTINGS.md section 8, open). The Spanish text was written for this project and has not been reviewed by a native speaker (unverified).

## 9. Integration (not written yet)
1. Create one `OverlayController` with the loaded `Settings`, the current `OperationMode`, the system language; set `Hooks::apply` to push
   the applied settings into the renderer and runtime and `Hooks::save` to `save_to_file`; fill `Capabilities`.
2. Each frame on the presenter thread: build a `PadFrame` from the pad (the same `SwitchPadState` the input mapper reads), call
   `update`, feed the game `game_buttons` (and neutral sticks when `block_game_input`), push a `PerfSample`, call `draw`, replay the draw
   list over the finished frame.
3. On dock changes call `menu.set_console_mode`. Pass the loader's `Diagnostics` with `set_diagnostics`.
Open points: the Switch font-atlas backend, the touch coordinate transform (surface vs. 1280x720), and where `update` runs relative to the
game's pad read.

## 10. Tests (host, ASan + UBSan, `-Wall -Wextra -Wpedantic -Werror`)
`make -C src/overlay test`: 72 test cases, 1359 checks, 0 failures (font and draw list 11, localisation 6, PNG 8, menu model 26,
controller 11, performance overlay 6, golden images 4). Not covered: any console behaviour, the real renderer, real controllers, hand-feel
of the repeat timing.

## 11. What is unverified
- Everything on a console: frame cost of the overlay, readability of 8x16 text at 6.2 in handheld (the default scale 2 is a guess),
  touch coordinates, repeat timings.
- Which rows the renderer can apply live (defaults are the cautious ones).
- That the pause hook exists in the recompiled game; that 10 s is the right confirmation time.
- Spanish wording; the key hint line assumes the Switch face-button names.

## 12. Requests and open questions
Schema requests, all done in settings v3 (2026-12-15, review follow-up F10/F11): `[docked]`/`[handheld]` `fps_mode`;
`[general]` `overlay_large_text`, `overlay_high_contrast` and the optional `overlay_chord`. The menu's former session-only
`Extras` struct is gone.

Questions: do we want a "Info" row for build id and GPU driver; is the 10 s timeout acceptable for people with slower reaction; should
Save also be offered automatically when leaving the menu with unsaved changes; do we add a second overlay language later (the list is
data, `Capabilities::languages`).
