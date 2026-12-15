# ADR 0007: Settings architecture

Status: **Accepted** 2026-12-15 (founder, chat). Owner: settings-ux-engineer / switch-platform-engineer.

## Context
The port must let users change resolution, graphics and frame rate, with different values docked and handheld. Reference
ports differ ([research](../architecture/SETTINGS.md#2-reference-ports)): nfsmw-nx uses a commented `nfsmw.toml` plus an
overlay debug menu and picks 720p/1080p automatically ([README](https://github.com/StevensND/nfsmw-nx)); defjam-sw uses a
KEY=VALUE env file and has no in-game menu ([repo](https://github.com/R-drg/defjam-sw)); ngbrecomp has an in-game
RECOMP SETTINGS menu and the Switch fork stores `recomp-settings.ini` ([fork](https://github.com/aniikiki/ngbrecomp-nx)).
Settings must be testable without a Switch or game data.

## Decision
1. **Portable library** `src/settings/` (C++17, no platform or game includes) owns schema, defaults, validation, TOML
   load/save, migration and mode resolution. Platform code and the renderer only consume `ResolvedGraphics`.
2. **File: `ngb-switch.toml`** next to the NRO (see PLATFORM_LAYER.md for paths), TOML, every key commented, with
   `config_version`. The game never needs the file to exist.
3. **Two profiles, `[docked]` and `[handheld]`**, selected by the console operation mode; `general.profile_select`
   can force one. Input and general options are global.
4. **Tolerant loading**: a bad value falls back to its default (or is clamped) with a warning; a syntax error yields all
   defaults plus an error; a newer `config_version` is read best-effort and flagged so the app does not overwrite it;
   older versions are upgraded by a chain of in-memory migrations. Saving always writes the current version, via temp
   file + rename.
5. **Own minimal TOML-subset parser** (`toml_lite`, about 150 lines, original code) rather than a vendored library: the
   schema is flat scalars only, which keeps the dependency count at zero and the build trivial on devkitPro. If we ever
   need arrays/inline tables we will vendor toml++ (MIT) and record it in ATTRIBUTION.md.
6. **Overlay menu is drawn by our own presenter**, not injected into game menus (the game binary is not available yet);
   it edits a working copy of `Settings`, applies live where the renderer supports it, and calls `save_to_file`.
   Behaviour: SETTINGS.md section 6.

## Consequences
- Settings behaviour is unit-tested on macOS/Linux (`make -C src/settings test`).
- The file is rewritten in full on save, so user comments outside the generated ones are lost (nfsmw-nx rewrites only
  non-default keys; we prefer a complete, self-documenting file). Revisit if users object.
- `fps_cap = 30` is a presentation cap only: game logic is tied to 60 Hz in the reference game (per the feasibility
  research, unverified for our build). A true 30 Hz logic mode is out of scope.
  **Amended 2026-12-15 (review F11):** superseded by ADR 0004, which makes the game's own 2-tick mode the 30 fps MVP and
  rejects a present-only cap as a performance lever. Settings v3 replaces `fps_cap` with `fps_mode` = "60" |
  "30_present" | "30_2tick"; v2 files migrate `fps_cap = 30` to "30_present" (unchanged behaviour), and the file and
  the menu say that "30_present" does not reduce CPU load.
- Renderer options (anisotropic, shadow quality, bloom, post) are requests; the renderer may clamp them and must report
  what it applied so the overlay can show it.
- Defaults are guesses until measured on hardware; they are recorded in SETTINGS.md section 5.

## Alternatives considered
- INI / KEY=VALUE (defjam-sw): no sections, so per-mode profiles are awkward.
- JSON: no comments.
- Vendored toml++: full TOML, but large header and slow compile for features we do not use.
