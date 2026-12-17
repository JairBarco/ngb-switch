"""Post-lift MMIO classification (`ngb build` stage apply-annotations; ADR 0018, ADR 0021 PERF-11).

The toolkit lifts every x86 memory operand to a plain load or store through the guest window (`MEM32(addr)` and its
siblings in the generated `recomp_types.h`). Device registers (NV2A, APU, AC97, USB at 0xFD000000-0xFEFFFFFF) are
left unmapped in that window, so each such access faults into the ADR 0018 handler, which decodes the instruction and
calls the device bus. This module rewrites the accesses it can classify so they call the bus directly
(`ngb_mld32` / `ngb_mst32` and friends, defined in `src/recomp_rt/ngb_gen_prelude.h`):

- **direct** (`ngb_m*`): the address is a constant inside the device range. The accessor asks the bus first; when no
  device serves it (or the device refuses), it performs the plain access, which faults exactly as before.
- **guarded** (`ngb_g*`): the address is a device-range constant plus a variable offset, or the access is in a
  function listed as a fault site (`sites`: the harness's NGB_MMIO_SITES_OUT file, mapped to lifted functions by
  mmiosites.py inside this stage; NGB_MMIO_SITES and NGB_MMIO_SITES_BINARY in build.py),
  or `mode="all"`. A cheap check (`NGB_MMIO_IS` in the prelude: a range compare, or the page-class table with
  NGB_MMIO_GUARD_TABLE=1) sends device addresses to the direct accessor and everything else to the plain access.

In `mode="all"` two more rewrites serve the console layout (NGB_CONSOLE_MEM in the prelude; ADR 0036), where no fault
handler exists: esp-relative accesses are renamed `NGB_STK_<macro>` (an unchecked window access there: guest stacks are
window memory) and the lifter's block string operations (rep movs, rep stosb) are routed through NGB_BLOCK_PTR /
NGB_BLOCK_PLAIN / ngb_memset8 (rewrite_blocks). On a host build every one of them is the original code.

Correctness never depends on the classification: a rewritten site that turns out not to be MMIO performs the original
access, and a site that is left alone keeps the fault path (on the host; the Switch has none, so switch-build refuses
a lift with any skipped access: build.py `_guard_console_mmio`). So the rewriter is conservative: it skips anything it
does not fully understand (increments, address-of, assignments used as values, compound assignment on float memory or
on an address with side effects, XMM/MMX accesses) and leaves comments and strings untouched.

The accessors stand in for the generated header's MEMn macros, so the stage checks that header's shape first
(check_types_header) and stops on anything else. Everything this module writes is derived from the game and stays
in the local build folder (hooksplit.py's rules).
"""
from __future__ import annotations

import ast
import os
import re
from dataclasses import dataclass, field
from typing import Dict, FrozenSet, List, Optional, Tuple

VERSION = 4  # 2: binary `x & MEMn(a)` is a load, not address-of; 3: block string operations; 4: NGB_STK_*, NGB_BLOCK_PTR
MODES = ("off", "const", "all")
DEVICE_LO, DEVICE_HI = 0xFD000000, 0xFF000000  # every device window (NV2A, APU, AC97, USB) lies inside

# macro -> (width in bits, value kind): u = unsigned integer, s = signed integer, f = float, d = double
KINDS: Dict[str, Tuple[int, str]] = {
    "MEM8": (8, "u"), "MEM16": (16, "u"), "MEM32": (32, "u"),
    "SMEM8": (8, "s"), "SMEM16": (16, "s"), "SMEM32": (32, "s"), "SMEM64": (64, "s"),
    "MEMF": (32, "f"), "MEMD": (64, "d"),
}
_CTYPE = {(8, "u"): "uint8_t", (16, "u"): "uint16_t", (32, "u"): "uint32_t", (8, "s"): "int8_t",
          (16, "s"): "int16_t", (32, "s"): "int32_t", (64, "s"): "int64_t"}
