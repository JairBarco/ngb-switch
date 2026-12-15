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
