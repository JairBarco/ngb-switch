# Open questions for the founder (and a lawyer)

Agents record questions here with a default; only the founder decides. Not legal advice. Fill the "Founder decision"
column, then the agents act on it.

| # | Question | Default used until decided | Founder decision |
|---|----------|----------------------------|------------------|
| Q1 | Is the project's own-copy, build-locally model (ADR 0008) acceptable, or should any prebuilt binary ever be released? | Own-copy, build locally, no binaries with game code | |
| Q2 | May we publish SHA-256 hashes and sizes of the expected game files (to detect the right build)? | Yes, hashes of the expected input only, nothing else | |
| Q3 | Should a lawyer review `docs/LEGAL.md`, the README notices and the takedown policy before the repo is promoted? | Yes, before any public promotion; until then repo stays low-profile | |
| Q4 | Which game releases are supported (USA retail only, as ngbrecomp)? Does the founder's dump come from a legally owned disc, and is the founder comfortable with how it was made (agents do not ask or advise)? | USA retail only | |
| Q5 | Do we reuse code from GPL/MIT projects (ngbrecomp, xboxrecomp, xemu-derived files)? Confirm the licence-compatibility plan and attribution format in `docs/ATTRIBUTION.md`. | Reuse only with compatible licence and attribution; never copy no-licence code (nfsu2-sw, BLACK-NX-PORT) | |
| Q6 | Takedown / rights-holder response policy: who responds, within what time, comply immediately or consult first, counter-notice stance? | Comply promptly by removing the identified material, then consult a lawyer; no public argument | |
| Q7 | Contributor terms: DCO sign-off only (current), or also a CLA? Make the `dco` job a required check? | DCO only; maintainer makes `dco` required | |
| Q8 | Use of the game name, logo or cover art in the README or releases? | Plain-text name only, with a non-affiliation notice, no logos or art | |
| Q9 | Contact address for security and conduct reports (currently GitHub private reporting only); response-time target? | GitHub private vulnerability reporting; ~7 days acknowledgement | |
| Q10 | Jurisdiction and entity: does the founder publish personally, and does their country raise extra issues (dumping, circumvention, homebrew)? | Publish personally as individual maintainer; no assumptions about law | |
| Q11 | May documentation mention that running homebrew needs a modified console, without steps? | Yes, one-line disclaimer only | |
| Q12 | Accept or edit ADR 0008. | Proposed | |

## Recompilation pipeline (from ADR 0005 and RECOMP_PIPELINE.md)

| ID | Question | Context | Default until decided | Founder decision |
|---|---|---|---|---|
| RECOMP-1 | (legal) May the repo publish hand-written annotations: function and variable addresses, sizes, calling conventions, our own names, hook lists, indirect-call target lists? | They are observations about the executable, not its bytes. Every recomp project studied publishes them. They get riskier as they get denser (RECOMP_PIPELINE.md §4) | Yes: function-level and variable-level facts only, reviewed; no per-instruction detail, no bytes | |
| RECOMP-2 | (legal) May the repo carry byte signatures, or XbSymbolDatabase-derived symbol names with addresses? | Signatures are short runs of library or game bytes. Names plus addresses are facts | Names plus addresses: yes. Byte signatures: no; use XbSymbolDatabase fetched at build time under its own licence | |
| RECOMP-3 | (legal) How must replacements of game functions be written? | ngbrecomp edits lifted output and commits it (`tools/take_function.py`) | From behaviour notes in our own words, never by editing lifted output. Small changes are `patches.json` address ops applied locally | |
| RECOMP-4 | (legal) May shader or pipeline seeds recorded from play be shipped? | ngbrecomp ships `packaging/d3d-seed.bin`, built from the game's own shaders | No. Build the cache on the player's first run, optionally in the background | |
| RECOMP-5 | Which toolkit source is the default, and what licence do ngbrecomp's changes inside its `xboxrecomp/` directory carry (MIT per that directory's LICENSE, or GPL-3.0 as part of ngbrecomp)? | ADR 0005 | ngbrecomp's `xboxrecomp/` subtree, sparse-fetched at a pinned commit; attribute it as both MIT (xboxrecomp) and GPL-3.0 (ngbrecomp changes) until clarified, ideally by asking its author | |
| RECOMP-6 | May we reuse ngbrecomp or ngbrecomp-nx hand-written source files? | They are GPL-3.0 and compatible, but some files mix in lifted code | Only file by file, after an audit shows no lifted code; record each in ATTRIBUTION.md | |
| RECOMP-7 | May addresses distilled from the founder's runtime logs (ICALL dumps) be published? | Feedback loop, RECOMP_PIPELINE.md §1.3 | Yes, addresses and flags only, after review; never raw dumps, memory or register snapshots | |
| RECOMP-8 | (legal) May the project ever publish a prebuilt `.nro` or other binary containing lifted code? | Other ports distribute prebuilt binaries; our model is local builds only | Never | |
| RECOMP-9 | Is PAL or NTSC-J support in scope, and when? | Each region needs its own hashes and annotations. PAL raises a 50/60 Hz question; JP needs `NinjaTomoe.xbe` for the arcade game | NTSC-U only for the first playable build | |
| RECOMP-10 | Should `scripts/check-no-game-data.sh` also fail on lifted-code markers (`RECOMP_ENTRY(0x`, `loc_XXXXXXXX:`)? | A second wall against committed generated code; owned by build-ci-engineer and legal-steward | Yes; propose it in that owner's PR | |
