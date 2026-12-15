# Decisions log

One line per decision; the questions and their context are in [OPEN_QUESTIONS.md](OPEN_QUESTIONS.md). Founder, 2026-12-15,
chat: "Go with the recommended answers for questions". Each decision below is the default stated in that file.

Tags: `[A]` accepted. `[L]` legal: accepted as a working assumption only, not legal advice, **not cleared**, a lawyer
review is still owed. `[H]` accepted, blocked on the founder's disc dump or a hardware measurement.

ADR statuses moved from Proposed to Accepted on 2026-12-15: 0001-0008 (0001, 0003, 0005, 0008 keep their legal caveat).

| Id | Decision | Source | Date |
|---|---|---|---|
| Q1 | Own-copy, build locally, no binaries with game code [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q2 | Yes, hashes of the expected input only, nothing else [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q3 | Yes, before any public promotion; until then repo stays low-profile [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q4 | USA retail only [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q5 | Reuse only with compatible licence and attribution; never copy no-licence code (nfsu2-sw, BLACK-NX-PORT) [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q6 | Comply promptly by removing the identified material, then consult a lawyer; no public argument [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q7 | DCO only; maintainer makes `dco` required [A] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q8 | Plain-text name only, with a non-affiliation notice, no logos or art [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q9 | GitHub private vulnerability reporting; ~7 days acknowledgement [A] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q10 | Publish personally as individual maintainer; no assumptions about law [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q11 | Yes, one-line disclaimer only [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| Q12 | Accept as proposed [L] | [ADR 0008](adr/0008-legal-stance.md) / [OPEN_QUESTIONS](OPEN_QUESTIONS.md) | 2026-12-15 |
| RECOMP-1 | Yes: function-level and variable-level facts only, reviewed; no per-instruction detail, no bytes [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-2 | Names plus addresses: yes. Byte signatures: no; use XbSymbolDatabase fetched at build time under its own licence [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-3 | From behaviour notes in our own words, never by editing lifted output. Small changes are `patches.json` address ops applied locally [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-4 | No. Build the cache on the player's first run, optionally in the background [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-5 | ngbrecomp's `xboxrecomp/` subtree, sparse-fetched at a pinned commit; attribute it as both MIT (xboxrecomp) and GPL-3.0 (ngbrecomp changes) until clarified, ideally by asking its author [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-6 | Only file by file, after an audit shows no lifted code; record each in ATTRIBUTION.md [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-7 | Yes, addresses and flags only, after review; never raw dumps, memory or register snapshots [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-8 | Never [L] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-9 | NTSC-U only for the first playable build [H] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| RECOMP-10 | Yes; propose it in that owner's PR [A] | [RECOMP_PIPELINE](architecture/RECOMP_PIPELINE.md) / [ADR 0005](adr/0005-recompiler-reuse.md) | 2026-12-15 |
| ADR1-Q1 | No distribution, so no GPL distribution duty; scripts are our own work [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q2 | Yes: never commit or ship them; build caches on the console (overlaps RECOMP-4) [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q3 | Edition hashes yes (`tools/editions.toml`); address lists stay upstream and are fetched (overlaps RECOMP-1) [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q4 | Expected yes; unverified [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR1-Q5 | Yes: names and addresses only, no lifted bodies [L] | [ADR 0001](adr/0001-base-strategy.md) | 2026-12-15 |
| ADR2-Q6 | No: stock plus the official handheld boost only [A] | [ADR 0002](adr/0002-native-settings.md), [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| ADR2-Q7 | Minus + R, configurable in the TOML [A] | [ADR 0002](adr/0002-native-settings.md) | 2026-12-15 |
| ADR3-R1 | Only after legal-steward review; the spike may use it locally [L] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR3-R2 | Build from source in CI; never commit binaries [A] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR3-R3 | No; generate it locally from the player's XBE [L] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR3-R4 | Yes: an official mode, not an overclock [H] | [ADR 0003](adr/0003-renderer-backend-switch.md) | 2026-12-15 |
| ADR4-Q1 | Yes [H] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| ADR4-Q2 | As proposed [H] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| ADR4-Q3 | No: user-chosen only [A] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| ADR4-Q4 | Yes, kept local [H] | [ADR 0004](adr/0004-performance-strategy.md) | 2026-12-15 |
| SETTINGS-Q1 | xbox_position [A] | [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| SETTINGS-Q3 | "auto"; list needs disc data [H] | [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| SETTINGS-Q4 | Ship, labelled "presentation cap" [H] | [SETTINGS.md](architecture/SETTINGS.md) | 2026-12-15 |
| PLATFORM-Q1 | L/R [A] | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) | 2026-12-15 |
| PLATFORM-Q2 | audout [A] | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) | 2026-12-15 |
| PLATFORM-Q3 | SD only [A] | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) | 2026-12-15 |
