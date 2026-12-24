# ADR 0048: Lex Project: layering and boundaries

- Status: Proposed
- Date: 2026-12-24
- Deciders: founder (accepts); proposed by the Lex audit lane
- Evidence: [docs/research/LEX_AUDIT.md](../research/LEX_AUDIT.md)

## Context

The work here (static recompilation runtime, kernel shim, scheduler, device bus, NV2A to GPU backend, audio, settings,
overlay, packaging) should be reusable for other games. The repo keeps its name. The audit found the data coupling low
(no title addresses or hashes in code) but structure and policy mixed: a `platform` grab-bag used by 9 modules, a 3009-line
Switch entry, a 4270-line renderer, title policy in the runtime, 442 flat env names. `GpuBackend` (#404), `ISched`, `IVfs`,
`AudioSink` and `IPerfBackend` are the interfaces to copy.

Rule R1 (unchanged): game data stays local-only. Game bytes, lifted C, annotation sets, recipes, profiles, keys, XBE and
disc hashes, guest addresses and per-title tuning never enter the repo or the docs. This ADR describes categories only.

## Decision

Four layers. They are a target for directory ownership and include direction, adopted in steps (below), not a rename.

| Layer | Contents (today's location) | Must not know |
|-------|-----------------------------|---------------|
| **lex-core** (portable runtime) | `sched`, `kshim` core (kernel, objects, memory, VFS interfaces, wait contract), device bus and `StubDevice`/IRQ/MMIO (`devices` bus part, `platform/mem`), diag and trace (`diag_log`, `log_format`, `json_writer`, `sched/trace`), settings engine (parse, migrate, validate, registry), path map, atomic save, pure pacing and profiler logic | libnx, Vulkan, deko3d, any title, Xbox hardware register layouts |
| **lex-platform-switch** | `src/switch` (boot host, backends), libnx wrappers, NXVK and deko3d presenters (`present_vk`, `gfx_dk`, `present`), audout sink, overlay host (session, compositor glue), perf and overclock backends, build scripts for devkitPro | Xbox semantics, title data |
| **lex-xbox-hw** | NV2A (`devices/nv2a`, `pgraph`, `gfx` renderer logic, `GpuBackend`), APU (`apu*`, ADPCM, mixer), pusher, Xbox kernel exports and structures (`kshim` export tables), AC97, USB/XID | Switch APIs, a specific title |
| **game-ngb** | annotation set (local), hooks and data names, hot hooks and movie kernels, game-speed and intro-skip policy, scene classes, presets and `default_settings` game section, menu content and strings, packaging profile (title name, icon, templates, known-hash table, checklist), tests with title text | nothing below it may include it |

Existing top-level dirs map onto layers; `src/platform` is split by file: portable files to core, Switch policy files
(perf, overclock, applet, quit) to platform-switch, audio DSP to xbox-hw, title policy to game-ngb.

### Dependency rules (enforced by include-direction check, audit R01)

1. `game-ngb` may depend on every layer; no layer depends on `game-ngb`. Title facts reach the runtime through registered
   interfaces (`IGamePolicy`, annotation-set names read at run time), never through includes or constants.
2. `lex-platform-switch` depends on `lex-core` and `lex-xbox-hw` interfaces; it is the only layer that includes libnx,
   NXVK, deko3d headers.
3. `lex-xbox-hw` depends on `lex-core` only. It talks to GPU, audio and presentation through interfaces it owns
   (`GpuBackend`, `AudioSink`, `IPresenter`), implemented in platform-switch (or a host backend for tests).
4. `lex-core` depends on nothing in this repo outside itself and the C++ standard library.
5. No upward includes, no cycles, no new global state shared across layers; a dependency that points the wrong way becomes
   an interface in the lower layer, implemented in the upper.
6. Config: each layer reads configuration through one `Config` interface in lex-core; new env names carry a layer prefix
   and are listed in the flag registry (audit R04). Existing `NGB_*` names keep working.
7. Game data stays local-only (R1). The no-game-data guard runs on every layer.

### What moves where (target)

- `platform`: portable files to core; `perf_config`, `overclock`, `applet_state`, `quit_policy`, `thread_cores` to platform-switch;
  `audio_*`, `adpcm_xbox` to xbox-hw; `skip_intro`, scene classes in `profiler.hpp` to game-ngb behind interfaces.
- `recomp_rt`: loader and fibers to core; hook/kernel host (`ngb_mv.hpp` contract, G2 diff) to core as `IHookHost`;
  movie kernels, hot hooks, `game_speed` to game-ngb.
- `pgraph`/`gfx`: stays xbox-hw; the overlay and presenter dependency is inverted (interfaces); `settings` is passed as a
  plain parameter struct.
- `switch/boot/main.cpp`: split into generic boot stages (platform-switch) and a title boot profile (game-ngb).
- `settings`: engine to core, schema keys and presets contributed by a registry from game-ngb.
- `tools/ngbtool`: generic stages (fetch, lift driver, zpack, package, verify) vs a game profile (names, hashes table,
  templates, icon). The profile stays local or in a separate data file; no game data in repo.
- Name: namespace `ngb::` and `NGB_` stay as the compatible surface; `lex::` aliases are added for new code, last.

## Staged extraction order

Starts only AFTER RC13 ships and the founder says "stable". No big refactor of hot paths before then. Until then only
the NOW items (docs, scripts, CI, tool profile data) from the audit backlog are allowed. One step per PR set, each behind
an identity gate (sync pusher, frames + WAV identical; `ctest`; TSan where noted; perf A/B for hot paths). A step is
merged only when its gate passes; anything that cannot be proven identical waits. Hot-path steps go one at a time.

| Step | Change | Risk | Gate |
|------|--------|------|------|
| 0 | This ADR + audit; include-direction check in CI with a baseline of today's edges (R01); flag registry (R04) | low | doc + check self-test |
| 1 | Tool-side profile: title name, hashes table, templates, icon, annotation-set name as data (R05, R06) | low | ctest + package verify dry run |
| 2 | C++ title strings to `game_profile.hpp` (R07); `RamView` move (R08); settings-to-gfx plain struct (R09) | low | ID + ctest |
| 3 | Split `platform` by folder only, headers forwarded, no code change (R10) | low-med | ID + ctest + build of all targets |
| 4 | `Config` reader for env flags, same names and defaults, one module per PR, non-hot modules first (R14) | med | ID + ctest |
| 5 | Settings registry and menu data (R13, R15); presets into game-ngb | med | settings tests, golden images, ID |
| 6 | Inversions: `pgraph` to overlay and presenter via interfaces (R16); scene classes behind `ISceneClassifier` (R11) | med | ID + perf A/B |
| 7 | `IGamePolicy`: game speed, intro skip, movie kernels, hot hooks register from game-ngb (R25) | med | ID + G2 diff + A/B |
| 8 | `rt_boot` and `switch/boot/main` stage split (R18, R17) | med / high | ID + console smoke; R17 waits for console proof |
| 9 | Kernel and shim facades (R19) | med | ctest + ID + TSan |
| 10 | `GpuBackend` facets (R22), after deko3d lands | med | ID + ctest |
| 11 | HOT, one at a time: scheduler (R20), Nv2a (R21), VkNvRenderer (R23), APU (R24) | high | ID + A/B + TSan each; WAV identity for APU |
| 12 | Directory move to layer folders, `lex::` aliases; optional second game as the proof | low (mechanical) | ID + full CI |

## Consequences

Good: a second title adds a game-ngb-like layer and a profile, not forks; hot paths are touched last and one by one;
rules are checkable by a script. Bad: many small PRs; a transition period with forwarding headers and two names.
Not decided here: separate repos or one; the Lex name stays internal, the repo is not renamed. Open: whether `lex-xbox-hw`
is split further for non-Xbox targets (not needed for the next port).
