# ADR 0039: Real-time audio output (VP paced by the wall clock, jitter buffer, concealment, drift correction)

- Status: Accepted (2026-12-18, standing policy)
- Date: 2026-12-18
- Deciders: founder (accepts); proposed by switch-platform-engineer (audio)
- Amends: [ADR 0027](0027-apu-audio-output.md) (output side, VP clock)

## Context
rc4 on the console (handheld, an 835 s mission run, logs kept locally): the founder says the sound is horrible.
`AUDIO_STATS ring_underruns=27,451` (about 33 per second), `out_frames=20.6 M`, `nonsilent=13.7 M`,
`mix_us_per_block=46.5`: the mixer is cheap, so the cost is not the problem. The same run shows `guest_vblanks=25,779`
(about 30.9 per second) and about 31 guest flips per second, while the presenter holds 60 Hz.

How audio was produced and consumed (ADR 0027 as built in rc4):
- **Production follows guest time.** The runtime's scheduler runs a simulated clock (guest time advances only with
  guest work, ADR 0014). The VP runs from `Apu::frame()` once per vblank, for the 32-sample frames due on that guest
  clock. The real-time anchor (ADR 0031) only *waits* when the guest is ahead of the wall clock; when the guest is slower
  (CPU-bound) guest time simply runs slower. Vblanks are 60 per guest second, so 25,779 vblanks in 835 s means guest
  time ran at about 0.515 of real time, and the VP made about 0.515 × 48,000 ≈ 24,700 frames per real second
  (20.6 M / 835 s = 24,640: the same number).
- **Consumption follows real time.** audout plays 48,000 frames per second from three 1024-frame buffers (21.3 ms each,
  about 46.9 refills per second). Each refill read the `AudioRing` (4800 frames) directly; a short read was padded with
  zeros and counted as one underrun.
- **No decoupling.** No jitter buffer (the ring was read as soon as it had anything), no concealment (a hard cut from the
  last sample to 0: a click at every refill that came up short), no drift handling, and the VP arrived in bursts of a
  whole vblank (about 32 ms of real time at 31 vblanks per second).

Why about 33 underruns per second: the producer supplies about half of what the device takes, so in the slow parts of
the run every refill (46.9 per second) comes up short; the console average of 33 per second is that rate over the parts
of the run where the guest was slow (menus and loading keep up better). The simulated reproduction below gives 46.8
per second at a constant 0.515.

## Options considered
1. **Stretch the guest's audio to real time** (resample 0.515× up, or time-stretch without pitch change): the first
   drops the pitch by more than an octave, the second (WSOLA and the like) is audible on music and voices at 2×, and both
   hold the VP's notifiers to guest time, so streamed music is starved anyway.
2. **VP on its own host thread, paced by a timer**: the VP walks the voice lists in guest RAM and the PIO methods arrive
   from the fault handler on the guest thread; without a lock around every voice structure access the two would race,
   and the guest's stream refills would still come at guest speed. Not in this ADR.
3. **VP paced by the wall clock on the guest thread** (chosen) plus a real-time output stage.
4. **Do nothing until the guest is fast enough**: the stable-30 fps work (ADR 0030) is weeks away and the guest will
   still stall on loads.

## Decision
Option 3, in two parts.

**Production (APU, `src/devices/apu.*`, `src/recomp_rt/rt_boot.cpp`).** `Apu::set_pace_clock()`: with a pace clock the
VP's frames are due on it (48 kHz of real time) instead of the guest clock. The boot sets it only when vblanks follow
real time (`VblankHooks::realtime`, the game NRO), from the same wall clock the vblank anchor uses, and adds a
`glue::ServiceTick` every 4 ms of guest time that calls `Apu::frame()`, so the frames due reach the audio thread in
steps of a few ms rather than one burst per late vblank. A catch-up after a stall is capped at 150 frames (100 ms); the
rest is skipped and counted (`pace_skipped_frames`), as `VblankSource` drops vblanks the clock jumped over. `XGSCNT`
counts the same samples (the guest value at the first paced tick plus the real time since). Everything still runs on
the guest thread, in the scheduler's dispatch context; the host harness and every replay keep the guest clock (no hooks
set), so they stay pure functions of the program.

