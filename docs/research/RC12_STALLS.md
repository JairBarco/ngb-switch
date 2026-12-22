# rc12 notes from the rc11 stall trace

From the host stall trace ([../perf/STALL_TRACE.md](../perf/STALL_TRACE.md)): with the pipelines known (warm cache), a
scene change on the mission-1 route costs frames of 50 to 110 ms, not seconds. Texture decode, uploads, zpack and file
reads are under 4 % of the stall time. Two leads are left; neither is proven on the console, so nothing changed in rc11
beyond the measurement.

## 1. Judder: frames of three vblanks paired with frames of one

With the CPU model at 1/6 speed, a quarter of the gameplay frames come in pairs of 50 ms and 16 ms instead of two of
33 ms (597 of one vblank, 2380 of two, 601 of three in 120 s). No time is lost: the average stays 30 fps and the game
speed stays 100 %. Inside the long frame the guest thread is asleep in the vblank wait for 25 to 44 ms: it is early,
not late. The spacing is the game's own frame limiter counting guest vblanks: a frame whose work crosses a vblank edge
flips one vblank late and the next one catches up. The wall anchor (`glue/vblank.cpp`) only sleeps when the guest is
ahead, so shortening that sleep would not move the game's count (and would fast-forward the game). At host speed the
same route has almost none.

- rc11 measures it on the console: `GFRAME_VBL n1.. n5p` in each diag block (flip spacing in vblanks, cumulative);
  `scripts/diag-summary` prints the shares and the upper bound of judder pairs.
- If the console shows it (n3 and n1 both above a few percent in gameplay): try a vblank delivery grace behind an
  off-by-default flag. When the guest vblank falls due while the game's frame is nearly done (its flip is expected
  within a few milliseconds, from the last frames' work time), hold the vblank interrupt until the flip or the end of
  the grace (4 ms at most), so the limiter counts two. Measure the spacing histogram, the game speed and the audio
  drift before and after; frames and audio must be identical with the flag off.

## 2. Guest thread time in system libraries at load

In the stall frames, 31 % of the guest thread's CPU-zone samples have a pc outside the executable (traps or libc), not
symbolised yet. The rc10 console log has `PUSHER lock_contended=804057 lock_yields=385457 lock_sleeps=10913` in nine
minutes, so the async pusher's DMA lock is the first suspect (the guest yielding while the pusher thread holds it).
Next step: symbolise those samples on the host (dyld shared cache), and log the lock's hold and wait times per scene
on the console before changing it.

## Not worth doing (measured)

Texture decode off the decoding thread, zpack decode on the I/O worker, batched uploads: 0.3 %, 0 % and 0.6 % of the
stall time on this route.
