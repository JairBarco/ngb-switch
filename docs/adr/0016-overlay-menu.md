# ADR 0016: Overlay menu architecture

- Status: Accepted (2026-12-15, standing policy)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by settings-ux-engineer

## Context
SETTINGS.md section 6 designs an nfsmw-nx-style in-game overlay ([repo](https://github.com/StevensND/nfsmw-nx), read only) but nothing
was built. Constraints: it must run on the console on top of a finished frame, in menus, videos and loading screens, without going
through the game renderer; it must be testable on a Mac or Linux CI without a GPU; the schema in `src/settings` is fixed for this
task; no third-party font or code may enter the repository (ADR 0008, AGENTS.md); the platform input layer already reserves the
chord L+R+Right (amended 2026-12-15, review F10: the chord is now Minus+R per decision ADR2-Q7 and configurable with
`[general] overlay_chord`).

## Options considered
1. **Dear ImGui (MIT).** Fast to build, but pulls a large third-party dependency and font data (needs an ATTRIBUTION entry and a
   backend per renderer), immediate-mode state makes the confirmation/revert and change tracking logic harder to unit test, and
   goldens would depend on the library version.
2. **Draw through the game's renderer.** Simple on paper, but fails in menus/videos where the game does not draw, and ties the UI
   to the recompiled engine.
3. **Own retained-mode model plus a tiny draw-list, replayed by a backend.** More code, but fully testable headlessly, no
   dependencies, deterministic golden images.

## Decision
Option 3. `src/overlay` holds a retained-mode `Menu` (pages, items, focus, three settings copies: saved, working, applied; per-row apply
policy; keep-or-revert timer; accessibility flags), a view that emits a `DrawList` of rectangles and text, an embedded 8x16 bitmap
font we authored (ASCII plus Spanish), English and Spanish tables in one X-macro list, a `PerfOverlay` fed by the `src/gfx`
frame-statistics interface, and an `OverlayController` that handles the platform chord, hold-to-repeat and input blocking.
A software rasteriser and our own PNG codec render draw lists to images for golden-image tests and for `tools/ngb-menu-preview`
(sample images in `docs/img/overlay`). The Switch presenter replays the same draw list; that backend is future work.

Details that matter:
- The three copies keep "apply now" and "restart needed" honest: green rows copy to `applied` and call a hook, yellow rows wait.
- Risky changes (resolution preset, frame-rate mode, vsync, custom scale above 1080 lines) on the profile in use open a modal
  dialog that reverts everything after 10 s without an answer (SETTINGS.md section 6).
- Frame-rate mode has three choices (60, 30 display cap, 30 2-tick, per ADR 0004). The 2-tick choice and the accessibility flags
  are session-only (`Extras`) until the schema grows fields; nothing is added to the schema here.
  **Amended 2026-12-15 (review F10/F11):** settings v3 adds `fps_mode`, `overlay_large_text`, `overlay_high_contrast` and
  `overlay_chord`; `Extras` is removed and the menu edits the schema directly. The 30 fps present cap is labelled
  "30 (no CPU saving)" so it is not offered as a CPU-saving mode (ADR 0004).
- Draw list = rects and text only, no clipping commands; the view emits only what fits. Keeps every backend trivial.
- Goldens compare decoded pixels, not file bytes, so an encoder change does not invalidate them.

## Consequences
- Good: no dependencies; 72 host test cases (1359 checks) under ASan/UBSan; reviewable images committed; the same code can later drive
  a Vulkan or software presenter.
- Good: the font and PNG codec are ours, so there is nothing to attribute.
- Bad: more code to maintain than a UI library; a bitmap font has no scripts beyond ASCII and Spanish accents; text readability at
  handheld size is unmeasured.
- Follow-ups: Switch backend (font atlas quads), touch coordinate transform, renderer `Capabilities`, schema fields
  (`fps_mode`, `overlay_large_text`, `overlay_high_contrast`, optional `overlay_chord`), native review of the Spanish strings.
- Open questions are listed in docs/architecture/OVERLAY_MENU.md section 12.
