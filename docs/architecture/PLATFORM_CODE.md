# Platform layer: code map, tests and ngb-diag

Status: implemented as portable code plus a libnx backend; **the Switch side has compiled only against the libnx
headers, never run on a console**. Design lives in [PLATFORM_LAYER.md](PLATFORM_LAYER.md); decision record:
[ADR 0012](../adr/0012-platform-layer-code.md). Owner: switch-platform-engineer.

## 1. Layout

| Path | What | Built by |
|---|---|---|
| `src/platform/` | portable logic, C++17, no platform headers (namespace `ngb::platform`) | CMake (host) and `./Makefile` (ngb-diag) |
| `src/switch/backend/` | libnx glue: npad/rumble, applet hooks, audout | `./Makefile` only |
| `src/switch/diag/` | the **ngb-diag** console app | `./Makefile` (`APP=ngb-diag`) |
| `src/switch/main.cpp` | the original hello-world NRO, untouched | `./Makefile` (`APP=ngb-switch`) |
| `tests/platform/` | host tests, one binary per area (`platform_<area>_test`) | CMake / CTest |

`make` (as run by the CI job `switch-nro`) now builds **both** `ngb-switch.nro` and `ngb-diag.nro`; the workflow
uploads both artifacts. `scripts/check-diag-readonly.sh` (CTest `diag_readonly`) fails if ngb-diag ever calls a clock or
performance setter.

## 2. Input (`input_map.*`, `backend/pad_backend.*`)

`map_pad(SwitchPadState, InputConfig) -> XboxPad`. Switch bits (`SwBtn`) equal libnx `HidNpadButton` bits, and
`pad_backend.cpp` `static_assert`s that against the real header, so a libnx change breaks the build instead of the
mapping. `XboxPad` has the original-Xbox shape: `buttons` (d-pad, start, back, thumbs), `analog[8]` (A B X Y black white
LT RT, 0 or 255) and four s16 stick axes. The bit values come from the nxdk headers
(<https://github.com/XboxDev/nxdk>, `lib/xid`; recalled from memory, **unverified** until checked against the XDK the
game used).

- Face buttons: `layout = xbox_position` (default) swaps A/B and X/Y so physical position matches the Xbox pad;
  `nintendo_label` keeps the labels. Since settings v6 the Full pad styles use a table mapping (`InputConfig::use_map`, built by `input_config_from` from the layout preset or the validated `[controls]` table, [ADR 0029](../adr/0029-controls-layouts-and-quality-presets.md)); the legacy layout fields remain for tests and ngb-diag.
- Black/white: on L/R (default, decision PLATFORM-Q1 in [DECISIONS_LOG](../DECISIONS_LOG.md)); `ShoulderMode` also
  supports black/white on ZL/ZR with L/R as triggers. Not in the TOML schema yet; the code is ready if the founder flips it.
- Sticks: radial deadzone, rescale `(m-dz)/(outer-dz)`, optional exponent curve, magnitude clamp 1.0, symmetric
  +/-32767 output. Parameters are clamped, so bad TOML values cannot produce NaN.
- Triggers: digital 0/255; `TriggerRamp` gives an optional ramp (default off).
- Rumble: `map_rumble(left_motor, right_motor, strength%)` -> `RumbleValue` shaped like libnx `HidVibrationValue`
  (left motor -> low band, right motor -> high band). 160/320 Hz band centres are placeholders to be tuned on hardware.
- Single Joy-Con: reduced best-effort mapping documented in code (left alone: d-pad buttons are the face buttons, SL/SR
  the triggers, Minus is Start). Rotation as reported by HID in sideways grip is **unverified**.
- Overlay chord (default Minus+R, `kOverlayChord`; configurable through `overlay_chord_mask` and `settings_bridge.hpp`'s
  `overlay_chord_from`) is stripped (`strip_overlay_chord`); `StyleTracker` reports hot-plug style changes.
- `settings_bridge.hpp` converts the `[input]` section of the settings library.

## 3. Audio (`audio_*`, `adpcm_xbox.*`, `backend/audout_sink.*`)

