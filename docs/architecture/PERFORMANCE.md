# Performance: methodology, overhead model and optimisation levers

Owner: `perf-engineer`. Related: [TIMING_AND_THREADS.md](TIMING_AND_THREADS.md),
[ADR 0004](../adr/0004-performance-strategy.md), [scripts/bench/README.md](../../scripts/bench/README.md).

Gate G0 is now a proxy gate checked on every PR ([ADR 0021](../adr/0021-gate-g0-proxy.md)); the per-frame budget table
is [docs/perf/FRAME_BUDGET.md](../perf/FRAME_BUDGET.md).

This page plans how we measure and speed up the recompiled game on the Switch. It is written before we have
the game. It separates what other projects measured from what we estimate.

## Number labels (used on every figure in this page and in ADR 0004)

| Label | Meaning |
|---|---|
| **(M: src)** | Measured by the cited source, on the hardware it names. We have not reproduced it. |
| **(E)** | Our estimate or arithmetic on measured numbers. Treat it as a hypothesis. |
| **(U)** | An unverified claim (a fact we believe but have not checked against a source or hardware). |

Sources, pinned to the commits we read (read-only, Dec 2026):

- **NX**: ngbrecomp-nx, the existing NG Black Switch fork, branch `nx` @ `eb138ef`
  ([repo](https://github.com/aniikiki/ngbrecomp-nx/tree/eb138ef5b0c8c3671a969aa54be69a3836c569b5)). Its perf docs are
  in Chinese under `docs/performance/`.
- **NG**: ngbrecomp, the PC/Android recomp of NG Black, @ `7f88422`
  ([repo](https://github.com/gamboozino/ngbrecomp/tree/7f884229d785780dc1ca5bd520352632ffe57b99)). It vendors a fork of
  xboxrecomp under `xboxrecomp/`.
- **MW**: nfsmw-nx, the NFS Most Wanted (Xbox 360) Switch port, @ `900e8bd`
  ([repo](https://github.com/StevensND/nfsmw-nx/tree/900e8bdcb73467922da3cb66593d619640de115b)).
- **XR**: xboxrecomp upstream @ `e71693b`
  ([repo](https://github.com/sp00nznet/xboxrecomp/tree/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2)).

## 1. Where we stand: the known blocker

The game is limited by the **CPU**: one guest "game thread" runs the game logic and the draw preparation. The GPU is not
the problem.

| Quantity (Alma boss fight, NX v0.56.25) | Value | Label |
|---|---|---|
| Clocks during the run | CPU 1785 / GPU 921.6 / EMC 1600 MHz (read back 25 times) | (M: [NX switch-alma-cpu.md][alma]) |
| Game frame interval, mean / P95 | 19.153 / 21.071 ms | (M: [alma]) |
| Game-thread CPU per frame, mean / P95 | 18.873 / 20.917 ms | (M: [alma]) |
| Render-thread CPU per frame | 11.809 ms (runs in parallel) | (M: [alma]) |
| GPU command-buffer time per frame | 5.630 ms | (M: [alma]) |
| Later build (v0.57.x), game thread mean / P99, two sessions | 16.915 / 21.997 ms and 17.661 / 20.721 ms; 54.5 % and 85.7 % of frames over 16.667 ms | (M: [NX switch-native-xdk.md][xdk]) |
| v0.57.83 opening ninpo scene at 1785/921.6 MHz | 51.94 fps mean, 47.35 fps in the densest 25 frames | (M: [NX releases](https://github.com/aniikiki/ngbrecomp-nx/releases), quoted by our earlier research) |

1785 MHz is not stock. Stock is **1020 MHz** for the CPU, docked and handheld
(M: [MW platform-notes.md][mwplat]). A 921.6 MHz GPU is above the official docked 768 MHz, so those runs used a
user-side overclock (E).

**How the game thread scales with the CPU clock.** NX ran the same build at both clocks (v0.52.3, attract demo,
frames 31-120, GPU 307.2 MHz both times; the memory clock was not checked):

| CPU clock | Wall time over 90 frames | Per frame | P95 |
|---|---|---|---|
| 1020 MHz | 2964 ms | 32.9 ms (E: 2964/90) | 34.601 ms |
| 1785 MHz | 1946 ms | 21.6 ms (E) | 25.148 ms |

(M: [NX switch-opening-120.md][open], the "0.52.3 真机 CPU 提频对照" entry.) A 1.75x clock gave only a 1.52x speed-up (E).
Part of the work waits on memory, and memory does not speed up with the CPU clock.

**Projection to stock clocks (E).** Scaling the v0.57 game thread by 1.52 (measured) or by 1.75 (linear) gives:

| | at 1785 MHz | at 1020 MHz, ×1.52 | at 1020 MHz, ×1.75 |
|---|---|---|---|
| Mean | 16.9-17.7 ms (M) | 25.7-26.9 ms (E) | 29.6-31.0 ms (E) |
| P99 | 20.7-22.0 ms (M) | 31.5-33.4 ms (E) | 36.3-38.5 ms (E) |

Older stock-clock runs agree on the order of magnitude. Heavy combat in the attract demo took 50.53 ms per frame
(v0.43.0) and later 44.37 ms (v0.51.0-rc1), at 1020 MHz CPU and 307.2 MHz GPU (M: [NX switch-0.47.md][s047],
[NX switch-0.51.md][s051]).

**Why "fps" is the wrong word (key timing point).** NG Black runs its logic in fixed ticks of 1/60 s. Each frame runs
`MEM32(0xD21E70)` ticks, normally one (M: [NG TECHNICAL.md, Keep 60 FPS][ngtech]). It does not stretch a tick to make
up for a late frame. So a frame that takes longer than 16.7 ms is **slow motion**, not a dropped frame. That conclusion
is our reading of the source (U); confirm it on the PC build before relying on it (see ADR 0004, question Q1). At an
estimated 26-31 ms per tick at stock, the current fork would run at roughly 54-64 % of real speed (E). The real target
is therefore **game speed**, measured as logic ticks per wall second, and only after that the presented fps.

## 2. Profiling methodology on Switch homebrew (no game data needed to build it)

A retail Horizon console has no `perf` and no debugger, so the game must measure itself. MW explains the method;
NX applies it to this game. We copy their ideas, not their code (see section 6 on licences).

### 2.1 Instruments to build into the runtime

| Instrument | How (libnx) | Cost / caveat | Precedent |
|---|---|---|---|
| Wall clock | `armGetSystemTick()`, 19.2 MHz (U: libnx `armGetSystemTickFreq`) | Cheap. Reading it 50k times per frame still costs real time: MW measured close to a quarter of a thread's CPU | (M: [MW measuring.md][mwmeas]) |
| Per-thread CPU time | `svcGetInfo(InfoType_ThreadTickCount, thread)` (firmware 13.0.0+) | Exact kernel accounting; read it once per frame per thread | [MW switch_perf.cpp][mwperf] |
| Sampling profiler | A priority-0x2A thread pauses the target with `svcSetThreadActivity(Paused)`, reads pc/lr/fp with `svcGetThreadContext3`, walks the x29 chain, then resumes it | While the target is paused, never take a lock (no malloc, no stdio). MW samples at 1 kHz. NX took about 4 samples/s, 82 per 20 s window, which is too few: one sample is worth about 0.23 ms | (M: [mwperf], [alma]) |
| Clock read-back | `clkrstOpenSession` + `clkrstGetClockRate` for `PcvModuleId_CpuBus`, `_GPU`, `_EMC`, at start and every few seconds | `apmSetPerformanceConfiguration` returns before the clocks change, and `pcv` restores the EMC clock of the active configuration | (M: [mwmeas], [mwplat]) |
| GPU time | Vulkan timestamps around the frame's submissions | On NVK under Horizon, `timestampPeriod` says 1 ns but one unit is **1.627 ns**. Use `BOTTOM_OF_PIPE` on both sides | (M: [mwmeas]) |
| libnx call counters | `--wrap` around `nvFenceWait`, `nvGpuChannelKickoff`, `nvMapCreate`, `svcSleepThread`... | Every fence check is an ioctl. Every `vkQueueSubmit` is an IPC call | (M: [mwplat]) |
| Guest-side counters | Per frame: logic ticks run, draws, function-entry polls, fiber switches, interrupts delivered | Pair every "failures" counter with an "attempts" counter | (M: [mwmeas] "Counters that lie") |
| Log writer | Bounded per-thread ring buffers, drained by a low-priority thread that formats CSV and writes to SD | NX moved writing off the display thread for this reason | (M: [xdk]) |

### 2.2 Frame-time capture (the record we keep)

One CSV row per presented frame, plus one per guest tick. The column list and units are in
[scripts/bench/README.md](../../scripts/bench/README.md#frame-capture-schema). The required columns are: guest tick
index, ticks this frame, wall time of the game's flip, wall time of the actual queue-to-display, game-thread CPU,
render-thread CPU, GPU time (already scaled by 1.627), draws, fiber switches, polls, clocks (CPU/GPU/EMC), operation
mode (docked/handheld) and build ID. NX's logs lacked a build ID or hash, so an archive could not prove which build it
came from (M: [alma]). We always record the NRO's SHA-256 and the git commit.

### 2.3 Stock vs handheld vs docked clocks

| Mode | CPU | GPU | Memory | How we get there |
|---|---|---|---|---|
| Handheld, default for homebrew | 1020 | 307.2 | 1331.2 MHz | What the app gets at launch (M: [mwplat]) |
| Handheld, official performance config | 1020 | 460.8 | 1331.2 MHz | `apmSetPerformanceConfiguration(0x92220008)`, which is not an overclock (M: [mwplat]) |
| Docked | 1020 | 768 | 1600 MHz | Default (M: [mwplat]) |
| User boost (reference only) | 1785 (NX) | 921.6 (NX) | 1600 | The user's own clock tooling. Out of scope: we never set or ship overclocks, and we only **read back** the clocks |

Rules:
1. **CPU-bound results do not depend on the mode**, except through memory: 1600 MHz docked against 1331.2 MHz
   handheld (E). Measure both, because about a third of the game thread looks memory-sensitive (E: from the 1.52x
   against 1.75x scaling).
2. A run counts as "stock" only if every clock read-back in it is a stock value. Otherwise the analysis script rejects
   it.
3. Run on both chip revisions when we can. MW found that a margin measured on Mariko may not hold on Erista in long
   sessions, because Erista heats up sooner (M: [mwplat]).
4. Never use the PC build or an overclocked console to decide what limits performance. MW lost days to this: a build
   that ran at 34 fps overclocked ran at 15 at stock, with the GPU as the limit (M: [MW performance-history.md][mwhist]).

### 2.4 Reproducible benchmark protocol (summary; full design in scripts/bench)

- **Scenes.** Fixed, scripted segments, replayed from the user's own save and a recorded input stream: B1 the attract
  demo (no input; the NX "heavy combat" window, frames 1801-1920), B2 the opening (frames 31-120), B3 a heavy fight
  (NX used Alma: Missions → Captivating Goddesses → Phase 1), B4 Chapter 1 traversal, B5 menus and loading (reported
  separately and never averaged into gameplay). The saves and input files stay on the user's machine. We store only
  their hashes.
- **Warm-up.** Discard the first 30 frames of each scene and every frame that compiles a shader pipeline (log the
  pipeline-cache misses).
- **A/B, done the MW way** (M: [mwmeas]): alternate A and B inside one session, either every N frames or every 30 s
  for timing. Use a balanced order (ABBA). Report the paired difference with an 8-frame block-bootstrap 95 % interval,
  as NX does (M: [s047]). Run a no-op control (A against A) to measure the noise floor. Change one thing at a time,
  and never run two measured processes at once.
- **Report:** mean, median, P95, P99, the share of frames over 16.7 / 33.3 / 50 ms, game speed (ticks per wall second
  divided by 60) and the presented-interval deviation, all from the same log. Never take the inverse of the CPU time
  and call it fps (NX's rule too).
- **Normalise** by the driver of the cost (draws, ticks, indices) when sessions differ in load (M: [mwmeas]).
- **Accept** an optimisation only if the paired interval excludes zero **and** the no-op control's interval includes
  zero. NX's history is full of changes whose interval crossed zero and that it rightly did not ship (M: [open]).

## 3. Where recompiled-code overhead comes from

The xboxrecomp-style lifting (XR / NG) turns each x86 function into a C function over guest state. Each item below
says how it works, why it costs time on a Cortex-A57, and how big it is.

| Source | Mechanism in xboxrecomp-style output | Why it costs on A57 | Size |
|---|---|---|---|
| **Memory access translation** | `MEM32(a)` = `*(volatile uint32_t*)((uint32_t)a + g_xbox_mem_offset)` ([XR recomp_types.h:672-682][xrtypes]) | `volatile` stops the compiler from merging, hoisting or removing any guest load or store. The base offset is a global that is reloaded. NX adds a software page check on top: a page-table load and compare, plus `and #0x7fffffff` address masking | In NX, 10 of 82 game-thread samples sat on the page-table load `ldr wN,[x27,xM,lsl #2]` and 3 on the masking `and` (M: [alma]). That is not a cache-miss count; ≈ 12-16 % of samples are in translation instructions (E) |
| **Guest registers in memory** | `g_eax`... in one thread-local struct `RecompRegs` ([NG TECHNICAL.md][ngtech]); `ebp` is a C local ([XR register-model.md][xrreg]) | Every register access is a load or store through TLS. Under `dlopen` on Android each TLS access was a resolver call (11 % of the game thread) | Android TLS fix: 48 → 54 fps (M: [ngtech]). NX keeping 7 guest registers in x19-x25 in 14 hot units: 5.518 → 5.063 ms of host game-thread time, −8 % (M: [NX switch-0.50.md][s050], host ARM Linux, not Switch) |
| **Indirect calls** | `RECOMP_ICALL`: a manual-override table, then a dispatch table (binary search over about 22k entries, or a flat array when built), then a kernel bridge ([XR indirect-calls.md][xricall]; flat index in NG `tools/recomp/translator.py`) | A binary search is about 15 dependent compares and loads (E: log2 22k). Even a flat table blocks inlining and leaves the branch predictor cold. Vtables and D3D COM calls are hot in a C++ engine | Not measured for NG Black (U). MW: making 79,612 of 83,077 calls direct (not through weak aliases) enabled LTO, and together with LTO and PGO it took a race from 30.3 to about 34 fps (M: [MW toolchain.md][mwtool], [mwhist]) |
| **Flag handling** | The lifter computes EFLAGS for the instructions whose flags are read; flags are published across calls only where the far side reads them ([XR README #311][xrreadme]) | Recomputing CF/OF/ZF/SF/PF in C costs a few ALU instructions each. Over-publishing inflates code: the earlier "publish at every call/ret" made generated C 32.7 % larger | The 32.7 % growth was (M: [xrreadme]); the cost per flag set is (E) |
| **x87 emulation** | A double-backed register stack with a TOP index in thread-local state, precision-control and rounding emulation, transcendentals reduced with a 66-bit pi to match the P3 ([XR recomp_types.h][xrtypes], [xrreadme]) | Every `fld`/`fstp` moves through a memory array with an index computed at run time, which defeats register allocation. `fsin`/`fcos` take the slow, exact reduction path | Not measured (U). NX's Alma samples include `__kernel_cos`, atan/cos helpers and float-to-int conversion (`0036FDB8`) among the geometry samples (M: [alma]) |
| **SSE/MMX emulation** | `RecompXmm` / `__m128` intrinsics in the runtime header; on ARM they need a NEON translation | When the translation is 1:1 it is cheap. Emulating MXCSR and denormals is not. P3 SSE1 is single-precision only | (U) |
| **Endianness** | None: x86 and AArch64 are both little-endian | Unlike the Xbox 360 ports (MW), there is **no byte swapping** | (M: architecture fact) |
| **Address-space mapping** | The guest's 64 MB (plus MMIO windows) lives at a host base. NV2A and APU registers are trapped | On Linux, MMIO is a page fault decoded by `mmio_decode_a64.h` ([NG TECHNICAL.md][ngtech]). On Horizon, faults are expensive and libnx has one exception stack per process (M: [mwplat]). NX uses inline software checks instead | See the memory row |
| **Scheduler polling** | NX: `ngb_reg_checkpoint` at function entries. Every 4th poll checks interrupts; every 256th yields the fiber ([NX runtime.c][nxrt], [NX checkpoint.S][nxcp]) | A load, an add, a store and a test at every function entry | 3/82 samples sat in the checkpoint itself; the runtime, scheduler and host support were 9/82, about 11 %, ≈ 2.1 ms at 1785 MHz (M: [alma]) |
| **Spinning guest code** | Guest busy-waits on GPU or other threads burn real CPU | On one virtual CPU a spin can stall the thread it is waiting for | MW hooked two such loops in the game's D3D layer; on PC the two threads dropped to 25 % and 17 % (M: [mwplat]) |
| **HLE draw path** | D3D calls are intercepted and turned into Vulkan state diffs | A `memcmp` over 1336-byte state blocks and 1024-byte constant blocks on every draw, plus `unordered_map` lookups for resource headers | 11/82 samples, ≈ 2.5 ms (M: [alma]). The command recording is ≈ 2.6-2.7 ms, the state interface ≈ 1 ms and the deferred sync ≈ 0.8 ms (M: [xdk]) |

The NX game-thread budget, by sample group (82 samples, 1785 MHz; rough shares, not timings) (M: [alma]):
game model/material/render-list preparation 17.1 %, HLE draw and recording 13.4 %, original XDK state 11.0 %,
object geometry and math 22.0 %, collision 9.8 %, runtime/scheduler 11.0 %, NV2A FIFO parse 4.9 %, character
state 4.9 %, other 4.9 %, BlockOnTime 1.2 %. In round terms, rendering-side work is about 46 % and logic-side work
about 43 % (E: sums of those rows).

## 4. Optimisation levers, ranked

The ranking weighs expected gain at stock clocks, our confidence in it, cost, and whether we can prove it without the
game. Gains are on the game thread unless stated. "Proof" names the microbenchmark in
[scripts/bench](../../scripts/bench/README.md) that can test the lever before we have game data.

| # | Lever | Expected gain | Confidence | Cost / risk | Proof without the game |
|---|---|---|---|---|---|
| 1 | **Use the game's own 2-ticks-per-frame mode** for a full-speed 30 fps: set `0xD21E70` = 2 and presentation interval 2 globally, as the game already does in some scenes ([ngtech]) | Rendering-side work (≈ 46 %, E) is paid once per two ticks: per-tick cost ≈ 0.77× (E) | Medium: the mechanism exists in the game, but forcing it everywhere is untested (U) | Some per-frame effects may behave differently (motion blur, the GPU-load callback). Check on PC first | No. Needs the game (ADR 0004, Q1) |
| 2 | **Memory access without `volatile`** for ordinary RAM: keep MMIO separate (static address-range proof, or a fast check with a cold MMIO path), with the base pinned in a register and a single `ldr w,[xbase,wN,uxtw]` | 10-25 % (E), since NX samples show ≈ 12-16 % sitting in translation instructions | Medium-high | Breaks code that relies on ordering around MMIO and DMA. Needs a fence model and a lifter change | **Yes**: K1 |
| 3 | **Guest registers as locals or pinned host registers** (MW `non_volatile_as_local`; NX private ABI x19-x25) | 8 % (M: NX host, 14 units); more if applied widely (E) | Medium | NX hit a GCC IPA-RA miscompile and had to use `-fno-ipa-ra` (M: [NX switch-0.49.md][s049]). Callbacks and interrupts must sync registers | **Yes**: K2 |
| 4 | **Direct calls + LTO + PGO + function ordering** | MW: about +12 % fps all together (30.3 → about 34, M: [mwhist]). NG PC: PGO about −4 % CPU (M: [ngtech]) | High | LTO memory and link time on a 2.2M-line generated codebase. PGO profile drift. MW: `-fno-profile-values` on Horizon (TLS reads as 0), `-fprofile-correction`, keep `_start` at 0, and strict-aliasing bugs surfacing under LTO ([mwtool]) | **Yes**: K3 (PGO on synthetic call graphs) |
| 5 | **Hand-written native replacements of hot game functions**, guarded: run both versions, compare, then trust the native one (MW) | MW: 34 → 35.4 fps and −70 % of ≥ 60 ms frames (M: [mwhist]). For NG Black, the hot spots are geometry/matrix math (≈ 22 %), model and material submission (≈ 17 %) and collision (≈ 10 %) (M: [alma]) | Medium. NX's many micro-trials mostly had intervals crossing zero (M: [open]) | Each function is its own project. Correctness needs differential testing | Partly: the harness can be built now; the targets need the game |
| 6 | **Cheaper HLE draw path**: dirty bits instead of `memcmp` over state blocks; hashing resource headers without `unordered_map` | 1-2 ms at 1785 MHz (E) out of ≈ 2.5 ms (M) | Medium-high | Ours entirely, no game knowledge needed | **Yes**: a synthetic D3D state stream |
| 7 | **Indirect-call dispatch**: a flat table always; inline caches or devirtualisation at hot call sites guided by PGO | 1-5 % (E) | Medium | Table memory (≈ 4 bytes × code span, E) | **Yes**: K4 |
| 8 | **Flag liveness elision**: compute only the flags a later reader actually uses (XR #311 already does this) | 2-5 % (E) | Medium | Lifter correctness. XR's 2.98M fpdiff vectors are the safety net | **Yes**: K5 |
| 9 | **x87 → SSA doubles**: give stack slots fixed names when TOP is statically known within a function, and use fast transcendentals where exactness is not needed | 1-5 % (E); hot in math-heavy code | Medium-low | Precision divergence from the P3 changes game behaviour (U) | **Yes**: K6 |
| 10 | **Scheduler and polling**: a ready-aware picker (NX saved 0.39-0.46 ms of about 6 ms on the host, −7 %, M: [s047]); poll at loop back-edges only where loops can spin; skip work when no timer is armed | 1-5 % (E) | Medium | Semantic risk to thread timing (see TIMING_AND_THREADS) | **Yes**: K7 |
| 11 | **Thread placement on the 3 usable cores** (guest CPU / renderer / audio+IO) | Mostly frame-pacing and worst-case gains, not mean (E) | High for "do no harm" | MW: an exclusive core mask pinned the thread but made the worst frames worse (16.3 against about 21 fps min). A preferred core does not pin. Only priority 0x3B time-slices (M: [mwplat]). The 4th core is the OS's; unlocking it destabilised system modules (M: MW issue #23 via our earlier research) | **Yes**: K8 |
| 12 | **Busy-wait hooks**: turn guest polling loops into real waits (MW) | Frees whole cores (M: MW PC 25 %/17 %); on one virtual CPU it frees the critical path (E) | High once found | Needs the game to find them | No |
| 13 | **Compiler flags**: `-mcpu=cortex-a57`, `-O2` against `-O3` per unit, `-fno-plt`-style direct linkage, `-fomit-frame-pointer` only where the profiler does not need frames | 0-5 % (E). NG: `-O3` measured no different from `-O2` on PC (M: [ngtech]) | Low-medium | NX builds game code with `-O2 -ffp-contract=off -fno-strict-aliasing -fwrapv` ([NX runtime/CMakeLists.txt][nxcmake]). Keep `-ffp-contract=off` for FP fidelity | **Yes**: K1-K6 under flag variants |
| 14 | **Moving whole game tasks to other cores** | Large in theory | **Low**: NX measured 46-168 changed words per frame shared between tasks, and the longest dependency chain is 88.6 % of the work (M: [NX switch-critical-path.md][crit], [NX switch-0.48.md][s048]) | High: races and nondeterminism | No |

**Frame-skip, 30 fps logic mode and the timing-coupling risk.** A present-only cap (draw every other frame while the
logic still runs every frame) saves no game-thread CPU, because the game still prepares every frame's draws. Lever 1
is the only safe "30 fps" we know of, because it uses the game's own tick multiplier, which keeps the speed right.
Inventing a 30 Hz logic step (one tick of 1/30 s) would change physics, input windows and animation timing, and is
out of scope. Lowering the emulated vblank rate also slows the game: NG notes that a 120 Hz display doubles the speed
(M: [ngtech]), and by the same logic 30 Hz halves it (E).

**What lever 1 buys at stock (E).** Write logic L and rendering R per tick, with L+R ≈ 26-29 ms mean and about 32 ms
P99, and L ≈ 0.54(L+R). Then:

| Target at stock | Condition (P99) | Cut needed from P99 ≈ 32 ms |
|---|---|---|
| 60 fps at full speed | L+R ≤ 16.7 ms | ≈ 48 % (E) |
| 30 fps at full speed with lever 1 | 2L+R ≤ 33.3 ms, so L+R ≤ 21.6 ms | ≈ 33 % (E) |

ADR 0004 turns these numbers into the go/no-go gate.

## 5. What we can prove without the game

1. **Microbenchmarks on synthetic, recompiled-style code** (design in [scripts/bench/README.md](../../scripts/bench/README.md)).
   A generator writes C that has the *shape* of xboxrecomp output (TLS register struct, `MEM32` macros, lifted flags,
   x87 stack, `RECOMP_ICALL` dispatch, entry checkpoints, fiber switches). It is built from random programs and
   kernels, never from the game. Each lever above is a switch in the generator. We measure the A/B *ratios*.
2. **Platforms, in order of fidelity:**
   - **Switch NRO** (the user's own console, stock clocks read back). This is the ground truth for ratios and for
     Horizon costs: thread switch, `svcSetThreadActivity` pause latency, fiber switch, fence ioctl.
   - **NVIDIA Jetson Nano / TX1-class board**: the same Tegra X1 SoC family, with 4× Cortex-A57. Linux there gives
     `perf` with PMU counters, and the CPU can be locked at 1020 MHz. The GPU differs (128 against 256 cores) (U:
     [NVIDIA Jetson Nano spec](https://developer.nvidia.com/embedded/jetson-nano)). It is the best proxy for the
     CPU-side ratios (E).
   - **Raspberry Pi 4** (Cortex-A72, a close descendant of the A57; it can be clocked down) (U). A good second proxy.
   - **Apple Silicon** (the founder's Mac): much wider cores. Use it only for correctness and for "does the transform
     reduce instruction count". Its timing ratios do not transfer (E). NX's ARM Linux host replay ran the same game
     code at about 5-6 ms where the Switch took 44-50 ms (M: [s050], [s051]), an 8-9x gap, so only relative A/B
     results transfer, and even those need checking on the console.
3. **Horizon behaviour tests** (NRO, no game data): priority preemption latency, 0x3B time slicing, core-mask effects,
   the cost of `svcGetInfo(ThreadTickCount)`, the clock read-back delay after `apmSetPerformanceConfiguration`, and the
   NVK timestamp scale. Each reproduces a MW/NX claim before we depend on it.
4. **What we cannot prove without the game:** the real hot functions, the real tick cost, whether lever 1 is safe
   globally, the real busy-wait sites, and the final fps. Those wait for the founder's dump (ADR 0004, phase P2).

## 6. Licences and reuse

All four sources were only read. No code was copied into this repository. NX and NG are GPL-3.0, which is compatible
with our licence. MW is GPL-3.0, with its SDK changes under BSD-3 per our earlier research. XR is MIT with LGPL parts.
If we later take code, it goes through `docs/ATTRIBUTION.md` first (AGENTS.md).

[alma]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-alma-cpu.md
[xdk]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-native-xdk.md
[open]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-opening-120.md
[s047]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-0.47.md
[s048]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-0.48.md
[s049]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-0.49.md
[s050]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-0.50.md
[s051]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-0.51.md
[crit]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/docs/performance/switch-critical-path.md
[nxrt]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/packaging/switch/runtime/runtime.c
[nxcp]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/packaging/switch/arm-registers/checkpoint.S
[nxcmake]: https://github.com/aniikiki/ngbrecomp-nx/blob/eb138ef5b0c8c3671a969aa54be69a3836c569b5/packaging/switch/runtime/CMakeLists.txt
[ngtech]: https://github.com/gamboozino/ngbrecomp/blob/7f884229d785780dc1ca5bd520352632ffe57b99/docs/TECHNICAL.md
[mwmeas]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/docs/measuring.md
[mwplat]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/docs/platform-notes.md
[mwhist]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/docs/performance-history.md
[mwtool]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/docs/toolchain.md
[mwperf]: https://github.com/StevensND/nfsmw-nx/blob/900e8bdcb73467922da3cb66593d619640de115b/sdk/src/ui/switch_perf.cpp
[xrtypes]: https://github.com/sp00nznet/xboxrecomp/blob/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2/templates/runtime/recomp_types.h
[xrreg]: https://github.com/sp00nznet/xboxrecomp/blob/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2/docs/technical/register-model.md
[xricall]: https://github.com/sp00nznet/xboxrecomp/blob/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2/docs/technical/indirect-calls.md
[xrreadme]: https://github.com/sp00nznet/xboxrecomp/blob/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2/README.md
