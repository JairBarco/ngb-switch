# Switch platform layer (design)

Scope: everything between the recompiled game and Horizon OS except GPU and CPU/recompilation: input, audio, save data,
filesystem layout, display and applet lifecycle, memory limits, logging. Status: design; implemented as portable code + libnx backend, see [PLATFORM_CODE.md](PLATFORM_CODE.md) (never run on a console yet).
libnx API names below come from memory of libnx (https://github.com/switchbrew/libnx) and are **unverified** against the
header version that CI will pin; switch-platform-engineer must check them when the toolchain exists.
Layer ownership of these files (core, platform-switch, xbox-hw, game-ngb): [ADR 0048](../adr/0048-lex-project-layering-and-boundaries.md).
Related: [SETTINGS.md](SETTINGS.md), [ADR 0007](../adr/0007-settings-architecture.md).

Interface principle: the game side sees Xbox-style APIs (XInput-like pad state, DirectSound-like buffers, XAPI paths).
A thin `platform/` interface exposes only portable types so the host build can stub it; the Switch backend implements it.

## 1. Input: Switch controllers to Xbox pad
Source: libnx `hid` npad (player 1 plus handheld). Style bits: Full Key (Pro Controller), Joy-Con dual, Joy-Con left or
right alone, Handheld. Merge all styles for player 1 into one Xbox-style pad (original Xbox S/Duke pad has A, B, X, Y, black,
white, two triggers, two sticks, d-pad, start, back, stick clicks; see research on the XBE input path later).

| Xbox control | Switch control (layout xbox_position) | layout nintendo_label |
|---|---|---|
| A (bottom) | B | A |
| B (right) | A | B |
| X (left) | Y | X |
| Y (top) | X | Y |
| Left trigger | ZL, 0 or 255 (digital) | same |
| Right trigger | ZR, 0 or 255 | same |
| Black | L | same |
| White | R | same |
| Start | Plus | same |
| Back | Minus | same |
| Left/right stick click | L3 / R3 | same |
| D-pad | D-pad | same |
| Sticks | left / right stick | same |

(The black/white-to-L/R choice is a proposal; the original pad has these as analogue buttons. Confirm once the game's input
use is known; alternative is L and R as triggers and ZL/ZR as black/white. Open question.)
- **Layout option**: `[input] layout` swaps the four face buttons as above. Motivation: defjam-sw issue #2 asks for mapping by Xbox
  position ([issue](https://github.com/R-drg/defjam-sw/issues/2)); nfsmw-nx has `input_xbox_layout` in its TOML ([README](https://github.com/StevensND/nfsmw-nx)).
- **Single Joy-Con** (sideways): left Joy-Con alone: stick = left stick, SL/SR = L/R shoulders mapped to the triggers, face buttons are the d-pad.
  Supported as a reduced mapping; the game may need both sticks, so single Joy-Con is "best effort" (unverified feasibility).
- **Sticks**: normalise libnx s16 (+/-32767) to float; apply a radial dead zone `[input] deadzone_left/right`
  (default 0.15) with rescaling `(m - dz) / (1 - dz)` so output reaches 1.0 at full travel; then convert to the Xbox s16 range.
  Clamp magnitude to 1.0 (Switch sticks have octagonal gates).
- **Triggers**: ZL/ZR are digital; present 255 when pressed. Optional later: ramp over ~30 ms for analogue-feel games.
- **Rumble**: Xbox pads have two motors (low/high frequency). Map the game's left motor to the Joy-Con low-frequency band and the
  right motor to the high band via `HidVibrationValue`, scaled by `rumble_strength`. Rumble is stopped on pause, applet focus
  loss and exit. HD rumble handles are initialised only for connected pads. Handheld Joy-Cons rumble too.
- **Hot-plug**: poll style set each frame; when player 1 changes controller type, rebuild the mapping; if no pad is connected the game keeps the last neutral state and the overlay shows "connect a controller".
- **Overlay chord** (default Minus+R, decision ADR2-Q7; rebind with `[general] overlay_chord`) is consumed by the platform and
  never reaches the game while the whole chord is held; a partial chord passes through. L+R alone stays the game's Black+White
  (PLATFORM-Q1). A lone Joy-Con has no Minus+R pair; single-Joy-Con players need a custom chord (limitation).
- Touch (handheld) is used by the overlay only.

## 2. Audio output
- Output: audout or audren (libnx). Plan: start with `audout` (simple PCM queue) at 48 kHz stereo 16-bit with 3 buffers of 1024
  samples, the layout nfsmw-nx's SDK runs ([docs/audio-and-video.md](https://github.com/StevensND/nfsmw-nx/blob/main/docs/audio-and-video.md)); move to `audren`
  (hardware mixer, voices, effects, lower CPU) only if CPU profiling shows mixing hot. Decision deferred to perf-engineer; **unverified** which is cheaper for us.
- Mixing from DirectSound-style calls: the game creates sound buffers and voices (`IDirectSoundBuffer`-like: play, stop, set volume/pan/frequency, loop, 3D position). We implement a software mixer:
  per-voice resampling to 48 kHz (linear to start), volume and pan, loop points, ADPCM decode (Xbox ADPCM is IMA-like; verify format from the game later),
  summing to a float accumulator, clip to s16. Runs on its own thread at fixed-rate pump so the output queue never starves
  (nfsmw-nx needed a steady pump and a small queue of about 50 ms, per the audio doc linked above).
- Thread priority above the game's render thread but below input; core assignment decided with perf-engineer (3 cores available to applications; research says 0x7 core mask).
- Volume: master volume in the overlay is a later addition (not in schema v2). Mute on applet focus loss; resume without clicks via 5-10 ms fades.
- Music/streams: WMA/XMV style streams are decoded by a bundled decoder (licence to be chosen; FFmpeg LGPL is what nfsmw-nx uses; decision for recomp-engineer/legal-steward). Not designed here.

## 3. Save data and profile directories
Xbox saves live in `E:\UDATA\<TitleID>\<SaveID>\` and the game also uses `T:` (title data) and `Z:` (cache) partitions (XDK convention; mapping of exact IDs unverified, needs the XBE).
Decision (2026-12-15, review F21, standing policy): `T:` and `E:\TDATA\<title id>` map to the same save root, as `U:` and
`E:\UDATA\<title id>` already did; the title-id folder is spelled the same (upper-case hex) whichever way the game names it.
Mapping to the SD card, no cloud, no Switch save-data device for homebrew by default:

| Xbox path | Host path |
|---|---|
| `D:\` (game disc) | `<root>/game/` (user-supplied files) |
| `E:\UDATA\...` | `<root>/saves/UDATA/...` |
| `E:\TDATA\...` | `<root>/saves/TDATA/...` |
| `T:\` (title data; on the Xbox the same folder as `E:\TDATA\<title id>`) | `<root>/saves/TDATA/<title id>/` |
| `U:\` (same as `E:\UDATA\<title id>`) | `<root>/saves/UDATA/<title id>/` |
| `Z:\` | `<root>/cache/Z/` (disposable) |

- A path-translation layer lower-cases and normalises separators; the SD card is FAT32/exFAT and case-insensitive, no names over 255, none of `<>:"|?*`.
- Writes: write to temp, flush, rename. Keep one `.bak` of the previous version of each save file. Never write while the console is sleeping or the applet has lost the right to (see section 5).
- Switch's per-user save data (`fsdevMountSaveData`) is not used: an NRO launched through the homebrew menu has no save data of its own, and Switch cloud backup is excluded on purpose (no accounts, no network).
  Users back up by copying `saves/`. Save-transfer documentation like nfsmw-nx issue #24 is a docs task.
- Save files are user data: git-ignored, never committed.

## 4. Filesystem layout on the SD card
```
sdmc:/switch/ngb-switch/
  ngb-switch.nro
  ngb-switch.toml          settings (SETTINGS.md)
  game/                    user-supplied disc contents (copied by the user; never shipped)
  saves/UDATA, saves/TDATA persistent game data (T: = saves/TDATA/<title id>, U: = saves/UDATA/<title id>)
  cache/                   shader caches, Z: data; safe to delete
  logs/ngb-switch.log      and one previous log
```
Same shape as nfsmw-nx's `nfsmw.toml` beside the NRO and defjam-sw's installer layout (research). The root is derived from `argv[0]` (the NRO path) so a renamed folder works; fallback `sdmc:/switch/ngb-switch/`.
Preflight at boot: check the folders, check free space (warn under 100 MB), check `game/` exists and show an on-screen message instead of crashing. Nothing in `game/` is validated here (that is the loader's job).

## 5. Display and applet lifecycle
- Surfaces: docked 1920x1080, handheld 1280x720 (nfsmw-nx also resolves 1080p/720p this way; [README](https://github.com/StevensND/nfsmw-nx)). `settings::resolve()` gives internal render size per profile; the presenter scales to the surface.
- **Operation mode**: query at start (`appletGetOperationMode`), and subscribe to the applet hook (`appletHook` / operation-mode-changed message) to get dock/undock events. On event: re-resolve settings, ask the renderer to recreate the swapchain/render target at a frame boundary, update clock request (perf-engineer). Debounce 500 ms (docking sends several events, unverified).
- **Performance mode / clocks**: stock clocks; handheld GPU can request an official faster profile like nfsmw-nx does ([platform-notes](https://github.com/StevensND/nfsmw-nx/blob/main/docs/platform-notes.md)); handled by perf-engineer, not a setting yet.
- **Focus / suspend**: on focus lost or HOME press: pause game time, stop audio and rumble, stop presenting. On sleep: same, plus flush any pending save. On resume: restore and re-poll input. An exit request (`appletMainLoop` returns false) triggers flush and clean shutdown within the OS grace period (short; keep exit work under about a second).
- Frame pacing: vsync via the swapchain FIFO; `fps_mode = "30_present"` presents every second vsync (no CPU saving); `"30_2tick"` also forces the game's 2-tick mode (ADR 0004). Presentation limits from nfsmw-nx notes: three swapchain images, FIFO and IMMEDIATE only (Vulkan on NVK; deko3d option is renderer's call).
- Overlay and loading screens are drawn by the platform presenter so they work during blocking loads.

## 6. Memory
- Applications get about 3.2 GB; applet mode (Album launch) "does not provide enough memory" (sources: [mkda-nx](https://github.com/FOTLabs/mkda-nx), nfsmw-nx; research). The launch docs must say: start via a title (hold R when launching a game), not via Album.
- The original Xbox has 64 MB RAM; the guest address space is therefore small (ngbrecomp-nx uses a 128 MiB layout, per research). Reserve it at fixed addresses with commit-on-demand; Horizon caps total mapped size (nfsmw-nx hit error 2001-0103 when mirror views multiplied mappings and fixed it by lazily committing 4 MB chunks). We expect fewer mirrors than Xbox 360 but must check.
- Do not read free memory with `svcGetInfo(InfoType_UsedMemorySize)` in homebrew; it counts the entire heap (nfsmw-nx platform notes).
- Budget (initial proposal, unmeasured): guest 128 MB, mixer 8 MB, renderer/GPU decided by gpu-renderer-engineer within what remains, leaving at least 256 MB headroom.
- `svcSetProcessMemoryPermission` is refused on guest pages (nfsmw-nx): page-protection tricks must not rely on it.
- libnx provides one exception stack per process; SIGSEGV-style handling for MMIO needs to account for that (same source).
  The MMIO bus, decoder, fault core and slot pool are in `src/platform/mem/` ([GUEST_MEMORY_MMIO.md](GUEST_MEMORY_MMIO.md), ADR 0018); the Horizon entry point is not written yet.

## 7. Threads
Application cores: three (mask 0x7). Priority 0x3B is the only level that time-slices on a core (nfsmw-nx notes; unverified for our code). Assignment proposal: core 0 game thread, core 1 renderer submit, core 2 audio + input + presenter. perf-engineer owns the final layout.

## 8. Logging
- File `logs/ngb-switch.log`, rotated at start (keep the previous one as `.1`), line format `HH:MM:SS.mmm LEVEL tag: message`; levels error/warn/info/debug; default info.
- Written through a ring buffer flushed on a background thread and on exit/crash handler; never blocks the game thread. Optional mirror to nxlink/UDP `stdout` when a host is present.
- Logs the settings diagnostics (warnings/errors from `load_from_string`), resolved resolution, operation-mode events, and applet transitions.
- Must never log game data content or user save contents; only paths and sizes.

## 9. Host stub
Each section above has an interface; the host build gets stubs (keyboard/gamepad input, null audio, working-directory paths) so the
platform-independent parts (settings, path translation, mixer maths) are unit-testable on macOS/Linux. Only the settings library is written so far.

## 10. Open questions
| Question | Default | Founder decision |
|---|---|---|
| Black/white buttons on L/R or on triggers? | L/R | |
| audout vs audren for first implementation | audout | |
| Save root on SD only, or also the title's own save device? | SD only | |
