# ADR 0027: APU audio output (voice mixer on its own thread, GP/EP DSP bypassed)

- Status: Accepted (2026-12-16, standing policy); output side and VP clock amended by [ADR 0039](0039-real-time-audio-output.md)
  (2026-12-18: the VP is paced by the wall clock in the game NRO, audout reads the ring through `AudioPacer`, 4 × 512 frames)
- Date: 2026-12-16
- Deciders: founder (accepts); proposed by switch-platform-engineer (audio)

## Context
ROADMAP M4 asks for "the opening movie with sound". Since #76 the APU model (`src/devices/apu.*`) runs the voice
processor (VP) on the guest clock: it walks the three voice lists every 32-sample frame, advances each voice's play
position by `32 * 2^(pitch/4096)` samples, loops, ends voices and posts stream-packet notifiers, but fetches no samples.
The title's audio library (XDK DirectSound) drives the VP directly through NV1BA0 PIO methods; the HLE `Mixer` in
`src/platform/audio_mixer.*` (DirectSound-style buffer API) has no caller. On the harness the title touches AC97 only
for the codec handshake (40 register accesses in a 120 s run, no bus-master channel started), so AC97 PCM out is not
mixed (follow-up if a title starts it).

On the real console the VP mixes voices into 32 mixbins, and the global processor (GP, a DSP56300 running a program
the audio library loads: reverb, I3DL2, crosstalk, speaker mapping) and the encode processor (EP, AC-3/stereo encode)
turn the bins into the output. Emulating the DSP is a large separate project (xemu has one).

Facts used (xemu, <https://github.com/xemu-project/xemu> at `9896f073e739`, `hw/xbox/mcpx/apu/vp/vp.c`
`voice_get_samples`, `voice_process`, `get_data_ptr`, `fe_method`, and `apu_regs.h`, read 2026-12-16 for facts only,
LGPL-2.1+, no code copied; one source, unverified against hardware):
- voice format `NV_PAVS_VOICE_CFG_FMT`: container (B8, B16, ADPCM, B32), sample size (U8, S16, S24, S32), stereo, loop,
  stream, samples per block; eight output slots: bins in `CFG_VBIN` (V0..V5) and `CFG_FMT` (V6, V7), 12-bit
  attenuations in `TAR_VOLA..C` (1/64 dB; `0xFFF` silent); 3D voices (handle < 64) take bins 0-3 from
  `SET_HRTF_SUBMIXES`;
- buffer voices read through the VP scatter-gather table (`NV_PAPU_VPSGEADDR`, entries set by
  `SET_CURRENT_INBUF_SGE`/`_OFFSET`), stream voices from segment physical addresses; ADPCM blocks are 36 bytes per
  channel and a play offset addresses 64 samples per block (`ADPCM_SAMPLES_PER_BLOCK`, marked FIXME there);
- the VP plays a buffer through EBO inclusive and on from LBO within the same frame; streams continue in the next
  segment.

## Options considered
1. **Mix on the guest thread inside the VP** (fetch and resample per frame in `vp_voice`): simplest, exact, but it puts
   the whole mix on the guest core, the busiest one (FRAME_BUDGET.md).
2. **Voice records to an audio thread** (chosen): the VP reports, per frame and voice, where the frame's samples are
   (source runs), the pitch phase, volumes and bins; a lock-free SPSC ring carries the records to an audio thread that
   fetches from guest RAM, decodes, resamples and mixes. The guest thread copies about 90 bytes per voice per frame.
3. **Snapshot of the voice table polled by the audio thread** at its own rate: no per-frame records, but the audio thread
   would have to re-derive positions and loops (drift against the cursor the title polls).
4. **Route the title through the HLE `Mixer`** (DirectSound-level hooks): needs per-function annotations of the
   library; nothing calls it today.
5. **Emulate the GP/EP DSP**: faithful effects; large, slow on the Switch CPU, out of scope.

