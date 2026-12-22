# ADR 0047: Room reverb on the I3DL2 send (default off, Settings toggle)

- Status: Accepted (2026-12-21), default off
- Date: 2026-12-21
- Deciders: founder (accepts; decides the default after listening); proposed by switch-platform-engineer (audio)
- Amends: [ADR 0027](0027-apu-audio-output.md) (effect sends dropped)

## Context

The console's global processor (GP, a DSP56300) runs the title's effects; this port does not emulate it (ADR 0027), so
every effect-send mixbin is dropped. A harness run of the first mission (voice setups logged locally, counts only)
shows that every 3D voice (275 of 275 distinct setups) sends to mixbin 10, the I3DL2 reverb input, 0 to 4 dB louder
than its direct path (median +2.4 dB). 2D voices (music, menus) have no sends. On the original console every sound in
the world (footsteps, enemies, ambience) therefore has room reverb; here it played dry. The four DirectSound helper
voices 64-67 (all 31 bins at -6 dB) always play silence; they are what the console's `effect_only` count shows.

The title's reverb parameters: a scan of guest RAM for the I3DL2 listener structure (room, room HF, rolloff, decay time
and HF ratio, reflections and delay, reverb and delay, diffusion, density, HF reference; the public I3DL2 / DirectSound
`DSI3DL2LISTENER` layout) finds the standard table of I3DL2 environment presets in the title's data and one live copy
holding the I3DL2 default environment (room -1000 mB, room HF -100 mB, decay 1.49 s, HF ratio 0.83, reflections
-2602 mB at 7 ms, reverb +200 mB at 11 ms, diffusion and density 100 %, HF reference 5 kHz). It stays at those values
from boot through the first mission's opening (340 s of guest time; the cave was not reached). How the library turns
them into GP coefficients is not known, and following the live copy at run time would need a title-specific address,
which this repository does not carry. So the reverb uses the default environment's values.

## Decision

`I3dl2Reverb` (`src/devices/apu_reverb.hpp`): a small reverb with the I3DL2 parameter set. Room gain and a one-pole
room-HF low-pass on the input; four reflection taps around the reflections delay; a four-line feedback delay network
(Householder mix) with a loop gain per line for the decay time and an in-loop low-pass for the HF ratio, entered after
both delays, its level set from the energy of its own impulse response (so the steady-state late level is the reverb
level relative to the input); the lines summed into left and right with alternating signs.

`ApuMixer` with reverb on: a voice with an I3DL2 send is rendered once at unity gain, then mixed with its own gains and
added into the frame's send; the frame's send goes through the reverb and is added to the mix. A voice heard only
through that send is no longer played dry by the monitor rule. With reverb off nothing changes (bit for bit: a 340 s
harness capture of the first mission has the same checksum as before).

Switches: Settings, General page, "Room reverb" (`[audio] room_reverb`, config v12, live); `NGB_APU_REVERB=1` forces it
on, `=0` off. Default off for rc10: nobody has heard it on the console, and the title's per-scene settings beyond the
default environment are not decoded. The founder's A/B decides the default.

## Measurements

- Unit tests (`tests/devices/test_apu_audio.cpp`): the direct sound is unchanged until the first reflection; the tail
  decays at the default environment's rate (-14 dB at 100-300 ms, -23 dB at 300-500 ms after a 10 ms burst); a
  send-only voice is wet, not dry; the live toggle gives the same output as the option. Standalone: measured T60 0.41 /
  1.54 / 4.30 s for 0.4 / 1.49 / 4 s, steady-state level within 0.1 dB of the setting.
- Host harness, first mission (340 s, deterministic): off is bit-identical to the previous build; on, the cutscenes with
  3D sounds get a wet signal 5 to 15 dB under the dry mix; the walk with no 3D sends is unchanged.
  `mix_ms_per_5ms_block` 0.0050 -> 0.0123 (M1), about 1.5 % of an A57 core with the x10 console proxy (ADR 0021).
- Stall harness (ADR 0046 load, 400 ms guest stalls every 3 s, sinc, reverb on): 0 underruns, 0 concealed.

