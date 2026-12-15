---
name: settings-system
description: "Design and implementation guide for the user-adjustable settings system: resolution scale, graphics quality, frame-rate cap and 60 fps options, schema versioning, validation, persistence, controller-first menu, per-setting cost notes. Use for 'settings', 'resolution option', 'fps cap', 'graphics preset', 'config file', 'settings menu', 'profile'."
---
# settings-system

Owner: `settings-ux-engineer`; renderer hooks from `gpu-renderer-engineer`; costs from `perf-engineer`. This is the project's headline feature (comparable ports expose resolution/graphics/fps controls: https://github.com/StevensND/nfsmw-nx, README; unverified detail).

## Design rules
- Settings are data: a versioned schema (`schema_version`), typed values, ranges, defaults, and a one-line description each. Store as a plain text file (TOML or JSON, per ADR) in the platform save/config location.
- Validate on load; clamp or reset invalid values, never crash on corrupt config; keep the last good file.
- Separate **display** (output resolution, docked/handheld), **render** (internal resolution scale, texture filtering, MSAA if feasible, shader options), and **timing** (fps cap, keep-60 option, vsync) groups.
- Every option declares: safe default, whether it needs restart, expected cost (estimate until measured by `switch-perf-profiling`).
- Per-title profiles and handheld/docked presets; a reset-to-defaults action.
- Frame-rate options must not change game simulation speed unless the ADR says how (game logic is tied to the original 60 Hz behaviour: unverified for NG Black; investigate before promising).

## Method
1. Check `docs/adr/` for the settings ADR and `docs/settings.md`; if absent, write the ADR first.
2. Implement schema, parser and validation as host-testable code with unit tests (valid, invalid, missing, future version).
3. Expose renderer options through a small interface; renderer applies changes at frame boundaries.
4. Menu: controller-first, readable handheld and docked, shows cost hints, confirms risky changes with a revert timer.

## Pitfalls
- Settings that need renderer recreation: define which apply live.
- Out-of-range resolution causing OOM on 3.2 GB budget.
- Saving settings into the same file as game saves.
- Localisation: keep strings in one table.

Links: `nv2a-to-vulkan`, `switch-perf-profiling`, `ngb-architecture`.
