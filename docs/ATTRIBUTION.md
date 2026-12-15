# Attribution

One row per external source this project references or reuses. **Read** means the source was studied for
understanding only, and none of its text is in this repository. **Reused** rows must name the files taken, the
commit and the licence, and the copied files must keep their original notices.

Rules (from AGENTS.md):

- Check the licence before copying.
- No licence means all rights reserved, so do not copy.
- Record every reuse here in the same PR that adds it.

As of 2026-12-15 **no third-party code has been copied into this repository**. Every row below is "read".

| Source | URL | Commit / version studied | Licence (as read) | Status | What was used | Notes |
|---|---|---|---|---|---|---|
| Ninja Gaiden Black Recompiled (gamboozino) | https://github.com/gamboozino/ngbrecomp | `7f884229d785780dc1ca5bd520352632ffe57b99` (2026-12-14) | GPL-3.0-or-later; `xboxrecomp/` MIT; parts MIT (TGP482), LGPL-2.1-or-later and GPL (xemu); see its `THIRD_PARTY.md` | Read | Architecture, module map, settings and hook points (docs/architecture, ADR 0001/0002) | Planned to be **fetched at build time, not vendored** (ADR 0001). Contains game-derived files that must never enter this repo (OVERVIEW §3.6) |
| ngbrecomp-nx (aniikiki; commits by "wuke") | https://github.com/aniikiki/ngbrecomp-nx (branch `nx`) | `eb138ef5b0c8c3671a969aa54be69a3836c569b5` (2026-12-03) | GPL-3.0-or-later | Read | Horizon runtime design (cooperative fibers, timers, files, audio, settings catalogue), Switch renderer notes, validation and performance docs | Candidate for selective porting with attribution (REUSE_MAP). Some files transliterate game routines and must not be ported |
| xboxrecomp (sp00nznet) | https://github.com/sp00nznet/xboxrecomp | `e71693bb389e604cefd2f39dc35cc18b1a8ff5c2` (2026-12-06, v0.19.0) | MIT; xemu-derived files LGPL-2.1-or-later (its `NOTICE`) | Read | Pipeline stages, runtime layout, licence boundaries | ngbrecomp's modified copy (base `1409a7d`) is the one we plan to build |
| NFSMW-NX (StevensND) | https://github.com/StevensND/nfsmw-nx | `900e8bdcb73467922da3cb66593d619640de115b` (2026-11-27) | GPL-3.0 (repo); `sdk/` BSD-3-Clause; Mesa/shader changes MIT (its `THIRD_PARTY_NOTICES.md`) | Read | Horizon platform notes (memory mapping, exception stacks, thread priorities, NVK quirks), settings UX (TOML + overlay), clock/perf services | `sdk/` Switch files (BSD-3) are candidates for adaptation with notice |
| MKDA-NX (FOTLabs) | https://github.com/FOTLabs/mkda-nx | `d4ea81514e1045d05336d61f71b89b6ecb0ba5b0` (2026-10-20) | MIT; `sdk/` xemu files LGPL-2.1-or-later | Read | Switch pad input (`sdk/src/input/xinput_nx.c`), cooperative task pattern, frame pacing without catch-up, LGPL relink practice (`docs/legal.md`) | `xinput_nx.c` is a candidate for adaptation (MIT notice) |
| xemu | https://github.com/xemu-project/xemu | via ngbrecomp's `xboxrecomp/src/nv2a_vk`, `src/apu` | LGPL-2.1-or-later; shader generators "GPL-2.0 or GPL-3.0" per ngbrecomp `THIRD_PARTY.md` | Read (indirect) | NV2A model role (fences, vblank, flips) | Compatibility of the shader generator grant with GPL-3.0-or-later is open question Q4 (ADR 0001) |
| Xbox XBE Recomp SDK / SCDA-XBERecomp (TGP482) | https://github.com/TGP482/Xbox-XBERecomp, https://github.com/TGP482/SCDA-XBERecomp | `65e959d4`, `0fd0044` (as cited in ngbrecomp `src/d3d/NOTICE`) | MIT | Read (indirect) | Origin of ngbrecomp's shader/vertex/texture translation and render thread | Not opened directly; facts from ngbrecomp's NOTICE |
| NXVK (PalindromicBreadLoaf) | https://github.com/PalindromicBreadLoaf/nxvk | `c3abea1efde44027b7e3e20b48eb55beeecd5ab4` (as pinned by ngbrecomp-nx) | Mesa licences (mainly MIT); **unverified** | Referenced | Planned Vulkan driver on Horizon | Will be fetched and built in Docker, not vendored |
| mesa-switch (danfromtico) | https://github.com/danfromtico/mesa-switch | not studied | MIT (per nfsmw-nx notices) | Referenced | Alternative NVK build used by nfsmw-nx | |
| devkitPro devkitA64 / libnx | https://github.com/devkitPro, https://github.com/switchbrew/libnx | image `devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282` (as pinned by ngbrecomp-nx) | libnx ISC; toolchain per component | Referenced | Toolchain | |
| deko3d (devkitPro) | https://github.com/devkitPro/deko3d | not studied | **unverified** | Referenced | Possible later renderer backend (M7) | |
| doa3-nx (toniisound) | https://github.com/toniisound/doa3-nx | not cloned (earlier research) | GPL-3.0 | Referenced | "Each user builds it" distribution model | |
| defjam-sw, nfsu2-sw | https://github.com/R-drg/defjam-sw, https://github.com/antoxa2584x/nfsu2-sw | not cloned (earlier research) | defjam-sw MIT (nfsu2-derived files unclear); **nfsu2-sw has no licence** | Referenced | Settings precedents | **Do not copy from nfsu2-sw** |

## Task PLATFORM (feat/platform-settings): settings library and platform design
- `src/settings/` (settings library, `toml_lite` TOML-subset parser, tests): original code written for this project, GPL-3.0-or-later. No third-party source copied.
- Design ideas (not code) were taken from reading, under their licences: nfsmw-nx (GPL-3.0, https://github.com/StevensND/nfsmw-nx: TOML config and docked/handheld auto resolution, overlay colour scheme, audio output parameters, memory notes); defjam-sw (MIT, https://github.com/R-drg/defjam-sw: settings keys, button-layout issue #2); ngbrecomp / ngbrecomp-nx (https://github.com/aniikiki/ngbrecomp-nx: settings menu options). No files copied.