## Decision
Option 2, with the GP/EP DSP bypassed:
- `apu.cpp` reports to a process-wide `ApuVoiceTap` (`apu_voice_tap.hpp`, installed as nv2a's method tap); it now
  applies the inbuf SGE and HRTF submix methods and carries a loop's or segment's overshoot (the mix and the play cursor
  stay in step; #76 dropped it).
- `ApuAudio` (`apu_audio.*`): SPSC ring of fixed slots, a frame published whole at `frame_end`, a frame that does not
  fit dropped and counted (the guest never waits); the audio thread mixes every published frame and hands the sink
  blocks of 240 frames (5 ms).
- `ApuMixer` (`apu_mixer.*`): PCM U8/S16/S24/S32 and Xbox ADPCM (`platform::xadpcm_decode_block`), linear
  interpolation at the VP's 16.16 phase, attenuation → millibels (PC-2 units) → gain, mixbins → stereo: 0/4/6/8 left,
  1/5/7/9 right, 2 centre at -3 dB on both, 3 (LFE) and 10+ (effect sends) dropped; a voice audible only on dropped
  bins plays at its loudest slot on both sides (xemu's VP-monitor rule). Envelopes, filters, HRTF and submix headroom
  are not applied.
- Sinks (`platform/audio_sink.*`): null, WAV file, `AudioRing` (paced by the device), tee. Switch: audout drains the
  ring (`AudoutSink`, 3 × 1024 frames); macOS harness: AudioQueue (`tools/host-boot/coreaudio_sink.*`, `--audio-out`)
  and `--audio-wav`/`--audio-timeline` for local measurements under `~/ngb-local` (refused inside a git checkout).
- Audio thread core: the presenter's core (2 by default), priority 0x2B, above the 0x2C game threads
  (`platform::audio_core`, decision AUD-3).

## Consequences
- Cost (host, Apple M1, release build, `apu_audio_test`): 32 voices (16 ADPCM, 16 PCM16, assorted pitches) mix in
  0.041 ms per 5 ms block; ×10 proxy (ADR 0021, (E)) ≈ 0.41 ms per 5 ms block, about 8 % of one core, ≈ 2.8 ms per
  33.3 ms frame (the R6 allocation in FRAME_BUDGET.md is 8 ms). On the host harness (the title, at most 11 voices) the
  mix costs 0.009-0.016 ms per 5 ms block, about 0.1-0.16 ms projected.
- Harness (2026-12-16, counts only): the title's sound effects, music and voices play. The opening movie was silent
  at first: its DirectSound buffer (voice 68, a looping stereo S16 buffer) is a top-down allocation above 64 MiB of
  the 128 MiB window, and the device view refused physical addresses at or above RAM, so the mixer read zeros while
  the title decoded and wrote real PCM. The device view now covers the window (`GuestMemory::phys_ptr`, the same
  physical space `MmGetPhysicalAddress` hands out); the movie is 95.7 % non-silent from 37 to 80 s of guest time
  (1,974,344 / 2,063,232 output frames, renderer on).
- Effects (reverb, I3DL2 rooms, crosstalk) are absent; music or voices routed only through effect bins still play,
  without the effect. LFE content is dropped. Submix headroom is ignored, so levels may differ from hardware.
- Guest RAM is read on the audio thread a few ms after the guest frame; a title that rewrites a stream packet within
  that lag is heard with the new data (rare: the packet is in use until its completion notifier).
- Voices with very small loops (more than three loop passes in one 32-sample frame) are cut to three passes per frame.
- Mixbin numbering (XDK DSMIXBIN order) and the 64-samples-per-ADPCM-block addressing are single-source:
  OPEN_QUESTIONS AUD-1, AUD-2. AC97 PCM out is not mixed (AUD-4).
- Follow-ups: applet focus loss should close the output gate (the HLE `Mixer` has a `GainRamp`; the VP path has none
  yet); envelopes (attack/release) when a title is heard clicking; a GP/EP DSP is a separate project.
