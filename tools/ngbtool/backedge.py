"""Loop back edges as compiler barriers (`ngb build` stage promote-registers; ADR 0041 R2).

With guest RAM accesses no longer volatile (NGB_GUEST_VOLATILE=0 in src/recomp_rt/ngb_gen_prelude.h), the compiler may
keep a value loaded from guest memory across loop iterations. Inside one host thread that is exact: nothing else runs
between two iterations of a loop without a call. Another host thread can still write guest memory (the asynchronous
NV2A pusher releases semaphores and writes notifiers that guest loops poll), so every loop must read memory again on
each iteration, as volatile accesses did. This pass marks every backward `goto` (a jump to a label that appears
earlier in the same function) as

    { NGB_BACK_EDGE(); goto loc_X; }

where NGB_BACK_EDGE() is a compiler barrier (`asm volatile("" ::: "memory")`, no instruction) or nothing when volatile
is kept. Every cycle in a function's control flow has at least one edge that jumps backward in the text, so every
iteration of every goto loop passes a barrier; the lifter's own C loops (rep string operations) are bounded copies
and fills that poll nothing. The spin back edges (RECOMP_SPIN) carry the barrier in the prelude as well.

The pass edits only `goto` statements, never anything the lifter computes, and is idempotent. Its output is derived
from the game and stays in the local build folder (hooksplit.py's rules).
"""
from __future__ import annotations

import os
import re
import shutil
from typing import Dict, Tuple

VERSION = 1
MARK = "NGB_BACK_EDGE();"
CHUNK_RE = re.compile(r"^(recomp_\d{4}|hooks_orig)\.c$")
FUNC_START_RE = re.compile(r"^(?:static\s+)?void\s+[A-Za-z_]\w*\s*\(\s*void\s*\)\s*$")
LABEL_RE = re.compile(r"^\s*([A-Za-z_]\w*)\s*:(?!:)")
GOTO_RE = re.compile(r"\bgoto\s+([A-Za-z_]\w*)\s*;")
_NOT_LABELS = frozenset(("default", "case", "public", "private"))


def apply_text(text: str) -> Tuple[str, int]:
    """Return (text with every backward goto marked, number marked). A text that already carries the mark is
    returned unchanged."""
    if MARK in text:
        return text, 0
    out = []
    seen = set()
    marked = 0
    in_func = False
    for line in text.splitlines(keepends=True):
        if not in_func:
            if FUNC_START_RE.match(line):
                in_func = True
                seen = set()
            out.append(line)
            continue
        if line.startswith("}"):
            in_func = False
            out.append(line)
            continue
        m = LABEL_RE.match(line)
        if m and m.group(1) not in _NOT_LABELS:
            seen.add(m.group(1))
        if "goto" in line:
            def mark(g):
                nonlocal marked
                if g.group(1) in seen:
                    marked += 1
                    return "{ %s %s }" % (MARK, g.group(0))
                return g.group(0)
            line = GOTO_RE.sub(mark, line)
        out.append(line)
    return "".join(out), marked


def apply_dir(gen_dir: str, out_dir: str, log=lambda m: None) -> Dict[str, int]:
    """Mark the lifted chunks of gen_dir into out_dir (other files copied unchanged). out_dir may equal gen_dir only
    for a folder this build stage wrote itself (gen-promoted); the lift's own gen/ is never edited."""
    os.makedirs(out_dir, exist_ok=True)
    same = os.path.abspath(gen_dir) == os.path.abspath(out_dir)
    total = files = 0
    for name in sorted(os.listdir(gen_dir)):
        src = os.path.join(gen_dir, name)
        dst = os.path.join(out_dir, name)
        if not os.path.isfile(src):
            continue
        if not CHUNK_RE.match(name):
            if not same:
                shutil.copy2(src, dst)
            continue
        with open(src, "r", encoding="utf-8", errors="surrogateescape") as fh:
            text = fh.read()
        new, n = apply_text(text)
        if n or not same:
            with open(dst, "w", encoding="utf-8", errors="surrogateescape") as fh:
                fh.write(new)
        total += n
        files += 1
    log("back edges marked: %d in %d lifted file(s) (NGB_BACK_EDGE, ADR 0041 R2)" % (total, files))
    return {"back_edges": total, "files": files}
