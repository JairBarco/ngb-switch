# ADR 0037: Native kernels for the game's movie decoder, attached as hooks with the lifted code as fallback

- Status: Accepted (2026-12-17) by the orchestrator under the founder's standing policy (take the recommended option); the founder's direction for the full version with the movie speedup was relayed by the main session. Implementation follows the gates below; default-on only after G1–G3.
- Date: 2026-12-17
- Deciders: founder (accepts); proposed by the movie-decode performance pass
- Related: [MOVIE_DECODE.md](../perf/MOVIE_DECODE.md) (profile and measurements),
  [BOOT_TIME.md](../perf/BOOT_TIME.md) §7 (the movie on the console proxy, `skip_intro`),
  [ADR 0030](0030-performance-strategy-v2.md) rules 1 to 5 (no content loss, lossless default, RECOMP-3),
  [ADR 0036](0036-console-memory-layout.md) (console memory layout), [ADR 0008](0008-legal-stance.md),
  [RECOMP_PIPELINE.md](../architecture/RECOMP_PIPELINE.md) §3 (`hooks.json`, `hooksplit.py`)

Labels as in ADR 0021: (H) measured on the macOS host harness, (E) estimate, (U) unverified. No Switch measurement.

## Context

The game plays its intro movie and its cutscenes through its own software player (MPEG-1 video, ADX audio), which
runs as lifted code on the guest thread. On a build configured like the console's, with the generic codegen wins
of MOVIE_DECODE.md §3 applied, the movie runs at about 1.15x real time on the M1 E-core, about **0.34x on the A57
estimate** (E). Without help, a 17 s movie takes about 50 s on the console, and so does every cutscene played by the
same player (U: cutscenes not profiled).

The profile (MOVIE_DECODE.md §2) is narrow: four roles hold 96 % of the guest thread. They are colour conversion,
coefficient decode with dequantisation, motion compensation and the 8x8 IDCT. All four are standard MPEG-1 decoder
stages with a fixed input/output contract on guest memory. The generic items still open (lift-time jump tables, cheaper
bounds checks, a cheaper NaN check) are estimated to reach about 0.45x together (E). That is not enough for real time
with margin. The lifted code pays costs that native code does not:
- every guest access is volatile and bounds-checked;
- the x87 prescale goes through the register block;
- the coefficient dispatch is a 166-way compare chain;
- the colour tables are read through checked 8-byte loads.

## Options considered

1. **Lifted code only; the player skips with `skip_intro`.** No new risk. Cutscenes cannot be skipped this way
   without losing content, so this fails the no-content-loss rule wherever a player wants to watch them.
2. **More generic codegen** (MOVIE_DECODE.md §5 ranks 2 to 4). Worth doing for the whole game, but it tops out at
   about 0.45x (E) for the movie.
3. **Native kernels for the four hot roles, attached through `hooks.json`, with the lifted functions as fallback (this
   proposal).** Each kernel reproduces the game's own results bit for bit on guest memory: the same integer and float
   arithmetic (the IDCT's single-precision operations in the same order, the same rounding and saturation), and
   the game's own tables read from guest memory at run time. NEON, no per-access checks. A kernel that does not
   recognise its input state calls the lifted fallback. Expected 3 to 6x on the 96 % (E): about **1.0 to 1.5x on the
   A57 estimate**.
4. **Replace the whole player with an open-source MPEG-1 decoder** (for example pl_mpeg, MIT,
   <https://github.com/phoboslab/pl_mpeg>, read for understanding only). It is faster still, but its IDCT and colour
   conversion would not match the game's bit for bit. That makes it a quality change (ADR 0030 rule 2: a preset option,
   off by default). It would also take over the player's timing and audio. Rejected as the default; it could become
   an opt-in fallback later.
5. **Run the decoder on another core.** All guest code runs as fibers on one host thread (ADR 0017), so the lifted
   decoder cannot move. Inside option 3, a kernel may split one frame's colour conversion across a second host core
   as an internal detail, deterministic and joined before it returns.
6. **Opt-in frame skip** (a setting, off by default). This changes what the player sees, so it is acceptable only as
   a fallback setting. Not part of this decision.

## Decision

Option 3, gated:

1. **Where the code lives.** The kernels live in `src/` (GPL-3.0-or-later), named by role (`ngb_mv_colour`,
   `ngb_mv_coeffs`, `ngb_mv_mc_*`, `ngb_mv_idct`), plus `ngb_mv_mb` for the player's per-macroblock functions that
   chain them (same gates and switches; MOVIE_DECODE.md section 6.2). They are written from behaviour notes in our own words:
   - what each stage computes on which guest buffers, in terms of the MPEG-1 standard (ISO/IEC 11172-2) and the
     instruction semantics;
   - never by copying, translating or paraphrasing lifted C or disassembly (RECOMP-3).

   The notes that name game addresses stay local (`~/ngb-local/notes`). The binding (guest VA to hook symbol,
   `fallback: true`) is in the local annotation set's `hooks.json`, as for every hook. Nothing game-derived is
   committed: no tables, no addresses, no frames.
2. **Bit-exactness gates**, all required before a kernel is enabled by default:
   - **G1**: synthetic unit tests per kernel against an independent reference written from the standard. Inputs:
     edge coefficients, saturation, half-pel cases, NaN-free float paths.
   - **G2**: a local differential harness. It calls the lifted fallback and the kernel on the same guest-memory state,
     captured during movie playback, and compares the written buffers byte for byte. Local only: the state is game
     data.
   - **G3**: `--deterministic-capture` equality of frames and WAV against the lifted build, for the intro movie and
     every cutscene reachable with the scripted inputs.
   - **G4**: a console measurement of the movie's real-time factor and of `PACING_STATS` re-anchors.
3. **Switches.** `NGB_MOVIE_KERNELS=on|off` (build) and a per-kernel off switch, for A/B tests and bisection.
   The lifted path stays compiled in, and is the fallback whenever a kernel's precondition check fails.

## Consequences

- Good: the movie and the cutscenes reach real time on the proxy (E). This is the only option that does so without
  a quality change. The kernels are generic MPEG-1 stages, so other titles' players are not affected.
- Bad: four hand-written kernels to keep bit-exact. G2 needs captured game state locally, so it cannot run in CI.
  The binding is per game build (a different XBE needs new `hooks.json` rows).
- Legal: same footing as the existing hooks (ADR 0008, RECOMP_PIPELINE.md §3). Recorded as MOVIE-1 in
  [OPEN_QUESTIONS.md](../OPEN_QUESTIONS.md). Not legal advice; lawyer review owed for the "behaviour notes in our own
  words" process applied to a codec stage.
- Until this is accepted and built, the player-side answer stays `[general] skip_intro` (off by default).


## Review (2026-12-17, orchestrator)

Reviewed: the four stages are standard MPEG-1 stages, written from the public standard and our own behaviour notes; the game's tables are read from guest memory at run time, so nothing game-derived is committed; the lifted functions stay as the fallback; G1–G3 gate default-on and G4 is owed to the console run. The clean-room aspect stays a working assumption (MOVIE-1; not legal advice, lawyer review owed).
