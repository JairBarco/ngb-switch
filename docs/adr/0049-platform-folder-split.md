# ADR 0049: Split `src/platform` into audio, diag, input and system

- Status: Proposed (2026-12-25); applied only after the RC13 queue drains and the founder says "stable"
- Date: 2026-12-25
- Deciders: founder (accepts); proposed by the Lex/UI lane
- Evidence: [LEX_AUDIT.md](../research/LEX_AUDIT.md) R10, [ADR 0048](0048-lex-project-layering-and-boundaries.md); a dry run (61 files moved, 131 rewritten) built and passed every host test.

## Context

`src/platform` holds 40+ flat files used by nine modules. ADR 0048 gives them different layers (lex-core, xbox-hw, platform-switch,
game-ngb), but the folder does not show which is which, and the include-direction check has to list them file by file.

## Decision

Four subfolders, `mem/` unchanged:

| Folder | Files (by name) |
|--------|-----------------|
| `audio/` | adpcm_xbox, audio_device_stats, audio_interp, audio_mixer, audio_pacer, audio_resample, audio_ring, audio_sink |
| `diag/` | crash_context, diag_log, diag_report, event_trace, json_writer, log_bundle, log_format, prof_hooks, prof_sampler, profiler, stall_watch |
| `input/` | input_map, input_pump, input_script, skip_intro, xbox_pad_bridge |
| `system/` | applet_state, atomic_save, env_edit, env_file, guest_rate, overclock, path_map, perf_config, quit_policy, renderer_guard, settings_bridge, spin, thread_cores |

Files move with `git mv` (history follows). The move is one mechanical commit produced by `r10-split.sh`, which can be re-run on
a fresh main: it rewrites includes to paths relative to the including file, rewrites path strings in Makefiles, CMake, CI
workflows, scripts and docs, adds the new folders to the non-recursive devkitPro `SOURCES` lists, and then builds and tests.
It stops if a file in `src/platform` is not in its map. No file content changes besides paths.

## Consequences

- The include-direction check sees edges that bare-name includes used to hide (3 on the dry run: `rt_boot` to the pad bridge, `main.cpp` to skip-intro). They are fixed by interfaces before the move: `platform/pad_source.hpp` (lex-core pad interface) and `platform/intro_skip.hpp` (schedule defined by the game layer in `src/switch/boot/game_ngb.cpp`).
- Layer rules in `scripts/check_include_direction.py` become folder-level where a folder is one layer, and stay per-file where it is not.
- Merge order: land it when no other open PR touches `src/platform`; every open PR that does needs a rebase (the script can be re-applied to a branch that was cut before the move).
- Not covered by the dry run: the devkitA64 NRO and the `tools/host-boot` build were checked by CI/host build only as far as the rewrite goes; run both before merging.

## Alternatives considered

- Forwarding headers at the old paths: no churn for open PRs, but it keeps two paths for every file and hides the layer again.
- Splitting by layer instead of by topic: several files serve two layers; topic folders keep each file in one place and let the layer table name exceptions.
