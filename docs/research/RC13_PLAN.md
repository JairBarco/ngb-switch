# RC13 plan: CPU, graphics, deko3d

Status: plan only, nothing is built yet. Written 2026-12-24 after the RC12 delivery.
Evidence tags used throughout: [console] measured on the founder's console, [Mac model] measured on the Mac harness with the
console-like settings, [estimate] reasoning or an older ADR number. No game data, addresses or captures in this document.

## Priority update (founder, 2026-12-24): deko3d becomes the target default renderer

- deko3d is now the MANDATORY target renderer; Vulkan (NXVK) becomes the optional fallback.
- Default flip gated by parity: no shipped build changes its default until deko3d passes go/no-go on the founder's console
  (full NXVK feature set: combiner, bump, shadow maps, vertex programs, movies, dyn-res/FSR1, MSAA/aniso presets, overlay/menu)
  and the identity/perf gates. Until then the shipped default stays Vulkan.
- The RC13 Renderer row ships both choices. After parity: default deko3d, "Renderer: Vulkan (fallback)", and automatic
  fallback to Vulkan if deko3d fails to start.
- Every graphics fix (workstream B) is designed for BOTH backends behind the GpuBackend interface; no Vulkan-only feature work.
- Lane order (3-agent cap): 1) deko3d Phase 0 (shim, DKSH gate, self-test chain, replay/compare), 2) deko3d slices
  (GPU vertex programs first: the longest item), 3) Graphics (G1/G2 kit, then backend-independent fixes). CPU (A) pauses after
  its current PR and resumes when a deko3d or graphics lane frees; Lex low-risk fixes run only in gaps.
- Estimates unchanged (honest): deko3d 10 / 14 / 22 working days, 3 / 4 / 6 console visits, about 17 / 31 / 55 calendar days
  at one visit every 3-7 days. The parity flip itself needs one extra confirmation visit after the last slice passes.
- Delivery freeze: no NSP or iCloud folder changes until the founder sends RC12 console logs and says go.

## Scope and sequencing update (founder, 2026-12-24, "hurry")

RC13 scope: deko3d as default (parity-gated) + Lex layering (lex-core / lex-platform-switch / lex-xbox-hw / game-ngb, ADR 0048)
+ Cheats tab + Renderer row with auto-fallback + help-text fix + graphics + CPU wins.

Lanes (3-agent cap, continuous, one owner per module, never two lanes in one module):
| Lane | Model | Owns | Work, in order | Effort |
|---|---|---|---|---|
| D-infra | Opus | dk shim, harness wiring, CI gates, self-test chain, replay/compare tools | P2 DKSH gate, P1 dk-on-Vulkan shim + frame diff, P4 self-test M0-M5, P5 replay, P6 compare | 10-13 d |
| D-render | Opus | src/switch/gfx_dk (DkNvRenderer), shader translation | GPU vertex programs/FF transform, BC textures, movies, shadows, bump, scale/MSAA/FSR, zero-copy present, frames in flight | 12-17 d serial path |
| Lex/UI | Sonnet | src/present + src/platform + src/overlay + settings + tools packaging | FIRST the renderer-adjacent boundaries (presenter, compositor, host_frames, memory budget behind GpuBackend: ~3.25 d, in step with D-render), then ADR 0048 steps in identity-gated small PRs, then Renderer row + auto-fallback, help-text fix, Cheats tab | ~8-12 d + ~7-9 d UI |
| Graphics | Sonnet | pgraph policy (backend-independent) | G1/G2 now; fixes after the founder's console run, for both backends | ~5 d, mostly after console run 1 |
| CPU | Opus | devices/pusher, kshim/sched hot paths | paused after its current PR; resumes in a gap | ~9-10 d with lanes |
Graphics and CPU share the third slot with Lex/UI when it is free; hot-path modules (pusher, sched, pgraph translator, apu) take one lane at a time.

Batched console visits (founder, 10 minutes or less of hands-on each, plus optional longer runs):
- V1 (about working day 8): ngb-dkprobe log; self-test chain M0-M3 on deko3d (boot, menu, intro movie, level 1); auto-fallback proof
  (NGB_GFX_DEKO3D_FAIL=1); 2 photos; Export logs. Also the graphics run 1 kit (5 fight variants, about 1 h) if not done on RC12.
- V2 (about day 12-14): deko3d S4 (shadows, bump, effects) self-test + photos; graphics fix verification fight; CPU A/B pair.
- V3 (about day 16-20): deko3d S5 perf + the full parity go/no-go checklist (every NXVK effect, overlay/menu, dyn-res/FSR, MSAA/aniso presets).
- V4 (after V3 passes): one confirmation run of the flipped default build.

Critical path: deko3d (D-infra -> V1 -> D-render slices -> V2 -> V3 -> V4). Lex/UI and graphics finish inside it.
If deko3d misses parity when everything else is ready, the supervisor decides: slip, or ship RC13 with deko3d opt-in.

## Testing policy (founder, 2026-12-24)

- The founder tests on the console first; no more 6-hour gates.
- Per PR: unit tests/ctest, TSan on the touched modules, and only the short identity routes the change can affect
  (card, fight 840, movie 3582; sync pusher, frames + WAV).
- Per batch, before a build goes to the founder: ~/ngb-local/rc13-fast-gate.sh, target 60-75 min. It does the candidate build
  (base runs cached per base commit), 4 short identity routes, TSan subset, SPIR-V pin, short stall run, 10-min soak, table.
- Full gate (FULL=1: all routes, 60-min soak, full TSan): once, for a final release candidate, and only if the founder asks.

## Summary

| Workstream | Goal | Primary metric (RC13 target) | Critical path | Founder console time |
|---|---|---|---|---|
| CPU | less guest CPU per frame, no behaviour change | guest CPU per presented frame in a fight: about 9.5 ms -> 8.0 ms [Mac model]; fight flips within 34 ms 56% -> 75% | about 20 days serial, 9-10 days with 3 lanes; PGO retrain last | 1-2 A/B runs with the profiler on |
| Graphics | remove the 40-75 ms GPU spikes in level 2 fights | GPU frames over 33.3 ms per minute in a level 2 fight: 3.75 -> 0.5 or fewer [console baseline] | about 5 agent-days plus 2 founder sessions; Ryu 4-6 days | run 1 (GPU_PASSES + profiler + 5 variants), run 2 (verify), Ryu captures |
| deko3d | the target default renderer: reach parity with Vulkan, then flip the default (Vulkan stays the fallback) | go/no-go vs Vulkan on the same console (section C, part g) | 10 / 14 / 22 working days (best/likely/worst), 3 / 4 / 6 console visits, about 17 / 31 / 55 calendar days at one visit every 3-7 days | 3-6 visits of 10 minutes or less each |

## Already decided for RC13 (from the founder, 12-24)

