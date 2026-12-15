# Open questions for the founder (and a lawyer)

Agents record questions here with a default; only the founder decides. Not legal advice.

On 2026-12-15 the founder said in chat: "Go with the recommended answers for questions". Every default below is therefore
accepted, with two exceptions marked in the decision column: legal items are a working assumption only and are **not
cleared** (a lawyer review is still owed), and items that need the disc dump or a hardware measurement are accepted but
blocked. Every decision is logged in [DECISIONS_LOG.md](DECISIONS_LOG.md).

| # | Question | Default used until decided | Founder decision |
|---|----------|----------------------------|------------------|
| Q1 | Is the project's own-copy, build-locally model (ADR 0008) acceptable, or should any prebuilt binary ever be released? | Own-copy, build locally, no binaries with game code | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q2 | May we publish SHA-256 hashes and sizes of the expected game files (to detect the right build)? | Yes, hashes of the expected input only, nothing else | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q3 | Should a lawyer review `docs/LEGAL.md`, the README notices and the takedown policy before the repo is promoted? | Yes, before any public promotion; until then repo stays low-profile | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q4 | Which game releases are supported (USA retail only, as ngbrecomp)? Does the founder's dump come from a legally owned disc, and is the founder comfortable with how it was made (agents do not ask or advise)? | USA retail only | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q5 | Do we reuse code from GPL/MIT projects (ngbrecomp, xboxrecomp, xemu-derived files)? Confirm the licence-compatibility plan and attribution format in `docs/ATTRIBUTION.md`. | Reuse only with compatible licence and attribution; never copy no-licence code (nfsu2-sw, BLACK-NX-PORT) | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q6 | Takedown / rights-holder response policy: who responds, within what time, comply immediately or consult first, counter-notice stance? | Comply promptly by removing the identified material, then consult a lawyer; no public argument | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q7 | Contributor terms: DCO sign-off only (current), or also a CLA? Make the `dco` job a required check? | DCO only; maintainer makes `dco` required | Default accepted (founder, 2026-12-15, chat) |
| Q8 | Use of the game name, logo or cover art in the README or releases? | Plain-text name only, with a non-affiliation notice, no logos or art | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q9 | Contact address for security and conduct reports (currently GitHub private reporting only); response-time target? | GitHub private vulnerability reporting; ~7 days acknowledgement | Default accepted (founder, 2026-12-15, chat) |
| Q10 | Jurisdiction and entity: does the founder publish personally, and does their country raise extra issues (dumping, circumvention, homebrew)? | Publish personally as individual maintainer; no assumptions about law | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q11 | May documentation mention that running homebrew needs a modified console, without steps? | Yes, one-line disclaimer only | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| Q12 | Accept or edit ADR 0008. | Accept as proposed | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |

## Recompilation pipeline (from ADR 0005 and RECOMP_PIPELINE.md)

| ID | Question | Context | Default until decided | Founder decision |
|---|---|---|---|---|
| RECOMP-1 | (legal) May the repo publish hand-written annotations: function and variable addresses, sizes, calling conventions, our own names, hook lists, indirect-call target lists? | They are observations about the executable, not its bytes. Every recomp project studied publishes them. They get riskier as they get denser (RECOMP_PIPELINE.md §4) | Yes: function-level and variable-level facts only, reviewed; no per-instruction detail, no bytes | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-2 | (legal) May the repo carry byte signatures, or XbSymbolDatabase-derived symbol names with addresses? | Signatures are short runs of library or game bytes. Names plus addresses are facts | Names plus addresses: yes. Byte signatures: no; use XbSymbolDatabase fetched at build time under its own licence | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-3 | (legal) How must replacements of game functions be written? | ngbrecomp edits lifted output and commits it (`tools/take_function.py`) | From behaviour notes in our own words, never by editing lifted output. Small changes are `patches.json` address ops applied locally | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-4 | (legal) May shader or pipeline seeds recorded from play be shipped? | ngbrecomp ships `packaging/d3d-seed.bin`, built from the game's own shaders | No. Build the cache on the player's first run, optionally in the background | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-5 | Which toolkit source is the default, and what licence do ngbrecomp's changes inside its `xboxrecomp/` directory carry (MIT per that directory's LICENSE, or GPL-3.0 as part of ngbrecomp)? | ADR 0005 | ngbrecomp's `xboxrecomp/` subtree, sparse-fetched at a pinned commit; attribute it as both MIT (xboxrecomp) and GPL-3.0 (ngbrecomp changes) until clarified, ideally by asking its author | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-6 | May we reuse ngbrecomp or ngbrecomp-nx hand-written source files? | They are GPL-3.0 and compatible, but some files mix in lifted code | Only file by file, after an audit shows no lifted code; record each in ATTRIBUTION.md | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-7 | May addresses distilled from the founder's runtime logs (ICALL dumps) be published? | Feedback loop, RECOMP_PIPELINE.md §1.3 | Yes, addresses and flags only, after review; never raw dumps, memory or register snapshots | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-8 | (legal) May the project ever publish a prebuilt `.nro` or other binary containing lifted code? | Other ports distribute prebuilt binaries; our model is local builds only | Never | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed |
| RECOMP-9 | Is PAL or NTSC-J support in scope, and when? | Each region needs its own hashes and annotations. PAL raises a 50/60 Hz question; JP needs `NinjaTomoe.xbe` for the arcade game | NTSC-U only for the first playable build | accepted, blocked on disc/hardware (hashes and annotations per region need a dump); scope default NTSC-U only |
| RECOMP-10 | Should `scripts/check-no-game-data.sh` also fail on lifted-code markers (`RECOMP_ENTRY(0x`, `loc_XXXXXXXX:`)? | A second wall against committed generated code; owned by build-ci-engineer and legal-steward | Yes; propose it in that owner's PR | Default accepted (founder, 2026-12-15, chat) |