Chain used by the game (ADR 0027): APU voice processor (`src/devices/apu.cpp`, guest thread) -> `ApuVoiceTap` records
-> lock-free SPSC ring -> audio thread (`ApuAudio`, `src/devices/apu_audio.*`) -> `ApuMixer` (fetch, PCM/ADPCM decode,
pitch, millibel volumes, mixbins to stereo; `src/devices/apu_mixer.*`) -> `AudioSink` (`audio_sink.*`): `RingSink` ->
`AudioRing` -> `AudioPacer` (jitter buffer, concealment, drift; ADR 0039) -> `AudoutSink` on Switch (4 x 512 frames at
48 kHz stereo s16; decision PLATFORM-Q2: audout), AudioQueue on
the macOS harness (`tools/host-boot/coreaudio_sink.*`, `--audio-out`), `WavSink`/`NullSink` for tests and local
recordings (`--audio-wav`, `--audio-timeline`, kept under `~/ngb-local`). The audio thread runs on the presenter's core
at priority 0x2B (`audio_core`, AUD-3). GP/EP DSP effects are bypassed (AUD-1, AUD-4).

The DirectSound-style `Mixer` below predates the VP path and has no caller in the game today (kept for an HLE route and
its tests): `Mixer` -> `AudioPump` -> `AudioRing`.

- `AudioRing`: SPSC lock-free stereo ring. Underrun: the reader gets silence and `underrun_frames/events` count it.
  Overrun: the newest frames are dropped and counted. Tested with a producer and a consumer thread (and under TSan).
- `LinearResampler`: 32.32 fixed-point phase, output independent of how input is chunked (tested with chunk sizes
  1..999), exact at integer positions, handles stereo and changing ratios.