Guest-visible semantics: on the console the APU is a separate chip on its own crystal; it plays 48 kHz of real time no
matter how fast the CPU is. Pacing the VP by the wall clock keeps that: voices end, loop and post their stream-packet
notifiers at the hardware rate in real time, the title's audio code (driven by those notifiers) refills at that rate,
and its game logic keeps its own (slower) guest clock. When the guest keeps up (guest time = wall time, ADR 0031) the
two clocks agree and nothing changes. What does change when the guest is slow: relative to guest time the VP runs fast
(up to 1/0.515 ≈ 1.9× at rc4's rate), so a title that compares XGSCNT with its own timers sees the APU ahead; a title
whose streaming thread cannot keep up at real time starves its own stream (its library then plays silence or repeats
the packet, as on hardware). Both need the console to confirm (below).

**Output (`src/platform/audio_pacer.hpp`, `AudoutSink`, the harness's CoreAudio output).** The device feeder no longer
reads the ring directly; `AudioPacer` answers each request:
- jitter buffer: start (and restart after an underrun) once the ring holds 60 ms (2880 frames); ring 9600 frames
  (200 ms);
- concealment: when the ring cannot cover a request, the frames there are played, the last sample decays to 0 over
  2 ms, the rest is silence; the restart fades in over 2 ms;
- drift: the fill, smoothed over 0.5 s, steers a linear-interpolation resampler within ±5000 ppm (0.5 %; at the full
  correction the pitch moves under a tenth of a semitone); producer and device clocks that differ by a few hundred ppm
  settle near the target;
- overflow: above 120 ms (a burst after a stall, a producer far above real time) the fill is cut back to the target
  with a 2 ms crossfade, counted as dropped.
audout: four 512-frame buffers (10.7 ms each) instead of three of 1024. Output latency ≈ 60 ms (ring) + 37 ms (the
service's average queue) ≈ 97 ms. The audio thread keeps its core (the presenter's, 2) and priority (0x2B, above every
0x2C/0x2D thread on that core, AUD-3); it polls audout at least every 1 ms.

**Diagnostics.** Each periodic and exit block of `logs/diag-NNN.txt` gets an `AUDIO` line (`platform::format_audio_counters`):
`vp_pace` (wall or guest), seconds of device output, underruns and underruns per second, latency, current, average,
minimum and maximum fill, target, drift in ppm, concealed and dropped ms, starts, output and non-silent frames, VP
frames and VP frames skipped. `scripts/diag-summary` prints it on one line (and flags 1 or more underruns per second);
for older logs it falls back to the `AUDIO_STATS` milestone in `boot-ui.log`.

## Measurements (host, simulated console: no game data)
The extracted game files the host harness boots from are no longer on this machine and the disc folder is not touched,
so the before/after comparison runs the real pipeline (`Apu` VP, `ApuAudio`, `ApuMixer`, `RingSink`, `AudioRing`,
and the device side) on a synthetic guest: a looping 100 Hz sine voice, the guest clock at a fixed fraction of a
simulated wall clock, vblanks and the 4 ms tick on the guest clock, the audio thread draining every 1 ms, the device
taking a buffer whenever one is due (`tests/devices/test_apu_audio.cpp`, `simulate()`). Steady state, after 5 s:

| path | guest rate | underruns/s | clicks | fill (avg) | latency |
|---|---|---|---|---|---|
| rc4 (VP on guest time, 3 × 1024 read directly) | 0.515 | 46.8 | 1716 in 30 s | - | - |
| this ADR (VP on the wall clock, pacer, 4 × 512) | 0.515 | 0 | 0 | 60.1 ms | 97.5 ms |
| this ADR | 1.0 / 0.5 / 0.3 | 0 | 0 | 60.5-61.7 ms | about 98 ms |
| this ADR, 400 ms guest stall | 0.515 | 1 underrun (faded) | 0 | - | - |

Pacer alone (`tests/platform/test_audio.cpp`): 33 ms bursts at real rate (about 30 guest frames per second): no underrun,
fill 43-77 ms; producer at +0.3 % and -0.3 %: drift +2994 / -3006 ppm, no underrun or drop over 120 s; producer at 1.6×
for 3 s: cut back with crossfades, ring never overflows, no click.

## Consequences
- The slow-guest underruns go away because the VP now makes 48 kHz of real time; the pacer covers bursts, hitches
  shorter than about 90 ms (ring plus device queue) and clock drift. A guest stall longer than that is one faded gap.
- Latency grows from about 43-64 ms (device queue only, when it worked) to about 97 ms. Acceptable for this title;
  lip-sync in movies follows whatever the movie player syncs to (see below).
- The console must confirm: (1) the `AUDIO` line in a mission run shows `vp_pace=wall` and `underruns_per_s` near 0;
  (2) music and voices sound continuous and at the right pitch and speed while the game itself runs slow; (3) streamed
  music does not starve (no repeating or silent stretches) at about 31 guest flips per second; (4) the opening movie's
  picture keeps up with its sound (the player may sync video to the audio clock, which now runs at real time); (5) no
  new hitch from the 4 ms service tick; (6) audout accepts four 512-frame buffers in one page each (unverified, libnx).
- The host harness keeps the guest clock (no real-time vblanks); its `--audio-out` path now reads through the pacer and
  prints an `audio_out:` line.
- Follow-ups: a VP off the guest thread (option 2) if the console shows the paced VP still starving during long guest
  stalls; applet focus loss closing the output gate (ADR 0027 follow-up) can use the pacer's fades.

## Addendum (rc8): resampling quality, NGB_APU_SRC (default off)
Audit of the output path on the Mac (no console data), `tests/devices/test_apu_quality.cpp`: sine tones through the real
VP, mixer and pacer, windowed-DFT measurements.
- Pacer drift correction (linear interpolation, every sound): at any non-zero correction the interpolation fraction
  sweeps, so the treble is amplitude-modulated. 15 kHz tone at +505 / +2934 ppm (harness / rc6 console drift): THD+N
  -15.6 / -13.2 dB; 8 kHz: -30.6 / -26.7 dB. With the 24-tap windowed sinc: -73.8 / -71.5 dB and -91.0 / -87.1 dB.
- VP pitch interpolation (linear) for the title's 44.1 kHz music: a tone at f gets an image at f + 3.9 kHz;
  10 kHz: -21.2 dBc (-1.5 dB droop), 5 kHz: -35.7 dBc. Sinc: below -74 dBc, droop 0.00 dB to 18 kHz. A clip of the
  title's music (decoded locally, never in the repository) through the VP and mixer against an ideal 512-tap resample
  at the same positions: SNR 36.5 dB linear, 39.7 dB cubic, 56.4 dB sinc. 48 kHz voices (the title's effects) are
  passed through exactly by every kernel.
- Cost (`kernel_cost_per_5ms_block`, `pacer_kernel_cost`, host M-series, ×10 console proxy of ADR 0021): mixer, the
  title's case (one 44.1 kHz stereo stream and ten 48 kHz voices) 1.5 % → 2.7 % of a core; worst case (16 resampled
  voices) 2.3 % → 13.6 %; pacer 0.13 % → 0.90 %. Harness run: `mix_ms_per_5ms_block` 0.0051 → 0.0104.
- Not defects: Xbox ADPCM decode matches an independent decoder on 1.92 M random samples; clip counter 0, gains exact
  (0.00 dB), pitch error -0.07 cents (the pitch field's quantisation); every voice the title plays has its
  envelope registers at zero (no envelope to emulate); 21 gain steps and 1 hard stop in a 120 s harness run (new
  `apu_mix:` counters `gain_steps`, `hard_starts`, `hard_stops`).
`NGB_APU_SRC=cubic|sinc` switches both stages; off, every bit is unchanged (the golden-checksum test).

rc10 (2026-12-21): sinc is the default; `NGB_APU_SRC=linear` is the rc9 path (still bit for bit the golden checksum).
The rc9 opening cinematic on the host harness, against the disc's ADX track: linear is -2 dB at 8 kHz, -3 dB at 12 kHz
and -5 dB at 20 kHz; sinc is within 0.5 dB to 20 kHz. The console's rc9 drift correction ran at +2058 / -295 ppm, where
linear interpolation amplitude-modulates the treble (above). With the voice processor on its own thread (ADR 0046) the
stall gate holds with sinc: host harness, opening cinematic, 400 ms guest stalls every 3 s: 0 underruns, 0 concealed,
0 replayed blocks; guest at 0.47 plus the same stalls (185 s): 0, 0, 0. Mixing cost `mix_ms_per_5ms_block` 0.0054
(linear) -> 0.0098 (sinc) on the M1, about 2 % of an A57 core with the x10 console proxy (ADR 0021), plus the pacer's
0.8 %: far below a quarter of the audio core.