## Consolidated from other docs

Moved here from the end of their source docs (de-duplicated: the SETTINGS.md clock question is the same as ADR2-Q6, so it
appears once). The source docs keep their tables as the original record; this file is authoritative for decisions.
Ids are prefixed by source because ADR 0001, 0002 and 0004 each number their own Q1.. lists.

| ID | Question | Default | Founder decision | Source |
|---|---|---|---|---|
| ADR1-Q1 | Does building an NRO locally from GPL sources plus the user's own lifted code, without distributing it, raise any obligation or risk for the project that publishes the build scripts? | No distribution, so no GPL distribution duty; scripts are our own work | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed | [ADR 0001](adr/0001-base-strategy.md) |
| ADR1-Q2 | Are ngbrecomp's stripped shader seeds game data for our purposes? | Yes: never commit or ship them; build caches on the console (overlaps RECOMP-4) | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed | [ADR 0001](adr/0001-base-strategy.md) |
| ADR1-Q3 | Are lists of game addresses (`icall_targets.json`, `manual_functions.json`, edition hashes) acceptable in our tree? | Edition hashes yes (`tools/editions.toml`); address lists stay upstream and are fetched (overlaps RECOMP-1) | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed | [ADR 0001](adr/0001-base-strategy.md) |
| ADR1-Q4 | Is the licence grant in xemu's `psh.c` and `vsh-prog.c` headers compatible with GPL-3.0-or-later? | Expected yes; unverified | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed | [ADR 0001](adr/0001-base-strategy.md) |
| ADR1-Q5 | Is a symbol name acceptable in `--wrap` lists when the body is ours? | Yes: names and addresses only, no lifted bodies | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed | [ADR 0001](adr/0001-base-strategy.md) |
| ADR2-Q6 | Offer above-stock clock profiles? (same as SETTINGS-Q2) | No: stock plus the official handheld boost only | Default accepted (founder, 2026-12-15, chat) | [ADR 0002](adr/0002-native-settings.md), [SETTINGS.md](architecture/SETTINGS.md) |
| ADR2-Q7 | Reserved overlay combo configurable, and its safe default? | Minus + R, configurable in the TOML | Default accepted (founder, 2026-12-15, chat) | [ADR 0002](adr/0002-native-settings.md) |
| ADR3-R1 | May uam (Mesa/nouveau-derived, per-file licences) be linked into our GPL NRO? | Only after legal-steward review; the spike may use it locally | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed | [ADR 0003](adr/0003-renderer-backend-switch.md) |
| ADR3-R2 | Must the NXVK/mesa-switch build be reproducible in our CI, or may we pin a third-party prebuilt? | Build from source in CI; never commit binaries | Default accepted (founder, 2026-12-15, chat) | [ADR 0003](adr/0003-renderer-backend-switch.md) |
| ADR3-R3 | May a per-edition descriptor with game addresses (aspect constants, hook points) be committed? | No; generate it locally from the player's XBE | Default accepted by founder as working assumption; not legal advice; a lawyer review is still owed | [ADR 0003](adr/0003-renderer-backend-switch.md) |
| ADR3-R4 | Ask for the 460.8 MHz handheld GPU mode by default? | Yes: an official mode, not an overclock | accepted, blocked on disc/hardware | [ADR 0003](adr/0003-renderer-backend-switch.md) |
| ADR4-Q1 | Is 30 fps full speed via the game's 2-tick mode at stock an acceptable MVP? | Yes | accepted, blocked on disc/hardware | [ADR 0004](adr/0004-performance-strategy.md) |
| ADR4-Q2 | Gate numbers: speed >= 0.98, <= 1 % off cadence, P99 thresholds | As proposed | accepted, blocked on disc/hardware | [ADR 0004](adr/0004-performance-strategy.md) |
| ADR4-Q3 | Allow an automatic 60/30 mode switch based on load? | No: user-chosen only | Default accepted (founder, 2026-12-15, chat) | [ADR 0004](adr/0004-performance-strategy.md) |
| ADR4-Q4 | May benchmarks use saves and input recordings from the founder's own copy, kept outside the repo (only hashes in the repo)? | Yes, kept local | accepted, blocked on disc/hardware | [ADR 0004](adr/0004-performance-strategy.md) |
| SETTINGS-Q1 | Default controller layout: xbox_position or nintendo_label? | xbox_position | Default accepted (founder, 2026-12-15, chat) | [SETTINGS.md](architecture/SETTINGS.md) |
| SETTINGS-Q3 | Which languages does the game offer (list for `language`)? | "auto"; list needs disc data | accepted, blocked on disc/hardware | [SETTINGS.md](architecture/SETTINGS.md) |
| SETTINGS-Q4 | Is a 30 fps cap worth shipping if CPU-bound? | Ship, labelled "presentation cap" | accepted, blocked on disc/hardware | [SETTINGS.md](architecture/SETTINGS.md) |
| PLATFORM-Q1 | Black/white buttons on L/R or on triggers? | L/R | Default accepted (founder, 2026-12-15, chat) | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) |
| PLATFORM-Q2 | audout vs audren for the first implementation | audout | Default accepted (founder, 2026-12-15, chat) | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) |
| PLATFORM-Q3 | Save root on SD only, or also the title's own save device? | SD only | Default accepted (founder, 2026-12-15, chat) | [PLATFORM_LAYER.md](architecture/PLATFORM_LAYER.md) |
