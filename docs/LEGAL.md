# Legal notes

**This is not legal advice.** It is a high-level, jurisdiction-dependent summary written by a software agent to explain
the project's rules. Ask a lawyer before relying on any of it. Open items are in `docs/OPEN_QUESTIONS.md`; the
decision is ADR 0008 (`docs/adr/0008-legal-stance.md`).

## Project rules (short)
1. Bring your own legally owned copy of the game. We never provide, host, link to or explain how to get game files,
   keys, firmware or BIOS.
2. Nothing derived from the game is published: no disc image, `.xbe`, assets, generated code, shader caches, saves or
   binaries that embed game code. Each user builds locally.
3. We identify builds by hash only.
   Pull requests that contain game data in any commit are closed unmerged and their branch is deleted (see
   [CONTRIBUTING.md](../CONTRIBUTING.md)); `main` accepts squash merges only.
4. No console-modification or copy-protection-defeating instructions. Running homebrew on a Switch needs a modified
   console, which is the user's own legal and warranty matter.
5. Our code is GPL-3.0-or-later; contributions are signed off under the DCO.
6. Not affiliated with or endorsed by Koei Tecmo, Team Ninja, Microsoft or Nintendo. Names are trademarks of their owners.

## How comparable projects phrase it
Quoted or paraphrased from public READMEs (read-only, checked 2026-12-15 via the agent's research notes; re-verify
before quoting).
- **ngbrecomp** (Ninja Gaiden Black PC recomp, https://github.com/gamboozino/ngbrecomp): "You need your own copy of the
  game"; contains none of the game's data; on first start it asks for your disc image; made for the retail USA release;
  closes with "Ninja Gaiden is a trademark of Koei Tecmo. This project is not affiliated with or endorsed by Koei Tecmo
  or Team Ninja." It does not commit generated C from the game.
- **nfsmw-nx** (https://github.com/StevensND/nfsmw-nx, README "Legal" section): no
  affiliation with the publisher; "contains no assets or program code from the original game"; users must provide their
  own legally obtained copy and the installer page builds the package on their own computer; running homebrew violates
  Nintendo's ToS and can get a console banned, "your call". Code GPL-3.0.
- **doa3-nx** (https://github.com/toniisound/doa3-nx): ships no prebuilt NRO because the NRO carries the game's own
  executable, "so each user builds it". This is the model ADR 0008 follows. GPL-3.0.
- **defjam-sw** (https://github.com/R-drg/defjam-sw): GPL-3.0 / MIT mix; its installer packages the user's disc files
  locally; contains `LICENSES.txt`.
- **xemu** (https://xemu.app): an Xbox emulator that does not distribute the console BIOS or boot ROM; users must supply
  their own. Wording on its site was not fetched; **unverified** here.
- **Cxbx-Reloaded** (https://github.com/Cxbx-Reloaded/Cxbx-Reloaded): Xbox emulator, GPL-2.0, users supply their own
  games. Specific wording **unverified** (not fetched).

## What a package carries (rc10)
`ngb package` / `ngb install` put `switch-sd/switch/ngb-switch/licenses/NOTICES.txt` (project licence, source location, notices for libnx,
NXVK/Mesa, zstd with its BSD-3-Clause text, the forwarder and hacBrewPack, and the statement that no font or key is bundled) and
`LICENSE-GPL-3.0.txt` into the package; `ngb package --verify` fails without them. The NSP's `INSTALL-NSP.txt` is written
with the same `licenses/` folder next to it. Source of the texts: `tools/ngbtool/templates/NOTICES.txt` and the repo `LICENSE`.
Guards: `scripts/check_no_game_data.py` blocks keys (`*.keys`, `keys/`, and pasted `master_key_NN = <hex>` lines under any
name), `*.nsp`, `*.nca`, `*.nro`, shader recipe lists and pipeline caches, in the repo (CI) and in release artefacts.

## Legal basics, at a high level (not advice)
- **Copyright** in the game's code, art, audio and video belongs to its owner. Owning a disc is generally a licence to
  use that copy, not a right to redistribute it or derivatives of it. Prebuilt binaries that embed recompiled game code
  are plausibly derivative works; this is why we do not ship them.
- **Interoperability and preservation** are arguments commonly made for reverse engineering and for emulation. Courts
  and statutes differ by country; some jurisdictions allow limited reverse engineering for interoperability (for
  example EU Software Directive 2009/24/EC art. 6, **unverified here**), and US case law on emulators (for example
  Sony v. Connectix, Sony v. Bleem) is often cited. These arguments do not cover distributing the game or its derivatives
  and do not settle every case. Treat them as context only.
- **Personal backups.** Whether a person may make a backup of a disc they own varies by country.
- **DMCA section 1201 (US)** prohibits circumventing technical protection measures, separately from copyright
  infringement. The 2024 triennial rulemaking renewed a video-game preservation exemption only for libraries, archives
  and museums and did not extend it to individuals (https://gamehistory.org/dmca-2024-statement/,
  https://gamedeveloper.com/business/u-s-copyright-office-rejects-dmca-exemption-to-support-game-preservation). This is
  why we give no dumping or protection-defeating steps and do not ask how a dump was made.
- **Console modification.** Running homebrew on a Switch breaches Nintendo's terms, can void support and risk online
  bans, and may be unlawful in some jurisdictions. User's responsibility; we give no steps.
- **Takedowns.** Other publishers have acted against fan recomp ports in late 2026 (Bandai Namco: Ace Combat 6 and
  Tekken 6 PC ports; also Nintendo-title recomps): https://automaton-media.com/en/news/tekken-6-unofficial-pc-port-taken-down-following-request-from-bandai-namco-entertainment-creators-not-taking-any-chances/,
  https://outsidergaming.com/ace-combat-6-pc-port-dmca/, https://pbxscience.com/?p=25383. No Koei Tecmo action against
  a Ninja Gaiden recomp was found as of 2026-12-15; its stance is **unverified**.
- **Trademarks and artwork.** Game titles, logos and cover art belong to their owners. We avoid them or use them minimally
  and labelled.

## If a rights holder contacts the project (placeholder)
Acknowledge, remove the identified material promptly, do not argue in public, and consult a lawyer before replying
further. The contact address and who responds are undecided (OPEN_QUESTIONS Q6, Q9).
