# Known-good input hashes

`tools/ngb verify-input <path>` reads the table below. It compares the user's own `default.xbe` with these
values before anything is recompiled. The generated code, the per-game annotations and the hooks are only valid for
the exact executable they were written against. A different region, a revision, or a modified or corrupted dump
would produce code that runs against data it was not built for.

Rules for this file:

- **Hashes and sizes only.** Never paste bytes, headers, keys, signatures or any other content from the game.
- **Do not search for these values, and do not invent them.** The founder fills each row from their own legally
  owned disc, hashing it locally with `tools/ngb verify-input` (the command prints both hashes even when the row
  is empty). A row whose hash cell is not exactly 64 hex digits counts as "not populated" and never matches.
- `SHA-256` is the hash of the whole `default.xbe` file. `Sections SHA-256` is computed by `tools/ngb`: a hash of
  every section's name, size and raw bytes, in table order. It leaves out the header and certificate, so a
  re-packed image whose header differs but whose code and data are identical still matches. That result is
  reported as "MATCH (sections only)", exit code 4.
- `Title ID` holds 8 hex digits from the XBE certificate (`tools/ngb xbe-info` prints it). It is used only to
  explain a mismatch ("same game, different version").
- `Region flags` (the certificate's game-region bit mask: 0x1 NA, 0x2 JP, 0x4 rest of world) and `XBE timestamp`
  (the certificate timestamp, hex) are optional. `verify-input` prints both, and when they are filled it uses them
  with `Title ID` and `Version` (a number) to say which release a header claims to be, even when the bytes differ.
  Fill them from your own disc like the hashes; never guess them.
- The arcade executables (`NinjaTrilogy.xbe` and `NinjaTomoe.xbe`, see RECOMP_PIPELINE.md) get their own rows once
  that stretch goal is planned.

| Region | Title ID | Version | Disc | File | Size (bytes) | SHA-256 | Sections SHA-256 | Region flags | XBE timestamp | Source | Notes |
|---|---|---|---|---|---|---|---|---|---|---|---|
| NTSC-U | 5443000D | 5 | 1 | default.xbe | 4571136 | 5fa3997b0d518a9db3867ca6ae2942c99e5349fd138f536ff56772e1a0202200 | 98e0d989bffd113d5e8f85324df69562abeaab2cf723a73d7677bc0cf4fff0af | 0x1 | - | founder's own disc | Primary target. USA retail ("NINJA GAIDEN Black", region NA, retail certificate), hashed locally by the founder with `tools/ngb verify-input` on 2026-12-15. Hashes and header facts only; no game bytes. ngbrecomp's README says it supports this release ([source](https://github.com/gamboozino/ngbrecomp)). |
| PAL | TODO: founder to supply | TODO: founder to supply | 1 | default.xbe | TODO: founder to supply | TODO: founder to supply | TODO: founder to supply | TODO: founder to supply | TODO: founder to supply | - | Stretch goal. Needs its own annotations (addresses differ). |
| NTSC-J | TODO: founder to supply | TODO: founder to supply | 1 | default.xbe | TODO: founder to supply | TODO: founder to supply | TODO: founder to supply | TODO: founder to supply | TODO: founder to supply | - | Stretch goal. Needs its own annotations (addresses differ). |

Exit codes of `verify-input`: 0 match, 1 unknown input, 2 error (unreadable file or list), 3 the list has no
populated rows yet, 4 the sections match but the header differs. With `--accept-unknown`, 1 and 3 become 0 for a
file that is an Xbox executable ("not in the list, continue at your own risk").
