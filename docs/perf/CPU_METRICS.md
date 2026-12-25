# CPU-lane metrics M1/M2/M3 and the A/B gate

Status: RC13 CPU lane, item C8 ([RC13 plan](../research/RC13_PLAN.md), section A). Code:
[`tools/perf/cpu-metrics`](../../tools/perf/cpu-metrics) (one run, or an A/B summary) and
[`tools/perf/ab-run`](../../tools/perf/ab-run) (interleaved A/B harness runs). Tests:
`tools/tests/test_cpu_metrics.py` (synthetic data only). Standard library only; nothing game-specific in either script.

## Metrics

| Metric | Meaning | Source |
|---|---|---|
| M1 | guest CPU ms per presented frame | `prof.txt` (`--profile-out`) and `flip.csv` (`--flip-log`) |
| M2 | % of flip intervals (`shown_ns` deltas) <= 34.0 ms; also the mean flip and the share over 50 ms | `flip.csv` |
| M3 | pusher share: top-of-stack samples of the pusher symbols over all active samples | macOS `sample` text (`sample.txt`) |

- **M1.** For each 10 s `PROF` scene, the guest-thread zones `lifted,shim,lock,mmio` (`--zones`) as a share of the scene's
  samples, times the scene's ms, summed over the window and divided by the flips in it. The share, not the raw count, is
  used: on the Mac harness under `--cpu-slow 12` the sampler gets far fewer than `hz` ticks per second (400 to 8000 per
  10 s scene), so counting a sample as 1 ms understates the guest.
- **M2** uses the same intervals as the flip log; it is not the console `UNDER30 m1_pct` (host presentation, strict
  33.3 ms, scene classes). Report both, do not mix them.
- **M3** reads the "Sort by top of stack" section. Pusher symbols (`--pusher-re`): `Nv2a::pull`, `Nv2a::run_pusher*`,
  `MethodRecorder::method`, `Nv2a::pgraph_method`, `PgraphTap::method`, `Kelvin::method_span`. Idle waits removed
  from the total (`--idle-re`): `__semwait_signal`, `__psynch_cvwait`, `__psynch_mutexwait`, `__workq_kernreturn`,
  `__ulock_wait`, `swtch_pri`, `mach_msg2_trap`. `n/a` without a sample file.
- **Device waits.** With the harness `report` (the run's stdout) next to the files, the run line adds the whole-run
  counters `dev_wait_ms` (guest time held behind a busy pusher, the RC12 hold cap), `dev_waits`, `hold_releases`,
  `lock_wait_ms` and `flip_wait_ms`; `ab` compares `dev_wait_ms` too (item C2).
  Since RC13 C2 the report also splits `dev_wait_ms` by what the pusher was doing when guest time was held:
  `dev_wait_decode_ms` (parsing), `dev_wait_flip_ms` (waiting for the renderer to take a flip),
  `dev_wait_uber_ms` (that flip wait while a draw waits for its pipeline) and `dev_wait_submit_ms` (while the
  renderer submits). Not in a flip wait, the pusher thread's phase splits the rest: `dev_wait_decode_ms` is only the
  time inside `run_pusher_l` (holding the device lock), `dev_wait_lock_ms` waiting for the device lock,
  `dev_wait_reserve_ms` waiting for tap ring room, `dev_wait_idle_ms` between chunks or waking. The seven sum to
  `dev_wait_ms` up to rounding; `ab` compares each. `NGB_PUSHER_CPU_TIME=1` (off by default, two clock reads per
  chunk) adds `pusher_run_wall_ms` / `pusher_run_cpu_ms` (wall vs thread CPU time of the chunks): a CPU time well
  below wall means the pusher was descheduled or spinning inside a chunk. Counters only.
- **Window.** The flip log covers the real-time part of the run (`--realtime-from-ms`), the profiler the whole run. They
  are aligned at the end (last flip = profiler end), so the default window is the flip log's span; `--from-s` /
  `--to-s` (seconds from the profiler start) narrow it, e.g. to a `sample` window.

```
python3 -I tools/perf/cpu-metrics run [--from-s S] [--to-s S] [--sample sample.txt] [--json m.json] RUN_DIR
cpu-metrics: m1_ms=11.706 m2_pct=56.21 m3_pct=22.38 guest_pct=29.41 mean_flip_ms=39.80 over50_pct=19.82 flips=4439 window_s=176.7 prof_window_s=176.7
```

## A/B gate (Mac model)

A performance claim for a CPU-lane item needs **n >= 3 runs per side, interleaved**, on the perf command (real time,
console-like pacing): `--pusher async --apu-pace wall-hold --cpu-slow 12 --profile 1000`, same route, same inputs.
One run is not evidence (M1 noise is about +-0.4 ms).

```
tools/perf/ab-run --n 3 --out DIR --lock LOCKDIR --sample-after 60 --sample-s 40 --name c1 A_BIN B_BIN -- \
    RUN_SCRIPT {bin} {name} {out} ...
```

`RUN_SCRIPT` is the caller's local run script (it knows the local inputs); `{bin}`, `{name}` and `{out}` are filled per
run and it must leave `prof.txt` and `flip.csv` in `{out}`. Runs go AB, BA, AB, ... With `--lock` each run is one hold
of the lock directory (owner file, released at exit, `--gap-s` 30 s before the next take; a `.lock-reserved` file next
to it blocks taking it). At the end it prints `cpu-metrics ab`: per side mean +- standard deviation and n, the B-A delta
and a verdict per metric: `gain` / `loss` when |delta| is over twice the pooled standard deviation with n >= 3 per side,
`noise` otherwise, `n<3` below three runs. `DIR/ab.json` keeps the rows.

A CPU-lane flag turns on by default only when **both** hold:
1. identity: `--pusher sync --deterministic-capture`, frames and WAV identical on the gate routes (movie, fight, long)
   and the guest counters equal; TSan clean for threaded changes;
2. this A/B: M1 (or M3 for a pusher item) `gain`, and M2 not `loss`.

## Baseline (main af2aec9a, fight route, rt from 300 s, n=1) [Mac model]

M1 11.7 ms over the whole 176.7 s rt window (guest 29.4 %); 11.3 ms over a 40 s mid-run window (50-90 s); M2 56.2 %
(mean flip 39.8 ms, 19.8 % over 50 ms); M3 22.4 %. The plan's 9.5 ms used another window and share; this kit's definition
(four zones, share-scaled, whole rt window) is the one to compare against from now on.

## Console

The console has no `sample`; M1 there is `GUEST_CLOCK` (thread tick count) over frames and M2 comes from the `UNDER30`
line and the flip log. The Mac numbers are a model: compare ratios, not absolute ms.
