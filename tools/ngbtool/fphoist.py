"""x87 precision-control test hoisted out of each arithmetic result (`ngb build` stage promote-registers; ADR 0041 R6).

The lifter rounds every x87 arithmetic result through RECOMP_FP_PC(x), which reads the guest's control word
(`g_fp_control_word`) each time: a global, reloaded after every guest store because a store may alias it. The word
changes only through the guest's own fldcw / fninit / frstor, in this function or in a callee (each guest thread keeps
its own across fiber switches). This pass gives each function that rounds a local copy:

    uint32_t ngb_fpcw = (uint32_t)(g_fp_control_word);           after RECOMP_ENTRY
    RECOMP_FP_PC(x)  ->  NGB_FP_PC(x)                              reads ngb_fpcw (src/recomp_rt/ngb_gen_prelude.h)
    ngb_fpcw = (uint32_t)(g_fp_control_word);                      after every statement that calls out or writes
                                                                   the word, and at every label

A statement "calls out" unless every call in it is a known helper that cannot change the word (memory and flag
macros, the vector and x87 helpers, libm). A function where a refresh cannot be placed right after such a statement
(`if (c) f(); else ...`) is left unchanged. Idempotent; the output is derived from the game and stays in the local
build folder (hooksplit.py's rules).
"""
from __future__ import annotations

import os
import re
from typing import Dict, List, Optional, Tuple

VERSION = 1
CHUNK_RE = re.compile(r"^(recomp_\d{4}|hooks_orig)\.c$")
FUNC_START_RE = re.compile(r"^(?:static\s+)?void\s+[A-Za-z_]\w*\s*\(\s*void\s*\)\s*$")
LABEL_RE = re.compile(r"^(\s*[A-Za-z_]\w*\s*:\s*;)")
CALL_RE = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
CW_WRITE_RE = re.compile(r"\bg_fp_control_word\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)")
DECL = "uint32_t ngb_fpcw = (uint32_t)(g_fp_control_word); /* ngb x87 PC hoist */"
REFRESH = " ngb_fpcw = (uint32_t)(g_fp_control_word);"
# Calls that cannot change the guest's x87 control word: C keywords, the lifter's memory, stack, flag and bit macros,
# the prelude's accessors and vector helpers, the x87 stack and rounding helpers, and libm. Anything else (lifted
# functions, the ABI and dispatch macros, kernel and port calls, the runtime) counts as a call out.
PURE_RE = re.compile(r"^(?:if|while|for|switch|return|sizeof|"
                     r"NGB_STK_\w+|ngb_g(?:ld|st)\d+[om]?|S?MEM\w*|PUSH32|POP32|NGB_V_\w+|XMM_\w+|MMX_\w+|"
                     r"ngb_[uf]2[fud]|ngb_d2u|ngb_u2d|fp_\w+|RECOMP_FP_PC|NGB_FP_PC|NGB_FP_\w+|"
                     r"LO8|LO16|HI8|SET_\w+|CMP_\w+|ZX\d+|SX\d+|TEST_\w+|RO[LR]\d+|RECOMP_FCMP\w*|RECOMP_PARITY8|"
                     r"RECOMP_DF_STEP|NGB_BLOCK_\w+|NGB_ICALL_SITE|NGB_BACK_EDGE|memcpy|memset|memmove|ngb_memset8|"
                     r"sin|cos|tan|atan|atan2|sqrt|fabs|log|log2|log10|exp|exp2|ldexp|frexp|floor|ceil|trunc|round|"
                     r"fmod|pow|rint|nearbyint|isnan|isinf|signbit|"
                     r"recomp_fist|recomp_frndint|recomp_fxam|recomp_fp_round24|RECOMP_ENTRY)$")


def _calls_out(code: str) -> bool:
    if CW_WRITE_RE.search(code):
        return True
    return any(not PURE_RE.match(m.group(1)) for m in CALL_RE.finditer(code))


def _strip_comments(line: str) -> str:
    return re.sub(r"/\*.*?\*/", lambda m: " " * len(m.group(0)), line)


def _instrument_line(line: str) -> Optional[str]:
    """Insert REFRESH after each `;` that ends a statement calling out; None if one cannot be placed safely."""
    code = _strip_comments(line)
    out: List[str] = []
    depth = 0
    start = 0  # start of the current statement in `code`
    pos = 0
    for i, ch in enumerate(code):
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif ch in "{}" and depth == 0:
            start = i + 1
        elif ch == ";" and depth == 0:
            if _calls_out(code[start:i]):
                rest = code[i + 1:].lstrip()
                if rest.startswith("else"):
                    return None
                out.append(line[pos:i + 1])
                out.append(REFRESH)
                pos = i + 1
            start = i + 1
    if _calls_out(code[start:]):
        return None  # a statement that calls out continues on the next line: no safe place on this one
    out.append(line[pos:])
    return "".join(out)


def transform_function(lines: List[str]) -> Tuple[List[str], bool]:
    """lines: a function from its signature line to (excluding) its closing brace."""
    body = "".join(lines)
    if "RECOMP_FP_PC(" not in body or "ngb_fpcw" in body:
        return lines, False
    out: List[str] = []
    declared = False
    for line in lines:
        new = line
        if not declared and "RECOMP_ENTRY(" in line:
            out.append(line)
            indent = re.match(r"\s*", line).group(0)
            out.append(indent + DECL + "\n")
            declared = True
            continue
        if declared:
            m = LABEL_RE.match(line)
            if m:
                new = m.group(1) + REFRESH + line[m.end():]
            elif _calls_out(_strip_comments(line)):
                ins = _instrument_line(line)
                if ins is None:
                    return lines, False
                new = ins
            new = new.replace("RECOMP_FP_PC(", "NGB_FP_PC(")
        out.append(new)
    if not declared:
        return lines, False
    return out, True


def apply_text(text: str) -> Tuple[str, int]:
    lines = text.splitlines(keepends=True)
    out: List[str] = []
    n = 0
    i = 0
    while i < len(lines):
        if FUNC_START_RE.match(lines[i]):
            j = i + 1
            while j < len(lines) and not lines[j].startswith("}"):
                j += 1
            new, changed = transform_function(lines[i:j])
            out.extend(new)
            n += changed
            i = j
            continue
        out.append(lines[i])
        i += 1
    return "".join(out), n


def apply_dir(out_dir: str, log=lambda m: None) -> Dict[str, int]:
    """Rewrite the lifted chunks of out_dir in place (a folder this build stage wrote itself, never gen/)."""
    total = 0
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
    log("x87 precision-control test hoisted in %d function(s) (NGB_X87_PC_HOIST, ADR 0041 R6)" % total)
    return {"x87_pc_hoisted": total}
