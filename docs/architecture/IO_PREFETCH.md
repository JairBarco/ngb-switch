# File I/O: zpack read-ahead, decoded-block cache, overlapped reads

Status: implemented on the host harness (ADR 0030 item (m), PR #108). Console: the code builds in the game NRO and the
I/O worker is pinned there, but zpack itself is not enabled on the console yet (ADR 0020: compress stays opt-in, and
the game NRO does not link libzstd). Console numbers are open (marked U below).

## Problem

ADR 0020 cut every game file into 128 KiB zstd blocks. A read decodes every block it touches, synchronously, on the
guest thread, through a 1 MiB LRU. The title reads about 21 times per second in gameplay (ADR 0030 M1) and in bursts
on load screens. A decode costs about 0.25 ms per block on the M1 host (P) and several times that on the A57 (E), so
load screens and streaming reads turn into stalls of the one guest CPU.

## Design

```
guest NtReadFile ──► Kernel (file_io.cpp) ──► ZpackVfs (game/ only) ──► backend (PosixVfs / libnx)
        │  overlapped (event/APC, non-synchronous handle)     ▲  read-ahead tasks
        └──► I/O worker (io_worker.hpp) ───────────────────────┘
```

**One I/O worker thread** (`src/kshim/io_worker.hpp`) runs two FIFO queues: *urgent* (the guest's overlapped reads;
a guest thread may be waiting) before *background* (read-ahead decodes). It starts on first use. On the console it is
pinned by `io_thread_start_hook` to the presenter's core (core 2 in the #75 layout) at priority **0x2D**, below audio
(0x2B) and the presenter (0x2C) (`platform::io_core`, `kIoThreadPriority`; ADR 0030 (h)). On the host it is left to
the OS.

**Decoded-block cache** (`io::BlockCache`, `src/kshim/io_prefetch.hpp`): two LRU tiers with their own byte budgets.
*General* (16 MiB) takes streamed blocks; *hot* (4 MiB) takes the blocks of containers whose original size is at most
256 KiB, so a long stream never evicts the small, often re-read files. 20 MiB in total, inside the RENDERER.md §11
memory budget. A block inserted by read-ahead is flagged until first use, so used and wasted read-ahead are counted.

**Concurrent decodes without double work** (`ZpackVfs`): one mutex for the decorator's state, another around every
call into the backend (the host backends are not thread-safe); decodes run outside both, with a pool of zstd contexts.
Each block key is *absent*, *queued* (read-ahead waiting on the worker), *in flight* (some thread decoding it) or
*cached*. A reader that finds its block in flight waits for that decode instead of starting another; a reader that
finds it queued takes it over and decodes it itself (the worker later skips it). Read-ahead never changes the bytes a
read returns.

**Sequential detection** (`io::SeqDetector`, one per open handle): Idle → Candidate (one read seen) → Streaming (a
read starts where the last ended, or skips forward by at most one block). Streaming asks for a window after the read's
last block: 4 blocks (512 KiB), doubling per further sequential read up to 16 (2 MiB). A read that starts inside the
last one and runs past it keeps the window; a backward or far seek drops back to Candidate. A first read at offset 0
covering a whole block starts streaming at once (load screens read files from their start).

**Recorded prefetch list** (`io::PatternList`, optional): the first-touch order of (file, block) pairs from the user's
own scripted run. While the guest reads, the list follows it: a demand read found at list position *i* queues the next
16 pairs, including files the guest has not opened yet (their headers are read on the worker; up to 16 such containers
stay open). Made locally:

```sh
NGB_IO_TRACE=~/ngb-local/io/run.trace ngb-host-boot ... --input-script <your script>
tools/ngb io-prefetch-list --trace ~/ngb-local/io/run.trace --out <SD root>/ngb-io-prefetch.txt
```

The trace and the list hold game file names and the game's access order: game-derived, local only, never committed,
shipped or uploaded. Both commands refuse paths inside a git checkout.

Without any tool, the runtime learns the list itself (`NGB_IO_PREFETCH_LEARN`, on by default): the first-touch order of
this run's demand reads is written to the list path every 20 s and at exit when it holds more pairs than the loaded list.

**Scene prefetch** (rc11 P3, `KernelConfig::io_scene_window`, `NGB_IO_SCENE=<blocks>`, off by default; 64 is the
measured setting). The
learner also writes a `#scene` line before a first-touch read that comes `io_scene_gap_ms` (1000, `NGB_IO_SCENE_GAP_MS`,
0 = no marks) after the previous first-touch read, so each segment is one burst of new reads: one scene or zone load
(`tools/ngb io-prefetch-list --scene-gap-ms` does the same from a trace, on guest time). Older builds read `#scene` as
a comment. On a segmented list the plain 16-pair lookahead still runs, and on top of it:

- a read inside another segment of at least 8 pairs makes that segment the active scene when it missed the decoded-block
  cache or is one of the segment's first 4 pairs (the plain lookahead often has those cached already); a cached re-read
  further in, such as shared data, does not; shorter segments are streams that started on their own, which the
  sequential detector handles;
- reads in the active scene queue its pairs up to 64 blocks (8 MiB, half the general tier) ahead of the guest, each
  pair once, never past the segment's end (the list's next segment is the next scene of the run that recorded it, not
  necessarily the next one now);
