# ADR 0043: Guest-fed streams on the wall clock (feed holds)

- Status: Accepted (2026-12-19, standing policy)
- Date: 2026-12-19
- Deciders: founder (accepts); proposed by switch-platform-engineer (audio)
- Amends: [ADR 0039](0039-real-time-audio-output.md) (the wall-clock voice processor)

## Context

rc6 on the console (handheld, 835 s, `diag-002.txt`, kept locally): the founder hears distortion, very low quality and
"two tracks playing at once". `AUDIO`: 671 underruns (0.8/s), 133 s concealed, 178,128 of about 1.06 M voice-processor
frames skipped, `vp_pace=wall`. Guest time ran at about 0.58 of real time (28,858 vblanks in 835 s) while game speed
(ADR 0040, ticks per second) averaged 85 %.

ADR 0039 runs the voice processor (VP) on the wall clock. That is right for a voice whose samples are already in memory,
but the title also streams: it rewrites a looping buffer behind the play cursor (a DirectSound streaming ring) and
refills it at the rate its own code runs. When the guest is slow, the read point passes the guest's write point and
the VP plays the samples it played there one lap earlier. That is the "two tracks". The title then sees its cursor a
lap ahead and writes its new data behind it, so the new music is also heard a lap late.

Host harness evidence (Apple M1, real game, `tools/host-boot --realtime-from-ms 20000 --load guest-jitter:A:B`, menus,
intro movie and the first cutscenes, numbers below):
- the title uses no SSL stream lists here; its streams are 5 looping 16-bit PCM buffers it rewrites (`ring_voices=5`);
- at full speed the VP never reads a block it has played before without the guest rewriting it first
  (`ring_stale=0`);
- with the rc6 wall-clock VP and a slow guest, the detector counts tens of thousands of such stale reads, and 2.6 %
  of the 40 ms blocks of the device output are exact copies of audio played 0.05 to 3 s earlier;
- the title's stream writer follows guest time, not game speed. In a run at 103 % game speed with guest time at 0.4 of
  real time, the music it wrote was enough for about 0.4 of real time. No VP clock makes that continuous.
- the clip counter (#217) reads 0 in every run, so hypothesis A2 (mixbins summed past full scale) does not show here.
  The gain structure is unchanged.

## Decision

The VP must never consume a guest-fed stream faster than the guest feeds it. Every other voice keeps the wall clock.

**Detector (always on).** `Apu::FeedStats`:
- looping buffer voices: the VP hashes each block of the buffer (64 or more sample frames, up to 1024 blocks) as its
  read point enters it. A block whose bytes changed since the last pass marks the buffer as guest-fed (`ring_voices`).
  Entering a block of a guest-fed buffer whose bytes are still the ones it played there last time is a replay
  (`ring_stale`). All-silent blocks never count.
- SSL stream voices: moving on to an SSL list (A or B) that the guest has not re-armed since the VP last played it is
  a replay (`ssl_stale`). Re-arming means an SSL A/B method or a segment write into the list's pages.

**Feed hold (on with the wall clock, the game NRO default).** A guest-fed voice waits at the guest's write point
instead of replaying:
- a ring voice stops one block before the first stale block it would enter. The title's cursor then stays just behind
  its write position, so it sees almost the whole buffer free and fills it: no deadlock.
- a held ring voice resumes once the guest has written 50 ms ahead (`kResumeFrames`, or half the ring). A slow writer
  is then heard in a few longer runs, not chopped into 1-frame grains: 712 holds become 119 in the synthetic test.
- an SSL voice waits at the start of a list that has not been re-armed, after posting the previous list's notifier as
  before.
- a held voice does not advance its position and sends nothing to the mixer, so only that voice is silent. The first
  held frame fades it out over one 32-sample frame, and the frame it resumes on fades it in, so there is no click.
- a hold is capped at 500 ms (`kMaxHoldFrames`). After that the voice plays on and the buffer is learnt again
  (`hold_timeouts`). This covers a writer that rewrites identical bytes.

The time base is unchanged. One wall clock paces the VP (ADR 0039) and game speed (ADR 0040). A stream follows its own
writer, which is the guest. The host harness and every replay keep the guest-clock VP with no hold, so they stay
deterministic. The detector only records hashes and does not change the output (the golden checksum test passes).

**Switches (`ngb-env.txt`, apu_ab.hpp):**
- `NGB_APU_PACE=wall` is the rc6 behaviour: wall clock, no feed hold.
- `NGB_APU_PACE=guest` is the rc5 guest-time VP.

**Diagnostics.** `APU_VOICES` gains `rings=`, `ring_stale=`, `ssl_stale=`, `holds=`, `held_ms=` and
`holds_given_up=`. `scripts/diag-summary` prints a `streams:` line and flags `STALE REPLAY`.

## Measurements

Host harness, real game, one run per cell, device output simulated at 48 kHz wall in 512-frame buffers
(`--audio-device-wav`), window guest 20-140 s. Metrics from the recorded device output: replay is the share of loud
40 ms blocks that are exact copies (normalised correlation > 0.99) of audio 0.05-3 s earlier. A gap is a run of 10 ms
windows below -60 dBFS between sounds. A click is a second-difference spike above 12 times its local level and above
3000.

RESULTS_TABLE

Synthetic (`tests/devices/test_apu_audio.cpp`, a cursor-driven DirectSound-style ring writer):
- guest at 0.6 with a capped writer: rc6 path, 6,646 stale replays; feed hold, 0 replays, 119 holds, none given up;
- 300 ms guest stalls every 2 s: rc6 path, 670 replays; feed hold, 0;
- at full speed: no hold;
- static loops: unaffected.

## Consequences

- Good: no replay. Each stream sample is heard once and in order, at the right pitch. The title's cursors stay
  consistent with what it wrote.
- Bad, and honest: when the title's stream writer runs slower than real time (it follows guest time), its streams
  pause in short gaps. Sound effects keep real time. The cure is guest speed (ADR 0041), not audio. Time-stretching
  1/0.58 = 1.7x was rejected in ADR 0039 option 1. A gentle stretch of the final output (option c of the rc7 brief)
  cannot help a deficit that large and was not added.
- The console must confirm: `streams:` shows replays 0 and `holds_given_up` near 0, the "two tracks" are gone, and the
  music's pauses track the slow scenes.
- Follow-ups: the VP still runs on the guest thread, so a long guest stall still empties the jitter buffer (concealed
  time; ADR 0039 option 2). The catch-up cap (100 ms) is unchanged: a held stream cannot be consumed twice by a burst.
