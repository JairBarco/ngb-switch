"""Guarded accesses split into register and displacement (`ngb build` stage promote-registers; ADR 0041 R3b).

The MMIO classifier (mmioclassify.py, mode all) routes every variable-address guest access through the guarded
accessors `ngb_gldN(addr)` / `ngb_gstN(addr, v)`; in the console layout each checks its whole address against the
window. Most addresses are an x86 `[reg + disp]`: one register plus a small constant. This pass rewrites

    ngb_gld32(ngb_r_esi + 0x10)        ->  ngb_gld32o(ngb_r_esi, 0x10)
    ngb_gst8(ngb_r_ebx, (uint8_t)(x))  ->  ngb_gst8o(ngb_r_ebx, 0, (uint8_t)(x))

for a plain identifier and a literal displacement 0 <= disp < 0x10000 (NGB_RANGE_SLACK), and (VERSION 2) a negative
displacement, which the lifter writes as `reg + -disp`, as

    ngb_gld32(ngb_r_ebp + -16)         ->  ngb_gld32m(ngb_r_ebp, 0x10)

for 0 < disp <= 0x10000, so the prelude (src/recomp_rt/ngb_gen_prelude.h, NGB_RANGE_BASE) can check the register once
for every access through it. Anything else (larger displacements, scaled indices, expressions) is left as it is. The o-forms compute the same
address and fall back to the unchanged accessor, so the rewrite never changes which access is made. Idempotent; the
output is derived from the game and stays in the local build folder (hooksplit.py's rules).
"""
from __future__ import annotations

import os
import re
from typing import Dict, Tuple

VERSION = 2
SLACK = 0x10000
CHUNK_RE = re.compile(r"^(recomp_\d{4}|hooks_orig)\.c$")
# ngb_g{ld,st}N( IDENT [+ LITERAL] followed by `)` (a load) or `,` (a store's value follows)
ACCESS_RE = re.compile(r"\bngb_g(ld|st)(8|16|32|64)\(\s*([A-Za-z_]\w*)\s*(?:\+\s*(-\s*)?(0[xX][0-9A-Fa-f]+|\d+)[uU]?\s*)?([,)])")


def apply_text(text: str) -> Tuple[str, int]:
    n = 0

    def sub(m):
        nonlocal n
        kind, width, reg, neg, disp, end = m.groups()
        d = int(disp, 0) if disp else 0
        if neg and d:
            if d > SLACK:
                return m.group(0)
            n += 1
            return "ngb_g%s%sm(%s, 0x%X%s" % (kind, width, reg, d, end if end == "," else ")")
        if d >= SLACK:
            return m.group(0)
        n += 1
        return "ngb_g%s%so(%s, %s%s" % (kind, width, reg, ("0x%X" % d) if d else "0", end if end == "," else ")")
    return ACCESS_RE.sub(sub, text), n


def apply_dir(out_dir: str, log=lambda m: None) -> Dict[str, int]:
    """Rewrite the lifted chunks of out_dir in place (a folder this build stage wrote itself, never gen/)."""
    total = files = 0
    for name in sorted(os.listdir(out_dir)):
        if not CHUNK_RE.match(name):
            continue
        path = os.path.join(out_dir, name)
        with open(path, "r", encoding="utf-8", errors="surrogateescape") as fh:
            text = fh.read()
        new, n = apply_text(text)
        if n:
            with open(path, "w", encoding="utf-8", errors="surrogateescape") as fh:
                fh.write(new)
        total += n
        files += 1
    log("register-based range checks: %d guarded accesses split into register and displacement in %d lifted "
        "file(s) (NGB_RANGE_BASE, ADR 0041 R3b)" % (total, files))
    return {"range_base_sites": total}
