# Intro movie decode: profile, codegen wins, and what is left

Follow-up of [BOOT_TIME.md](BOOT_TIME.md) §7.1 and §10 rank 3: the game's intro movie (MPEG-1 video and ADX audio,
decoded by the game's own player in the lifted code) ran at 0.44 to 0.52x real time on the M1 E-core in #154, about
0.15x on the A57 estimate. Target: at least 1.0x on the console proxy with margin, content unchanged.

Labels as in ADR 0021: **(H)** measured on the macOS host harness (Apple M1), **(E)** estimate, **(U)** unverified. No
number here is a Switch measurement. Aggregate figures only: no function names, guest addresses, frames or audio from
the game are recorded here (AGENTS.md).

## 1. Method (local only)

- Lift: the rc4 lift with the local annotation set, then the console build's own post-lift stages on the player's
  machine (devirtualise with no recorded target set, `promote-registers` in its default mode), harness built with
  `NGB_CONSOLE_MEM=1 GEN_OPT=-O2` and run with `--console-memory` (ADR 0036), as the Switch build compiles the lift
  (`-O2`, register promotion on). #154 measured an `-O1` build without devirtualisation or register promotion; both are
  reported below.
- Determinism: fresh root per run with a pre-formatted cache partition (no relaunch), no input, `NGB_IO_ASYNC=0
  NGB_IO_PREFETCH=0`, `--pusher sync`; the guest clock is simulated, so the guest's work per guest second is fixed and
  the instruction counts repeat exactly between runs of one build.
- Window: guest 38 to 54 s (the movie), `--perf-window-ms 38000 --time-limit-ms 54000`: guest-thread CPU, process
  retired instructions and cycles over the window. **Cycles** are the A/B measure (independent of the host's load;
  four other agents shared the machine). Real-time factor (RTF) = 16 guest s / guest-thread CPU s on the E-core
  (`taskpolicy -b`); the A57 estimate is E-core RTF / 3.3 as in BOOT_TIME.md §1 (E).
- Profile: macOS `sample` (1 ms) of the E-core run for 12 to 14 s inside the window, top-of-stack counts on the
  harness binary, grouped by role from each hot function's instruction mix (local scripts, not committed). The
  in-process sampler (`--sample-ms`) cannot be used on a register-promoted build: it reads the guest register block
  from a signal handler, which the promotion's debug check forbids.

## 2. Where the time goes (H, console-faithful baseline, E-core, 8,374 busy samples)

| Role (lifted code) | Functions | Share | Shape |
|---|---:|---:|---|
| Colour conversion (YUV to RGB through lookup tables) | 1 | 29.6 % | MMX `paddw`/`psraw`/`packuswb`/`pextrw`, table loads |
| Coefficient decode and dequantisation (VLC through a 166/174-entry jump table, prescale through the x87 stack) | 2 | 25.2 % (16.7 + 8.5) | integer, `imul`/`sar`/`or`, `fild`/`fmul`/`fstp`, an indexed jump per coefficient |
| Motion compensation (half-pel averages, block copies) | about 14 | 23.8 % (largest 7.1 %) | integer byte loads and stores, MMX `pavgb` |
| IDCT (float, 8x8) | 1 | 17.5 % | packed SSE `addps`/`subps`/`mulps`/`shufps`, `cvtps2pi` + `packssdw` |
| Everything else | | 3.9 % | ADX audio decode, memcpy (0.4 %), file reads (0.2 %), kernel calls, icall lookups (0.8 %): each under 1 % |

- **Scheduler**: the guest thread is saturated through the movie (guest-thread CPU = wall time); it never waits.
  All guest threads run as fibers on one host thread (ADR 0017), so the decoder is not starved by another guest
  thread, and there is no idle time to recover.
- **I/O**: 264 reads, 7.8 ms blocked in 58 s with synchronous reads: not a factor.
- **GPU upload**: not on the guest thread's path in these runs (renderer off; with `--frames` the flip waits at most
  50 ms for the render thread, ADR 0025).
- **Bounds checks** (ADR 0036): the same promoted lift in the host layout (no checks, fault handler) takes 13.20 G
  cycles against 15.16 G in the console layout: the checks cost **1.15x** in the movie (5.6 % in gameplay).