MACRO_RE = re.compile(r"\b(SMEM64|SMEM32|SMEM16|SMEM8|MEM32|MEM16|MEM8|MEMF|MEMD)\(")
COMPOUND_OPS = ("<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=")
_LIT_RE = re.compile(r"\b(0[xX][0-9A-Fa-f]+|\d+)[uUlL]*\b")
_CAST_RE = re.compile(r"\(\s*(?:u?int(?:8|16|32|64)_t|unsigned|int)\s*\)")
_CALL_RE = re.compile(r"[A-Za-z_]\w*\s*\(")
_STACK_RE = re.compile(r"^[\s(]*(?:g_)?esp\b")
# A device-range literal: hex 0xFDxxxxxx/0xFExxxxxx, or the negative decimal form the lifter also emits (-N with
# 2**32 - N in range, so N has eight digits).
_DEVICE_LIT_RE = re.compile(r"\b0[xX][Ff][DdEe][0-9A-Fa-f]{6}(?![0-9A-Fa-f])|-\s*\d{8}(?!\d)")


# The generated header's guest-access macros that the accessors in ngb_gen_prelude.h stand in for, with the type
# each must dereference. The rewrite is only equivalent while every one is `(*(volatile T *)XBOX_PTR(addr))` and
# XBOX_PTR truncates to 32 bits (the accessors take a uint32_t address).
TYPES_HEADER = "recomp_types.h"
_MACRO_TYPE = {"MEM8": "uint8_t", "MEM16": "uint16_t", "MEM32": "uint32_t", "SMEM8": "int8_t", "SMEM16": "int16_t",
               "SMEM32": "int32_t", "SMEM64": "int64_t", "MEMF": "float", "MEMD": "double"}
_DEFINE_RE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)\([ \t]*(\w+)[ \t]*\)(.*)$", re.M)  # body trimmed below


def check_types_header(gen_dir: str) -> None:
    """Raise ValueError unless gen/recomp_types.h defines the access macros in the shape the accessors assume."""
    path = os.path.join(gen_dir, TYPES_HEADER)
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            text = fh.read()
    except OSError as e:
        raise ValueError("MMIO classification needs %s (%s); run stage lift again" % (path, e)) from None
    defs = {m.group(1): (m.group(2), " ".join(m.group(3).split())) for m in _DEFINE_RE.finditer(text)}
    bad = []
    ptr = defs.get("XBOX_PTR")
    if ptr is None or "(uint32_t)(%s)" % ptr[0] not in ptr[1].replace(" ", ""):
        bad.append("XBOX_PTR")
    for name, ctype in _MACRO_TYPE.items():
        arg, body = defs.get(name, ("addr", ""))
        if body.replace(" ", "") != "(*(volatile%s*)XBOX_PTR(%s))" % (ctype, arg):
            bad.append(name)
    if bad:
        raise ValueError("%s: %s not defined as the MMIO accessors assume (`(*(volatile T *)XBOX_PTR(addr))`, "
                         "XBOX_PTR truncating to 32 bits); the toolkit's header changed, so the classification "
                         "stops instead of guessing (set NGB_MMIO_CLASSIFY=off to build without it)"
                         % (path, ", ".join(bad)))


@dataclass
class Counts:
    direct: int = 0
    guarded: int = 0
    skipped: int = 0  # accesses in scope that were left to the fault path (shape not understood)
    functions: int = 0  # site-list functions found in the text
    blocks: int = 0  # rep movs / rep stosb blocks routed through the block checks (mode all, see rewrite_blocks)
    stack: int = 0  # esp-relative accesses renamed NGB_STK_* (mode all): unchecked in the console layout

    def add(self, o: "Counts") -> None:
        self.direct += o.direct
        self.guarded += o.guarded
        self.skipped += o.skipped
        self.functions += o.functions
        self.blocks += o.blocks
        self.stack += o.stack


