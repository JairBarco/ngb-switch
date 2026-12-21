# ADR 0046: The paced voice processor on its own thread

- Status: Accepted (2026-12-20)
- Date: 2026-12-20
- Deciders: founder (accepts); proposed by switch-platform-engineer (audio)
- Amends: [ADR 0039](0039-real-time-audio-output.md) (follow-up "option 2"), [ADR 0043](0043-guest-fed-streams-on-the-wall-clock.md)

## Context

rc9 on the console (handheld, 773 s, `diag-002.txt`, kept locally): the founder hears breaking, "cheap" sound.
`AUDIO`: 927 underruns (1.2/s), 99.1 s concealed (13 % of the time), `vp_skipped=135,219` of 1,013,651 voice-processor
(VP) frames (90 s). The game ran with hitches: 227 frames of 100 ms or more, the longest 916 ms, 84 flip timeouts.

ADR 0039 paces the VP by the wall clock, but runs it from a 4 ms scheduler service tick, which fires only on the guest
thread. When the guest thread stalls (a long flip wait, a pipeline compile, a slow frame), no VP frame runs; when it
comes back, at most 100 ms (`kMaxCatchupFrames`) are caught up and the rest is skipped. The output ring (60 ms) runs
dry long before that, so every stall over about 90 ms is an underrun plus a skip: the concealed time (99 s) is the
skipped VP time (90 s) plus the restarts. Concealment itself fades to silence; it never repeats audio.

## Decision

With the wall clock (the game NRO), the VP runs on its own host thread (`Apu::start_vp_thread`), every 2 ms of real
time, in chunks of at most 8 frames:
- the guest-fed voices (stream voices and the looping buffers the guest rewrites, ADR 0043) pause while the guest
  thread has not called `frame()` for 50 ms (`kGuestStallNs`; the 4 ms service tick stays installed as its sign of
  life), fading out over one frame and in again when it is back. Their writer is the stalled guest: without the pause
  they ran into the feed hold, which the title answers with no writes at all (it refills from the play cursor), so the
  holds hit their cap and replayed old laps (rc9 console: `holds_given_up=22`);
- the feed hold's cap is 2 s (was 500 ms);
- the guest's MMIO handlers, `Apu::frame()` and the VP serialise on one spin lock (the handlers may run in the fault
  handler; the VP holds it for at most 8 frames, a few microseconds);
- an interrupt the VP raises is posted as before (lock-free) and the thread wakes an idle dispatcher
  (`Scheduler::wake_idle`, as the pusher thread does, ADR 0033);
- `frame()` on the guest thread then only acknowledges GP commands and marks the guest alive;
- on the console the thread runs on the audio core at the audio priority (`apu_vp_thread_start_hook`);
- the tap's guest time for the per-second timeline comes from the pace clock (the scheduler clock belongs to the
  guest thread).

The VP is a separate chip on the console, so running it beside the CPU is the hardware's own model. Guest-fed streams
keep the feed hold (ADR 0043): a stream still waits for its writer, so a stalled guest pauses only its streams, while
sound effects and every voice already in memory play on.

`NGB_APU_VP=guest` (ngb-env.txt) restores the rc9 service tick. The harness and every replay keep the guest clock and
no thread: frames and WAV captures are unchanged.

## Measurements

Host harness (M1, rc9 lift, console memory layout), the opening cinematic from New Game, device output simulated at
48 kHz (`--audio-device-wav`), `--apu-pace wall-hold`, new load model `guest-stall:P:L` (the guest thread stops for L ms
every P ms of real time). Replayed blocks, gaps and clicks as in ADR 0043.

| load | VP | underruns | concealed | holds (given up) | replayed blocks | interior gaps |
|---|---|---|---|---|---|---|
| none (90 s) | thread | 0 | 0 | 0 (0) | 0 % | 1.5 s |
| guest-stall:3000:400 (90 s) | service tick (rc9) | 26 | 8.4 s | 0 (0) | 0 % | 8.9 s, 27 runs |
| guest-stall:3000:400 | thread, no stall pause | 0 | 0 | 37 (21) | 2.8 % | 11.0 s |
| guest-stall:3000:400 | thread, hold cap 2 s, no stall pause | 0 | 0 | 28 (24) | 9.0 % | 47.3 s |
| guest-stall:3000:400 | **thread + stall pause** | **0** | **0** | **0 (0)** | **0 %** | 9.7 s, 29 runs |
| guest-jitter:30:36 + guest-stall:3000:400 (185 s) | service tick (rc9) | 55 | 17.8 s | 2,949 (0) | 0 % | 38.7 s, 1,173 runs |
| same | **thread + stall pause** | **0** | **0** | 2,861 (0) | **0 %** | 31.5 s, 993 runs |

The gaps that remain are the guest-fed movie music waiting for a slow guest (ADR 0043; the cure is guest speed).
Deterministic captures (no pace clock) are unchanged: the opening cinematic's music matches the disc's ADX track
(r = 0.997 per second, same autocorrelation and spectrum within the linear-interpolation droop of the ADR 0039
addendum).

## Consequences

- Good: a guest stall no longer starves the output; the VP is skipped only if its own thread stalls for 100 ms.
- Bad: a lock on every APU MMIO access (uncontended: one atomic operation). The VP now reads and writes voice state in
  guest RAM concurrently with the guest, as the hardware does.
- `APU_VOICES` gains `stall_pauses=` and `stall_ms=`; `scripts/diag-summary` prints them on the `streams:` line.
- The console must confirm: `AUDIO` underruns per second near 0, `vp_skipped` near 0 and `holds_given_up` near 0 in a
  mission run.