- a scene switch bumps a generation: scene blocks queued for the old scene and not reached yet are dropped by the
  worker (files not opened yet are not even opened).

All of it is background work on the I/O worker (below the guest's overlapped reads) into the same bounded cache, so the
bytes a read returns and the guest-time completion points do not change (deterministic harness run, scene on vs off:
identical frames and WAV). Summary counters: `scene_switches`, `scene_queued`, `scene_cancelled`.

Harness A/B (rc11, realtime gameplay route 240 s, zpack game files, `NGB_IO_SLOW_BLOCK_US=3000`, list learned on the
same route): no list: IO blocked 1283 ms, max stall 47 ms, hit rate 0.934; plain list: 193 / 168 ms, 44 / 34 ms,
0.993; scene on top (64): 173 ms, 44 ms, 0.994, wasted read-ahead 1197 vs 572 blocks. Frames of 100 ms or more: 0-1
in every run (none from I/O). On a replayed route the plain list already covers the scene, so the window stays off;
it may help where the route differs from the learned one (console data, U).

**Overlapped reads** (`Kernel::read_async`, file_io.cpp). `NtReadFile` on a read-only drive (the game files) through
a handle opened without `FILE_SYNCHRONOUS_IO_*` that passes an event or an APC returns `STATUS_PENDING` (on a writable
drive a write, truncation, rename or shadow commit could race the worker's read of the same fd, and saves are small,
so the save path is untouched): the IOSB is set to pending, the event
reset, the file and event objects referenced (a handle closed meanwhile is fine), and the read is queued on the
worker into a host buffer. A deferred scheduler callback (`ISched::defer`, one per request, at least one clock unit
later) completes the *oldest* outstanding request: if the worker is reading it, it waits; if the worker has not started
it (busy, or not scheduled yet by the host OS), the callback reads it itself rather than wait for a thread wake-up.
Then it copies the bytes into guest memory, writes the IOSB, sets the event and queues the APC (`ISched::queue_user_apc`,
run at the issuing thread's next alertable wait as `ApcRoutine(ApcContext, IoStatusBlock, 0)`).

Guarantees: completion order is issue order; every guest-visible effect happens on the scheduler's thread at a point
fixed by guest time, so a run on the simulated clock still replays bit for bit (`tests/glue/test_glue_game.cpp`
checks the trace across repeats and fiber backends with overlapped reads on). Synchronous handles, reads without an
event or APC, and a scheduler without `defer` keep the old synchronous path.

**Stopping**: `IoWorker::stop()` lets the running task finish, joins, and calls every queued task once with
`cancelled = true`; an overlapped read cancelled this way completes with `STATUS_CANCELLED`. `~ZpackVfs` waits for its
outstanding tasks (queued read-ahead becomes a no-op); tasks hold containers weakly, so no task outlives the decorator.

## Configuration

`KernelConfig::io_*` (defaults above). Host overrides for A/B runs: `NGB_IO_ZPACK`, `NGB_IO_ASYNC`, `NGB_IO_PREFETCH`,
`NGB_IO_LEGACY` (zpack as before (m): 1 MiB cache, no worker), `NGB_IO_CACHE_MB`, `NGB_IO_HOT_MB`, `NGB_IO_READAHEAD`,
`NGB_IO_LATENCY_US`, `NGB_IO_PREFETCH_LIST` (default `<root>/ngb-io-prefetch.txt` when present), `NGB_IO_TRACE`
(absolute path outside any checkout). The harness prints an `io:` summary line at exit.

Non-blocking completion point (rc11 R10, off by default, `NGB_IO_NONBLOCK=1`, also from `ngb-env.txt`): when the oldest
overlapped read is not finished at its guest-time completion point, the point moves on by `NGB_IO_NONBLOCK_US` (100)
of guest time instead of reading it on the completion thread or waiting for the worker, so the other guest threads keep
running. Each outstanding read owns one completion callback and each callback completes the oldest read, so issue
order, IOSB, event and APC are as before; only the guest time of a completion can be later. After
`NGB_IO_NONBLOCK_MAX_US` (500000) of guest time past the first point it waits as before. Synchronous reads are
unchanged. The completion moment depends on host timing, so `--deterministic-capture` forces it off. Summary counters:
`nonblock`, `nb_defers`, `nb_fallbacks`. `NGB_IO_SLOW_US=N` (harness A/B only) sleeps N us before every guest file read
(a slow-SD-card stand-in). `NGB_IO_SLOW_BLOCK_US=N` (harness A/B only) instead sleeps N us per zpack block read from
the backend, one read at a time with the backend lock held: a slow card that read-ahead can hide (a demand read still
waits behind a read-ahead read in progress, as on a real card).

Pacing: a slice only helps while another guest thread can run. When none is runnable the simulated clock jumps to the
next point, which would run through the whole bound of guest time in no host time and then wait as before. A point
that arrives less than half a slice of host time after the previous one therefore first waits for the worker for up
to the rest of that slice (`nb_paced`, `nb_paced_ms`): guest time moves on no faster than the host's while a read is
outstanding. A read whose handle was closed completes normally (the request keeps the file object); a read the
stopped worker cancelled completes with `STATUS_CANCELLED` at the next point.

`blocked_ms` by cause: `sync_blocked_ms` (synchronous reads on the guest thread: the whole guest waits, with or without
the flag), `stolen_blocked_ms` (overlapped reads the completion point read itself) and `worker_wait_ms` (completion
points that waited for the worker). The flag can only remove the last two.

Memory budget: `Kernel::io_set_cache_mb(general, hot)` resizes the two cache tiers at run time (any thread; a smaller budget evicts the least recent blocks at once; false without an active zpack layer). The memory-budget owner uses it under pressure instead of a rebuild.

Guard: `scripts/check-no-game-data.sh` blocks `ngb-io-prefetch*` by name and any file whose first line is the trace or list header, whatever its name; `.gitignore` lists `ngb-io-prefetch*` and `*.iotrace`.

Trace format (v1): `F <id> <path below the root>`, `R <guest_ns> <id> <offset> <length> <got> <blocked_ns> <S|A>`,
`C <guest_ns> <id> <wait_ns> <worker_ns> <got>` (overlapped completion), and a `# summary` line.

### Latency policy at packaging (RC12 5.1)

`NGB_ZPACK_POLICY=<file>` (local, off by default) gives `ngb install` / `ngb package` a list of latency-critical files.
Each line is `independent <glob>` or `raw <glob>`: a relative tree path with `/`, matched case-insensitively, `#` starts a
comment, and the first matching rule wins. An `independent` file never references another file's block or a prefix
(zpack v2 deltas and cross-file duplicates are off for it, so every block decodes on its own). A `raw` file is also
stored uncompressed. Either way the decoded bytes are the same as the original's (the package verify checks the
SHA-256). With no policy the output is byte-identical to before. The list names game files: keep it local, next to the
package, never in the repository. Choose files from the IO trace or the zpack counters (`zp_req_mb` against
`zp_phys_mb`, `zp_decode_ms`, `zp_read_max_ms`).
### Request states (RC12 5.2, NGB_IO_REQ=1, off by default)

`src/kshim/io_request.hpp` keeps one record per block in flight: queued, reading, decoding, CPU-ready, uploading,
GPU-ready, failed. Rules:

- A second submit of a key coalesces with the first. Demand outranks audio streaming, which outranks speculative; an
  upgrade moves a queued request to the higher queue.
- A speculative submit is refused past `max_queued` or the speculative byte budget. A refused block is simply not read
  ahead.
- A demand submit is never refused: it pushes out the newest speculative request, or else counts an overflow.
- A demand reader that finds its block in flight waits for CPU-ready or failed. Failed is never ready: the reader reads
  the block itself.
- Eviction waits for the last pin.
- A scene change drops the queued speculative requests.

With `NGB_IO_REQ=1`, ZpackVfs sends every read-ahead block and every demand miss through the table. A block retires
once it is in the decoded-block cache (which owns the bytes) or has been copied to the reader. The IO line gains
`req_submitted`, `req_coalesced`, `req_upgraded`, `req_refused`, `req_displaced`, `req_scene_dropped`, `req_failed`
and `req_max_queued`. The uploading and GPU-ready states are for the renderer's consumers (5.3). The trace hook
(`set_trace`) is where lane T's event trace attaches IO spans.

## Measurements

See [docs/perf/FRAME_BUDGET.md](../perf/FRAME_BUDGET.md), section "zpack read-ahead and overlapped reads".

## Tests (synthetic data only)

- `tests/kshim/test_io_prefetch.cpp`: cache tiers and eviction, prefetch accounting, the detector's state machine, the
  list, worker priorities and FIFO order, stopping while a task runs, the start hook.
- `tests/kshim/test_io_async.cpp`: pending then completion with event and IOSB, issue-order completion with APCs,
  synchronous handles, a handle closed before completion, a stopped worker (`STATUS_CANCELLED`), teardown with reads
  outstanding, trace path refusal.
- `tests/kshim/test_zpack_vfs.cpp`: read-ahead on the worker, no read-ahead for random reads, the list prefetching
  unopened files, small files resident while streaming, readers waiting on in-flight blocks (four threads), stopping
  or destroying with read-ahead queued. Also clean under ThreadSanitizer.
- `tools/tests/test_ioprefetch.py`: trace to list, refusal inside the repository.

## Open (console, U)

Decode cost per block on the A57 at stock clocks; whether the worker on the presenter's core disturbs present
pacing; SD card read throughput for random 128 KiB reads; enabling zpack in the game NRO (libzstd portlib link).