# The lifter's block string operations (rep movs, rep stosb) take host pointers from XBOX_PTR and call memcpy/memset,
# outside the MEMn macros, so a device range there (a rep movsd from APU memory, seen in one real lift) was served by
# the fault handler only. rewrite_blocks gates them on NGB_BLOCK_PLAIN / routes them to ngb_memset8 (both in
# ngb_gen_prelude.h): on a host build they are the original code; in the console layout a block that is not plain
# window memory takes the element loop the lifter already emits for overlapping copies, which is guarded.
_MOVS_RE = re.compile(r"if \(_d \+ _n <= _s \|\| _s \+ _n <= _d\) memcpy\(_d, _s, _n\);")
_MOVS_PTR_RE = re.compile(r"uint8_t \*_d = \(uint8_t\*\)XBOX_PTR\((\w+)\), \*_s = \(uint8_t\*\)XBOX_PTR\((\w+)\);")
_STOSB_RE = re.compile(r"memset\(\(void\*\)XBOX_PTR\((\w+)\), \(uint8_t\)(\w+), (\w+)\);")
_RAW_PTR_RE = re.compile(r"\bXBOX_PTR\(")
_ATOMIC_RE = re.compile(r"RECOMP_ATOMIC_\w+\(\s*XBOX_PTR\(")


def rewrite_blocks(text: str, counts: Counts) -> str:
    """Route the lifter's block string operations through the prelude's checks (the copy's two host pointers become
    NGB_BLOCK_PTR, which in the console layout yields no pointer for an address outside the window and the alias, so
    the guarded element loop runs); count raw XBOX_PTR uses left (other than locked read-modify-writes) as skipped."""
    def movs(m):
        counts.blocks += 1
        return "if (NGB_BLOCK_PLAIN(_d, _s, _n) && (_d + _n <= _s || _s + _n <= _d)) memcpy(_d, _s, _n);"

    def ptrs(m):
        return "uint8_t *_d = (uint8_t*)NGB_BLOCK_PTR(%s), *_s = (uint8_t*)NGB_BLOCK_PTR(%s);" % m.groups()

    def stosb(m):
        counts.blocks += 1
        return "ngb_memset8(%s, (uint8_t)%s, %s);" % m.groups()
    text = _MOVS_RE.sub(movs, text)
    if "NGB_BLOCK_PLAIN(_d, _s, _n)" in text:
        text = _MOVS_PTR_RE.sub(ptrs, text)
    text = _STOSB_RE.sub(stosb, text)
    raw = len(_RAW_PTR_RE.findall(_strip_comments(text)))
    atomics = len(_ATOMIC_RE.findall(text))
    counts.skipped += max(raw - atomics, 0)
    return text


def _strip_comments(text: str) -> str:
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


@dataclass
class Options:
    mode: str = "const"
    site_vas: FrozenSet[int] = field(default_factory=frozenset)

    def active(self) -> bool:
        return self.mode != "off" or bool(self.site_vas)


def const_value(expr: str) -> Optional[int]:
    """Value of an address expression made only of integer literals, casts and + - (mod 2**32), else None."""
    e = _CAST_RE.sub("", expr)
    e = _LIT_RE.sub(lambda m: str(int(m.group(1), 0)), e)
    if not re.fullmatch(r"[\d\s+\-()]+", e) or not re.search(r"\d", e):
        return None
    try:
        return _eval(ast.parse(e, mode="eval").body) & 0xFFFFFFFF
    except (SyntaxError, ValueError):
        return None


def _eval(n: ast.AST) -> int:
    """Integer literals, unary and binary + and - only (no eval of lifted text)."""
    if isinstance(n, ast.Constant) and isinstance(n.value, int):
        return n.value
    if isinstance(n, ast.UnaryOp) and isinstance(n.op, (ast.USub, ast.UAdd)):
        v = _eval(n.operand)
        return -v if isinstance(n.op, ast.USub) else v
    if isinstance(n, ast.BinOp) and isinstance(n.op, (ast.Add, ast.Sub)):
        a, b = _eval(n.left), _eval(n.right)
        return a + b if isinstance(n.op, ast.Add) else a - b
    raise ValueError("not a constant address")