- **SSE to NEON**: the IDCT's packed float ops are vector locals as intended; each op carries the x86 NaN check
  (compare, reduce, branch: five A64 instructions next to the one that computes), and each 16-byte access paid two
  compares (RAM range, then the console window).

## 3. Changes (generic: the lifter's output is not edited, RECOMP-3)

| # | Change | Where | Cycles in the window (H, E-core) | Speedup |
|---|---|---|---:|---:|
| 0 | #154's build (`-O1`, no devirtualisation, no register promotion) | | 39.36 G | (0.50x of 1) |
| 1 | Console-faithful baseline (`-O2`, devirtualise, register promotion as the Switch build) | | 19.76 to 20.14 G | 1.00x |
| A1 | **MMX helpers are register-free**: the promotion's purity scan now knows helpers defined by a macro invocation per name and the x86 intrinsics their x86-64 variant calls; before, every MMX statement was a sync point that published and reloaded all GPRs | `tools/ngbtool/regpromote.py` VERSION 4 | 15.41 to 15.51 G | **1.30x** |
| A2 | **MMX as NEON**: one NEON instruction per MMX instruction instead of the generated header's lane loops, bit-exact | `src/recomp_rt/ngb_gen_mmx.h`, prelude | 15.29 G | 1.01x |
| A3 | **MMX registers promoted** to function locals (13 functions in this lift) | `regpromote.py` | 15.21 G | 1.005x |
| B1 | **One compare per packed SSE access** in the console layout (window test first) | `src/recomp_rt/ngb_gen_sse.h` | 15.07 G | 1.004x |
| | **All (A1 to B1) against the baseline** | | 19.76 G to 15.07 G | **1.31x** |

Real-time factor over the movie (H for the M1, E for the A57):

| Build | M1 E-core RTF | A57 estimate |
|---|---:|---:|
| #154's build | 0.47x | 0.14x |
| Console-faithful baseline | 0.84 to 0.92x | 0.26 to 0.28x |
| This change (A1 to B1) | 1.13 to 1.17x | **0.34 to 0.35x** |
| Host layout, no bounds checks (upper bound for option (b)) | 1.30x | 0.40x |