| Item | Scope | Size |
|---|---|---|
| Cheats tab | New Page::Cheats after General: one-time notice; master "Enable cheats" off at every launch (never persisted); rows only for patches verified for the detected disc hash; kill switches (master off, ZL+ZR+Minus chord, crash/safe start); "Block game saves while cheats on" default on; patch table in a user-local cheats.toml, the repo ships the mechanism and an empty example only. Open: whether guest save writes can be blocked. Details: ~/ngb-local/notes/rc13/design.md | 4-6 days |
| Renderer row | Settings > Graphics "Renderer: Vulkan / deko3d (experimental)" with help line and EXP tag; writes the backend choice through settings; restart prompt (NRO relaunch where Horizon allows, NSP: save, exit, ask to relaunch); deko3d start failure or crash-loop -> automatic fallback to Vulkan with a message | 1.5-2 days, needs the deko3d lane's start path |
| Help-text layout fix for large text | The RC12 help line (#410) must fit the menu at the large-text scale: wrap to at most 2 lines, shrink the list instead of overlapping the hint row, overlay goldens at both scales | 0.5-1 day |

## How the three workstreams fit together

- They run in parallel; the only shared resource is the one heavy Mac job lock (identity runs, builds).
- One founder session can serve several lanes: the graphics run 1 (GPU_PASSES + profiler + GUEST_CLOCK) also gives the CPU lane its
  console baseline; each deko3d visit package can carry the CPU/graphics A/B switches as extra ngb-env lines.
- PGO retrain (CPU C3) must come after every change to lifted code or runtime hot paths in RC13, so it is the last CPU item.
- A graphics shed that changes the image needs the founder's OK before default-on.

## Biggest risks

- deko3d: every slice needs at least one console visit (the Mac stand-in cannot run DKSH); a shader miscompile has no fallback
  compiler; a hang needs the founder. The outcome may be no-go: combat is GPU-bound at 11-14 ms and a new API does not change that.
- Graphics: a Mac replay cannot see a Tegra driver bug; fight spikes do not reproduce exactly, so variants need repeats; there is no
  Mac route with many shadow stages, so identity cannot cover the shed path.
- CPU: no single item gives the target; the gain needs several 2-5% items; bounds-check and PGO numbers need the console.

## What only the founder's console can validate

GPU milliseconds of any kind, the spikes themselves, shadow/MSAA/filtering/blending cost on Tegra, clocks and heat, NXVK clipping (Ryu),
real PGO I-cache gains, bounds-check cost on the A57, every deko3d slice, and the deko3d go/no-go.

# A. CPU workstream

Tags: [console] real card log | [Mac model] harness --cpu-slow 12 console-like | [estimate] reasoning/ADR number.
Fresh data: main af2aec9a, harness ~/ngb-local/etrace/hb-cpu (-O2, console layout, NOT PGO), run ~/ngb-local/etrace/runs/cpu13-fight{,.sample.txt,.raw,.stall.txt}.
Flags: fight.txt 420 s, rt from 300 s, --pusher async --apu-pace wall-hold --cpu-slow 12 --profile 1000 --profile-raw, NGB_IO_SLOW_US=2000. n=1. gameplay-long NOT rerun (one run per plan); lane T Dec 23 numbers reused.
Caveat: sample window overlapped phase changes (guest idle 400 samples/10 s at t 90-120); treat shares as +-3 pts. RC12_SPEC lives at ~/ngb-local/RC12-SPEC.md (not in repo docs/research on main).

## Goal
Cut guest-thread CPU per presented frame so fights hold 30 fps on a 1.02 GHz A57 with margin, and give the pacer/dyn-res (RC12 s6) more headroom. No behaviour change: every item bit-exact (movie 120 / fight 840 / long 1426 hashes + WAV, console_stray=0), flag-gated, scalar reference kept.

## Success metric
M1 (primary): guest CPU ms per presented frame = (lifted+shim+lock+mmio profiler samples) / flips, fight route, cpu-slow 12 model.
- Baseline now: guest non-idle = 23.8 % of wall in rt window (lifted 21.8, shim 0.8, lock 0.8, mmio 0.4) x 39.8 ms mean flip => ~9.5 ms/frame [Mac model]. Agrees with ADR 0041 A57 estimate 9.5 ms/frame [estimate].
- RC13 target: <= 8.0 ms/frame (-15 %) fight; gameplay-long same direction. Stretch 7.5.
M2 (outcome): % fight flips <= 34 ms in rt window. Baseline 56 % (flip.csv shown_ns deltas, 4440 flips; 880 = 20 % > 50 ms; mean 39.8 ms) [Mac model]. Target >= 75 %. NB UNDER30 m1_pct=89.3 uses a different metric (host presentation) - report both, do not mix.
M3: pusher thread CPU share: Nv2a::pull+run_pusher_l+MethodRecorder+pgraph_method+PgraphTap = 22.3 % of all active CPU now [Mac model]; target <= 15 %.
How measured Mac: same command as this run (etrace/samplerun.sh pattern, hb build of branch), awk over flip.csv + prof.txt category sums; A/B pairs interleaved, n>=3 (M1 noise ~+-0.4 ms; one run is not evidence). Kit (C8): `tools/perf/cpu-metrics` + `tools/perf/ab-run`, definitions and the gate in [CPU_METRICS.md](../perf/CPU_METRICS.md); with that kit the baseline reads M1 11.7 ms over the whole rt window (the 9.5 above used another window and share; compare against the kit's number).
How measured console: Settings>General 'Profiler in logs' (#384) on => PROF/HOT lines (Mac model has 1 kHz, card same sampler); GUEST_CLOCK diag line (#382: guest CPU ms via ThreadTickCount, device_wait ms, idle jumps) / frames => M1 [console]; UNDER30 line + flip log for M2; STALL_EVENT trace (#379) for cause shares. Founder: fight route 5 min, 2 builds (A/B NRO flag pairs), log pulled via ngb-local console-logs.

## Hotspot table (ranked by expected win, not by raw share)
Shares = % of all active CPU samples in the 40 s sample unless stated.
| # | Hotspot | Share | Evidence | Win est. (of guest CPU) |
|---|---|---|---|---|
| 1 | Lifted guest code, flat (top5 subs 002E5820 2.9, 0013F960 2.4, 00149CB0 1.8, 0013ED30 1.7, 0003AE90 1.5 = 10.3 %); whole 65 % incl rt helpers; 21.8 % of guest wall | 65 | [Mac model]; Dec 23 long route 44 % of stall time, fight 19 % [Mac model] | PGO retrain 3-9 % (A57 I-cache 10-15 % of lifted [estimate]); micro items below 1-3 % |
| 2 | Pusher interpreter+decode (pull 6.5, run_pusher_l 6.0, MethodRecorder::method 3.8, pgraph_method 3.8, PgraphTap::method 2.2) | 22.3 | [Mac model] post-#409; 14 % of critical path pre-#409 | off guest thread when async, but gates device hold + lock waiters; -30 % of it = ~6.5 % total CPU, -2..3 % guest wait |
| 3 | Device hold (device_wait_step) | 30 % guest fight pre-cap | [Mac model] lane T, [console] mechanism diag-007 | cap 5 ms merged (d47aad5f): speed 0.950->0.984, reanchors 125->66 [Mac model n=1]; card not reproduced. Residual not re-measured here (dev_hold 222 ms in the one trace event) |
| 4 | Guest memory bounds checks (ADR 0036) | ~5.6 of guest | [Mac model] ADR, rc2 lift, 120 s no-input run, 13.44 vs 12.73 CPU s; A57 unverified. NOT re-measured (needs lift rebuild, heavy) | fold/hoist could give 1-2 % (R3b alone +3.5 % worse; alias fold R4 -0.4 %) |
| 5 | Out-of-line guest access helpers ngb_v_store_b 1.1, ngb_gld*_b ~0.4, ngb_mld/mst ~0.2 | 1.7 | [Mac model] | inline fast path in generated C: ~1 % |
| 6 | kshim/sched: consume, fiber_swap 0.7, kernel_trampoline 0.3, fiber_of 0.3, on_entry/on_kernel_call, do_wait, queue_dpc, timer_push | ~3 | [Mac model] | lookup table + skip checkpoint work: ~1 % |
| 7 | Time reads: mach_continuous_time 1.0, thread_selfusage 0.4, clock_gettime/gettimeofday/steady_clock ~0.5 | 1.9 | [Mac model] ONLY (console uses armGetSystemTick, cheaper; F4 open) | Mac artefact; do not chase. Console cost unknown |
| 8 | libm sin/cos/atan2/tan (x87 fsin/fpatan) | 0.8 | [Mac model] | none (bit-exact needs libm) |
| 9 | memmove/memset/memcmp | 1.7 | [Mac model] | find big copies (CTX/ring) ~0.5 % |
| 10 | Guest 'io' blocked (file read) | 23.4 of guest wall | [Mac model] artefact of NGB_IO_SLOW_US=2000; console zpack read-ahead differs | not CPU; streaming lane (RC12 s5) |
| 11 | Render: record replay 9-13 %, submit/present 8 %, record CPU 9-11 %, parse 11-14 % of stall-frame time (Dec 23, pre-#409) | - | [Mac model] lane T | MoltenVK part belongs to deko3d lane; parse part = row 2 |
| 12 | Texture decode 0.7, vertex 0.9, apu buf_hash 0.2, hash64 0.2, Apu 0.3 | <1 each | [Mac model] | NEON here is below 5 % on every route; skip unless loading spikes (below) |

Rule: only rows 1, 2, 3(residual) and 4 can reach >= 5 % of guest time. Everything else is <= 3 % each; bundle only when cheap.

## NEON / vectorisation
- Already NEON: hash.cpp, apu_mixer.cpp, vtx_index.hpp, movie mc/idct/colour, SSE-as-NEON in generated C (PERF-14: -2.6 % instr).
- Not NEON: nv_texture.cpp (swizzle/unswizzle/format convert; 0 intrinsics), image.cpp, ngb_mv_coeffs/mb (movie VLC/macroblock, scalar by nature).
- Measured shares say none reaches 5 %. Texture convert is a loading/streaming-spike item (stall frames, not steady fight): do it for spikes, not for M1. Size 2-3 d, gated by byte-identical texture dumps.
- Lifted x87/MMX/SSE: no further vectorisation without changing numerics; not recommended.

## PGO / LTO
- Profile installed Dec 24 01:05 (run-all, 4 routes; gates: frames+WAV identical, counters 0 diff; 'play' UNDER30 counters flagged false positive). Mac wall play 601->565 s (-6 %) [Mac model]. A57 gain console-only.
- Refinements: (a) train on the post-#409 pusher + hold-cap runtime and re-lift exactly as shipped; stale profile = silent coverage loss (ADR 0042 0 mismatch check must pass); (b) add legs: combat, transitions, FMV (#402 --extra exists), loading (io path); (c) -fprofile-partial-training / hot-cold split to keep .text +12 % in check (iTLB on A57, 34.6 MB); (d) function ordering by HOT list (hot 100 funcs = 80 % of lifted time, ADR 0030c) via -freorder-functions / linker order: est 2-4 % lifted on A57 [estimate]; (e) check LTO partition count vs build RAM. Mac cannot show I-cache/iTLB: cachegrind A57 proxy gives instructions and L1I misses only.
- Cost: retrain 1 d + one 55-min hold; gate 1 d. Needs a frozen lift (any lifter change => retrain).

## Work items
| ID | Item | Days | Deps | Parallel? | Risk |
|---|---|---|---|---|---|
| C1 | Pusher interpreter pass 2: batch runs of methods per subchannel (Kelvin::method_span path), drop per-method MethodRecorder/PgraphTap virtual+vector push, prefetch ring, avoid memmove of method blobs; flag NGB_PUSHER_FAST (default on after gate) | 4 | none; builds on #409 | yes (src/devices, src/pgraph) | bit-exactness of recorder order; async ordering/TSan. Gate: 3 identity routes + TSan |
| C2 | Device-hold residual: re-measure hold 5 ms under fight+long with GUEST_CLOCK/dev_wait_ms (#403); if >=5 % remains, notify-based wake instead of poll; adaptive cap by NV2A queue depth | 2 | C1 data (same trace) | yes with C1 reading only | speed regression in non-fight scenes; reanchor counts. Console confirms |
| C3 | PGO v2: retrain on current main lift + legs + function order | 2 + 1 hold | after C1/C4/C5 land (profile must match code) | no: last | stale profile; gate false positives (UNDER30 wall timing) |
| C4 | Bounds-check A/B on A57: build lift with R3b/R4 switches {NGB_RANGE_BASE,NGB_ALIAS_MASK} (existing), plus new inline fast path for ngb_v_store_b/gld*_b (row 5); measure instr + cachegrind; ship the console winner | 3 | needs gen rebuild (heavy hold, ~ lift time) | yes (own build dir) | R3b alone was +3.5 % instr; keep checks (ADR 0036 no fault path: never elide for non-stack) |
| C5 | kshim/sched hot-path trims: table lookup for kernel call dispatch, fiber_of cache, skip timer_push when empty, batch checkpoints; ADR 0041 R-items style, flagged | 2 | none | yes (src/kshim, src/sched) | scheduler determinism: compare guest counters (264) |
| C6 | Back-edge checkpoints for call-free lifted loops (re-lift): fixes guest time standing still => reanchors | 3 | re-lift => forces PGO retrain; shares RC12 sched lane | after C4 (one lift change batch) | lift diff size; slows tight loops; only if reanchors persist |
| C7 | NEON texture convert/swizzle (nv_texture) for loading spikes | 3 | none | yes | texture identity dumps; low M1 value |
| C8 | Measurement kit: script computing M1/M2 from prof.txt+flip.csv, committed under tools/; add to gate | 1 | none | yes, do first | none |
Total: ~20 d serial, ~9-10 d wall with 3 parallel lanes (C1+C2, C4+C6, C5+C7+C8). Critical path: C4/C6 lift change -> C3 PGO -> gate. C3 hold 55 min + gate 90 min; heavy Mac holds are the real bottleneck (one hold each: C4 build, C3 train, per-item A/B n=3 = 3 holds).
Expected: C1 -2..3 % guest wait, C3 -3..9 % lifted, C4 -1..3 %, C5 -1 %, C2 0..5 % => M1 9.5 -> ~8.0-8.5 ms (-10..15 %) [estimate]. Honest: no single item is a 20 % win; PGO + pusher dominate.

## Risks
- All gains on Mac are a proxy: M1 baseline 9.5 ms equals ADR estimate by coincidence of model; I/O 23 % blocked share is a harness constant (NGB_IO_SLOW_US).
- Mac `sample` shows system libs; MoltenVK time under-attributed (0.1 % here) because render threads mostly wait; do not use it for GPU side.
- Pusher speedups may just expose GPU/fence waits (flip_wait 14.9 s at 2.25x on card [console], fixed by dyn-res #367); CPU wins only matter where guest is the bottleneck: fights where guest >33 ms (diag-007: 59 of 98 level hitches guest [console]).
- PGO invalidated by every lift/runtime change; schedule it last, freeze lift first.
- Hold-cap 5 ms: Mac n=1 gain not reproduced on the card; keep NGB_SCHED_DEVICE_HOLD_MS switch.

## Console-only validation (founder)
1. M1/M2 on the card for fight + gameplay-long with profiler on: build A (RC12 default) vs B (RC13 flags), 5 min each; GUEST_CLOCK ms/frame, UNDER30, PROF/HOT lines.
2. PGO benefit (I-cache/iTLB): PGO on/off NROs, same route; the only valid number.
3. Bounds-check cost on A57 (ADR 0036 'unverified'): C4 variants as separate NROs, GUEST_CLOCK ms/frame.
4. Device hold cap residual on card (not reproduced on Mac).
5. armGetSystemTick cost (F4) decides time-read changes; A57 proxy factor 10 (G2).
6. Thermal/clock state (OC_SAMPLE) logged, so A/B pairs run at same effective clock.

# B. Graphics workstream

Written 2026-12-24, read-only on repo (origin/main af2aec9a = RC12). No Mac job run. Tags: [console] = in dec23/dec23b logs,
[Mac model] = host harness/ratios only, [estimate] = my guess. Graph not queried; sources = docs + logs + rc11-state.

## 1. Goal
Level 2 fights: no GPU-caused frame > 33 ms (30 fps lock holds). Ryu looks right on console. Image change only when A/B proves gain.

## 2. Metric (measurable, console)
- M-A "GPU spikes/min" = flips with gpu_ms >= 33.3 per minute of level-2 fight.
- Baseline [console]: diag-007 level min 5-12: 30 HITCH with_gpu (gpu_ms 42-75) in 8 min = 3.75/min. Only hitches >= 50 ms (first 30
  printed) are logged, so 33-50 ms spikes are UNSEEN. Real baseline unknown until G1.
- Target: <= 0.5/min, max gpu_ms <= 33 in 10 min fight, UNDER30 p99 <= 40 ms (diag-007 p99 200.9 incl. movie).
- Same fight, same save, same preset (Custom: 2.25 ceil, 2x MSAA, 8x AF, 60 target), GPU clock logged (OC_SAMPLE gpu_mhz; diag-007 was 614 not 921).
- Read with: ~/ngb-local/tools/lagsum.py (HITCH with_gpu, FRAMES, GFRAME_VBL) + new GPU_SPIKES line (G1) + GPU_PASSES table.

## 3. Hard facts from logs
- [console] diag-007 level: gpu_ms 10.6-16.0/flip mean, draws 330-445/flip, blended 33-73/flip, fence 0.03-1.8 ms. Mean is fine; spikes are 1-3 frame bursts.
- [console] spike frames: gpu 42.3/74.8/58.5/46.9/49.0/59.9/45.9, render_busy 23-72, guest_wait 31-134 ms (GPU spike stalls guest via device hold + fence).
- [console] dyn-res sat at floor 1.0 (362 s of 414 s). No headroom left to shed pixels. 15 scale changes total (each recreates targets).
- [console] UNSUPPORTED shadow_map cumulative 9k, 27k, 56k, 103k, 165k, 217k, 240k, 297k over 8 block prints: 9-62k stages/min. Blocks
  hold ~1400-2000 flips, so ~25-35 shadow-map stage uses per flip in the heavy blocks [estimate: stage-uses, not passes].
- [Mac model] Mac routes see <= 1 shadow-map stage/frame (RENDERER.md PCF note). So Mac cannot show shadow cost. This is the gap.
- [console] GPU_PASSES: ZERO lines in dec23 and dec23b (grep). The tool exists (NGB_PGRAPH_GPU_PASSES=1) but was never on. We have no per-pass
  console GPU data. Every cause below is a hypothesis until one run with it on.
- [console] pipelines fine: 878 recipes, 877 prewarmed, with_worker_compile 1. But uber_draws 1->1646, fallback_frames 1372 (draw on uber twin).
- [console] UNSUPPORTED bump*1584/1614 total in 12 min: tiny count.

## 4. Ranked causes of 40-75 ms GPU frames
| # | Cause | Evidence | Confirm | Odds |
|---|-------|----------|---------|------|
| 1 | Shadow-map lookups (PCF 4-tap texelFetch) on ~30 stages/flip, every lit draw in lvl-2 rooms/fights, at 2x MSAA fill | [console] stage counts; [estimate] cost. Mac blind | (a) GPU_PASSES: main-target pass ms + uber/blended share at spike vs calm flips. (b) A/B same fight: Shadows Low (1 tap) vs High. (c) PCF budget 24 + spike 33.3 env (shipped, opt-in): read `shadow_pcf_shed_frames`, with_gpu | high |
| 2 | Blended overdraw: fire/blood/ninpo/particles, 2x MSAA, 8x AF at floor 1.0 | [console] blended 33-73/flip; spikes in fights (t=382, 469, 550, 596, 601) | GPU_PASSES blended draws per pass; correlate spike t with fight/ninpo; MSAA off A/B; AF 8->4->1 A/B (NGB_PGRAPH_ANISO) | high |
| 3 | Dyn-res target recreation (scale change, MSAA twins, contents lost then re-clear) | [console] 15 changes vs 30 spikes: cannot be all. Cheap to rule out | G1 adds scale-change flag + t to HITCH/DYN_RES; check spike within 1 flip of change | low-med |
| 4 | Uber-twin draws (UBO interpreter, heavy on Tegra) for states without specialised pipeline | [console] fallback_frames 1372 (~6% of flips), uber_draws 1646 | GPU_PASSES uber share per pass; HITCH carries uber_draws delta (G1) | med |
| 5 | Scene-entry texture upload / re-upload (326 re-uploads, 10 of 768 MB used) | [console] 5 hitches only | with_tex_upload already logged; keep-warm = LOCKED30 5.5 | low (5/98) |
| 6 | Fixed per-pass cost of small targets (384x384, 192x192 effect/shadow targets, ~25% of GPU on Mac) | [Mac model] FRAME_BUDGET rc8 table | GPU_PASSES per target class on console | med (steady, not spike) |
| 7 | Bump, movie FSR, aniso, movie scale | bump count tiny [console]; FSR+scale cap only in movies (#336, #400; movie 177 hitches fixed by #367/#400 [Mac model]); AF constant cost not spike | AF/bump A/B in same run; bump = NGB_PGRAPH_BUMPMAP=0 | low |
| 8 | GPU clock 614 vs 921 request / stock 460 | [console] OC_REVERT, sys-clk (#365 detect) | OC_SAMPLE per run; rerun with same clock | variable, not cause |
Not GPU lane: 59 "guest code" hitches (stall lane; GUEST_CLOCK/trace/DEVICE_HOLD=5 in RC12 aim at them). Re-check dec-RC12 logs first.

## 5. Cheap wins first (no/low code, all need the founder's console)
W1 One instrumented run, zero code: ngb-env NGB_PGRAPH_GPU_PASSES=1 + Settings > General "Profiler in logs" (#384). Gives lvl-2 pass table + UNDER30 cls=fight. Prereq for everything. 0.1 d.
W2 Same run, 5 variants of the same fight save, 5 min each (script a card of ngb-env files): base; PCF budget 24 + spike 33.3; Shadows Low; MSAA off; AF 4. 0.5 d prep.
W3 texture_detail=low (documented, never tried, wants >= 0.3 ms): add to W2 matrix.
W4 Dyn-res floor below 1.0 for Custom/Balanced when GPU spikes persist (ladder 0.875/0.75/0.6 exists, gated to <=720p presets). Image change, sup call. 0.5 d.
W5 Release-note ask: ship GPU_PASSES + profiler ON by default in diag for RC13 (cost: timestamps after fence, no stall; frames identical 690/690). 0.3 d.
Rule: no default change without W2 numbers (spikes/min, mean gpu_ms, image diff on the capture frame).

## 6. Work items
| ID | Item | Days | Deps | Parallel | Risk |
|----|------|------|------|----------|------|
| G1 | GPU_SPIKES diag: per block count gpu_ms >33.3 / >50 per scene class; HITCH/spike lines add shadow-stage count, blended, uber draws, scale-change flag, tex uploads, MSAA, clock; DYN_RES t_s | 1 | none | with G2 | low, diag only |
| G2 | Founder run kit: ngb-env variants + checklist + extra lagsum.py spikes/min | 0.5 | G1 | with G1 | low |
| G3 | CONSOLE RUN 1 (founder, ~1 h): W1+W2 on lvl-2 fight | 0.3 founder | G1,G2 | - | needs a save at a repeatable fight |
| G4 | Analyse run 1, rank causes with numbers, pick fix | 0.5 | G3 | - | - |
| G5a | Shadow cost fix: cheaper PCF per draw (1 tap for small/far draws, adaptive), or default budget/spike shed ON, or shared shadow-lookup hoist | 2-3 | G4=cause1 | with G5b | image change; identity needs Mac fight route (shed unit-tested only) |
| G5b | Overdraw cap / particle shed (blended pixel budget, shed before submit) | 2-3 | G4=cause2 | with G5a | image change, high |
| G5c | Dyn-res: no step during fights, warm-start targets, panic = step 2 | 1 | G4=cause3 | yes | low |
| G5d | Uber fallback: prewarm uber-heavy states first, count uber GPU share, avoid uber for blended | 1-2 | G4=cause4 | yes | med (pipeline order) |
| G6 | Pre-submit cost model + preemptive shed (LOCKED30 5.4) | 3-4 | G4, G5a/b | after | high; only if reactive shed is too slow (spikes are 1-3 frames) |
| G7 | Texture keep-warm (LOCKED30 5.5) | 1 | none | yes | low; only 5 hitches, low value |
| G8 | Console run 2: verify fix, same fight, 10 min | 0.3 founder | G5 | - | - |
| R1-R5 | Ryu plan, section 7 | 4-6 total | founder capture | parallel to G | see below |
Critical path GPU: G1 (1) -> G3 (founder) -> G4 (0.5) -> G5 (2-3) -> G8 = ~5 agent-days + 2 founder sessions. Ryu parallel.
Mac use: G1/G5 need identity runs (fight/long/movie, sync pusher, hash vs gate). Those take the heavy lock. This plan runs none now. CPU lane first, G lane second; G5a needs a Mac lvl-2-like stress route (see 8).

## 7. Ryu broken-look plan (capture tool: #363/#364, Lab "Capture next frame", ngb-scene-tool replay, ngb-vk-replay)
Known [Mac]: sliver survives. Ruled out: DRAW_CACHE on/off 0/150 diff; GPU VP vs CPU interp <= 1 LSB on 50/180 draws; out-of-range ARL rel_oob=0 over 67.7M verts; xemu has same ARL; shadows lit vs map (no geometry change); scale toggle 2.25<->0.6 clean (952/959). Mac level-1 routes only. Level-2/console-only => suspect Tegra/NXVK driver or data we never see on Mac.
What we need from the founder (one 20 min session):
 1. Exact spot/time where Ryu looks wrong, plus a phone photo or video of the SAME moment (ground truth). Say which build, preset, scale, MSAA.
 2. 3 captures while it is visible (Lab > Capture next frame, ~22 MB each, SD capture folder). If the sliver flickers, the next frame may be clean: take 3-5. Also 1 control capture in a clean place of the same room.
 3. Console A/B at that spot, photo each: NGB_PGRAPH_GPU_VP=0 (CPU vertex programs); MSAA off; DRAW_CACHE=0 (NGB_PGRAPH_DRAW_CACHE=0 check name); Shadows off; scale fixed 1.0 (NGB_DYN_RES=0). This is 15 min and may decide driver vs ours with no replay.
 4. Copy files by hand (game data: never upload/attach/CI; user hands them to the Mac).
Mac steps (needs the lock, ~2 h CPU, one run at a time):
 R1 (0.5 d) zstd -d; replay on CPU ref (`ngb-scene-tool replay --capture F --out D`) and Vulkan (`ngb-vk-replay`), both with `--passes 2`. Compare each to the founder photo. Outcomes:
   a) Vulkan replay shows sliver -> our bug, bisect (R3). b) CPU ref shows it, Vulkan not -> VP path. c) Both clean -> Tegra/NXVK-only (d).
 R2 (1 d) per-draw tool: `--dump-draw N` (colour + clip-space verts) so CPU ref and Vulkan diff draw-by-draw; list draws touching Ryu pixels; print per draw: min |w|, max |xy/w|, NaN/denorm count, index range, vertex program id, uber/specialised, blend, depth, shadow stage. Flag |w|<1e-3 or |xy/w|>guardband (flung-vertex signature).
 R3 (1-2 d) if a/b: bisect to first bad draw, fix, check 150/150 identity on fight+long.
 R4 (1-2 d) if c (Tegra only): hypotheses [estimate]: near-plane/guard-band clipping differs (Maxwell vs Apple), VP shader fma contraction / missing NoContraction/invariant on gl_Position, denormal flush, w=0 skinned vertex, depth clamp, 16-bit index overrun. Console-testable fixes behind env flags: CPU VP for skinned draws only; clamp w; invariant position; CPU guard-band clip of suspect triangles. Founder photo A/B each.
 R5 (0.5 d) add .ref.png on console capture (presented frame next to capture) so every future capture has its own ground truth. Also capture records settings/clock.
Replay limit: render targets from earlier frames come from guest bytes, history effects differ; `--passes 2` partial fix. If capture lands on a flicker-free frame it proves nothing; keep the control frame.
Risk: Mac replay cannot see a Tegra driver bug; then R4 runs on console only (founder A/B, 2-3 builds). Budget 4-6 d incl. 2 founder rounds.

## 8. Dependencies and parallel work
- G1 and R2/R5 touch different files (diag/host_frames vs capture/scene_tool): parallel, 2 agents.
- G5a image change needs a Mac route with many shadow stages. Build one from the capture of lvl-2 fight (replay x N flips) or add synthetic stress to scene_tool; else identity only covers lvl-1 (shed path unit-tested only today).
- Stall lane/CPU lane share the Mac lock and the console (guest-code hitches 59 vs GPU 30): founder runs once for all lanes if the env file has GPU_PASSES + profiler + GUEST_CLOCK.
- deko3d lane (RC12 opt-in): all console GPU numbers are NXVK only; deko3d different. Repeat W2 only if deko3d becomes default.
- No deps on audio.

## 9. Risks
- GPU_PASSES overhead on console unmeasured [Mac: 0 stall, frames identical]; check mean gpu_ms with it on vs off in W2.
- Spike cause may be driver (Tegra shader recompile/clock ramp), not ours: GPU clock sag 614->460 under thermal, sys-clk 300 ms re-asserts. Log gpu_mhz per spike (G1).
- Shed fixes only react after spike 1; 1-3 frame bursts need G6 (pre-submit) to remove the first frame.
- Every shadow/overdraw cut changes the image: needs identity-vs-frames and founder OK.
- Single founder fight is not reproducible: build a save at the fight start before W2, 3 repeats per variant (n=1 is noise: Mac variance runs showed +-0.025 speed).
- 33-50 ms spikes may be 3-4x more numerous than the 30 logged. Count could jump after G1; target stays.

## 10. Console-only (cannot validate on Mac)
- Any GPU ms (M1 ~10x faster, ratios only), shadow/PCF/MSAA/AF/blended cost on Maxwell, spikes themselves, clock/thermal, NXVK/driver clipping (Ryu), FSR cost on Tegra, dyn-res feel, PresentScheduler/FIFO behaviour, sys-clk interaction.
- Mac can verify: identity (no image change when flags off), unit tests of shed logic, CPU/Vulkan replay of a capture, counters/diag format, crash-free.

# C. deko3d workstream


2026-12-24. Planning only. Base: origin/main af2aec9a (#404 seam, #405 first slice). Caveman.
Sources: docs/research/DEKO3D.md, src/pgraph/gpu_backend.hpp, src/switch/gfx_dk/dk_renderer.{hpp,cpp},
src/switch/dkprobe/dkprobe.cpp, src/pgraph/vk_renderer.hpp, vk_compositor.hpp, host_frames.cpp, src/switch/boot/*.
Truth today: nothing has run on a console or an emulator. "Compiles/links" only. Days = working days, one agent.
Constraint: founder is Mac-only most of the time; console only in short home visits, one every 3-7 days. No remote rig.
Legal: game data stays local (Mac or console SD). Only logs + hashes move; nothing to CI, nothing committed.

## Phase 0: Mac-side stand-ins + batched console visits

| Piece | What | Days |
|---|---|---|
| P1 dk-on-Vulkan shim | `libdk-vkshim` (host only): the dk* subset DkNvRenderer uses (~40 calls: device/queue/memblock/cmdbuf/image/sampler/descriptor/barrier/fence/draw) on Vulkan/MoltenVK. DkMemBlock = VkBuffer + GPU-address map; DkImage = VkImage; cmdbuf records into a list replayed as Vulkan cmds; dynamic state -> cached VkPipelines (or EDS where MoltenVK has it). DkShader: DKSH is not runnable, so the shim keys each DKSH by source name and binds the SPIR-V of the SAME GLSL. Harness `--renderer dk-shim`; frame-diff vs VkNvRenderer on the deterministic routes (sync pusher) | 4-6 |
| P2 DKSH gate | uam compile of ALL shaders x permutations (15 base, bump twin, FF/VP, every recipe of the shipped list + console cache 506, quality variants) in the devkitA64 image; fail on reject, new warning, GPR/local-mem growth. CI + `ngb install` | 1 |
| P3 Ryujinx eval | Ryubing fork: active, macOS Apple Silicon/universal builds. NRO via File > Load Application. deko3d drives nvservices + Maxwell 3D like NVN, which Ryujinx emulates, so the probe should start; NO source confirms deko3d homebrew works. Needs prod.keys (local) + firmware dumped from the founder's console (local). Probe only, no game files. ~100 MB app, not heavy | 0.5-1 |
| P4 self-test chain | In every package: `NGB_SELFTEST=1` (Settings > Lab or env line). Unattended, scripted pad input keyed on flip count (console port of host-boot `--input-script`), game_speed on, sync pusher. Modes chained with libnx `envSetNextLoad` (relaunch self, no human): M0 forced-fail fallback check, M1 NXVK reference route (writes captures + tile hashes to SD), M2 deko3d CPU-transform (S1+S2), M3 deko3d GPU VP/FF + BC + pack (S3), M4 + shadows/bump (S4), M5 perf mode (S5), each = boot -> menu -> intro movie -> level 1 ~90 s. At fixed flips: `read()` -> 16x16-tile mean/var + perceptual hash -> `SELFTEST` lines. Watchdog: no flip 20 s -> log + exit -> chain resumes next mode (state file on SD). Mode not built yet = skipped | 2.5-3 |
| P5 dk-replay | `ngb-dk-replay` NRO, last chain step: replays M1's NXVK captures on deko3d on the console, per-capture PASS/FAIL vs M1 tile hashes. Captures never leave the SD | 1.5 |
| P6 Export + compare | One button: Settings > Export logs bundles diag + SELFTEST + dkprobe log into one SD file. Mac `scripts/dk-selftest-compare`: deko3d modes vs M1 (same console; Mac MoltenVK is not the reference: driver/compiler differ) -> PASS/FAIL table | 0.5 |

Shim catches: state translation (blend/depth/stencil/cull/mask/scissor), descriptor slots + dirtiness, ring wrap and
GPU-address arithmetic, flush/fence order, frames-in-flight reuse hazards (Vulkan validation layers), resource lifetime,
eviction, RTT/zeta-as-texture plumbing, readback, VP/FF ring + state-block layout (via SPIR-V of the same GLSL), the
compositor and present seam logic. Shim cannot catch: uam/Maxwell miscompiles (no DKSH runs), DKSH binding mismatches
(P2 reflection goldens instead), image layout/tiling/format quirks, origin/winding flag semantics (the shim interprets
them), deko3d API misuse the real driver rejects, timing, memory. A shim pass = "logic right", not "console right".
Visit protocol (founder, <=10 min attention, ~30 min wall): copy package (or NSP update) at home; launch ngb-dkprobe
(1 min); launch game with self-test, leave it docked on the charger; glance at 2 checkpoints (menu, level 1) and take
2 photos on deko3d modes; Settings > Export logs; send the export file + photos. Crash/fatal screen: photo, relaunch,
the chain resumes. Each visit tests every slice the package has built in, so slices are never one visit each.
Emulator (P3) = start / roughly render only: no pixels proof, no perf.

## (a) Inventory vs the Vulkan renderer (features the game uses)

Status: E = exists (compiles, untested), P = partial, M = missing. Days = to console-verified.

| Feature (game use) | Vulkan | deko3d | Days |
|---|---|---|---|
| Device/queue/memory, clears (colour/zs, scissored), error callback -> fatal() -> CPU ref fallback | yes | E | 0.5-2 (S0/S1 fixes) |
| Pre-transformed draws, uber combiner (pgraph.frag 86 KB) | yes | E | in S1 |
| Blend/depth/stencil/cull/colour mask/scissor/window clip, two-sided, front-face winding | yes | E (winding unverified) | 0.5 |
| RGBA8 textures + mips, samplers, LOD bias, palette/YUV via Kelvin CPU decode | yes | E | in S1 |
| Render-to-texture (haze, blur, reflections) | yes | E | 0.5 |
| Readback `read()` (fb presenter, captures, self-test hashes) | yes | E | - |
| Specialised combiners (66-program pack, select per draw) | pipelines + prewarm | E (load/select); M `ngb install` build+place | 1 |
| GPU FF transform `draw_ff` (lighting, fog, texgen) | yes | M (shader compiles) | 2-3 |
| GPU vertex programs `draw_vp` (skinning, most of the game) | yes, default | M (shader compiles) | 1.5-2 |
| Upload ring + index generation (render split raw draws) | yes | M | 1 |
| BC1-3 textures native (DXT) | yes | M (CPU decode) | 0.5-1 |
| Movie frames ring (intro/cutscene FMV) + movie FSR | yes | M (BGRA no cache) | 1-1.5 |
| Shadow maps (zeta as compare texture, 2x2 PCF, PCF budget) | yes (`SHADOWS=map`) | M (reads lit) | 1-1.5 |
| Bump-env twin (water/heat haze) | yes | M (plain lookup; pgraph_bump.frag compiles) | 0.5-1 |
| Internal resolution scale + dyn-res hooks (Stable30) | yes | M (`set_quality` ignored) | 1-1.5 |
| MSAA + resolve, anisotropy | yes | M | 1 |
| Zero-copy present (`snapshot_frame`, own swapchain in game) | yes (ping-pong) | M (CPU copy per flip) | 2-3 |
| Compositor: overlay, sharp-bilinear, FSR EASU/RCAS | VkCompositor | M (shaders compile) | 2-3 |
| Frames in flight (3 contexts, fences, deferred destroy) | yes | M (`dkQueueWaitIdle` per flush) | 2-3 |
| Texture/target eviction in budget, mem_budget entry | yes | P (drop all over budget) | 1-1.5 |
| Counters, GPU timestamps, per-pass timing, overlay lines | yes | M (zeros) | 1 |
| Pipeline cache/prewarm/seed | yes | N/A (no pipeline objects: no hitches) | 0 |
| Settings Lab switch (menu goldens, en/es) | - | M (env line only) | 1 |
| Startup + forced fallback to NXVK | - | E (host-tested) | 0.5 (console proof) |
Dev total ~22-30 agent-days + Phase 0 ~10-13; split over 4 lanes it is not the calendar (see h).

## (b) Vertical slices (each validated by a self-test mode, many per visit)

| Slice | Entry (Mac) | Exit (from the export unless noted) | Founder checks |
|---|---|---|---|
| S0 probe | P2 green; probe in package | `DKPROBE result=PASS frames>=120`; M0 `open=fail ... active=vulkan` and NXVK route OK after it | launch probe, nothing else |
| S1 boot -> menu (2D/HUD) | shim: menu frames match | M2 title + menu tiles within threshold of M1; `GFX_BACKEND ... active=deko3d combiner_programs=66`; no fatal | 1 photo of menu (overlay on fb path) |
| S2 intro movie | shim: movie ring frames match | M2 movie checkpoints hash-stable; A/V sync line same as M1 | glance 10 s (judder) |
| S3 level 1 gameplay | shim: route1 frame-diff clean with VP/FF on | M3 loose PASS; `vp_draws>0 ff_draws>0 tex_bc>0 spec_draws>uber_draws`; dk-replay level-1 captures PASS | 1 photo of level 1 |
| S4 parity effects | shim: shadow/bump captures match | M4 + dk-replay shadow/bump/haze captures PASS; tight threshold | photo shadows/water, NXVK vs deko3d |
| S5 perf | shim: zero-copy, compositor, frames in flight clean (validation layers) | M5 gpu_ms / render-thread ms / stalls vs M1 (g) | 5 min handheld feel, FSR look |
Visit plan: V1 = S0+S1+S2+S3(first try). V2 = S3 fixes + S4 + S5 first try. V3 = S5 + regression. V4 = go/no-go A/B
(longer, combat route; founder plays 15 min). Extra visit per failed slice.

## (c) Lanes and dependencies (max 4 agents)

| Lane | Work | Depends on | Feeds |
|---|---|---|---|
| L0 test infra | P1 shim, P4 self-test chain, P5 dk-replay, P6 export/compare, P3 Ryujinx | seam moves (d) for P1 | every slice |
| L1 shaders GLSL->DKSH | P2 gate, DKSH reflection goldens vs SPIR-V reflection, FF/VP/bump DKSH headers | - | all |
| L2 combiner pack in `ngb install` | build pack from recipes, place in package `romfs:/ngb/`, key incl. uam version | L1 | S3 |
| L3 targets/blits/RTT/eviction | RTT, scale, MSAA resolve, target eviction, mem_budget | shim | S3-S5 |
| L4 shadows + bump | compare sampler on zeta, PCF, bump twin select | L3 | S4 |
| L5 movies | movie ring, upload; movie FSR after L7 | shim | S2 |
| L6 VP/FF on GPU | storage ring, state blocks, upload ring, index gen | L1, shim | S3 (long pole) |
| L7 present/compositor | second seam (d), deko3d swapchain in game, overlay, sharp-bilinear, FSR, zero-copy | seam | S5 |
| L8 frames in flight + dyn-res | per-frame cmd/data rings, fences, deferred destroy; dyn-res hooks | S3 on shim | S5 |
Day 1: L0 (shim + self-test), L1, L6, L7. Everything up to S5 is built for V1/V2 on the shim, not after a visit.

## (d) Reuse

As-is: NV2A translator (PGRAPH tap, Kelvin state/draw decode, combiner + VP semantics, 138-constant combiner key),
RenderSplit, NvCpuRenderer (reference + mid-run fallback), recipes.bin format, `choose_gpu_backend` /
`open_native_backend`, GameFrames via `attach_gpu`, GpuWorkCounters/GpuPipelineStats (fill the fields), GLSL sources,
dyn_res/render_scale/stable30 policy, nv_capture (captures for dk-replay), diag lines.
Must move behind an interface (Vulkan-typed today):
- presenter: `DisplayStack::vulkan()` returns `sw::VkBackend*`; main.cpp grabs gipa from it. Need
  `present::Backend::submit_gpu` with a backend-neutral GpuRecorder + a `DkBackend` presenter. 1 d.
- compositor: `pgraph::VkCompositor` used directly in main.cpp (record, Filter::Fsr/Linear, Picture). Extract
  `Compositor` interface (record(target, GpuFrameHandle, DrawList, filter)), Vk impl unchanged, Dk impl new. 1 d + impl.
- host_frames.cpp: owns `VkNvRenderer vk` by value, `VkCompositor`, `VkNvRenderer::PrewarmPhase/PipelineStats`. Switch to
  `GpuBackend&` + compositor interface; this is what lets the shim (P1) drive the harness. 1 d.
- mem_budget: `targets` row names VkNvRenderer; add the deko3d code/cmd/data blocks. 0.25 d.
All four are Vulkan-identical refactors: routine merges (identical frames).

## (e) Testing without hardware

Offline (Mac / devkitA64 container), every PR touching the backend:
1. P2: uam compile of every shader x permutation; size/GPR/local-mem budget per DKSH.
2. DKSH reflection goldens: parse the DKSH control block (bindings, GPRs, local mem), golden it, cross-check bindings
   vs SPIR-V reflection of the same GLSL (catches glsl_vk_to_dk.py drift).
3. P1 shim: DkNvRenderer end to end in the harness, frame-diff vs VkNvRenderer on deterministic routes
   (menu, movie, level 1 captures) with Vulkan validation layers on.
4. Draw-state translation vs CPU reference: NvDrawState -> Dk state as a pure function; table test vs the Vulkan
   pipeline-key translation and NvCpuRenderer semantics (compare/stencil ops, blend, winding).
5. Recording tests: shim in "record only" mode (no Vulkan) for ring wrap, descriptor dirtiness, fence order, eviction.
6. P3 Ryujinx: probe start; crash/API-misuse catch only.
Cannot be checked offline: Maxwell code from uam correct/fast, layout/tiling quirks, winding/origin flags,
deko3d + NXVK in one process, fb presenter next to a deko3d device, GPU ms, device memory.
Console cadence needed: 3 visits best, 4 likely, 6 worst (one per 3-7 days). Each visit = all built modes.

## (f) Console test protocol

Every mode logs: `GFX_BACKEND requested=deko3d active=deko3d combiner_programs=N`, `RENDERER`, build sha, preset,
dock state, `SELFTEST mode=Mx`. Missing line = mode invalid.
- Probe: launch ngb-dkprobe first; its log is folded into Export logs. `result=PASS`.
- Auto-fallback proof every visit (M0): `NGB_GFX_DEKO3D_FAIL=1` -> `open=fail ... fallback=vulkan active=vulkan`, route
  on NXVK OK; plus a bad pack key -> uber only, not fatal.
- Per visit checklist (<=10 min): probe, start self-test, 2 photos at the prompts (menu, level 1), Export logs, send
  the export + photos, 1-line feel note. V4 adds 15 min play docked + handheld.
- Crash: photo of the fatal screen + code, relaunch (chain resumes). Freeze: power hold, relaunch, note the mode.
- Mac after each visit: `dk-selftest-compare` table + dk-replay results into the lane's PR; fix list for next visit.

## (g) Go/no-go vs Vulkan (default switch = supervisor decision)

Same console, same build, same routes (route1 + combat route + movie), handheld and docked:
- Image: dk-replay all captures PASS (per-tile threshold, Vulkan uber vs spec tolerance); self-test tight PASS;
  founder side-by-side photos show no visible difference (shadows, water, haze, HUD, FSR).
- GPU ms/frame (timestamps): deko3d <= NXVK + 5% in combat (combat is GPU-bound 11-14 ms; an API does not fix that).
- CPU render thread ms: >= 20% lower or >= 2 ms/frame lower; flip waits lower.
- Stalls: zero pipeline-compile hitches (no pipelines), stalls > 50 ms <= NXVK count; no fatal in 30 min soak.
- Memory: device peak <= NXVK budget. Go = all hold. No gain on CPU/stalls = no-go, keep it opt-in.

## (h) Critical path (honest)

Path: shim + self-test (P1/P4, ~5 d) and L6 VP/FF in parallel -> V1 -> fixes -> V2 -> fixes -> V3 [-> V4 go/no-go].
Working days = agent work on the serial path; calendar = bounded by visits (first visit when V1 package is ready).

| Case | Working days (with shim) | Visits | Calendar (visit every 3-7 d) | Without shim |
|---|---|---|---|---|
| Best | 10 | 3 (every 3 d, V1 day 7) | ~2.5 weeks (17 cal days) | 4 visits, ~3 weeks |
| Likely | 14 | 4 (every 5 d, V1 day 8) | ~4.5 weeks (31 cal days) | 5-6 visits, ~6 weeks |
| Worst | 22 | 6 (every 7 d, V1 day 10) | ~8 weeks (55 cal days) | 8+ visits, ~11 weeks |
Ryujinx: if the probe runs there, V1 risk drops (a dead start no longer burns a visit): worst -1 visit (-7 d).
dk-replay + chained modes: one visit validates S0-S3, so visits are 3-6, not 6 slices x 2-3 runs.
What shortens more: more visits per week (largest lever: 7-day cadence -> 3-day halves the calendar); founder doing
two sessions per visit (morning run, evening re-run of a same-day fix: needs an agent ready to build in ~2 h);
drop MSAA + FSR-on-deko3d from first parity (-2 working days, maybe -1 visit); RC13 ships deko3d as opt-in
correctness-only (CPU present, no frames in flight) and S5 perf moves to RC14 (-1 to -2 visits, but no perf verdict).
Cannot be shortened: every slice needs >= 1 console visit (the shim cannot run DKSH); calendar >= visits x cadence;
a uam miscompile has no second compiler (GLSL workaround, unknown days, likely +1 visit); a hang needs the founder;
the go/no-go needs console telemetry on full routes; the result may be no-go (GPU-bound combat, CPU gain only).
Ryujinx sources: github.com/Ryubing, emulation.gametechwiki.com/index.php/Ryubing,
mintlify.com/yakushabb/mirror-ryujinx/user-guide/game-loading (NRO loading). deko3d support: not found, unverified.