def _split_top(expr: str, op: str) -> List[str]:
    out, depth, cur = [], 0, []
    for ch in expr:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == op and depth == 0:
            out.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    out.append("".join(cur))
    return out


def classify(addr: str, guard_all: bool) -> Optional[str]:
    """'direct', 'guarded' or None for one address expression."""
    v = const_value(addr)
    if v is not None:
        return "direct" if DEVICE_LO <= v < DEVICE_HI else None
    terms = _split_top(addr, "+")
    if len(terms) > 1 and any(DEVICE_LO <= (const_value(t) or 0) < DEVICE_HI for t in terms):
        return "guarded"
    if guard_all and not _STACK_RE.match(addr):
        return "guarded"
    return None


def _skip_ws(s: str, i: int) -> int:
    while i < len(s) and s[i] in " \t\r\n":
        i += 1
    return i


def _match_paren(s: str, i: int) -> int:
    """s[i] is '('; index of the matching ')' (ignores parentheses in comments and strings), or -1."""
    depth, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == "/" and s.startswith("/*", i):
            j = s.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c in "\"'":
            i = _skip_string(s, i)
            continue
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def _skip_string(s: str, i: int) -> int:
    q, i = s[i], i + 1
    while i < len(s) and s[i] != q:
        i += 2 if s[i] == "\\" else 1
    return i + 1


def _expr_end(s: str, i: int) -> int:
    """End of an assignment's right-hand side starting at i: the first ';' ',' or unmatched ')' at depth 0."""
    depth, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == "/" and s.startswith("/*", i):
            j = s.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c in "\"'":
            i = _skip_string(s, i)
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            if depth == 0:
                return i
            depth -= 1
        elif c in ";," and depth == 0:
            return i
        i += 1
    return -1


def _statement_start(s: str, i: int) -> bool:
    """True when the expression at s[i] starts a statement (so an assignment there is not used as a value)."""
    j = i - 1
    while j >= 0 and s[j] in " \t\r\n":
        j -= 1
    if j < 0 or s[j] in ";{}:" or (s[j] == "/" and j > 0 and s[j - 1] == "*"):
        return True  # a statement boundary, or the end of a comment (lifted statements carry trailing comments)
    if s[j] == ")":  # `if (...) MEM32(a) = v;`, `while (...)`, `for (...)`: the ')' closes a control header
        depth, k = 0, j
        while k >= 0:
            if s[k] == ")":
                depth += 1
            elif s[k] == "(":
                depth -= 1
                if depth == 0:
                    break
            k -= 1
        m = re.search(r"\b(if|while|for)\s*$", s[max(k - 64, 0):max(k, 0)])
        return m is not None
    return bool(re.search(r"\belse\s*$", s[max(j - 63, 0):j + 1]))


def _address_of(before: str) -> bool:
    """True when the text right before a MEMn( (whitespace already stripped on the right) ends in the unary
    address-of `&`, not the binary `&` of `x & MEM32(a)` (the lifter's `and reg, [mem]`) and not `&&`. VERSION 1
    read every `&` as address-of and left those reads to the fault path (74 sites in one real lift)."""
    if not before.endswith("&") or before.endswith("&&"):
        return False
    prev = before[:-1].rstrip()
    # Binary when the `&` follows an operand: an identifier or literal character, or a closing bracket.
    return not prev or not (prev[-1].isalnum() or prev[-1] in "_)]")


def _ld(cls: str, width: int, kind: str, addr: str) -> str:
    f = "ngb_%sld%d(%s)" % ("m" if cls == "direct" else "g", width, addr)
    if kind == "s":
        return "((%s)%s)" % (_CTYPE[(width, "s")], f)
    if kind == "f":
        return "ngb_u2f(%s)" % f
    if kind == "d":
        return "ngb_u2d(%s)" % f
    return f


