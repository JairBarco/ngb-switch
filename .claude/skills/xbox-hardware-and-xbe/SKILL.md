---
name: xbox-hardware-and-xbe
description: "Reference for original Xbox hardware and the XBE executable format as it matters to the port: Pentium III, NV2A, XDK static linking, kernel ordinals, how to study these safely with synthetic data. Use for 'what is an XBE', 'NV2A', 'Xbox kernel export', 'XDK', 'xbe header', 'section layout', or when sizing recompilation work."
---
# xbox-hardware-and-xbe

Facts below come from the project's feasibility research; sources are cited. Anything not cited is unverified. Never inspect a real XBE inside this repo; for study use public documentation and hand-made synthetic samples.

## Hardware (cited)
- CPU: custom Pentium III class, 733 MHz, 32-bit x86 with SSE and MMX. GPU: NVIDIA NV2A (GeForce 3 variant) with programmable vertex shaders and fixed-function register combiners for pixel work. Source: https://en.wikipedia.org/wiki/Xbox_technical_specifications
- The XDK (D3D8 variant, DirectSound, XAPI) is statically linked into each game's XBE, so a recompiler cannot just link to D3D8: library code must be identified and replaced (high-level), or the NV2A push-buffer must be modelled (low-level). See https://github.com/sp00nznet/xboxrecomp and https://github.com/aniikiki/ngbrecomp-nx/blob/nx/docs/TECHNICAL.md.
- Kernel services are reached through exported ordinals (example seen in the Switch fork's validation log: `MmClaimGpuInstanceMemory`, export 168; https://github.com/aniikiki/ngbrecomp-nx/blob/nx/docs/switch-validation.md).

## XBE (outline; verify against a public spec before relying on it)
Container with a header (base address, certificate, section table, kernel thunk table, entry point; some fields are obfuscated with keys defined by the format) followed by sections. Study via public format documentation and the xboxrecomp parser source (read-only, MIT with LGPL-2.1 parts: check before reuse).

## Method for any XBE-related task
1. Find the public spec or parser source, cite its URL and commit.
2. Build a synthetic XBE-like fixture in code (header plus tiny sections) and test the parser on it.
3. Real-title identifiers (title ID, region) come from the founder's local hash check, never pasted into the repo.

## Pitfalls
- Hardcoding addresses or offsets taken from a real game: unsourced game-specific facts are forbidden; keep them in local, git-ignored config.
- Assuming 32-bit pointer semantics survive on ARM64: guest memory needs an explicit mapping layer.
- Mixing up register-combiner (fixed function) with programmable pixel shaders; see `nv2a-to-vulkan`.

Links: `recompilation-workflow`, `nv2a-to-vulkan`, `legal-guardrails`, `docs/architecture/`.