Instructions retired in the window: 47.1 G to 38.0 G. A2 and A3 are kept although their gain is small on the M1: the
lane loops were already partly vectorised by clang, and they are the same NEON shape GCC (the console's compiler) is
given; their gain on GCC is not measured (U).

## 4. Equality proof (H)

The harness was not deterministic during the movie (ADR 0034 G3): two runs of one binary differed in 39 of 557 frames
and in the WAV from guest 38.5 s, with synchronous reads. Both captures, not the guest, were the cause: the audio
thread mixed voices from guest RAM whenever it ran, and a flip waited at most 50 ms for the render thread, which then
read texture memory the guest was already rewriting. `--deterministic-capture` (new, host harness) mixes audio on the
guest thread at each APU frame (`ApuAudio::Options::synchronous`) and lets a flip wait for the render thread without
that bound. With it:

| Pair (0 to 56 s guest: notices, the whole movie, the title fade; `--frames 6`, `--audio-wav`) | Frames equal | WAV |
|---|---:|---|
| baseline against baseline | 557 / 557 | equal |
| this change (A1 to B1) against baseline | **557 / 557** | **equal** |

Unit level: `tests/recomp_rt/test_mmx.c` (NEON against a scalar model of each MMX instruction, 8.6 M checks; the
model against the processor's own instructions on x86-64), the register-promotion differential test with MMX
statements and a dropped MMX publish or reload detected (`tools/tests/test_regpromote.py`), and the console-layout
test for packed SSE accesses (`tests/recomp_rt/test_console_mem.c`).

## 5. What is left, ranked (gain on the A57 estimate)

The movie needs about 3x more than the generic wins above deliver; the remaining generic items together reach about
0.45x (E):

| Rank | Option | Expected | Risk | Note |
|---|---|---|---|---|
| 1 | **(c) Native decoder kernels through the hook mechanism**: host implementations of the four hot roles (colour conversion, coefficient decode, motion compensation, IDCT) that reproduce the game's results bit for bit, written from behaviour notes in our own words, attached through the local `hooks.json`, the lifted functions kept as the fallback | 3 to 6x on 96 % of the movie (E): about 1.0 to 1.5x on the A57 | M: bit-exactness to the game's own float IDCT and rounding; RECOMP-3 process | ADR 0037, accepted; being built: section 6 |
| 2 | Jump tables as `switch` on the index at lift time: the coefficient decode's indexed jump is a 166-way compare chain (a binary search after the compiler) per coefficient; reading the table from the XBE at post-lift time turns it into one bounded indexed jump. Generic: every jump table in the game | up to 1.1x (E) | M | post-lift pass like `devirt.py`; needs the table bytes, which the lift already trusts |
| 3 | (b) Bounds checks: hoist or prove ranges at lift time (ADR 0036) | at most 1.15x (H, measured upper bound) | M | a guest base reloaded after every volatile store is part of it |
| 4 | Cheaper x86 NaN check per packed float op (branch-free fix-up instead of compare, reduce and branch) | about 1.05x (E) | L | IDCT only |
| 5 | (d) Another core | none without (c) | | all guest code runs on one host thread (ADR 0017); a native kernel could split a frame's colour conversion across two cores |
| 6 | (e) Frame skip | opt-in fallback only, off by default (ADR 0030 rule 2) | | changes what the player sees; not implemented |

Until then the player-side answer stays `[general] skip_intro` (BOOT_TIME.md §7.2), and cutscenes that use the same
player are affected the same way (U: not profiled).

## 6. Native kernels (ADR 0037), one per PR

Each kernel replaces one hot stage of the game's player through the local annotation set (`hooks.json`, `fallback:
true`; `data.json` names the game variables a stage touches, `gen/hooks_table.c` turns them into `ngb_data_table`
for `ngb_rt_data_va`, hooksplit VERSION 3). The kernels are in `src/recomp_rt/ngb_mv_*.cpp`, the shared host side
(switches, guest pointers, entry charges, the differential mode) in `src/recomp_rt/ngb_mv.cpp`. A kernel checks the
call's arguments and buffers first; anything it does not recognise (sizes, overlapping buffers, memory outside plain
RAM, a stream it cannot decode) declines before any guest-visible write and the lifted body runs. Each call charges
the guest clock the same function entries the lifted path would pass (100 ns each, rt_boot.cpp), so the guest's
timing and the scheduler's preemption points do not move.

Switches: `-DNGB_MOVIE_KERNELS=0` (build) compiles every hook to decline; `NGB_MOVIE_KERNELS=off` (environment)
forces the lifted path for all, `NGB_MV_OFF=colour,...` for some (groups `coeff`, `mc`, `mb`); `NGB_MV_STATS=1` prints
per-kernel counters. `-DNGB_MV_INLINE_HOOKS=0` (build, local A/B) keeps every hooked call on the out-of-line path of
#164 (section 6.2).

Gates, per kernel (ADR 0037):
- **G1** `tests/recomp_rt/test_mv.cpp` (`make -C src/recomp_rt test-mv`; NEON bodies on the arm64 CI job, the
  portable bodies on x86-64), synthetic inputs against references written from each stage's description.
- **G2** `NGB_MV_DIFF=1` (local, nothing saved): every call runs the kernel, records what it wrote and the registers
  it left, undoes it, runs the lifted function on the same state and compares the bytes, the eight general registers
  and the number of function entries; `NGB_MV_DIFF_FULL=<n>` also compares all of guest RAM (except the dead stack
  below the call) on the first 4 calls and every n-th.
- **G3** `--deterministic-capture`, kernels on against `NGB_MOVIE_KERNELS=off` on the same binary: frames
  (`--frames 6`) and WAV.

Movies reached by the local input scripts (names of game files stay local): the intro (no input, guest 38 to 54 s),
and the New Game opening cinematic (the scripted new game: menu presses, then guest 13 to 108 s, about 95 s, played to
the end; the presses do not skip it). The chapter cutscene movies need story progress no script from a fresh root
reaches (a 300 s scripted new game reads no other movie file; U: they use the same player).

| Kernel | G1 | G2 (intro, opening; calls compared) | G3 intro | G3 opening cinematic |
|---|---|---|---|---|
| Colour conversion (`ngb_mv_colour`) | 76 cases, 0 failures | 546 + 2,955, 0 mismatches (memory, registers, entries; 57 full-RAM compares) | 557 / 557 frames, WAV equal | 1,147 / 1,147 frames, WAV equal |
| Coefficient decode, intra and non-intra blocks (`ngb_mv_coeffs`) | 9,700 synthetic blocks (both kinds, escapes, invalid streams), 0 failures | 4,764,078 intra + 13,119,603 non-intra, 0 mismatches (plus sampled full-RAM compares) | with colour: 557 / 557, WAV equal | with colour: 1,147 / 1,147, WAV equal |
| Motion compensation and block reconstruction (`ngb_mv_mc`: intra and inter reconstruction, bidirectional, full-pel copy, half-pel h, v, hv) | 4,000 synthetic macroblocks and predictions (full-range clamp indices, coded masks, both averages), 0 failures | 33,593,010 real calls over 7 functions, 0 mismatches | all kernels: 557 / 557, WAV equal | all kernels: 1,147 / 1,147, WAV equal |
| IDCT (`ngb_mv_idct`) | 10,000 synthetic blocks (AAN-like and random constants, saturation, out of int32 range, NaN, round half to even), 0 failures | 16,159,656 real calls, 0 mismatches | with the above: 557 / 557, WAV equal | with the above: 1,147 / 1,147, WAV equal |
| Macroblock level (`ngb_mv_mb`: intra and non-intra coefficients with the IDCT stage and its DC fill; intra reconstruction with its destinations; forward, backward and bidirectional prediction with reconstruction), section 6.2 | 6,000 synthetic macroblocks (both kinds, DC predictor chains, coded patterns), 20,000 DC roundings, 20,000 prediction plans against ISO/IEC 11172-2 2.4.4, 6,000 reconstructions with clamp-shaped and altered tables, 0 failures | 1,323,429 (intro) + 6,338,818 (opening) real calls over 6 functions, 0 mismatches (memory, the eight general registers, entries; 285 + 1,289 full-RAM compares) | all kernels: 557 / 557, WAV equal | all kernels: 1,147 / 1,147, WAV equal |

The G3 rows compare each stage's kernels on (the earlier stages on too) against all of them off, on one binary.
The coefficient kernels keep what the game's code leaves in its own argument slots and in the block structure's
"last long code" fields; the non-intra one's scratch slot depends on the game's 9-bit decode windows, which the
kernel tracks (G2 found the rule: a window that ends the block with exactly one coefficient leaves that
coefficient's value there, any other leaves the bit window).

Measurement as section 1 (console layout, `-O2`, devirtualised and register-promoted lift as the Switch build; guest
38 to 54 s; one binary, `NGB_MOVIE_KERNELS=off` for the baseline). Decode time per movie frame = guest-thread CPU
over the window / 480 frames (16 s at 30 fps); the A57 estimate is the E-core figure times 3.3 (RTF / 3.3), (E).

| Build | Cycles (E-core) | P-core ms/frame, RTF | E-core ms/frame, RTF | A57 estimate ms/frame, RTF |
|---|---:|---:|---:|---:|
| Lifted (this lift, kernels off) | 14.27 G | 5.44, 6.12x | 27.9, 1.20x | 92.0, **0.36x** |
| + colour conversion | 12.62 G | 4.96, 6.72x | 25.1, 1.33x | 82.9, **0.40x** |
| + coefficient decode | 10.22 G | 3.77, 8.82x | 18.8, 1.77x | 62.0, **0.54x** |
| + IDCT | 8.21 G | 3.19, 10.49x | 16.1, 2.07x | 53.2, **0.63x** |
| + motion compensation (all four kernels) | 6.45 G | 2.63, 12.73x | 12.9, 2.58x | 42.6, **0.78x** |
| all four, after the IDCT PR's runtime changes (a second off/on pair, same session) | 6.18 G | | 2.28x faster than off | **about 0.82x** (E) |
| macroblock level (section 6.2; another session: lifted 15.38 G, block level 6.22 G) | 4.43 to 4.70 G | | 8.7 to 8.9, 3.74 to 3.82x | 28.8 to 29.4, **1.13 to 1.16x** |

The E-core's clock moves with the host's load (one binary gave 1.05 to 2 GHz between sessions), and so do its cycles
a little (memory stalls cost fewer cycles at a lower clock): compare rows within one session. In the session of the
last row, the cycle ratio against the lifted build (3.36x) applied to the lifted row above gives about **1.2x** on
the A57 estimate; the measured E-core time gives 1.13 to 1.16x.

New Game opening cinematic, guest 13 to 108 s (95 s, 2,850 movie frames at 30 fps), same method:

| Build | Cycles (E-core) | E-core ms/frame, RTF | A57 estimate ms/frame, RTF |
|---|---:|---:|---:|
| Lifted (kernels off) | 59.69 G | 18.2, 1.83x | 60.1, **0.56x** |
| Block-level kernels (`NGB_MV_OFF=mb`) | 26.89 G | 8.4, 3.96x | 27.8, **1.20x** |
| Macroblock level (two runs) | 21.61 to 21.93 G | 6.1 to 6.9, 4.80 to 5.43x | 20.2 to 22.9, **1.45 to 1.65x** |

The profile after #157 (section 3) is not section 2's: coefficient decode 29.6 %, motion compensation 26.8 %, IDCT
23.4 %, colour conversion 15.5 % (E-core sample of the A3 build). The order of the kernels follows ADR 0037 and
section 2 (colour first: smallest, it carries the shared host side); the rest go by the current profile.

### 6.1 Where the movie stood after the four kernels (#164)

With the four block-level kernels the intro decoded at about 2.3 to 2.6x real time on the M1 E-core, **about 0.8x on
the A57 estimate**. An E-core profile put a third of the time in the kernels' own work, a third in per-call cost
(about 11 M hooked calls in the intro, 59 M in the opening cinematic: one per 8x8 block and stage, each paying the
hook wrapper, the register copies, the argument checks and the entry charge), and the rest in the lifted
per-macroblock glue around the kernels. Section 6.2 takes the first two steps that profile suggested.

### 6.2 Macroblock-level hooks and a cheaper hook entry

**Hooks one level up.** Six of the player's per-macroblock functions are hooked (`src/recomp_rt/ngb_mv_mb.cpp`;
local notes in our own words, bindings in the local `hooks.json` and `data.json`). Each does in one call what the
lifted function does through 6 to 16 calls of the block-level stages, and leaves the same guest memory, the same
eight general registers (the published frame pointer included) and the same function-entry charge:
- intra macroblock: clear the six float blocks, decode six intra blocks (DC predictors chained per component), the
  flag bytes, then the IDCT stage (IDCT, or every sample = the DC rounded half away from zero for a DC-only block);
- non-intra macroblock: the coded blocks, the stage mask, the IDCT stage on the coded blocks;
- intra reconstruction with the macroblock's six destinations;
- forward, backward and bidirectional reconstruction: the player's six-prediction plan (full- and half-pel parts of
  the luma vector, the chroma vector halved toward zero, the prediction function from the player's own table, read
  at run time), the prediction job's fields as the last prediction leaves them, the destinations, the reconstruction.

Each checks the player's function pointers against the bound ones and checks ranges once per set of pointer values
(memoised); per call only the stream, the reference areas and the destinations are checked. Anything else declines
before a write and the lifted function runs, reaching the block-level hooks as before. In the intro the macroblock
hooks replace all block-level calls: **1.32 M hooked calls instead of 10.2 M** (6.3 M instead of about 59 M in the
opening cinematic).

The reconstructions also take a NEON path when the game's clamp table has the plain clamp shape over -256..511
(compared on every call) and a row's indices lie in that range; other rows and tables take the lookups.

**Cheaper hook entry (generic, every movie hook).** The common case of `ngb::mv::run` is now inline: one flag test,
the kernel inlined (a template argument instead of a function pointer), and the guest's eight general registers read
and written in place in the register block (`ngb_rt_gpr_block`) instead of copied in and out through two calls. The
first call, the differential mode and the statistics keep the out-of-line path. At block level (10.2 M calls in the
intro) it saves 1.1 G of 15.7 G instructions and 4 to 9 % of the cycles (A/B with `-DNGB_MV_INLINE_HOOKS=0`, same
session); at macroblock level the difference is within noise (1.3 M calls).

**What limits it now.** An E-core profile of the macroblock build (intro, 2 s inside the movie) is the kernels' own
work: intra coefficient decode 23 %, the IDCT 15 %, intra reconstruction 11 % (before its NEON path), colour
conversion 8 %, macroblock assembly and checks about 10 %; the lifted player code (slice and macroblock header
parsing, motion vectors) and the hook entries are a few percent each. Further gains are inside the kernels: a faster
VLC decode (two codes per table step), the IDCT on two blocks at a time, and (ADR 0037) splitting the colour
conversion of a frame across a second host core.

**Multithreaded decode** cannot go further: the player is one guest thread that decodes, predicts and
reconstructs block by block in stream order, and all guest code runs on one host thread (ADR 0017). Slice or frame
pipelining would need the player's own control flow to run out of order, which changes the guest's call order and
memory writes; only work inside one kernel call can move to another core, and the only call large enough is the
colour conversion (item 3).

The chapter cutscene movies need story progress no script from a fresh root reaches (a 300 s scripted new game reads
no other movie file; a no-input run stays on the intro and the title until it stalls at about 237 s guest), so they
are not covered by G3 (U: they use the same player and the same kernels).

### 6.3 Kernel speedups for the next version: IDCT in registers; a faster VLC decode measured and dropped

Method as section 1 and 6 (console layout, `-O2`, devirtualised and register-promoted lift, E-core, cycles over the
window; one binary per variant built from the same lifted objects, pairs alternated in one session). The A57 figures
apply the measured cycle ratio to section 6.2's range (E).

**IDCT (`ngb_mv_idct`, this change).** The NEON body transposes between its two passes in registers (4x4 transposes)
instead of storing the first pass and reloading it; the arithmetic and its order are unchanged. The scratch the guest
sees is written only when asked: at macroblock level every IDCT rewrites all of it, so only the last IDCT'd block of a
macroblock stores its first pass there. Micro-benchmark (H, synthetic blocks): 1.26x on both M1 core types. Two blocks
interleaved in one call gained on the P-core (1.38x) but lost on the E-core (1.20x, register spills), so it is not
used.

| Window (E-core cycles) | main | this change | Ratio |
|---|---:|---:|---:|
| Intro, guest 38 to 54 s (three pairs) | 4.66 to 4.78 G | 4.52 to 4.57 G | **1.04x** |
| Opening cinematic, guest 13 to 108 s | 21.85 to 21.92 G | 21.08 to 21.18 G | **1.03 to 1.04x** |

Real-time factor on the A57 estimate (E): intro **about 1.17 to 1.25x** (section 6.2: 1.13 to 1.2x), opening cinematic **about 1.50 to 1.70x** (1.45 to 1.65x; this session measured 1.38 to 1.44x for main and 1.42 to 1.48x with this change). Below the
1.4x intro target: the remaining time is spread over many stages (section 6.2's profile), and the coefficient decode
did not get faster (below).

Gates: G1 `test_mv` (the IDCT also without the scratch), 0 failures; G2 `NGB_MV_DIFF=1 NGB_MV_DIFF_FULL=1000`, intro
1,416,455 and opening cinematic 6,015,184 macroblock-level calls compared (plus the colour conversion's), 0 memory,
register or entry mismatches (1,441 + 6,043 full-RAM compares); G3 `--deterministic-capture`, kernels on against
`NGB_MOVIE_KERNELS=off` on one binary: intro 557 / 557 frames, opening cinematic 1,147 / 1,147 frames, WAV equal in
both.

**Coefficient decode: measured, not kept (#170, closed).** A 64-bit bit reader (refilled a word at a time, the
guest's reader state rebuilt from the bits consumed) with a 4,096-entry table that decodes up to two short codes and
the end of block per lookup. Bit-exact (G1 green, including streams cut to exactly the words the guest loads), and
1.31 to 1.44x on synthetic intra blocks on the P-core, but 1.08 to 1.12x on the E-core and no gain on the movie: intro
window 4.71 G cycles against 4.66 to 4.68 G for main; the same table over the guest-style 32-bit reader 4.81 G against
4.64 to 4.67 G. Counted on the intro (local instrumented build): intra blocks average 9.3 coefficients, inter blocks
11.6, and 14 % of the codes take the long-code or escape path; with that few codes per block the per-block cost
dominates and the 16 KB table does not pay for itself. A branch-free refill was slower still on the E-core.

**Colour conversion on a second core (ADR 0037 option 5): not done.** It is 8 % of the movie; splitting a frame in
two would save at most about 4 %, and on the console it needs a pinned worker on a core the platform's plan already
gives to the renderer or the presenter (src/platform/thread_cores.hpp). Left open with that estimate.