def _st(cls: str, width: int, kind: str, addr: str, value: str) -> str:
    p = "m" if cls == "direct" else "g"
    if kind == "f":
        v = "ngb_f2u((float)(%s))" % value
    elif kind == "d":
        v = "ngb_d2u((double)(%s))" % value
    else:
        v = "(%s)(%s)" % (_CTYPE[(width, kind)], value)
    return "ngb_%sst%d(%s, %s)" % (p, width, addr, v)


def rewrite(text: str, guard_all: bool, counts: Counts, enabled: bool = True) -> str:
    """Rewrite the classified accesses in a piece of lifted C. With enabled=False only nested text is scanned (the
    caller decided this span is out of scope)."""
    out: List[str] = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(text[i:j])
            i = j
            continue
        if c == "/" and text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(text[i:j])
            i = j
            continue
        if c in "\"'":
            j = _skip_string(text, i)
            out.append(text[i:j])
            i = j
            continue
        m = MACRO_RE.match(text, i) if (c == "M" or c == "S") else None
        if not m or (i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_")):
            out.append(c)
            i += 1
            continue
        name = m.group(1)
        open_p = m.end() - 1
        close_p = _match_paren(text, open_p)
        if close_p < 0:
            out.append(text[i:])
            break
        raw_addr = text[open_p + 1:close_p]
        addr = rewrite(raw_addr, guard_all, counts, enabled)
        width, kind = KINDS[name]
        cls = classify(raw_addr, guard_all) if enabled else None
        if enabled and guard_all and cls is None and _STACK_RE.match(raw_addr):
            name = "NGB_STK_" + name  # same lvalue shape; in the console layout an unchecked window access
            counts.stack += 1
        after = _skip_ws(text, close_p + 1)
        before = text[max(i - 64, 0):i].rstrip()
        orig = "%s(%s)" % (name, addr)

        op = next((o for o in COMPOUND_OPS if text.startswith(o, after)), None)
        is_store = op is None and text.startswith("=", after) and not text.startswith("==", after)
        if is_store or op:
            rhs_start = after + (len(op) if op else 1)
            rhs_end = _expr_end(text, rhs_start)
            if rhs_end < 0:
                out.append(text[i:])
                break
            rhs = rewrite(text[rhs_start:rhs_end], guard_all, counts, enabled)
            ok = cls is not None and _statement_start(text, i)
            if ok and op and (kind in "fd" or _CALL_RE.search(raw_addr) or "++" in raw_addr or "--" in raw_addr):
                ok = False
            if ok:
                val = rhs.strip() if not op else "%s %s (%s)" % (_ld(cls, width, kind, addr), op[:-1], rhs.strip())
                out.append(_st(cls, width, kind, addr, val))
                counts.direct += cls == "direct"
                counts.guarded += cls == "guarded"
            else:
                if cls is not None:
                    counts.skipped += 1
                out.append("%s%s%s" % (orig, text[close_p + 1:rhs_start], rhs))
            i = rhs_end
            continue

        unary = _address_of(before)
        incdec = text.startswith("++", after) or text.startswith("--", after) or before.endswith(("++", "--"))
        if cls is not None and not unary and not incdec and not before.endswith("sizeof"):
            out.append(_ld(cls, width, kind, addr))
            counts.direct += cls == "direct"
            counts.guarded += cls == "guarded"
        else:
            if cls is not None:
                counts.skipped += 1
            out.append(orig)
        i = close_p + 1
    return "".join(out)


def rewrite_function(body: str, va: Optional[int], opts: Options, counts: Counts) -> str:
    """Rewrite one lifted function's text (header comment included; comments are never touched)."""
    if not opts.active():
        return body
    in_sites = va is not None and va in opts.site_vas
    if in_sites:
        counts.functions += 1
    guard_all = opts.mode == "all" or in_sites
    if opts.mode == "off" and not in_sites:
        return body
    if not guard_all and not _DEVICE_LIT_RE.search(body):
        return body  # fast path: no device-range literal, nothing to classify
    out = rewrite(body, guard_all, counts)
    return rewrite_blocks(out, counts) if guard_all else out
