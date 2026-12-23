# rc12 audio: where the distortion is not, and two parts of the spec that are not done

Scope: section 4 of the RC12 plan (audio fidelity and real-time output). Every number here is from the Mac (unit tests,
the host harness, or analysis of a phone recording of the console); nothing in this note was measured on the console
itself unless it says so.

## 1. Stage isolation: no stage corrupts clean PCM

Generated signals only (sine tones, random ADPCM blocks, an encoded chirp).

| Stage | Check | Result |
|---|---|---|
| ADPCM decode | 4000 random blocks per layout against FFmpeg `adpcm_ima_xbox` (offline) | same layout (64 samples per block: header + 63 nibbles; nibble order; stereo interleave; saturation); rounding of the nibble expansion differs, at most 13 / 18 LSB, -84 dB |
| Voice pitch (sinc, the default) | tones at 22.05 / 32 / 44.1 / 48 kHz sources | THD+N -72 to -88 dB in the passband, gain error under 0.01 dB |
| HRTF, per-voice filter, envelope | - | not applied by the mixer at all (ADR 0027): a fidelity gap, not a corruption |
| Final mix | float accumulate, one clamp to 16 bits | 0 clipped samples in every harness run, peak -4.3 dBFS |
| Output resampler (pacer, sinc) | tones at 590 and 3583 ppm | THD+N -71 to -88 dB |
| PCM to audout | code reading | asynchronous append, 4 x 512 frames, page-aligned buffers; no play-and-wait |

The console recording that started this (the opening cinematic, rc11b) lines up with the harness mix of the same scene
at a constant lag (within 10 ms over 26 s) and with an older recording of the same scene; no clipping, no dropouts, no
spectral comb at the ADPCM block rates, the voice-processor frame rate or the device buffer rate.

What does break up the sound on the harness: guest time running slower than wall time. With the guest clock at about
40 % of wall time the guest-fed music and voice rings starve, and the feed holds and stall pauses chop them about 11
times a second (2350 holds and 976 stall pauses in 176 s). That is the stall work's ground, not the mixer's.

What is still unmeasured: the audout queue itself. `AUDIO_DEV` (dry polls, poll gap, played against wall time) and
`APU_RT` (voice-processor lateness, lock wait, mixer cost) exist for that; they need one console session.

## 2. Not done: the command queue and buffer ownership of spec 4.3

The plan asks for guest control commands to reach the mixer through a bounded queue, and for source audio to be owned
by the audio side. Today:

- Guest to voice processor: shared register state under one spin lock (`Apu::lock`, yield while busy). The voice
  processor thread takes it every 2 ms for a chunk of frames; the guest takes it in its register accesses.
- Voice processor to mixer: a bounded single-producer single-consumer ring of voice records. Whole frames are dropped
  and counted when it is full. This part already has the shape the plan asks for.
- Mixer: fixed per-voice state, no allocation per frame. It reads guest RAM directly, so a buffer the title rewrites
  or frees mid-frame is read as it is at that moment.
- Mixer to device: a bounded ring, a pacer with preallocated buffers, asynchronous audout submission.
- No disk read or decompression on either audio thread.

Why the rewrite is deferred: it changes when the guest sees a voice end, a stream packet complete or an interrupt, which
is the part of the audio path that took longest to get right (idle-voice traps, feed holds). There is no evidence that
the lock or the direct RAM reads cost anything on the console. On the Mac stall harness at the rc11b defaults (259 s,
guest stalls of 400 ms every 3 s) the voice processor's worst wake-up was 6.7 ms late, its worst wait for the lock was
11 microseconds, and the longest it held the lock was 12.4 ms (once).

What would justify it, from one console session with `APU_RT` and `AUDIO_DEV`:

| Measurement | Reading that justifies the rewrite |
|---|---|
| `vp_lock_wait_max_us` | regularly above 5000: the guest holds the lock long enough to delay audio; a command queue removes the lock |
| `vp_chunk_max_us` | regularly above 5000: audio delays the guest's register accesses; same remedy |
| `vp_late_max_us` with low lock wait | the thread is preempted, not blocked: a priority or core question, not a queue question |
| `AUDIO_DEV dry_polls` above 0 with `underruns` at 0 | the mixer thread polls audout too late: move the audout feed to its own thread first |
| `adpcm_rewrites`, replays (`ring_stale`) | the title rewrites source data under the mixer: ownership (a copy at voice start) is worth its memory |

## 3. Not applicable as written: media timestamps for prerendered video (spec 4.5)

The title's movies are decoded by the game's own MPEG-1 player, which is guest code. The port replaces only its hot
kernels (colour conversion, coefficient decode, IDCT, motion compensation) and returns the same bits. The movie's sound
is ordinary APU stream voices fed by that player. Picture and sound are kept together by the game, against guest time
and the voice processor's play cursor. There is no host media pipeline, so there are no media timestamps on our side
and no frame queue to manage.

What the host can do wrong is let guest time fall behind wall time while the voice processor keeps wall time: the
picture then lags and the sound holds or pauses. That is the same fault as section 1, and the remedy is the same
(guest time following wall time through device waits). Nothing replays audio to resynchronise.

## 4. Flags added for rc12 (all off by default)

| Flag | Effect |
|---|---|
| `NGB_APU_DRIFT=v2` | drift controller with a slew limit, anti-windup and a reset after a discontinuity. Correction step between two reads 1098 to 11 ppm; after a 30 s starvation, mean pitch error 2807 to 1319 ppm |
| `NGB_APU_DRIFT=off` | no adaptive resampling (isolation) |
| `NGB_APU_CONCEAL=fade` | on an underrun, a 2 ms decay and silence instead of replaying the last 20 ms |
| `NGB_APU_DECLICK=1` | gain ramps and start / stop de-click. Fight route: isolated spikes 85 to 66; quiet route: no change |
| `NGB_APU_ISO=nohrtf\|flat` | isolation: 3D voices routed by their own mixbins; every voice at one gain |
