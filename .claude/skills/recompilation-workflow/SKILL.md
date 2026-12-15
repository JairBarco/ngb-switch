---
name: recompilation-workflow
description: "Step-by-step method for the static recompilation pipeline: parse container, discover functions, lift to C/C++, link against runtime shims, build for ARM64, and test on synthetic inputs. Use for 'recompile', 'lift x86', 'function discovery', 'indirect call', 'shim a kernel function', 'add a lifter feature', or debugging recompiled output."
---
# recompilation-workflow

Owner: `recomp-engineer` (opus). Pipeline design is in `docs/architecture/*` and ADRs once written; this skill is the working method.

## Pipeline
1. **Ingest**: parse the container from a path argument or env var (never from inside the repo). Output metadata only to git-ignored dirs.
2. **Discover**: find code regions and function entries (symbols if any, call-graph walk, jump-table heuristics). Keep results as data files, git-ignored.
3. **Lift**: translate instructions to C/C++ with explicit flag and register state; start with a minimal ISA subset and grow it by tests.
4. **Link with shims**: kernel and library calls map to runtime functions (see precedent https://github.com/sp00nznet/xboxrecomp). Missing shim = loud failure, not silent no-op.
5. **Build**: generated sources compile with the Switch toolchain (`switch-homebrew-toolchain`) or the host toolchain for tests.
6. **Verify**: differential tests against a reference interpreter or hand-computed results on synthetic code.

## Commands (adapt to real paths once they exist; check `docs/BUILDING.md` and `scripts/`)
- Generated output goes to `recomp-out/` or `generated/` (both git-ignored). After any run: `scripts/check-no-game-data.sh`.
- Prefer deterministic output (sorted, stable naming) so diffs and caches are reproducible.

## Testing
- Build synthetic code by hand-assembling bytes in the test; document each fixture's recipe.
- One test per instruction semantics (flags, partial registers, string ops, FPU/SSE).
- Never copy a real function's bytes into a fixture.

## Pitfalls
- Self-modifying code and indirect calls: decide an explicit policy (ADR) before heuristics.
- Flag laziness: wrong carry/overflow semantics hide until late; test flags directly.
- Floating-point: x87 precision and rounding differ from ARM64; document the chosen model.
- Endianness and 32-bit address wrap in a 64-bit host.
- Output size: huge generated files break compilers; plan splitting early.
- Do not paste generated code in PRs or logs.

Links: `xbox-hardware-and-xbe`, `ngb-architecture`, `legal-guardrails`, `docs/adr/`.