## Consequences

- Good: 3D sounds get the room the original gives them, behind a toggle the founder can flip in game.
- Bad: one fixed environment for every scene (the title may switch presets per area: not seen in the first 340 s); no
  HRTF (3D sounds stay centred).
- Follow-up (done 2026-12-22, next section): decode the per-scene listener updates and drive the reverb from them.

## Per-scene parameters (2026-12-22)

Status: the code is in; it is not active in the rc11 builds. Activation needs the hooks.json entry in the local
annotation set and a rerun of the build's annotation stages over the lift (apply-annotations, devirtualise,
promote-registers), which the final rc11 build does not take this late: planned for the next build. Until then no
listener call reaches the engine and the reverb keeps the default environment, as before. The measurements below are
from a harness built on a copy of the lift with the one hook applied.

The title does change its environment: it calls the sound library's I3DL2 listener function (the public call: this,
a pointer to the twelve-word listener block, an apply flag) with one of the environments of its own table when an
area's script asks for it. The "live copy" above was the library's constant default, not the listener in use.

- Binding: a `hooks.json` entry of the local annotation set (`fallback: true`, hook `ngb_apu_i3dl2_listener_hook`) on
  the title's copy of that library function. The address is title data: it is in the annotation set only. Without the
  entry nothing changes (the default environment, as before).
- The hook (`rt_boot.cpp`) only reads: the block's twelve words, decoded and clamped to the I3DL2 ranges by
  `i3dl2_from_listener` (`apu_reverb.hpp`; a block with a non-finite float is ignored), posted to `I3dl2ListenerBox`.
  It returns 0, so the lifted function runs as before.
- `ApuAudio` binds to the box. A new value is remembered; while the reverb is on, a reverb with the new parameters is
  prepared on the calling thread (the impulse-response measurement is too long for the audio thread) and the audio
  thread swaps it in before its next frame (a try-lock, no allocation). The old tail ends at the swap.
- Switches: none new in the menu. `NGB_APU_REVERB_SCENE=0` (ngb-env.txt) keeps the default environment. The reverb
  itself stays off by default; with it off the output is bit for bit the same.
- Diagnostics: one `APU_I3DL2` line per change (count, guest time, every parameter, whether the reverb is on).

Measured on the host harness (M1, console memory layout, deterministic capture, 420 s from New Game into the first
mission, the hook bound by a local annotation entry):

- Reverb off: 840 of 840 sampled frames and the audio capture are identical to main without the hook.
- The title makes 13 listener calls, 6 of them changes: an open-air environment at boot (decay 1.49 s, HF ratio 0.50,
  reflections -2466 mB at 179 ms, diffusion 21 %), the I3DL2 default when the mission loads, then the mission's first
  area (decay 1.65 s, HF ratio 1.50, reflections -1363 mB at 8 ms, reverb -1153 mB at 12 ms), and the same three again
  when the area restarts after its opening scene. Reverb on: 5 reverbs swapped in (two calls in a row count once),
  frames identical to reverb off.
- Cost: `mix_ms_per_5ms_block` 0.0109 off, 0.0128 on (M1): +0.4 % of an A57 core with the x10 console proxy.
  Preparing a reverb takes 0.2 to 1.2 ms on the M1 (decay 0.4 to 10 s), on the calling thread.
- Stall harness (real time from boot, `guest-stall:3000:400`, the same 230 s route, sinc): 11 underruns and 1.8 s
  concealed with the reverb off, 7 and 1.0 s, then 6 and 0.8 s in two runs with it on. The underruns are the route's
  own (loading stalls); following the listener adds none.
- The stand-in's decay per environment (impulse response, Schroeder fit): 1.37 s for 1.49 s, 2.91 s for 2.91 s (the
  I3DL2 cave), 8.9 s for 10.05 s, 0.38 s for 0.4 s.
- Not measured: an area that asks for a cave or a hall environment. The harness's scripted input does not get past the
  first area's climb, so which areas use which environment is not known; the title's table holds them (decay 0.17 to
  10 s) and the same call carries them.

