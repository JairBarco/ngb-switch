# Stall trace (rc11)

Where a slow frame's time went, sample by sample, on the host harness. It complements the console's `HITCH` lines
(counters per hitch, [HITCHES.md](HITCHES.md)) and the self-profiler's scene blocks ([PROFILER.md](PROFILER.md)): those say
that a frame was slow and what moved; the trace says which thread was doing what during it. Local measurement only,
counters and code offsets, no game data.

## Taking a trace

```
ngb-host-boot ... --realtime --game-speed auto --profile 1000 --profile-raw trace.txt [--cpu-slow N]
python3 -I scripts/stall-trace [--symbols nm.txt] [--frames] trace.txt
```

- `--profile-raw <file>`: every sampler tick as one line: time (us), the guest thread's zone, the decoding thread's
  phase, the record thread's phase, helper threads busy (I/O worker read, read-ahead decode, compile worker, urgent
  compile lane), guest flips, presented frames, the guest thread's pc (offset in the executable).
- `--cpu-slow N`: the CPU-speed model. After each tick the threads that were doing CPU work (guest, decoding, record)
  are stopped for N - 1 times as long as they just ran, so they run at 1/N speed while waits (GPU, vblank, file reads,
  compiles) keep their real duration. A Mac core is several times faster than a Cortex-A57 at 1.02 GHz; N = 6 keeps the
  scripted routes at real time and loads the guest thread to 50-80 % in movies and 25-45 % in gameplay.
- Other console stand-ins, all harness-only: `NGB_IO_SLOW_US=2000` (2 ms per file read, the rc10 console average) and
  `NGB_PGRAPH_COMPILE_DELAY_MS=500:2700:miss`. The `:miss` form delays only what a console with a warm cache would
  really compile: a build of a known recipe (prewarm list or early twin) with a pipeline cache blob loaded is not
  delayed. Without `:miss` every build is delayed, cache hits included, which models a first launch: the prewarm then
  takes a minute and the game draws with the uber combiner meanwhile (about 0.9 ms of GPU per draw on the host), which
  is not what a second launch on the console does (about 300 known pipelines in 50 ms).
- `--symbols`: `nm -n` of the harness binary, for the hottest guest functions inside the stall frames. The output then
  names lifted functions: keep it local.

## Zones added for it

Guest thread: `io` (blocked in a file read: the read, the slow-storage stand-in, the wait for the I/O worker) and
`zpack` (a demand decode on the guest thread). Both were `shim` time before; the scene classes still count them as such.
Render threads: `texdecode` (texel hash and decode in Kelvin), `pipewait` (a draw waiting for its pipeline), `drain`
(waiting for the GPU to go idle: target changes, readbacks). `texture` is now the upload alone.

## How a stall frame is charged

A frame is the time between two presents; 50 ms or more is a stall frame. Each sample in it goes to one cause, from the
end of the chain back to its start, because a stage with nothing to do is waiting for the stage before it:

1. the record thread, when it is not idle: texture upload, pipeline wait, drain, GPU fence wait, submit/present, replay CPU;
2. else the decoding thread, when it is neither idle nor waiting for the record thread: texture hash/decode, upload,
   pipeline wait, drain, state, vertex, parse;
3. else the guest thread: lifted code, kernel shim, file read, zpack decode, pusher, or one of its waits (vblank pacing
   sleep, object wait, flip wait, ring wait).

Stall frames closer than 2 s form one event; the table at the end sums the events of 300 ms and more.

## rc11 findings (host, mission-1 route, 330 s, warm cache, CPU 1/6, 2 ms reads, miss-only compile model)

253 stall frames, 14.1 s (4.3 % of the run); the longest at a scene change is 114 ms. No on-demand compile, no draw
wait, no skipped draw.

| cause | ms in events | share |
|---|---|---|
| vblank pacing sleep after a late frame (a 30 fps frame that misses its slot waits for the next vblank) | 5867 | 50.3 % |
| guest: lifted code | 2105 | 18.1 % |
| record thread: replay CPU | 1023 | 8.8 % |
| decoding thread: parse, record calls, state, vertex | 1436 | 12.3 % |
| submit / present | 542 | 4.6 % |
| guest: kernel shim | 320 | 2.7 % |
| guest: file read (blocked) | 264 | 2.3 % |
| texture upload | 67 | 0.6 % |
| texture hash/decode | 33 | 0.3 % |
| GPU drain, zpack decode, pipeline wait | 0 | 0 % |

With the pipelines known, a scene change costs frames of 50 to 110 ms, not seconds: a frame is a few milliseconds of CPU
late and then sleeps a whole vblank. Texture decode, uploads, zpack and file reads together are under 4 % of the stall
time, so moving them to other threads would not show. At host speed (no CPU model) the same route has no stall frame
at all at the transition, cold or warm cache.

The rc10 console log agrees on what is left: of its first 30 `HITCH` lines, the 15 with a compile in flight
(`queue` > 0, no draw wait) carry 72 % of the hitch time.

Fight route (same setup, 420 s, cache warmed by the mission-1 route only): 258 stall frames, 20.7 s. One event stands
out, the first attacks at 320-339 s: 35 frames up to 436 ms, 7.7 s, of which 6.6 s is the record thread in draw waits
(46 on-demand compiles, 23 waits at the 410 ms frame cap, 647 skipped draws) for pipelines that the warming route never
drew. That is recipe coverage, the shader lever again; outside it the fight has the same 50-76 ms frames as above
(texture upload 71 ms and texture hash/decode 131 ms in the whole run).
