# ADR 0030: Performance strategy v2 (a Switch-tuned build, ranked from gameplay measurements)

- Status: Accepted (2026-12-16, standing policy); a plan: every gain below is a host (H), proxy (P) or estimated (E)
  figure, none is a Switch measurement
- Progress: item 4 implemented in #101 (PERF-14), item 5 (GPR and XMM promotion) in #104 (PERF-15); measured in
  [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md#adr-0030-items-4-and-5-host-2026-12-16-perf-1415); item 16 (memory, (n))
  in #107: budget table, planner with caps and fallback, lazy guest-window commit accounting, host peaks, in
  [MEMORY_BUDGET.md](../perf/MEMORY_BUDGET.md) (Horizon lazy backing and big pages are console follow-ups); item 10 (devirtualisation, (d)) in #112 and measured in
  [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md#adr-0030-item-d-devirtualised-indirect-calls-host-2026-12-16-perf-16)
  (PERF-16): 29 % of dynamic indirect calls direct by default, no host frame-time change
- Date: 2026-12-16
- Deciders: founder (accepts, standing policy); proposed by `perf-engineer` with the `recomp-engineer` and
  `gpu-renderer-engineer` perspectives
- Related: [ADR 0004](0004-performance-strategy.md) (v1 strategy, gates), [ADR 0009](0009-optimisation-recipe-v1.md)
  (recipe v1, items A/B), [ADR 0018](0018-mmio-fault-path.md), [ADR 0020](0020-install-size.md) (zpack),
  [ADR 0021](0021-gate-g0-proxy.md) (labels, gates), [ADR 0022](0022-m3-link-runtime.md),
  [ADR 0023](0023-m4-boot-sequence.md), [ADR 0025](0025-pgraph-method-renderer.md),
  [ADR 0026](0026-game-build-optimisation-profile.md) (LTO, PGO plumbing), [ADR 0027](0027-apu-audio-output.md) (audio),
  ADR 0028 (FF transform on the GPU, specialised combiner pipelines; PR #94), ADR 0029 (controls and presets, in
  flight), [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md), [BENCH_RESULTS.md](../architecture/BENCH_RESULTS.md) §12,
  [PERFORMANCE.md](../architecture/PERFORMANCE.md), [RENDERER.md](../architecture/RENDERER.md),
  [TIMING_AND_THREADS.md](../architecture/TIMING_AND_THREADS.md), [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md) (RECOMP-3,
  ADR2-Q6, ADR4-Q3, PERF-7..13)

Labels as in ADR 0021: **(H)** measured by us on the local macOS host harness (Apple M1), **(P)** measured by us on an
arm64 proxy, **(E)** our estimate, **(U)** unverified. "Stock" means a projection to a Cortex-A57 at 1020 MHz with the
×10 factor of PERF-2 (E). **Console unconfirmed** applies to every row.

## Context

The founder's directive: a version tuned for the Switch with **no content loss**, minimal or no visual loss, stable,
and optimised to first-party standard. The v1 strategy (ADR 0004, recipe v1 in ADR 0009) was ranked on synthetic
kernels. Since PR #87 the title runs Chapter 1 gameplay on the host harness, so the ranking can now come from the
real frame:

| Thread (per 16.7 ms gameplay frame) | Host (H) | Stock (E, ×10) | Budget (FRAME_BUDGET.md) |
|---|---|---|---|
| Guest thread, main at #87 | 2.72 ms CPU, 29.5 M A64 instructions | ≈ 27 ms | 13.3 ms (60 fps target), 26.7 ms per two ticks (30 fps target) |
| Guest thread with #92 (MMIO at lift time) | 25.1 M instructions (−15 %) | ≈ 23 ms | same |
| Render thread, #91 / #94 | 45 / 21 ms CPU per presented frame | ≈ 450 / 210 ms | 25 ms |
| GPU (synthetic `bench_vk_draws`, M1, #94) | 35-42 ms per frame at 1x | not projectable (G2) | 16.7 / 33.3 ms |

The render thread is the largest gap by an order of magnitude; the guest thread is ≈ 1.7x over its 60 fps target
and roughly at its 30 fps budget. Measurements taken for this ADR (section "Measurements", details in
[BENCH_RESULTS.md §12](../architecture/BENCH_RESULTS.md) and [FRAME_BUDGET.md](../perf/FRAME_BUDGET.md)) decide the
order inside each group.

## Rules (restated; they bind every item below)

1. **No content is removed.** No effect, object, animation, sound, cutscene or level element is cut or simplified to
   gain time. An optimisation that changes what the player sees or hears is a quality change (rule 2).
2. **Any quality-changing optimisation is a user-visible preset option, and the default is lossless.** "Lossless"
   means: the original game's output at its original internal resolution or higher, with no approximated maths that
   changes guest-visible results (ADR 0009 A3/B9: no fast trigonometry, no FP contraction in lifted code). Presets
   and their labels belong to ADR 0029 and [SETTINGS_GFX_MATRIX.md](../architecture/SETTINGS_GFX_MATRIX.md).
3. **No automatic quality switching** (ADR4-Q3, GFX-1): no dynamic resolution, no automatic 60/30 switch, no
   load-based LOD. A menu hint is allowed; the player chooses.
4. **Guest-visible behaviour stays bit-exact** for CPU work: every codegen item lands behind an option, keeps the
   checksum/differential tests green (ADR 0009 C), and is A/B-checked on the harness with identical guest-visible
   counts (flips, kernel calls, push-buffer words, MMIO, since PERF-7 makes runs deterministic).
5. **RECOMP-3:** game functions are never replaced by editing lifted output. Replacements are written from
   behaviour notes in our own words and attached through annotations (`hooks.json`, `patches.json`,
   [RECOMP_PIPELINE.md §3](../architecture/RECOMP_PIPELINE.md)); codegen improvements are passes or prelude macros
   that run on the user's machine. Nothing generated, no profile, no shader or pipeline cache and no function list
   derived from the game is committed or shipped (AGENTS.md).
6. **Clocks (l):** every preset's stability target is met at stock clocks plus the official handheld boost mode.
   An opt-in overclock setting exists (founder decision, PR #95: Off / Mild / Boosted, off by default, never
   applied at launch, clocks always restored); it is extra headroom only, never part of a preset's target, and it is
   last in the queue below.

## Measurements (this ADR, 2026-12-16)

Build: a private copy of the gameplay lift (`~/ngb-local/build-strat`, toolkit `7f884229`), `tools/host-boot` from
`main` at `0e4bf69`, lifted `-O2`, `NGB_PERF=1`, fresh root per run, the #87 input script and window (240-320 s of
guest time, 4,800 vblanks), Apple M1 under a load average of 20-46 (four other agents). Two harness runs in total
(renderer off with a 20 s `sample` profile; renderer on); local scripts `census.py`, `hot.py`, `mix.py` and
`proxy/sse_shape.c` under `~/ngb-local/build-strat`. Aggregate counts and shares only, never function names or
addresses.

**M1. Counts are unchanged from #87 (deterministic clock).** Per frame: 29.99 M instructions (`NGB_PERF=1`), 36,297
lifted calls, 1,026 indirect calls, 308.6 kernel calls (135 + 135 critical sections), 198.1 MMIO faults, 70,970
push-buffer words, 44.6 fiber switches, 232 spin back edges, **0.36 `NtReadFile` per frame** (≈ 21 reads per second
in gameplay: the title streams during play).

**M2. Where the guest thread's busy time goes** (`sample`, 1 ms, 20 s inside the window; idle threads removed):
lifted code **55.5 %**, push-buffer parse and PGRAPH stub **22.6 %**, MMIO signal path **14.6 %**, rest 7 % (the #87
split within noise).

**M3. Hot lifted functions are few.** Of 11,557 lifted functions, 290 have ≥ 5 self samples; **38 functions hold 50 %
of lifted self samples, 121 hold 80 %, 200 hold 92 %**; the hottest holds 3.8 %. Median hot function: 82 tagged
guest instructions.

**M4. What the hot code is made of** (each sampled function's instruction classes, weighted by its samples): integer
45 %, branches 13 %, calls/returns 7 %, **SSE scalar 15 %, SSE packed 12 %, x87 7.5 %**; ≈ 1.0 guest memory operand
per guest instruction. **53 % of lifted samples fall in functions where more than 20 % of the instructions are
FP/SIMD**; 22 % in functions with more than 5 % x87. Static census of the whole lift: SSE scalar 26.8 %, SSE packed
8.7 %, x87 4.3 %, transcendental 0.4 % of tagged instructions; 2,037 indirect-call sites, **0 guarded
(devirtualised) arms** (no recorded target sets were fed to the lift); 47 spin sites.

**M5. What the compiler makes of it** (one lifted object, A64, Apple clang `-O2`): **54 % of A64 instructions are
loads or stores, ≈ 3.9 per guest memory operand**. Guest registers (GPRs, XMM, the x87 stack) live in the global
register block, and every guest access is a `volatile` store through a pointer that may alias it under
`-fno-strict-aliasing`, so the compiler reloads registers after each guest store. This is the main cost inside
"lifted code".

**M6. SSE shapes on arm64 (P)** (`~/ngb-local/build-strat/proxy`, synthetic: a 4x4 matrix times vec4 plus a scalar
normalise tail, the lift's own shapes, identical checksums; gcc 13 arm64 Linux in the colima VM / Apple clang, M1
cores, 7 rounds, best):

| Variant | gcc 13 (VM) | clang |
|---|---|---|
| A: as lifted (XMM in the register block, packed ops as per-lane loops) | 1.00x | 1.00x |
| B: XMM promoted to local unions, every register published at exit | **0.61-0.70x (slower)** | 0.81-0.96x |
| D: B, publishing only live-out registers | 0.75x | 1.16x |
| C: XMM as vector-typed locals (GCC vector extensions = NEON) | **1.56-1.66x** | **1.55x** |

Promotion alone does not pay on gcc (devkitA64's compiler): gcc keeps union arrays in stack memory. The gain comes
from vector-typed locals, so register promotion (b) and SSE-to-NEON (f) are one design.

**M7. Render thread** (second run, renderer on, `main` before #94, renderer started at 250 s of guest time, window
252-264 s, 720 presented frames). State the title set before 250 s is missing (222 texture failures and ≈ 90,800
vertex-fetch failures per frame), so these are **lower bounds** of the real cost. Per presented frame (H):
render-thread CPU **15.0 ms** (≈ 150 ms stock, E); busy 141.7 ms wall, mostly waiting on fences (MoltenVK on a loaded
M1); FF transform on the CPU 8.5 ms; 234 draws, **220 of them fixed-function** (92 lit), 12 through vertex programs;
**30 MB of vertex upload**; 8 submits, 13 passes, 10 barriers. **35 pipelines were created in the run, the slowest
took 382 ms**: one compile inside a frame is a visible hitch. The guest thread waited 86 ms per frame for ring space.
#94 (indexed draws, one submit) measured 21 ms render CPU per frame with full state; ADR 0028 moves the transform to
the GPU.

## Evaluation

Gain = stock ms per frame (E) on the named thread, from the measurements above; "guest" means per 16.7 ms tick
(≈ 23 ms after #92: ≈ 14 ms lifted code, ≈ 6 ms push-buffer parse, ≈ 3 ms other). Risk: L/M/H. Effort: S (≤ 1 PR),
M (2-3 PRs), L (more). Where: **lifter** = a patch to the pinned third-party toolkit (`deps/patches/`, ADR 0005: MIT
for xboxrecomp files, rebased at every lock bump, recorded in ATTRIBUTION); **post-lift** = our own C-to-C pass in
`tools/ngbtool` (GPL-3.0-or-later, like #92's `mmioclassify.py`) or a macro in our force-included prelude
(`src/recomp_rt/ngb_gen_prelude.h`). We prefer post-lift: no fork to rebase, it runs on the user's machine like the
lift, and the lock stays a plain pin.

### CPU and recompiler

**(a) Lazy/dead EFLAGS, flag fusing across blocks.** Already mostly done: the pinned lifter computes flags into
function locals (`_fa`, `_fb`, `CMP_*`), and the C compiler removes dead ones and fuses compare-and-branch across
blocks inside a function (SSA). What is left is flags live across calls and labels reached from outside
(`lahf`/`sahf`, the fallback flag variable: ≈ 1 % of tagged instructions). Gain ≤ 0.2 ms guest (E). Risk M (flag
semantics across calls). Effort M. **Lifter** (cross-function liveness needs the CFG the lifter has). Owner
`recomp-engineer`.

**(b) Register promotion: guest registers in host registers through hot code.** Load the GPRs, XMM registers and
the statically known x87 slots into function locals at entry; publish to the register block only where something
outside the function can read them: before calls, indirect calls, kernel calls, spin hooks, the entry checkpoint
slow path and returns, and reload after them (B3 in ADR 0009, with MW's `non_volatile_as_local` precedent). With the
registers no longer in memory, guest RAM accesses can drop `volatile` (B1) except at MMIO, DMA and spin sites, since
one host thread runs all guest code. XMM registers become vector-typed locals (M6). Cross-function (B3a: live
registers as C arguments) comes after. Gain: M5 says most A64 loads and stores are register traffic; if half go,
**−2 to −4 ms guest (E)**; B3a adds ≈ −0.85 ms (36,300 calls × 23.5 ns, FRAME_BUDGET.md). Risk **M-H**: a missed
publish point is a silent wrong result; fibers switch inside kernel calls, so every switch point must be a publish
point. Effort L. **Post-lift** for intra-function promotion (the lifted C is regular: register macros, labelled
blocks, call macros); **lifter** for B3a (it changes the function signature). Owner `recomp-engineer`.

*MMIO and the register block (as built in #104, PERF-15).* The guarded MMIO accessors (`ngb_gld*`/`ngb_gst*`, every
variable-address access under `NGB_MMIO_CLASSIFY=all`) are **not** sync points; direct ones (`ngb_mld*`/`ngb_mst*`)
are. This is safe because nothing a device access runs can read or write the calling thread's register block
(`g_regs`) before it returns (checked 2026-12-16 on `main` + #92):
- the bus callbacks (`rt_boot.cpp` → `mem::MmioBus` → `src/devices`, the NV2A puller and its method sink, the APU,
  AC97, USB) reference no register-block symbol and call no guest code: `src/devices`, `src/pgraph`, `src/gfx`,
  `src/present`, `src/platform` and `src/core` contain no `g_regs`, `ngb_rt_regs_*`, `ngb_rt_gpr_*`,
  `ngb_guest_cur`, `call_guest` or scheduler entry;
- an IRQ raised by a store (`IrqSink::set_level` → `SchedAdapter::set_line` → `Scheduler::post_interrupt`) only sets
  a pending bit; the ISR and its DPCs run at the next service point (entry checkpoint, spin pause, kernel call, IRQL
  lowering), all of which are calls and therefore sync points, and `ngb_rt_enter` saves and restores the whole block
  around guest code entered from the host anyway;
- the ADR 0018 fault path (a classified access that misses, or any unclassified one) runs in a signal handler that
  touches only the host `ucontext` and the bus, under the same rules;
- guest SEH is an interface stub (`src/glue/guest_seh.h`): no hardware fault raises a guest exception yet. Wiring
  one (ngb_seh_raise from the fault path) would read guest esp/fs from the block inside a plain statement, so that
  change must make memory-faulting statements sync points or run with `NGB_REGPROMOTE=off`.
Guard: `ngb_mmio_rd`/`ngb_mmio_wr` count their depth (`ngb_rt_mmio_depth`), and every runtime entry that reads or
writes the block (`ngb_rt_regs_save/load`, `ngb_rt_gpr_get/set`, `ngb_rt_enter`, `ngb_rt_jump`, the kernel trampoline) reports a
use inside a device access (`ngb_rt_mmio_reg_uses`, fatal unless a test turns it off); `tests/recomp_rt/test_rt.cpp`
(`mmio_never_touches_registers`) checks both sides. `NGB_REGPROMOTE_MMIO_SYNC=all` restores the conservative form.

**(c) Hot-function profiling feeding PGO, LTO and function order (ADR 0026).** LTO is on (−4.4 to −5.6 % host).
M3: 121 functions hold 80 % of lifted time out of 11,557 and a 24 MB `.text`, so an order file that packs them
(and their callees) into a few hundred KB matters on the A57 (48 KB L1I, 2 MB shared L2) far more than on the M1,
which cannot show it. PGO needs a profile from GCC-instrumented code: the host harness uses clang (different
profile format), so the PGO profile comes from a console run (ADR 0009 A6) or a Linux arm64 harness. Gain **−0.7 to
−1.4 ms guest (E, 5-10 % of lifted)**, console-measured only. Risk L (no semantic change; A/B per ADR 0026). Effort
M. **Build only** (link order and flags; the function list is a local, game-derived file, never committed). Owner
`perf-engineer` with `build-ci-engineer`.

*Status 2026-12-16 (host half done, #106).* `tools/ngb profile --order -- <harness command>` samples the player's
own harness run (macOS `sample`, 1 ms, top of stack; C++ frames mapped back to mangled names with `--symbols`) and
writes `func_order.ld` (for `NGB_FUNC_ORDER`), `func_order.ld64` (host A/B) and a TSV under `~/ngb-local/profile`
(refused inside any repository). On the local lift, scripted gameplay (two runs, 20 s + 45 s of samples): 402
functions, 80 % of samples in 103 of them. **Hot-set layout (H, static, nm):** the 80 % set spans 19.4 MB of `.text`
on 193 4 KiB pages without the order and 474 KB on 120 pages with it (all 402: 20.1 MB / 553 pages → 1.27 MB / 318
pages); the A57's L1 iTLB has 48 entries (U). **Host time (H):** gameplay window 240-320 s, 5 interleaved runs per
arm on a shared M1: guest ms/frame 4.80 → 4.60 (median; per-run spread 3.5-5.2, noise), whole-run cycles and IPC
identical (1.968e11 vs 1.967e11, IPC 2.622 vs 2.624), as expected on the M1. **Switch link (real lift, default LTO
profile, pinned devkitA64):** `_start` stays at `.text` offset 0, 376 of the 402 listed functions keep a section
(the rest inlined by LTO), placed in the listed order (374 of 375 pairs) within 1.4 MiB from offset 0x130; NRO
24,578,245 bytes. The console A/B stays owed (CONSOLE_TEST_CHECKLIST.md §11); PGO still needs a console or Linux
arm64 GCC profile.

**(d) Devirtualised indirect calls, direct tail calls.** 1,026 indirect calls per frame, 309 of them kernel thunks;
the 64 KiB cache (PERF-9) makes each cheap. The pinned lifter already emits guarded arms from recorded target sets
(`RECOMP_ICALL_SAFE_AT`, `--icall-sites`), but our runtime does not write the feedback dump, so this lift has 0
guarded arms. Gain: the call itself ≤ 0.2 ms guest (E); the real gain is that LTO can then inline the direct target
(counted in (c)). Risk L (an unseen target takes the old path). Effort S-M: write `icall_sites.json` from our runtime
under `RECOMP_ICALL_FEEDBACK`, record from the scripted gameplay, feed the lift. Kernel thunks become direct calls
by import binding. Direct tail calls: the compiler already emits sibling calls at `-O2`. **Post-lift input to the
lifter's existing option** (no patch). Owner `recomp-engineer`.

*Status (#112, PERF-16, measured 2026-12-16).* Built as our own post-lift stage `devirtualise` (`tools/ngbtool/devirt.py`)
rather than the lifter option, fed by `ngb icall-sites`: 324 of 3,197 sites armed by default (392 arms, 80 % of recorded
calls); per frame 29 % of the 1,040 indirect calls and tail jumps go direct (59 % with `NGB_DEVIRT_POLY=top`), the
host frame time is unchanged within noise (25.233 to 25.220 M instructions, -0.05 %). The gain is expected from LTO
inlining (item 7), not from the call itself; kernel thunks are not yet bound direct. Default: stage on, `POLY=off`.

**(e) x87 to scalar double/float with precision-safe fast paths.** 7.5 % of hot instructions, 22 % of lifted time in
x87-bearing functions (M4). The x87 stack lives in the register block (`fp_top()`), double-backed with precision
control. Rename stack slots to locals where TOP is statically known (B8: 1.11x / 1.24x on x87 kernels, P) and
compute in `float` when the precision control is 24 bits (bit-exact for + − × ÷ √). `fsin`/`fcos` stay exact (B9).
Gain **−0.3 to −0.7 ms guest (E)**. Risk M (precision control and TOP tracking). Effort M. **Lifter** for TOP tracking
across blocks; slot renaming inside a block can be post-lift. Part of (b)'s pass. Owner `recomp-engineer`.

**(f) SSE to NEON 1:1, then hand-written NEON for the top maths kernels.** SSE is 27 % of hot instructions and FP/SIMD
functions hold 53 % of lifted time (M4). Two steps:
1. **Prelude NEON** (post-lift, S): on non-x86 hosts the lift implements packed ops as per-lane loops
   (`RECOMP_XMM_LANEWISE`). Our prelude redefines `XMM_ADD/MUL/...` with GCC vector extensions / `arm_neon.h`
   (B10: 2.8x / 13x on per-lane kernels, P), keeping IEEE single precision, no FMA contraction (A3), and checking
   NaN and denormal behaviour against the differential vectors (AArch64 default-NaN and SSE QNaN propagation differ:
   use the bit-exact path where a test shows a difference). Gain −0.5 to −1 ms guest (E).
   Exception, as built in #101: RCPPS/RSQRTPS are x86 table estimates (≤ 1.5 × 2^-12 relative error, tiny RCPPS
   results flushed to zero) and are not reproduced; the NEON helpers keep the toolkit's non-x86 answer (correctly
   rounded 1/x, 1/√x, subnormal inputs as zero), the same as its scalar `rcpss`/`rsqrtss` on this host. This is a
   documented divergence from rule 4, not a bit-exact result (PERF-14, `src/recomp_rt/ngb_gen_sse.h`).
2. **Vector-typed register promotion** with (b) (M6: 1.55-1.66x on a matrix shape, P). Gain inside (b).
3. **Hand-written kernels** for the top maths functions (matrix multiply, skinning, vector normalise, collision
   tests) once (b) has landed and the profile still names them: we write a behaviour note in our own words (inputs,
   outputs, precision, aliasing, what the function computes), implement it from the note in NEON, and attach it with
   a `hooks.json` entry (`sub_<VA>` calls our hook, with the lifted body kept as a fallback, RECOMP_PIPELINE.md stage
   8) or a `patches.json` `call-hook-at-entry`. A differential test runs the lifted body and our kernel on
   synthetic inputs and must match bit for bit (or within a documented ULP bound, then only behind a preset option,
   rule 2). Nothing in `gen/` is edited (RECOMP-3); only addresses and our own code are committed, under the
   RECOMP-1 review. Gain only after (b): each kernel is ≤ 3.8 % of lifted time (M3), so ≈ −0.1 to −0.4 ms per kernel
   (E). Owner `recomp-engineer` (notes, hooks) with `test-author`.

**(g) Xbox-specific costs.**
- *Bounds via the reserved 4 GiB window* (B2): already the host fast path (no check, ADR 0023); on the Switch
  BENCH-1 is emulator-verified, console unconfirmed. If the console refuses it, the fallback is the `a < 64 MB`
  check with a cold path (no measurable cost, P). Gain 0 against the plan; it is a console confirmation. Owner
  `switch-platform-engineer`.
- *Memory barriers*: one host thread runs guest code, so guest-to-guest ordering needs nothing. Barriers only where
  another host thread reads guest memory: the push buffer once PERF-10 moves the parse (release at the DMA_PUT
  write, acquire on the render side), the APU voice tap (already an SPSC ring, ADR 0027), USB/OHCI descriptors.
  Removing `volatile` from RAM accesses is part of (b) (B1: 1.05x, P).
- *Small kernel calls*: 270 of the 309 kernel calls per frame are critical-section enter/leave. An uncontended fast
  path in the prelude (one host thread: an owner/recursion check without the trampoline and the ≈ 600-byte register
  copy) saves ≈ −0.1 ms guest (E). Risk L-M (must match the shim on contention). Owner `recomp-engineer` with the
  kernel-shim owner.
- *Fiber switches*: 44.6 per frame × 64 ns (P) ≈ 0.03 ms stock: nothing to gain.
- *Spin waits to events*: done in #67 (232 back edges and 3.6 pauses per frame left).

**(h) Core assignment.** Today (#75): guest on core 0, render on core 1, presenter on core 2, audio on the
presenter's core at 0x2B, file I/O synchronous on the guest thread, core 3 never requested. Proposed v2, with
PERF-10: core 0 guest only; core 1 render thread plus the asynchronous pusher (the parse moves there, ≈ 6 ms stock);
core 2 presenter, audio (0x2B) and an I/O worker (zpack decode and prefetch, (m)) at a lower priority than audio;
core 3 left to the OS. No two busy threads at one non-0x3B priority on a core (TIMING_AND_THREADS §6). Gain: moves
≈ 6 ms (pusher) and the streaming decode off the guest core (E). Risk M (render core load grows; it is already over
budget, so (i)/(k) come first). Effort S once PERF-10 exists. Owner `switch-platform-engineer`.

### GPU

**(i) Combiner and FF as precompiled SPIR-V variants, pipeline cache built in the background.** ADR 0028 decides the
shape: an FF uber vertex shader, then combiner pipelines specialised with specialisation constants. The SPIR-V is
game-independent and ships with the port; specialised pipelines are compiled **on the console**, in a background
thread at first run (prewarm from the title's own recorded configuration list, built locally) and on first use with
the interpreter pipeline as fallback, so there is never a compile stall in a frame (RENDERER.md §7). The
`VkPipelineCache` blob and the configuration list are game-derived and stay on the SD card, never shipped. Gain:
render core, the CPU transform is 8.5-20 ms host per presented frame (M7, ADR 0028) plus 30 MB of vertex upload,
so **≈ −85 to −200 ms stock (E)** for the FF shader; the 382 ms pipeline compile in M7 is the stutter the
background prewarm removes; GPU fragment time down by the interpreter's share (unmeasured on Maxwell; the M1 bench is
pixel-bound). Risk M (two transform paths must agree; NXVK support for the spec constants, U). Effort L (ADR 0028).
Owner `gpu-renderer-engineer`.

**(j) DXT as native BC1-3, unswizzle once at install.** Today every texture, DXT included, is decoded to RGBA8 on the
CPU (`src/gfx/nv_texture.*`). Maxwell samples BC1-3 natively (RENDERER.md §8). Upload DXT as BC (no decode, 4-8x
less memory and bandwidth), and for swizzled formats either unswizzle once at install into a GPU-ready layout in
zpack (a local, game-derived artefact on the SD card, never shipped) or with NEON at first use, cached. Palettised
(P8) and YUV formats are decoded in the fragment shader (palette as a small texture). Lossless. Gain: render-thread
CPU per texture upload and GPU bandwidth (both unmeasured per frame on the harness; texture uploads are
scene-change spikes, so the gain is in hitches more than in the mean). Risk L-M (install-time layout must match the
runtime's address keys; guest writes to texture memory must still invalidate). Effort M. Owner
`gpu-renderer-engineer` with `build-ci-engineer` (zpack layout).

**(k) Resolution, upscale and frame-level GPU hygiene.**
- **Internal resolution:** the lossless default renders at the original 640×480 or higher (720p-class: 960×720 4:3 /
  1280×720 16:9 in handheld, as RENDERER.md §13), with a good upscale filter (sharp bilinear; FSR 1 optional).
  Higher internal resolution and MSAA are preset options (rule 2). The "Original" preset keeps 640×480.
- **Tile-friendly attachments** matter less on Maxwell (immediate mode, RENDERER.md §2) but cost nothing: clear or
  `DONT_CARE` loads, no `TRANSFER_DST` on depth (keeps ZCULL).
- **No readbacks** to guest memory or the CPU in a frame (luminance and occlusion answered on the GPU or one frame
  late).
- **Batching:** one submit per frame is done (#94: 12.1 → 1.0); indexed draws done (#94: 348 → 130 bytes per
  triangle). Next: instancing only where the guest repeats identical state (measured by draw-key duplicates), state
  sorting inside a render pass only where the guest's order does not matter (opaque, depth-tested, no blending),
  minimal barriers (one per render-to-texture transition), descriptor reuse (descriptor sets keyed by texture and
  sampler, ring-allocated), push constants for per-draw constants (c0/c1, matrices) instead of UBO writes.
Gain: unmeasured per item on Maxwell; the order follows the render-thread profile (M7) and G2. Risk L-M (state
sorting must not change blending results). Effort M per item. Owner `gpu-renderer-engineer`.

**(l) GPU clock.** Stock clocks plus the official handheld boost (`apmSetPerformanceConfiguration`, 460.8 MHz GPU,
not an overclock) are the target for every preset (rule 6, ADR2-Q6 as revised by PR #95). The opt-in overclock
(Off / Mild / Boosted, off by default, never at launch, always restored) is the last item and is not counted in any
budget. Owner `switch-platform-engineer` (clock calls), `settings-ux-engineer` (the setting).

### I/O and memory

**(m) zpack LZ4/zstd with async prefetch from recorded access patterns.** zpack exists (ADR 0020: zstd 19, 128 KiB
blocks, LZ4 selectable). In gameplay the title reads ≈ 21 times per second (M1), today synchronously on the guest
thread. Move decode to the I/O worker (h), prefetch blocks from a recorded access list (file, offset, order; local,
game-derived, never shipped) and keep a block LRU, so a guest read finds the block decoded. Gain: no load hitches
(spikes, not mean); ADR 0020 estimates zstd 19 at ≤ 10 % of a core while streaming. Risk L-M (prefetch must not
reorder guest-visible completion). Effort M. Owner `switch-platform-engineer`.
*Status (PR #108, host):* implemented as designed in [IO_PREFETCH.md](../architecture/IO_PREFETCH.md): an I/O worker
(core 2, 0x2D on the console), sequential read-ahead plus an optional recorded list, a two-tier 16 + 4 MiB decoded-block
cache, and the title's overlapped reads (5,582 of 5,589 reads in the new-game run) completing from the worker in issue
order at guest-time points. Host numbers in FRAME_BUDGET.md ("zpack read-ahead and overlapped reads"); console open.

**(n) Memory budget under the application limit.** RENDERER.md §11 targets ≤ 1.2 GB of ≈ 3.2 GB. Additions:
guest RAM and the NRO in big pages where Horizon maps them (fewer TLB misses for the 24 MB `.text` and 64 MB guest
RAM; U on the console), lazy commit of the 4 GiB window (BENCH-1), pool allocators for the renderer's per-frame
objects (no `malloc` in the frame), the indirect-call cache instead of the 115 MB flat table (PERF-9, done), BC
textures (j) cutting the texture cache. Gain: TLB and hitch avoidance (E, console only). Risk L. Effort S-M. Owner
`switch-platform-engineer`.

**(o) Audio.** Already on its own thread (ADR 0027): ≈ 8 % of a core projected for 32 voices. NEON in the mixer
(resample and mix four samples per step) and a decoded-ADPCM block cache keyed by guest address (invalidated on guest
writes) would take it to ≈ 3-4 % (E). Gain on the audio core only; the guest thread is untouched. Risk L. Effort S.
Owner `switch-platform-engineer` (audio). Low priority while the audio core has headroom.
Done (feat/audio-neon): AArch64 NEON kernels for resample + volume + accumulate, s16 to float, clamp and stereo
interleave (`apu_mixer.cpp`), bit-identical to the scalar path (same operations in the same order, no FMA; test
`neon_and_scalar_mixers_give_the_same_bits_on_random_voices`), golden WAV checksum unchanged. The ADPCM block cache
is now verified by content (raw 36/72 bytes compared once per voice per frame), so a block the title rewrites in place
is re-decoded (fixes the #89 nit). Host (H, Apple M1, synthetic voices, per 5 ms block): 11 voices (the harness's
title count) 0.0196 ms scalar to 0.0079 ms NEON, 32 voices 0.0301 to 0.0204 ms; x10 proxy (E): 0.20 to 0.08 ms and
0.30 to 0.20 ms.

### Frame pacing, latency, thermals

- **Exact pacing:** 60 fps = one present per vblank; 30 fps = the game's own 2-tick mode presented at a strict
  33.3 ms cadence (never a present cap that leaves logic at 60, RENDERER.md §12). IMMEDIATE plus our pacer against
  FIFO with swap interval 2, chosen by the S15 frame-time histogram (P99, count over 33.3 ms), not by feel.
- **Input latency:** sample input as late as possible before the guest tick that reads it (the pad bridge already
  hands the newest state); at most one frame queued in the presenter; no extra buffering in the pacer. Measure
  input-to-photon on the console with a high-speed camera (checklist).
- **No jitter:** no compile, allocation, file decode or readback on the guest or render thread inside a frame
  ((i), (m), (n)).
- **Handheld thermals and battery:** the boost mode raises GPU power; a 30-minute handheld soak on Erista (heats
  sooner) and Mariko at each preset, logging clocks, temperature (`tsSession`), battery drain per hour and frame
  times. Never react to temperature by lowering quality automatically (rule 3).

## Options considered

1. **Continue recipe v1 in its ADR 0009 order** (lifter items first). Rejected: the measured frame says the render
   thread is ≈ 10x over budget and the push-buffer parse and MMIO are 37 % of the guest tick; codegen alone cannot
   close the gap.
2. **Ranked by measured stock ms per frame, cheapest-first within a tie, with the rules above (chosen).**
3. **Quality-for-speed by default** (lower internal resolution, fewer effects, fast maths). Rejected: violates the
   directive and rules 1-2.

## Decision

Option 2. The ranked queue below is the implementation order. Every item is an A/B with identical guest-visible
counts on the harness and lands behind an option; console numbers replace the (E) column when the founder's runs
report them (CONSOLE_TEST_CHECKLIST.md §11).

## Ranked implementation queue (PR-sized)

| # | Item (scope letter) | Thread | Gain, stock ms per frame (E) | Risk | Effort | Depends on | Owner |
|---|---|---|---|---|---|---|---|
| 1 | Merge #92: MMIO classification at lift time (g, PERF-11) | guest | **−4** (−15 % instructions, H) | L | done, in review | — | `recomp-engineer` |
| 2 | FF uber vertex shader (i, ADR 0028 step 1) | render | **−85 to −200** | M | L | — | `gpu-renderer-engineer` |
| 3 | Asynchronous pusher on the render core (h, PERF-10): ADR, then implementation | guest | **−6** (moved to render) | M | L | 2 (render headroom) | `gpu-renderer-engineer` + device model |
| 4 | Prelude NEON for packed SSE (f.1). **Done: #101 (PERF-14)**, −1.0 stock (P from H) | guest | −0.5 to −1 | L | S | — | `recomp-engineer` |
| 5 | Register promotion pass: GPRs, vector-typed XMM, x87 known-TOP slots, non-volatile RAM (b, e, g, f.2). **GPR + XMM done: #104 (PERF-15)**, −2.4 to −6.7 stock (P from H, median to best of three; −9 % instructions); x87 slots built but off (no gain); non-volatile RAM not done | guest | **−2 to −4** | M-H | L (3 PRs: GPR, XMM, x87) | 4 | `recomp-engineer` |
| 6 | Specialised combiner pipelines + background prewarm + on-SD pipeline cache (i, ADR 0028 step 2) | GPU, render | GPU fragment time (G2); 0 stutter | M | M | 2 | `gpu-renderer-engineer` |
| 7 | Hot-function order file from host samples; console PGO run (c) | guest | −0.7 to −1.4 | L | M | 5 (profile after codegen changes) | `perf-engineer` + `build-ci-engineer` |
| 8 | Native BC1-3, P8/YUV in shader, install-time unswizzle (j) | render, GPU | upload spikes, memory 4-8x on DXT | L-M | M | — | `gpu-renderer-engineer` |
| 9 | Frame pacer: exact 30/60 cadence, S15 histogram, late input sampling (pacing) | presenter | P99 jitter | L | M | 2 | `gpu-renderer-engineer` + `switch-platform-engineer` |
| 10 | Indirect-call feedback dump → guarded arms; kernel thunks bound direct (d). **Arms done: #112 (PERF-16)**, 29 % of dynamic indirect calls direct (42 % of non-kernel), 0 measurable host gain (P); kernel thunks still generic; `NGB_DEVIRT_POLY=top` opt-in (changes counters) | guest | ≤ −0.2 (+ inlining in 7) | L | S-M | — | `recomp-engineer` |
| 11 | zpack decode on an I/O worker + recorded prefetch (m) and core plan v2 (h) | I/O | load hitches | L-M | M | 3 | `switch-platform-engineer` |
| 12 | GPU hygiene: push constants, descriptor reuse, minimal barriers, safe state sorting, no readbacks (k) | render, GPU | per G2 profile | L-M | M | 2, 6 | `gpu-renderer-engineer` |
| 13 | Hand-written NEON kernels via hooks for the top maths functions (f.3) | guest | −0.1 to −0.4 each | M | S each | 5, 7 | `recomp-engineer` + `test-author` |
| 14 | Critical-section fast path (g) | guest | −0.1 | L-M | S | 5 | `recomp-engineer` |
| 15 | B3a register arguments across lifted calls (b) | guest | −0.85 | H | L (lifter patch) | 5 | `recomp-engineer` |
| 16 | Memory: big pages, lazy commit, frame pools (n) | all | TLB, hitches (console) | L | S-M | BENCH-1 | `switch-platform-engineer` |
| 17 | Audio NEON mix + ADPCM block cache (o) | audio | audio core −4 % | L | S | — | `switch-platform-engineer` |
| 18 | Cross-call flag liveness (a) | guest | ≤ −0.2 | M | M (lifter patch) | 5 | `recomp-engineer` |
| 19 | Official handheld boost request per preset (l) | GPU | GPU 307 → 460.8 MHz | L | S | ADR 0029 | `switch-platform-engineer` |
| 20 | Opt-in overclock setting (l, PR #95), off by default, never in a preset target | — | headroom only | M | S | stock-clock results of 1-19 | `switch-platform-engineer` + `settings-ux-engineer` |

Expected guest tick after items 1, 3, 4, 5, 7 (E): ≈ 23 − 6 − 0.7 − 3 − 1 ≈ **12-13 ms stock**, inside the 60 fps
target of 13.3 ms only at the optimistic end, and comfortably inside 26.7 ms per two ticks for 30 fps. The render
core after item 2 is unknown until the profile is redone (it carries the pusher after item 3).

## Lifter versus post-lift (licence and pinning)

| Item | Where | Why |
|---|---|---|
| (a) cross-call flags | lifter patch | needs the lifter's CFG and call-site liveness |
| (b) intra-function promotion | post-lift pass + prelude | the lifted C is regular; our pass, GPL-3.0-or-later, runs locally |
| (b) B3a register arguments | lifter patch | changes every function's signature and call |
| (d) devirtualisation | neither: the lifter's existing `--icall-sites` option, fed by our runtime's dump | no patch |
| (e) x87 slot renaming in a block | post-lift | the stack ops are macros (`fp_top`, `fp_pop`) |
| (e) TOP tracking across blocks, precision-control propagation | lifter patch | needs the lifter's dataflow |

Lifter patches live in `deps/patches/` against the pinned commit (`deps/recompiler.lock`, ADR 0005). They modify
MIT-licensed xboxrecomp files, so they are ours under the file's licence (MIT) and recorded in ATTRIBUTION.md; the
open question whether ngbrecomp's modified copy is MIT or GPL-3.0 (ADR 0005, RECOMP-6) does not change our ability
to distribute patches, since both licences allow it (not legal advice). Each patch is rebased at every lock bump, so
we keep them few, small and behind lifter options (ADR 0009 C1), and offer them upstream. Post-lift passes avoid all
of this and are preferred whenever the generated C carries enough structure.

## Console-only measurements

Listed in [CONSOLE_TEST_CHECKLIST.md §11](../CONSOLE_TEST_CHECKLIST.md): the ×10 factor (PERF-2), function-order and
PGO A/Bs (c), register promotion and NEON A/Bs on the A57 (b, f), the 4 GiB window and big pages (g, n), the
Horizon MMIO fault cost (MEM-1, decides how much #92 is worth there), GPU time per preset at 307.2 / 460.8 / 768 MHz
(i, k, l), pipeline prewarm time at first run (i), zpack decode cost while streaming (m), frame-time histograms for
30/60 pacing, input-to-photon latency, and the 30-minute handheld thermal and battery soak.

## Consequences

- Good: the order follows measured cost; every item keeps the game's content and its default output.
- Good: most CPU items are post-lift passes or prelude macros, so the toolkit stays a plain pin.
- Bad: item 5 is the riskiest CPU change (silent wrong results); it needs a dedicated differential test set and the
  determinism of PERF-7 to A/B on the harness.
- Bad: the render core carries more work after item 3; items 2 and 6 must land first.
- Open questions added: PERF-12 (order file from host samples) and PERF-13 (register promotion as a post-lift pass),
  in [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md).
