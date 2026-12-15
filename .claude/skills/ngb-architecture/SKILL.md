---
name: ngb-architecture
description: "Orientation to the ngb-switch architecture: modules, data flow from recompiled guest code through runtime shims to renderer and Switch platform layer, where code belongs, and which docs are authoritative. Use when adding a feature, deciding which layer owns something, asking 'where does this go', 'how is the repo laid out', or before touching more than one area."
---
# ngb-architecture

Authority order: `AGENTS.md` > accepted ADRs in `docs/adr/` > `docs/architecture/*` > code comments. Those docs are written by sibling tasks and may not exist yet; if missing, say so and do not invent layout.

## Mental model (from public precedent; unverified for this repo until ADRs land)
Static-recompilation ports of console games share three layers:
1. **Recompiled guest code**: game CPU code lifted offline to C/C++, built for ARM64. Generated, never committed.
2. **Runtime and shims**: guest memory, kernel and library replacements, threads, timing. Precedent: https://github.com/sp00nznet/xboxrecomp, https://github.com/gamboozino/ngbrecomp, https://github.com/aniikiki/ngbrecomp-nx (docs/TECHNICAL.md).
3. **Platform layer**: Switch input, audio, save, display, memory via libnx; renderer on Vulkan (Mesa NVK) or deko3d. Precedent: https://github.com/StevensND/nfsmw-nx (docs/platform-notes.md, mesa.md).
Settings (resolution, graphics, fps) cut across renderer and platform; see `settings-system`.

## Rules for placing code
- Portable logic (lifter, settings validation, parsers) lives behind interfaces and tests on the host with no console.
- Switch-only code stays in the platform layer; hardware facts need a source URL or an `unverified` label.
- Generated or game-derived output goes only to git-ignored dirs (`recomp-out/`, `generated/`, `shader-cache/`); see `legal-guardrails`.
- Large decisions get an ADR (`docs/adr/NNNN-title.md`) before code; one ADR number per task, assigned by `ngb-orchestrator`.

## Method
1. Read `docs/ROADMAP.md` and the relevant `docs/architecture/*` file; list what is missing.
2. Locate real files with Grep/Glob; do not assume paths from this skill.
3. Decide the owning layer and agent (`docs/TEAM.md` has the roster map).
4. Record any new boundary in an ADR or architecture doc and link it from the docs index.

## Pitfalls
- Treating precedent repos as facts about this repo: they are references only.
- Putting game constants in code without a source: mark unverified, point to the doc.
- Copying upstream code: not allowed without a licence check and a row in `docs/ATTRIBUTION.md`.

Links: `docs/TEAM.md`, `docs/ROADMAP.md`, `docs/adr/`, `docs/architecture/`.
