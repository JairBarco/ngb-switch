"""Callee-saved register reloads after direct calls (`ngb build` stage promote-registers; ADR 0041 R5).

Register promotion (regpromote.py) keeps guest registers in locals and, after every call, reloads the ones still
live from the register block, because the callee may have changed them. The x86 ABI the title was compiled for makes
ebx, esi and edi callee-saved: after `call f` they hold what they held before, and before the call the local and the
block agree (promotion publishes at every sync point). So the reload of those three after a direct x86 call
(`RECOMP_ABI_CALL(va, sub_X)`) is redundant whenever sub_X keeps the ABI. This pass rewrites such reloads as

    ngb_r_esi = g_esi;   ->   NGB_CS_RELOAD(ngb_r_esi, g_esi);

which the prelude (src/recomp_rt/ngb_gen_prelude.h, NGB_CS_TRIM) compiles to nothing, to the reload (NGB_CS_TRIM=0),
or to a checked reload that reports any difference (NGB_CS_VERIFY=1, the gate's run).

Callees that may not keep the ABI are excluded per register, statically, from their lifted body: one that writes the
register without ever pushing it, or pops into it more often than it pushes it (an epilogue helper such as the
compiler's SEH epilogue, which restores its caller's saved registers), and anything not defined as a lifted function
in a chunk (hook wrappers, stubs, indirect targets). Tail jumps and indirect calls are never trimmed. Idempotent; the
output is derived from the game and stays in the local build folder (hooksplit.py's rules).
"""
from __future__ import annotations

import os
import re
from typing import Dict, List, Set, Tuple

VERSION = 1
CHUNK_RE = re.compile(r"^recomp_\d{4}\.c$")
FUNC_RE = re.compile(r"^void\s+(sub_[0-9A-Fa-f]+)\s*\(\s*void\s*\)\s*$")
CALLEE_SAVED = ("ebx", "esi", "edi")
CALL_RE = re.compile(r"\bRECOMP_ABI_CALL\(\s*[^,()\s][^,()]*,\s*(sub_[0-9A-Fa-f]+)\s*\)\s*;")
RELOAD_RE = re.compile(r"\bngb_r_(ebx|esi|edi) = g_\1;")
_RELOAD_ONLY_RE = re.compile(r"^\s*(?:(?:ngb_r_\w+ = g_\w+|ngb_x_\d+ = NGB_V_FROM_REG\(g_xmm\d\)|"
                             r"ngb_m_\d+ = g_mm\d|NGB_CS_RELOAD\(ngb_r_\w+, g_\w+\));\s*)+$")


def _reg_forms(r: str) -> str:
    return r"(?:ngb_r_%s|g_%s|%s)" % (r, r, r)


def callee_keeps(body: str) -> Set[str]:
    """The callee-saved registers this lifted body keeps, by the static rule in the module doc."""
    keeps = set()
    for r in CALLEE_SAVED:
        f = _reg_forms(r)
        pushes = len(re.findall(r"\bPUSH32\([^,]+,\s*%s\s*\)" % f, body))
        pops = len(re.findall(r"\bPOP32\([^,]+,\s*%s\s*\)" % f, body))
        writes = re.findall(r"(?<![\w.>])%s\s*(?:[-+*/%%&|^]|<<|>>)?=(?!=)\s*([^;]*);" % f, body)
        sets = len(re.findall(r"\bSET_(?:LO8|LO16|HI8)\(\s*%s\s*," % f, body))
        real = [w for w in writes if not re.fullmatch(r"\s*%s\s*" % f, w)]  # publishes and reloads copy the same value
        if pops > pushes:
            continue
        if (real or sets) and pushes == 0:
            continue
        keeps.add(r)
    return keeps


def scan_callees(chunks: Dict[str, str]) -> Dict[str, Set[str]]:
    out: Dict[str, Set[str]] = {}
    for text in chunks.values():
        lines = text.split("\n")
        i = 0
        while i < len(lines):
            m = FUNC_RE.match(lines[i])
            if m:
                j = i + 1
                while j < len(lines) and not lines[j].startswith("}"):
                    j += 1
                out[m.group(1)] = callee_keeps("\n".join(lines[i + 1:j]))
                i = j
            i += 1
    return out


def apply_text(text: str, keeps: Dict[str, Set[str]]) -> Tuple[str, int]:
    lines = text.split("\n")
    n = 0
    for i, line in enumerate(lines):
        for m in CALL_RE.finditer(line):
            ok = keeps.get(m.group(1), set())
            if not ok:
                continue

            def trim(rm, ok=ok):
                nonlocal n
                if rm.group(1) in ok:
                    n += 1
                    return "NGB_CS_RELOAD(ngb_r_%s, g_%s);" % (rm.group(1), rm.group(1))
                return rm.group(0)
            # the reload in the same statement group, right after the call (up to the group's close or a jump)
            tail = line[m.end():]
            stop = len(tail)
            for tok in ("}", "goto ", "return", "RECOMP_ABI_CALL(", "RECOMP_ICALL", "RECOMP_ITAIL"):
                k = tail.find(tok)
                if k >= 0:
                    stop = min(stop, k)
            seg = RELOAD_RE.sub(trim, tail[:stop])
            lines[i] = line[:m.end()] + seg + tail[stop:]
            line = lines[i]
            # or the next line, when nothing follows the call on its own line (regpromote's shape) and that line
            # holds only reloads
            if not re.sub(r"/\*.*?\*/", "", tail).strip():
                if i + 1 < len(lines) and _RELOAD_ONLY_RE.match(lines[i + 1]):
                    lines[i + 1] = RELOAD_RE.sub(trim, lines[i + 1])
    return "\n".join(lines), n


def apply_dir(out_dir: str, log=lambda m: None) -> Dict[str, int]:
    """Rewrite the lifted chunks of out_dir in place (a folder this build stage wrote itself, never gen/)."""
    names = [n for n in sorted(os.listdir(out_dir)) if CHUNK_RE.match(n)]
    chunks = {}
    for name in names:
        with open(os.path.join(out_dir, name), "r", encoding="utf-8", errors="surrogateescape") as fh:
            chunks[name] = fh.read()
    if any("NGB_CS_RELOAD(" in t for t in chunks.values()):
        log("callee-saved reloads already marked")
        return {"cs_reloads": 0}
    keeps = scan_callees(chunks)
    total = 0
    for name, text in chunks.items():
        new, n = apply_text(text, keeps)
        if n:
            with open(os.path.join(out_dir, name), "w", encoding="utf-8", errors="surrogateescape") as fh:
                fh.write(new)
        total += n
    excluded = {r: sum(1 for k in keeps.values() if r not in k) for r in CALLEE_SAVED}
    log("callee-saved reloads marked after direct calls: %d (callees excluded per register: ebx %d, esi %d, edi %d "
        "of %d) (NGB_CS_TRIM, ADR 0041 R5)" % (total, excluded["ebx"], excluded["esi"], excluded["edi"], len(keeps)))
    return {"cs_reloads": total}