- `Mixer`: DirectSound-style buffer model: `create` (PCM16 or Xbox ADPCM, decoded at creation), `play(loop)`, `stop`,
  `set_position`, `set_loop_region`, `set_volume` and `set_pan` in hundredths of a dB (DSBVOLUME_MIN = -10000),
  `set_frequency` (clamped 100..200000 Hz), play cursor in `status`. Sums to float, clips to s16, a `GainRamp` (8 ms) gates
  pause/resume without clicks. DirectSound units per Microsoft's public docs
  (<https://learn.microsoft.com/en-us/previous-versions/windows/desktop/ee418073(v=vs.85)>); that Xbox DirectSound uses
  the same units is **unverified**. Not thread safe by itself: the backend serialises with one mutex.
- `AudioPump`: tops the ring up to about 50 ms (2400 frames) from the audio thread.
- Xbox ADPCM (`adpcm_xbox.*`): implemented from public documentation: IMA step/index tables and algorithm
  (IMA Digital Audio Focus and Technical Working Groups recommended practices, as summarised at
  <https://wiki.multimedia.cx/index.php/IMA_ADPCM>), Microsoft IMA block layout
  (<https://wiki.multimedia.cx/index.php/Microsoft_IMA_ADPCM>), Xbox specifics from
  <https://xboxdevwiki.net/Xbox_ADPCM>: tag 0x0069, 36-byte mono / 72-byte stereo blocks, 64 nibbles per channel per
  block, **65 output samples per channel per block** (header predictor + 64). Tests encode synthetic audio with an
  encoder written in the test file; the decoder reproduces the encoder's reconstruction bit for bit (mono and stereo),
  and hand-computed steps check the algorithm independently. **Unverified**: the stereo group interleave against a real
  Xbox stream (the wiki's stereo table is marked FIXME). No code was copied from any project.

## 4. Save data and filesystem (`path_map.*`, `atomic_save.*`)

`map_xbox_path(roots, path)` accepts `D:\x`, `d:/x`, `\??\D:\x`, `\Device\CdRom0\x`, `\Device\Harddisk0\PartitionN\x`
and maps:

| Drive | Host (under `<root>`) | Writable |
|---|---|---|
| `D:` | `game/` | no |
| `E:` | the root (`saves/`), `saves/UDATA/...` and `saves/TDATA/...` only; any other `E:` folder is `NotMapped` | yes |
| `T:` | `saves/TDATA/<title id>/` (same folder as `E:\TDATA\<title id>`; `NotMapped` without a valid title id) | yes |
| `U:` | `saves/UDATA/<title_id>/` (title id config, `00000000` until the XBE is read) | yes |
| `Z:` `X:` `Y:` `C:` | `cache/Z|X|Y|C/` (disposable) | yes |
| `\Device\Harddisk0\Partition0` | `cache/partition0.img` (the bare device only; nothing below it) | yes |

Anything else is rejected, never guessed. The drive meanings and the Partition1..5 = E/C/X/Y/Z numbering (1 = E, 2 = C, 3/4/5 = X/Y/Z; open
question K4, ADR 0023) follow public xboxdevwiki conventions ([Hard Drive](https://xboxdevwiki.net/Hard_Drive)) and are **unverified** for this game. Sanitising: both separators, `.` and empty parts dropped, `..`
resolved lexically but **rejected if it would climb above the drive root**, reject control characters and `<>:"|?*`, trailing
dot/space, reserved device names, invalid UTF-8 (overlongs included), components over 255 bytes, host paths over 768.
A 5000-case structured fuzz asserts that every accepted path stays under `<root>/` and contains no `..`.
`root_from_argv0` derives the root from the NRO path (a folder with spaces works) with the documented fallback.

Case-insensitivity: the SD card is case-insensitive but case-preserving; hosts and user-copied `game/` trees may not be.
`resolve_case` walks components through an `IDirLister`: exact spelling wins, otherwise the case-insensitive match, and
several variants set `ambiguous` (log it). Missing tails keep the requested spelling so creating files works.

Atomic saves (`save_atomic`): write `<f>.tmp`, flush+sync, read back and compare, delete old `.bak`, rename `<f>` to
`<f>.bak`, rename `.tmp` to `<f>`. It never relies on rename-over-existing (the SD devoptab may refuse; the test fake
refuses it too). `recover_save` at boot restores a consistent state from any crash point; a test cuts power after every
operation (first save and overwrite) and checks the file is always the old or the new content, never torn. `PosixFileOps`
runs on host and on libnx's newlib (`sdmc:`); its real-disk test uses a temp directory.

## 5. Applet and operation mode (`applet_state.*`, `backend/applet_backend.*`)

`AppletMachine` is a pure state machine: `Running`, `Paused` (library applet over us), `Suspended` (HOME or sleep:
libnx reports both as `AppletFocusState_Background`, they cannot be told apart), `Exiting`. Events in, `Actions` out
(`PauseGame`, `MuteAudio`, `StopRumble`, `StopPresenting`, `FlushSaves`, `RepollInput`, `ResolveSettings(mode)`,
`RecreateSwapchain`, `BeginShutdown`, ...). Operation-mode changes are debounced 500 ms (restarted by each event; flapping back to the applied mode is a no-op);
a change that arrives while away is applied on resume without waiting. After exit everything is ignored. The backend maps
`appletHook` types `OnOperationMode`, `OnFocusState`, `OnResume`, `OnExitRequest` onto events. libnx's default focus
handling blocks the process inside `appletMainLoop()` while HOME is open, so hook timing around that is **unverified on
hardware**.

## 6. ngb-diag

`ngb-diag.nro`: copy to `sdmc:/switch/ngb-diag/` (or anywhere under `/switch/`) and start it from the Homebrew Menu in
**application mode** (hold R while launching a game, not via Album). It reads everything below, prints it, logs to
`<its folder>/logs/diag.log`, and writes `<its folder>/diag.json` (rewritten at checkpoints, atomically, so a crash in the
executable-memory test still leaves a file). Controls: `-` controller viewer, `A` rerun spin, `Y` 1 s test tone through our
mixer/ring/audout, `+` exit; viewer: `L+R+-` back, `L+R+Up` toggle face layout, `L+R+Down` toggle black/white, `L+R+A`/`+B`
rumble low/high motor, `L+R+Plus` exit. **Please send back `diag.json` and `logs/diag.log`.** They contain firmware and
hardware figures only: no serial number, console name, account, network or save data.

What is read, and the libnx calls (names checked against switchbrew/libnx headers, shallow clone fetched 2026-12-15; not run on a console):

| Item | Calls |
|---|---|
| Firmware | `setsysInitialize`, `setsysGetFirmwareVersion` (`display_version`), `hosversionGet` |
| Mode | `appletGetOperationMode`, `appletGetPerformanceMode`, `appletGetAppletType` |
| Clock rates (read only) | 8.0.0+: `clkrstInitialize`, `clkrstOpenSession(PcvModuleId_CpuBus/GPU/EMC, 3)`, `clkrstGetClockRate`, `clkrstCloseSession`; older: `pcvInitialize`, `pcvGetClockRate`. No setter is called anywhere (script-enforced). |
| Cores, priorities | `svcGetInfo(InfoType_CoreMask)`, `InfoType_PriorityMask`, `svcGetThreadPriority(CUR_THREAD_HANDLE)`, `armGetSystemTickFreq` |
| Memory | `svcGetInfo`: `TotalMemorySize`, `UsedMemorySize` (counts the whole heap in homebrew: not "free"), `TotalNonSystemMemorySize`, `UsedNonSystemMemorySize`, `SystemResourceSizeTotal`, `Heap/Alias/Aslr/StackRegionSize` |
| Executable memory | see section 7 |
| CPU spin | `spin_workload(50M)` x3 timed with `armGetSystemTick`; best and median Miter/s (a dependent xorshift/multiply chain; a relative figure, only comparable between runs of the same build) |
| Controller | `padConfigureInput`, `padInitializeDefault`, `padUpdate`, `padGetButtons`, `padGetStickPos`, `padGetStyleSet`; rumble: `hidInitializeVibrationDevices`, `hidSendVibrationValue` |

## 7. Executable memory (answer path for the open question in RECOMP_PIPELINE.md section 1.4)

libnx's `jitCreate` (source `nx/source/kernel/jit.c`) picks a mechanism from the syscalls **the homebrew loader hinted**:
`JitType_CodeMemory` if SVC 0x4B (`svcCreateCodeMemory`) and 0x4C (`svcControlCodeMemory`) are hinted (5.0.0+ needs a
kernel patch because the call is refused on the owner process otherwise), else `JitType_SetProcessMemoryPermission`
if 0x73, 0x77, 0x78 are hinted and the own-process handle is valid, else it returns `LibnxError_JitUnavailable`.
ngb-diag therefore records: `envIsSyscallHinted` for 0x4B 0x4C 0x73 0x77 0x78; `envGetOwnProcessHandle`; the rc of `jitCreate`,
`jitTransitionToWritable`, `jitTransitionToExecutable`; whether the RW and RX aliases differ; and then **runs two
instructions we wrote** (`mov x0,#0x2a; ret`) from the executable mapping, comparing the result with 0x2a. diag.json is
written to disk just before that call. This answers "is it possible, by which mechanism, under which launch mode". It does
not change the project rule: recompiled code stays ahead-of-time; runtime code generation is only a fallback for unknown
indirect-call targets (RECOMP_PIPELINE.md). nfsmw-nx's finding that `svcSetProcessMemoryPermission` is refused on guest
pages (PLATFORM_LAYER.md section 6) is a different mapping and is not tested here.

## 8. Tests (host)

`scripts/build-host.sh` (CMake): 7 platform test binaries, 103 test cases, 508 checks, plus the existing settings and
version tests and `diag_readonly`. Also run clean under `-fsanitize=address,undefined` and the ring test under TSan.
The Switch files were syntax-checked with clang against a shallow clone of libnx using a stub for the newlib lock
types (`-fsyntax-only`, no warnings under `-Wall -Wextra`); this is not a link or a run.

## 9. Open questions from this work (founder / later tasks; not edited into OPEN_QUESTIONS.md)

1. Rotation of d-pad/face buttons for a sideways single Joy-Con (needs hardware).
2. Does Xbox DirectSound use the DirectSound millibel units and 100..200000 Hz frequency range? (needs the game.)
3. Xbox ADPCM stereo interleave against a real stream (needs the game or a user-supplied sample).
4. The meaning of `T:`/`U:` and the title id for this game (needs the XBE).
5. Hook timing and distinguishability of HOME vs sleep on real firmware.
6. What ngb-diag reports for executable memory on the founder's firmware and launch path decides whether any runtime code
   generation fallback is even possible.
