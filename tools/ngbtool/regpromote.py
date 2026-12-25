"""Register promotion: a post-lift C-to-C pass over gen/ (ADR 0030 item 5, scopes b, e, f.2; PERF-13).

The lifted C keeps every guest register in one global block (`g_regs`): the GPRs behind the `eax`..`edi`, `esp`
macros, the XMM registers as `RecompXmm` unions, the x87 stack as `g_fp_stack[g_fp_top]`. Every guest store is a
volatile store through a pointer that may alias that block (`-fno-strict-aliasing`), so the compiler reloads
registers after each one (ADR 0030 M5: 54 % of A64 instructions are loads or stores). This pass gives each lifted
function local copies, which the compiler keeps in host registers:

- GPRs as `uint32_t` locals, XMM registers as vector locals (`ngb_v4f`: NEON on AArch64, ADR 0030 M6 measured
  1.55-1.66x for vector-typed locals against 0.61-0.70x for union locals on GCC), MMX registers as 8-byte
  `RecompMmx` locals (one host register; the MMX helpers are value in, value out), the x87 stack as eight `double`
  locals indexed relative to the stack top at the last reload (so a balanced push/pop sequence has constant
  indices the compiler can keep in registers), and the x87 compare result and condition codes as `int` locals.
- The locals are written back to the block ("publish") and read again ("reload") around every sync point: any
  statement that calls something outside the function (lifted calls, indirect calls, tail calls, kernel thunks,
  spin pauses, unimplemented-instruction reports, hooks, any function not proven register-free), and any statement
  that names the register block directly. Fiber switches, guest exceptions and DPCs only happen inside such calls
  (rt_gen_bridge.c, ADR 0017/0023). Returns publish first. A register is published only if the function writes it
  outside sync statements; it is reloaded if the function reads it.
- Statements are rewritten only where the pass understands them; everything else is left exactly as lifted and runs
  on the block. When a function has a shape the pass does not handle (a jump into a multi-line sync statement, a
  `break` that would skip a reload, the address of a register, an XMM lane view other than `.f[k]`, an unknown
  `XMM_*` helper, non-standard x87 macros), that register class or the whole function is left untouched and the
  reason is counted. Correctness over speed: a missed sync point is a silent wrong result.

Which calls are register-free is decided from the generated headers at run time (`pure_calls`): a helper is pure
when its definition names no guest register and calls only pure helpers or the C library; anything else is a sync
point. Nothing here edits the lift in place: the output is a separate directory, and the input stays the lift's own
(RECOMP-3: a local, mechanical pass that runs on the player's machine, like the lift).

The only entry point is the `ngb build` stage `promote-registers` (tools/ngbtool/build.py), which keeps every path
under the build folder: the output is game-derived code and must never land in a repository (as for mmiosites.py).
NGB_REGPROMOTE selects the classes (on: GPRs, XMM and MMX; all: also the x87 stack; gpr; off).

Which helpers are register-free also covers helpers the generated header defines through a macro invocation per name
(`DEFINE_OP(NAME, ...)`, the toolkit's MMX helpers) and the x86 SIMD intrinsics (`_mm_*`) their x86-64 variant calls:
before VERSION 4 neither was known, so every MMX statement was a sync point that published and reloaded every GPR
(the intro movie's colour conversion and IDCT: docs/perf/MOVIE_DECODE.md).

The vector and x87 helpers the rewritten code uses (`NGB_V_*`, `NGB_FP_*`) are defined in
src/recomp_rt/ngb_gen_sse.h and src/recomp_rt/ngb_gen_prelude.h, which every lifted file includes.
"""
from __future__ import annotations

import os
import re
import shutil
from dataclasses import dataclass, field
from typing import Dict, FrozenSet, Iterable, List, Optional, Set, Tuple

VERSION = 4  # 2: structured-flow edges (blocks skipped, loops, break/continue); 3: console-layout prelude helpers pure;
#             4: macro-generated helpers and x86 intrinsics in helper bodies are known (MMX helpers pure),
#                MMX registers promoted

GPRS = ("eax", "ecx", "edx", "ebx", "esp", "ebp_unused", "esi", "edi")
GPRS = tuple(g for g in GPRS if g != "ebp_unused")  # ebp is a lifter local already
XMMS = tuple("xmm%d" % i for i in range(8))
MMXS = tuple("mm%d" % i for i in range(8))
CHUNK_RE = re.compile(r"^(recomp_\d{4}|hooks_orig)\.c$")
SIG_RE = re.compile(r"^(?:static\s+)?void\s+([A-Za-z_]\w*)\s*\(\s*void\s*\)\s*$")
IDENT_CALL_RE = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
LABEL_RE = re.compile(r"^\s*([A-Za-z_]\w*)\s*:(?!:)")
C_KEYWORDS = frozenset(("if", "for", "while", "switch", "return", "sizeof", "do", "else", "goto", "case", "default",
                        "break", "continue", "_Generic", "_Alignof", "__alignof__", "typeof", "__typeof__",
                        "defined"))  # `defined(X)` inside an #if in a helper body is not a call
# The C library and compiler builtins lifted code calls; none of them can see the guest register block.
LIBC_PURE = frozenset((
    "memcpy", "memset", "memmove", "memcmp", "strlen", "abs", "labs",
    "sqrt", "sqrtf", "sin", "sinf", "cos", "cosf", "tan", "tanf", "atan", "atanf", "atan2", "atan2f", "asin", "acos",
    "fabs", "fabsf", "floor", "floorf", "ceil", "ceilf", "trunc", "truncf", "round", "roundf", "fmod", "fmodf",
    "ldexp", "ldexpf", "frexp", "frexpf", "exp", "expf", "exp2", "log", "logf", "log2", "log10", "pow", "powf",
    "nearbyint", "rint", "lrint", "llrint", "copysign", "copysignf", "signbit", "isnan", "isinf", "isfinite",
    "fpclassify", "scalbn", "modf",
    "__builtin_expect", "__builtin_bswap16", "__builtin_bswap32", "__builtin_bswap64", "__builtin_popcount",
    "__builtin_clz", "__builtin_ctz", "__builtin_memcpy", "__builtin_memset", "__builtin_unreachable",
    "__sync_fetch_and_add", "__sync_val_compare_and_swap", "__sync_lock_test_and_set", "__sync_synchronize",
    "_InterlockedExchangeAdd", "_InterlockedCompareExchange", "INT64_C", "UINT64_C", "INT32_C", "UINT32_C",
))
# Our own prelude's helpers, which the generated headers do not define (ngb_gen_prelude.h). The classified-MMIO
# accessors of PR #92: a direct bus access (ngb_mld*/ngb_mst*, a constant device address) is a sync point, so the
# device sees the guest registers published (orchestrator decision, 2026-12-16). The guarded forms (ngb_gld*/ngb_gst*,
# every non-stack access in NGB_MMIO_CLASSIFY=all) stay plain statements: they are guest RAM accesses except for
# device addresses, where they reach the same bus a plain access reaches through the fault path (ADR 0018), and the
# bus never reads or writes the guest register block (only src/recomp_rt/rt_gen_bridge.c does, from kernel calls
# and entry checkpoints). NGB_REGPROMOTE_MMIO_SYNC=all (Options.mmio_sync_all, read by
# the build stage) makes those sync points too. Why this is safe: ADR 0030 item 5, "MMIO and the register block".
PRELUDE_PURE = frozenset(("ngb_gld8", "ngb_gld16", "ngb_gld32", "ngb_gld64", "ngb_gst8", "ngb_gst16", "ngb_gst32",
                          "ngb_gst64", "ngb_u2f", "ngb_u2d", "ngb_f2u", "ngb_d2u", "NGB_MMIO_IS",
                          # Console layout (mmioclassify.py VERSION 3): stack accesses, block string operations.
                          "NGB_STK_MEM8", "NGB_STK_MEM16", "NGB_STK_MEM32", "NGB_STK_SMEM8", "NGB_STK_SMEM16",
                          "NGB_STK_SMEM32", "NGB_STK_SMEM64", "NGB_STK_MEMF", "NGB_STK_MEMD", "NGB_BLOCK_PLAIN",
                          "NGB_BLOCK_PTR", "ngb_memset8"))
GUARDED_MMIO = frozenset(n for n in PRELUDE_PURE if n.startswith(("ngb_gld", "ngb_gst", "ngb_memset8")))
# Helpers that take a register as an lvalue (argument index), on top of what the header scan finds.
LVALUE_ARGS: Dict[str, FrozenSet[int]] = {
    "PUSH32": frozenset((0,)), "POP32": frozenset((0, 1)), "SET_LO8": frozenset((0,)), "SET_LO16": frozenset((0,)),
    "SET_HI8": frozenset((0,)), "XMM_LOAD_LOW": frozenset((0,)), "XMM_LOAD_HIGH": frozenset((0,)),
}
# XMM helpers with a vector form in ngb_gen_sse.h (XMM_x -> NGB_V_x).
XMM_VECTOR = frozenset((
    "ADD", "SUB", "MUL", "DIV", "MIN", "MAX", "SQRT", "RCP", "RSQRT", "AND", "OR", "XOR", "ANDN", "CMP_EQ", "CMP_LT",
    "CMP_LE", "CMP_NEQ", "CMP_PRED", "MOVEMASK", "UNPACK_LOW", "UNPACK_HIGH", "SHUFFLE", "MOVE_LOW_TO_HIGH",
    "MOVE_HIGH_TO_LOW", "ZERO", "SCALAR", "SCALAR_BITS", "MEM", "STORE", "LOAD_LOW", "LOAD_HIGH", "STORE_LOW",
    "STORE_HIGH",
))
# The x87 macros every lifted function that uses the stack defines for itself (whitespace-normalised).
X87_DEFINES = {
    "fp_push": "#define fp_push(v) do { double _fp_value = (v); g_fp_top = (g_fp_top + 7u) & 7u; "
               "g_fp_stack[g_fp_top] = _fp_value; } while (0)",
    "fp_pop": "#define fp_pop() (g_fp_top = (g_fp_top + 1u) & 7u)",
    "fp_top": "#define fp_top() g_fp_stack[g_fp_top]",
    "fp_st": "#define fp_st(i) g_fp_stack[(g_fp_top + (i)) & 7u]",
    "fp_st1": "#define fp_st1() fp_st(1)",
}
X87_NAMES = ("fp_push", "fp_pop", "fp_top", "fp_st1", "fp_st")
# Names that make a statement touch the register block itself.
BLOCK_NAMES = frozenset(["g_regs", "RECOMP_REGS", "g_fp_stack"] + ["g_" + g for g in GPRS] +
                        ["g_" + x for x in XMMS] + ["g_" + m for m in MMXS])
REG_TOKENS = frozenset(GPRS + XMMS + MMXS)
X87_STATE = ("g_fp_top", "g_fp_cmp", "g_fp_cc")


class RegPromoteError(RuntimeError):
    pass


@dataclass
class Options:
    gpr: bool = True
    xmm: bool = True
    # MMX registers as RecompMmx locals (8 bytes: one host register); the MMX helpers are value in, value out.
    mmx: bool = True
    # The x87 stack as locals costs eight loads and stores per reload or publish; measured no better than leaving it
    # in the block on the gameplay window (PERF-15), so off by default (NGB_REGPROMOTE=all, --x87).
    x87: bool = False
    # Promote a register class in a function only when its references outside sync statements reach
    # min_ratio * (sync statements + 1): a function that is mostly calls only pays the publish and reload traffic.
    min_ratio: float = 1.0
    # Treat the guarded MMIO accessors as sync points too (see PRELUDE_PURE).
    mmio_sync_all: bool = False
    # Test hook (differential self-test only): drop the publish before sync statements, which must be caught.
    fault_drop_publish: bool = False
    # Test hook: drop the reload after sync statements, which must be caught too.
    fault_drop_reload: bool = False
    # Test hook: with fault_drop_publish/fault_drop_reload, drop only this register (e.g. "eax", "xmm1").
    fault_only: Optional[str] = None


@dataclass
class Stats:
    functions: int = 0
    promoted: int = 0
    gpr: int = 0
    xmm: int = 0
    mmx: int = 0
    x87: int = 0
    sync_units: int = 0
    skipped: Dict[str, int] = field(default_factory=dict)
    mxcsr_sites: int = 0

    def skip(self, reason: str):
        self.skipped[reason] = self.skipped.get(reason, 0) + 1

    def as_dict(self) -> dict:
        return {"functions": self.functions, "promoted": self.promoted, "gpr": self.gpr, "xmm": self.xmm,
                "mmx": self.mmx, "x87": self.x87, "sync_units": self.sync_units, "skipped": dict(sorted(self.skipped.items())),
                "mxcsr_sites": self.mxcsr_sites}


# ---- lexical helpers ------------------------------------------------------------------------------------------

def blank(line: str, in_comment: bool = False) -> Tuple[str, bool]:
    """The line with comments and string/char literals replaced by spaces (same length, so offsets map back)."""
    out = []
    i, n = 0, len(line)
    while i < n:
        if in_comment:
            j = line.find("*/", i)
            if j < 0:
                out.append(" " * (n - i))
                return "".join(out), True
            out.append(" " * (j + 2 - i))
            i = j + 2
            in_comment = False
            continue
        c = line[i]
        if c == "/" and line.startswith("/*", i):
            in_comment = True
            continue
        if c == "/" and line.startswith("//", i):
            out.append(" " * (n - i))
            break
        if c in "\"'":
            j = i + 1
            while j < n and line[j] != c:
                j += 2 if line[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(c + " " * (j - i - 2) + (c if j - i >= 2 else ""))
            i = j
            continue
        out.append(c)
        i += 1
    return "".join(out), in_comment


def sub_code(line: str, code: str, pattern: re.Pattern, repl) -> Tuple[str, str]:
    """Apply a regex substitution on the blanked code, mirrored into the original line."""
    pieces, cpieces, last = [], [], 0
    for m in pattern.finditer(code):
        r = repl(m) if callable(repl) else m.expand(repl)
        pieces.append(line[last:m.start()])
        cpieces.append(code[last:m.start()])
        pieces.append(r)
        cpieces.append(r)
        last = m.end()
    pieces.append(line[last:])
    cpieces.append(code[last:])
    return "".join(pieces), "".join(cpieces)


def call_args(code: str, open_paren: int) -> Tuple[List[str], int]:
    """Top-level arguments of the call whose '(' is at open_paren, and the index after its ')'."""
    depth, args, start = 0, [], open_paren + 1
    i = open_paren
    while i < len(code):
        c = code[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                args.append(code[start:i])
                return args, i + 1
        elif c == "," and depth == 1:
            args.append(code[start:i])
            start = i + 1
        i += 1
    return args, len(code)


# ---- header scan: which helpers are register-free ------------------------------------------------------------

_DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)(?!\w)(\([^)]*\))?(.*)$")
_INLINE_RE = re.compile(r"^\s*static\s+(?:inline\s+|__inline\s+|__inline__\s+|__attribute__\(\([^)]*\)\)\s+)*"
                        r"[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*\(([^)]*)\)\s*\{?.*$")


def _add_def(defs: Dict[str, Tuple[List[str], str]], name: str, params: List[str], body: str):
    """Every #if variant of a name counts: its bodies are joined, so it is pure only if all of them are."""
    if name in defs:
        old_params, old_body = defs[name]
        defs[name] = (old_params if len(old_params) >= len(params) else params, old_body + " ; " + body)
    else:
        defs[name] = (params, body)


_TYPE_WORDS = frozenset(("unsigned", "signed", "int", "char", "short", "long", "float", "double", "void", "const",
                         "volatile", "struct", "union", "_Bool", "bool"))
_PAREN_CALL_RE = re.compile(r"\(([^()]*)\)\s*\(")


def calls_through_expression(code: str, params: Iterable[str] = ()) -> bool:
    """True if code calls something that is not a plain function name: `(fn)()`, `(*p)()`, or a macro parameter
    used as a function. A parenthesised type followed by '(' is a cast, not a call."""
    for m in _PAREN_CALL_RE.finditer(code):
        inner = m.group(1).strip()
        toks = re.findall(r"[A-Za-z_]\w*|\*", inner)
        if toks and all(t == "*" or t in _TYPE_WORDS or re.fullmatch(r"\w+_t|Recomp\w+", t) for t in toks) \
                and re.fullmatch(r"[\w\s\*]+", inner):
            continue
        return True
    for p in params:
        if re.search(r"\b%s\s*\(" % re.escape(p), code):
            return True
    return False


def header_definitions(texts: Iterable[str]) -> Dict[str, Tuple[List[str], str]]:
    """name -> (parameter names, body code) for the function-like macros and static inline functions."""
    defs: Dict[str, Tuple[List[str], str]] = {}
    for text in texts:
        lines = text.split("\n")
        in_c = False
        code_lines = []
        for ln in lines:
            c, in_c = blank(ln, in_c)
            code_lines.append(c)
        i = 0
        while i < len(code_lines):
            c = code_lines[i]
            m = _DEFINE_RE.match(c)
            if m:
                body = m.group(3)
                while c.rstrip().endswith("\\") and i + 1 < len(code_lines):
                    i += 1
                    c = code_lines[i]
                    body += " " + c
                params = [p.strip() for p in (m.group(2) or "()")[1:-1].split(",") if p.strip()]
                _add_def(defs, m.group(1), params, body.replace("\\", " "))
                i += 1
                continue
            if re.match(r"^\s*static\b", c) and "(" in c and ")" not in c[c.index("("):]:
                k = i
                while k + 1 < len(code_lines) and ")" not in code_lines[k]:
                    k += 1
                c = " ".join(code_lines[i:k + 1])
                code_lines[k] = c
                i = k
            m = _INLINE_RE.match(c)
            if m and "(" in c:
                name = m.group(1)
                params = [re.split(r"[\s\*]+", p.strip())[-1] for p in m.group(2).split(",") if p.strip()]
                depth, body, j, seen = 0, [], i, False
                while j < len(code_lines):
                    seg = code_lines[j] if j > i else c[c.index(")"):]
                    for ch in seg:
                        if ch == "{":
                            depth += 1
                            seen = True
                        elif ch == "}":
                            depth -= 1
                    body.append(seg)
                    if seen and depth <= 0:
                        break
                    j += 1
                _add_def(defs, name, params, " ".join(body))
                i = j + 1
                continue
            i += 1
    return defs


def _mentions_registers(body: str) -> bool:
    toks = set(re.findall(r"\b[A-Za-z_]\w*\b", body))
    return bool(toks & (BLOCK_NAMES | REG_TOKENS | frozenset(X87_STATE)))


# x86 SIMD compiler intrinsics (`_mm_add_epi16`, ...): value in, value out, no guest state. The toolkit's MMX helpers
# call them in their x86-64 variant, and every #if variant of a helper must be pure for the helper to be pure.
INTRINSIC_RE = re.compile(r"^_mm_\w+$")
_INVOKE_RE = re.compile(r"^[ \t]*([A-Za-z_]\w*)[ \t]*\(", re.M)


def macro_generated_definitions(header_texts: Iterable[str],
                                defs: Dict[str, Tuple[List[str], str]]) -> Dict[str, Tuple[List[str], str]]:
    """Functions defined by a macro invocation at file scope, e.g. `RECOMP_MMX_BINOP(MMX_PADDW, 4, w, ...)` where the
    macro's body is `static inline RecompMmx NAME(RecompMmx a, RecompMmx b) { ... }`: name -> (parameters, the macro
    body with the invocation's arguments substituted). Without this the generated names are unknown, so every
    statement using one was a sync point."""
    out: Dict[str, Tuple[List[str], str]] = {}
    for text in header_texts:
        in_c = False
        codes = []
        for ln in text.split("\n"):
            c, in_c = blank(ln, in_c)
            codes.append(c)
        code_all = "\n".join(codes)
        for m in _INVOKE_RE.finditer(code_all):
            if m.group(1) not in defs:
                continue
            params, body = defs[m.group(1)]
            if not params or not re.search(r"\bstatic\b", body):
                continue
            # Arguments may hold parentheses and span lines: split the argument list at depth 0.
            args, end = call_args(code_all, m.end() - 1)
            if len(args) != len(params) or code_all[end:].split("\n", 1)[0].strip() not in ("", ";"):
                continue
            sub = body
            for p, a in zip(params, args):
                sub = re.sub(r"(?<![\w#])##\s*%s\b|\b%s\s*##|\b%s\b" % ((re.escape(p),) * 3), a.strip(), sub)
            fm = re.search(r"\bstatic\s+(?:inline\s+)?[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*\(([^)]*)\)\s*\{", sub)
            if not fm:
                continue
            inner = [re.split(r"[\s\*]+", p.strip())[-1] for p in fm.group(2).split(",") if p.strip()]
            _add_def(out, fm.group(1), inner, sub[fm.end() - 1:])
    return out


def pure_calls(header_texts: Iterable[str]) -> Tuple[FrozenSet[str], Dict[str, FrozenSet[int]]]:
    """The helpers a promoted statement may call, and the lvalue arguments of macros. A helper is pure when its body
    names no guest register and calls only pure helpers, compiler intrinsics or the C library (fixed point)."""
    header_texts = list(header_texts)
    defs = header_definitions(header_texts)
    for n, (params, body) in macro_generated_definitions(header_texts, defs).items():
        _add_def(defs, n, params, body)
    pure = set(n for n, (_, body) in defs.items() if not _mentions_registers(body))
    pure |= LIBC_PURE
    for _, body in defs.values():
        pure |= set(c for c in IDENT_CALL_RE.findall(body) if INTRINSIC_RE.match(c))
    # XMM helpers with a vector form: in a promoted function they become NGB_V_* (ngb_gen_sse.h, ours); elsewhere
    # they are ours too on AArch64 and the toolkit's value-in, value-out helpers on other hosts.
    changed = True
    while changed:
        changed = False
        for n in sorted(pure):
            if n not in defs:
                continue
            params, body = defs[n]
            if calls_through_expression(body, params):
                pure.discard(n)
                changed = True
                continue
            for callee in IDENT_CALL_RE.findall(body):
                if callee in C_KEYWORDS or callee in pure:
                    continue
                pure.discard(n)
                changed = True
                break
    pure |= set("XMM_" + h for h in XMM_VECTOR)
    lvalues = dict(LVALUE_ARGS)
    for n, (params, body) in defs.items():
        if not params:
            continue
        idx = set(lvalues.get(n, ()))
        for k, p in enumerate(params):
            pe = re.escape(p)
            if re.search(r"(?<![\w\)\]])\s*\(\s*%s\s*\)\s*(?:[-+*/%%&|^]|<<|>>)?=(?!=)|\(\s*%s\s*\)\s*(?:\+\+|--)|(?:\+\+|--)\s*\(\s*%s\s*\)"
                         r"|&\s*\(\s*%s\s*\)|\b%s\s*(?:[-+*/%%&|^]|<<|>>)?=(?!=)" % (pe, pe, pe, pe, pe), body):
                idx.add(k)
        if idx:
            lvalues[n] = frozenset(idx)
    return frozenset(pure | PRELUDE_PURE), lvalues


# ---- one function ---------------------------------------------------------------------------------------------

@dataclass
class Unit:
    kind: str            # "code", "pp" (preprocessor), "blank"
    lines: List[str]
    codes: List[str]
    depth_before: int = 0
    min_rel: int = 0
    net: int = 0
    sync: bool = False


def _depth_delta(code: str) -> Tuple[int, int, int]:
    """(net brace change, minimum running brace change, net paren change)."""
    b = mn = p = 0
    for ch in code:
        if ch == "{":
            b += 1
        elif ch == "}":
            b -= 1
            mn = min(mn, b)
        elif ch == "(":
            p += 1
        elif ch == ")":
            p -= 1
    return b, mn, p


def split_units(body: List[str]) -> List[Unit]:
    units: List[Unit] = []
    in_c = False
    cur: Optional[Unit] = None
    paren = 0
    i = 0
    codes = []
    for ln in body:
        c, in_c = blank(ln, in_c)
        codes.append(c)
    n = len(body)
    while i < n:
        ln, c = body[i], codes[i]
        if cur is None and c.lstrip().startswith("#"):
            u = Unit("pp", [ln], [c])
            while c.rstrip().endswith("\\") and i + 1 < n:
                i += 1
                ln, c = body[i], codes[i]
                u.lines.append(ln)
                u.codes.append(c)
            units.append(u)
            i += 1
            continue
        if cur is None and not c.strip():
            units.append(Unit("blank", [ln], [c]))
            i += 1
            continue
        if cur is None:
            cur = Unit("code", [], [])
        elif c.lstrip().startswith("#"):
            raise RegPromoteError("preprocessor line inside a statement")
        cur.lines.append(ln)
        cur.codes.append(c)
        _, _, dp = _depth_delta(c)
        paren += dp
        end = c.rstrip()
        nxt = i + 1
        while nxt < n and not codes[nxt].strip():
            nxt += 1
        next_else = nxt < n and re.match(r"\s*else\b", codes[nxt]) is not None
        if paren == 0 and end and end[-1] in ";{}:" and not next_else:
            units.append(cur)
            cur = None
        i += 1
    if cur is not None:
        raise RegPromoteError("unterminated statement")
    depth = 0
    for u in units:
        if u.kind != "code":
            continue
        net, mn, _ = _depth_delta(" ".join(u.codes))
        u.depth_before, u.net, u.min_rel = depth, net, mn
        depth += net
    if depth != 0:
        raise RegPromoteError("unbalanced braces")
    return units


@dataclass
class FuncResult:
    text: List[str]
    promoted: bool
    classes: Tuple[bool, bool, bool, bool]  # GPR, XMM, x87, MMX
    sync_units: int
    reason: Optional[str] = None


_GOTO_RE = re.compile(r"\bgoto\s+([A-Za-z_]\w*)\s*;")
_RETURN_RE = re.compile(r"\breturn\s*;")
_RETURN_ANY_RE = re.compile(r"\breturn\b")
_GPR_RE = re.compile(r"\b(%s)\b" % "|".join(GPRS))
_XMM_LANE_RE = re.compile(r"\bxmm([0-7])\s*\.\s*f\s*\[")
_XMM_MEMBER_RE = re.compile(r"\bxmm[0-7]\s*\.\s*(\w+)")
_XMM_RE = re.compile(r"\bxmm([0-7])\b")
_XMM_HELPER_RE = re.compile(r"\bXMM_([A-Z_]+)\s*\(")
_MMX_RE = re.compile(r"\bmm([0-7])\b")
_X87_CALL_RE = re.compile(r"\b(fp_push|fp_pop|fp_top|fp_st1|fp_st)\s*\(")
_ASSIGN_OP = r"\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)"


def _written(code: str, names: Iterable[str], lvalues: Dict[str, FrozenSet[int]]) -> Set[str]:
    out = set()
    for r in names:
        if re.search(r"\b%s\b%s|\b%s\s*(?:\+\+|--)|(?:\+\+|--)\s*%s\b" % (r, _ASSIGN_OP, r, r), code):
            out.add(r)
        elif r.startswith("xmm") and re.search(r"\b%s\s*\.\s*f\s*\[[^\]]*\]%s|\b%s\s*\.\s*f\s*\[[^\]]*\]\s*(?:\+\+|--)"
                                               % (r, _ASSIGN_OP, r), code):
            out.add(r)
        elif r.startswith("mm") and re.search(r"\b%s\s*\.\s*\w+\s*(?:\[[^\]]*\])?\s*(?:%s|\+\+|--)" % (r, _ASSIGN_OP), code):
            out.add(r)  # a lane or whole-value view written (mm0.ud[0] = ..., mm0.q = ...)
    for m in IDENT_CALL_RE.finditer(code):
        idx = lvalues.get(m.group(1))
        if not idx:
            continue
        args, _ = call_args(code, m.end() - 1)
        for k in idx:
            if k < len(args):
                for t in re.findall(r"\b[A-Za-z_]\w*\b", args[k]):
                    if t in names:
                        out.add(t)
    return out


def _closes_only_at_end(code: str) -> bool:
    """The statement's running brace depth dips below its start only in a trailing run of closing braces (the last
    statement of a block, e.g. a jump table's tail call): the publish goes inside the block, the reload after it."""
    depth = 0
    for i, ch in enumerate(code):
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth < 0:
                return re.fullmatch(r"[\s};]*", code[i:]) is not None
    return True


def _takes_address(code: str, names: Iterable[str]) -> bool:
    """A unary & applied to one of names (a binary & follows an operand: an identifier, a literal, ')' or ']')."""
    for m in re.finditer(r"&\s*\(?\s*(%s)\b" % "|".join(re.escape(n) for n in names), code):
        k = m.start() - 1
        while k >= 0 and code[k].isspace():
            k -= 1
        prev = code[k] if k >= 0 else ""
        if prev == "&" or not (prev.isalnum() or prev in "_)]"):
            if prev == "&" and k >= 1 and code[k - 1] == "&":
                continue  # "&& &x" is not a lifter shape; "a && b" is matched as prev '&' of '&&' below
            if prev == "&":
                continue  # the second '&' of '&&'
            return True
    return False


def transform_function(name: str, body: List[str], pure: FrozenSet[str], lvalues: Dict[str, FrozenSet[int]],
                       opts: Options) -> FuncResult:
    """body: the lines between the opening '{' line and the closing '}' line."""
    unchanged = lambda why: FuncResult(body, False, (False, False, False, False), 0, why)  # noqa: E731
    try:
        units = split_units(body)
    except RegPromoteError as e:
        return unchanged("shape: %s" % e)
    code_units = [u for u in units if u.kind == "code"]
    if not code_units:
        return unchanged("empty")
    all_code = "\n".join(" ".join(u.codes) for u in code_units)
    if re.search(r"\b(setjmp|longjmp|_setjmp|__builtin_setjmp|asm|__asm__)\b", all_code):
        return unchanged("setjmp or asm")
    if _takes_address(all_code, GPRS + XMMS + MMXS + ("g_regs", "RECOMP_REGS") +
                      tuple("g_" + r for r in GPRS + XMMS + MMXS)):
        return unchanged("address of a register")
    if re.search(r"\breturn\s+[^;\s]", all_code):
        return unchanged("return with a value")
    if re.search(r"\b(switch|case)\b", all_code):
        return unchanged("switch")  # case labels are jump targets the statement graph does not model

    # x87: only the canonical per-function macros, no direct stack access outside them.
    pp_x87 = {}
    for u in units:
        if u.kind == "pp":
            text = " ".join(" ".join(c.replace("\\", " ").split()) for c in u.codes)
            m = re.match(r"#\s*define\s+(fp_\w+)", text)
            if m:
                pp_x87[m.group(1)] = " ".join(text.split())
    x87_ok = opts.x87 and bool(pp_x87) and all(pp_x87.get(k) == v for k, v in X87_DEFINES.items()) \
        and set(pp_x87) == set(X87_DEFINES)
    # the first statement is the entry checkpoint; declarations go after it
    first = code_units[0]
    entry_unit = first if re.match(r"\s*RECOMP_ENTRY\s*\(", first.codes[0]) else None

    # classify: a statement is a sync point when it calls anything not proven register-free or names the block
    x87_pure = frozenset(X87_NAMES) if (bool(pp_x87) and all(pp_x87.get(k) == v for k, v in X87_DEFINES.items())
                                        and set(pp_x87) == set(X87_DEFINES)) else frozenset()
    for u in code_units:
        if u is entry_unit:
            continue
        code = " ".join(u.codes)
        impure = [c for c in IDENT_CALL_RE.findall(code)
                  if c not in C_KEYWORDS and c not in pure and c not in x87_pure]
        names = set(re.findall(r"\b[A-Za-z_]\w*\b", code))
        u.sync = bool(impure) or bool(names & BLOCK_NAMES) or calls_through_expression(code)

    sync_units = [u for u in code_units if u.sync]
    for u in sync_units:
        if u.min_rel < 0 and not _closes_only_at_end(" ".join(u.codes)):
            return unchanged("sync statement closes an outer block")
        if len(u.codes) > 1 and any(LABEL_RE.match(c) and not re.match(r"\s*default\s*:", c) for c in u.codes[1:]):
            return unchanged("label inside a sync statement")
        code = " ".join(u.codes)
        if re.search(r"\b(break|continue|case|default)\b", code):
            return unchanged("break/continue/case in a sync statement")
        if LABEL_RE.match(u.codes[0]) and not re.match(r"\s*default\s*:", u.codes[0]):
            return unchanged("label starts a sync statement")

    plain = [u for u in code_units if not u.sync and u is not entry_unit]
    plain_code = "\n".join(" ".join(u.codes) for u in plain)

    # register classes and their references outside sync statements
    gpr_refs = {g: len(re.findall(r"\b%s\b" % g, plain_code)) for g in GPRS}
    xmm_refs = {x: len(re.findall(r"\b%s\b" % x, plain_code)) for x in XMMS}
    mmx_refs = {x: len(re.findall(r"\b%s\b" % x, plain_code)) for x in MMXS}
    x87_refs = len(_X87_CALL_RE.findall(plain_code)) + sum(len(re.findall(r"\b%s\b" % s, plain_code))
                                                           for s in X87_STATE)
    budget = opts.min_ratio * (len(sync_units) + 1)
    do_gpr = opts.gpr and sum(gpr_refs.values()) >= budget and sum(gpr_refs.values()) > 0
    do_xmm = opts.xmm and sum(xmm_refs.values()) >= budget and sum(xmm_refs.values()) > 0
    do_mmx = opts.mmx and sum(mmx_refs.values()) >= budget and sum(mmx_refs.values()) > 0
    reason_parts = []
    if do_xmm:
        bad_member = [m for m in _XMM_MEMBER_RE.findall(all_code) if m != "f"]
        bad_helper = [h for h in _XMM_HELPER_RE.findall(plain_code) if h not in XMM_VECTOR]
        if bad_member or bad_helper:
            do_xmm = False
            reason_parts.append("xmm: lane view or helper without a vector form")
    do_x87 = x87_ok and x87_refs >= budget and x87_refs > 0
    if do_x87 and (re.search(r"\bg_fp_top\b%s|\bg_fp_top\s*(?:\+\+|--)" % _ASSIGN_OP, plain_code)
                   or re.search(r"\bg_fp_stack\b", plain_code)):
        do_x87 = False
        reason_parts.append("x87: direct stack access")
    if not (do_gpr or do_xmm or do_x87 or do_mmx):
        return unchanged("; ".join(reason_parts) or "not worth it")

    gprs = [g for g in GPRS if do_gpr and gpr_refs[g]]
    xmms = [x for x in XMMS if do_xmm and xmm_refs[x]]
    mmxs = [x for x in MMXS if do_mmx and mmx_refs[x]]
    x87_state = [s for s in ("g_fp_cmp", "g_fp_cc") if do_x87 and re.search(r"\b%s\b" % s, plain_code)]
    regs = gprs + xmms + mmxs + (["x87"] if do_x87 else []) + x87_state
    order = {r: k for k, r in enumerate(regs)}

    def writes_of(code: str) -> Set[str]:
        w = _written(code, gprs + xmms + mmxs, lvalues)
        w |= set(x for x in xmms if re.search(r"\bXMM_LOAD_(?:LOW|HIGH)\s*\(\s*%s\b" % x, code))
        if do_x87 and (re.search(r"\bfp_(?:push|pop)\s*\(", code)
                       or re.search(r"\bfp_(?:top|st1)\s*\(\s*\)%s" % _ASSIGN_OP, code)
                       or re.search(r"\bfp_st\s*\([^()]*\)%s" % _ASSIGN_OP, code)):
            w.add("x87")
        w |= set(st for st in x87_state if re.search(r"\b%s\b%s" % (st, _ASSIGN_OP), code))
        return w

    def mentions_of(code: str) -> Set[str]:
        toks = set(re.findall(r"\b[A-Za-z_]\w*\b", code))
        m = set(r for r in gprs + xmms + mmxs + x87_state if r in toks)
        if do_x87 and (_X87_CALL_RE.search(code) or "g_fp_top" in toks):
            m.add("x87")
        return m

    # Statement graph over the code units after the entry: fall-through plus gotos.
    flow = [u for u in code_units if u is not entry_unit]
    n = len(flow)
    label_at = {}
    for k, u in enumerate(flow):
        m = LABEL_RE.match(u.codes[0])
        if m and len(u.codes) == 1:
            label_at[m.group(1)] = k
    succ, writes, reads, mdef, has_ret = [], [], [], [], []
    for k, u in enumerate(flow):
        code = " ".join(u.codes)
        targets = _GOTO_RE.findall(code)
        if any(t not in label_at for t in targets):
            return unchanged("goto to an unknown label")
        succ.append(sorted(set(([k + 1] if k + 1 < n else []) + [label_at[t] for t in targets])))
        has_ret.append(bool(_RETURN_ANY_RE.search(code)))
        if u.sync:
            writes.append(set()); reads.append(set()); mdef.append(set())
            continue
        writes.append(writes_of(code))
        ment = mentions_of(code)
        md = set()
        if len(u.codes) == 1:
            m = re.match(r"^\s*([A-Za-z_]\w*)\s*=(?!=)([^;]*);\s*$", u.codes[0])
            if m and m.group(1) in gprs + xmms + mmxs and not re.search(r"\b%s\b" % m.group(1), m.group(2)):
                md = {m.group(1)}
        mdef.append(md)
        reads.append(ment - md)
    # Structured control flow: a braced block that spans statements may be skipped (an `if` without `else`, a loop
    # that runs zero times), entered again (a loop's back edge) or left early (`break`, `continue`), and an `else`
    # block is reached from its `if`. The opener of each block gets an edge to the statement that closes it and back,
    # and a break/continue gets edges to the opener and closer of every block around it. Some of these paths are
    # infeasible, which only adds publishes and reloads; a missing one would publish a stale local or skip one.
    blocks = []
    for k, u in enumerate(flow):
        low = u.depth_before + u.min_rel
        if u.depth_before + u.net > low:
            for j in range(k + 1, n):
                if flow[j].depth_before + flow[j].min_rel <= low:
                    blocks.append((k, j))
                    break
    extra: Dict[int, Set[int]] = {}
    for o, c in blocks:
        extra.setdefault(o, set()).add(c)
        extra.setdefault(c, set()).add(o)
    for k, u in enumerate(flow):
        if re.search(r"\b(break|continue)\b", " ".join(u.codes)):
            for o, c in blocks:
                if o <= k <= c:
                    extra.setdefault(k, set()).update((o, c))
    for k, ts in extra.items():
        succ[k] = sorted(set(succ[k]) | ts)
    # May-dirty (forward): written since the last reload; a sync statement leaves nothing dirty.
    dirty_in = [set() for _ in range(n)]
    changed = True
    while changed:
        changed = False
        for k in range(n):
            dout = set() if flow[k].sync else dirty_in[k] | writes[k]
            for t in succ[k]:
                if not dout <= dirty_in[t]:
                    dirty_in[t] |= dout
                    changed = True
    end_dirty = (set() if flow[-1].sync else dirty_in[-1] | writes[-1]) if n else set()
    ret_pub = [dirty_in[k] | writes[k] if has_ret[k] and not flow[k].sync else set() for k in range(n)]
    # May-live (backward): a local read before it is written, publishes counted as reads, so a register not
    # reloaded after a call is never published stale.
    live_in = [set() for _ in range(n)]
    live_out = [set() for _ in range(n)]
    changed = True
    while changed:
        changed = False
        for k in range(n - 1, -1, -1):
            lout = set().union(*[live_in[t] for t in succ[k]]) if succ[k] else set()
            if k == n - 1:
                lout |= end_dirty
            if flow[k].sync:
                lin = set(dirty_in[k])
            else:
                lin = (lout - mdef[k]) | reads[k] | ret_pub[k]
            if lout != live_out[k] or lin != live_in[k]:
                live_out[k], live_in[k] = lout, lin
                changed = True

    def pub_stmt(rs: Set[str]) -> str:
        out_ = []
        for r in sorted(rs, key=order.get):
            if r in gprs:
                out_.append("g_%s = ngb_r_%s;" % (r, r))
            elif r in xmms:
                out_.append("g_%s = NGB_V_TO_REG(ngb_x_%s);" % (r, r[3:]))
            elif r in mmxs:
                out_.append("g_%s = ngb_m_%s;" % (r, r[2:]))
            elif r == "x87":
                out_.append("NGB_FP_PUBLISH();")
            else:
                out_.append("%s = ngb_f_%s;" % (r, r[5:]))
        return " ".join(out_)

    def rel_stmt(rs: Set[str]) -> str:
        out_ = []
        for r in sorted(rs, key=order.get):
            if r in gprs:
                out_.append("ngb_r_%s = g_%s;" % (r, r))
            elif r in xmms:
                out_.append("ngb_x_%s = NGB_V_FROM_REG(g_%s);" % (r[3:], r))
            elif r in mmxs:
                out_.append("ngb_m_%s = g_%s;" % (r[2:], r))
            elif r == "x87":
                out_.append("NGB_FP_RELOAD();")
            else:
                out_.append("ngb_f_%s = %s;" % (r[5:], r))
        return " ".join(out_)

    decl = []
    for g in gprs:
        decl.append("uint32_t ngb_r_%s = g_%s;" % (g, g))
    for x in xmms:
        decl.append("ngb_v4f ngb_x_%s = NGB_V_FROM_REG(g_%s);" % (x[3:], x))
    for x in mmxs:
        decl.append("RecompMmx ngb_m_%s = g_%s;" % (x[2:], x))
    if do_x87:
        decl.append("NGB_FP_DECL();")
        for st in x87_state:
            decl.append("int ngb_f_%s = %s;" % (st[5:], st))
    index_of = {id(u): k for k, u in enumerate(flow)}

    gpr_re = re.compile(r"\b(%s)\b" % "|".join(gprs)) if gprs else None
    xmm_lane_re = re.compile(r"\bxmm([%s])\s*\.\s*f\s*\[" % "".join(x[3:] for x in xmms)) if xmms else None
    xmm_re = re.compile(r"\bxmm([%s])\b" % "".join(x[3:] for x in xmms)) if xmms else None
    mmx_re = re.compile(r"\bmm([%s])\b" % "".join(x[2:] for x in mmxs)) if mmxs else None
    x87_map = {"fp_push": "NGB_FP_PUSH(", "fp_pop": "NGB_FP_POP(", "fp_top": "NGB_FP_TOP(", "fp_st1": "NGB_FP_ST1(",
               "fp_st": "NGB_FP_ST("}

    def rewrite_plain(line: str, code: str, ret_s: str) -> str:
        if gpr_re:
            line, code = sub_code(line, code, gpr_re, lambda m: "ngb_r_" + m.group(1))
        if xmm_lane_re:
            line, code = sub_code(line, code, xmm_lane_re, lambda m: "ngb_x_%s[" % m.group(1))
            line, code = sub_code(line, code, xmm_re, lambda m: "ngb_x_" + m.group(1))
        if do_xmm:
            line, code = sub_code(line, code, _XMM_HELPER_RE, lambda m: "NGB_V_%s(" % m.group(1))
        if mmx_re:
            line, code = sub_code(line, code, mmx_re, lambda m: "ngb_m_" + m.group(1))
        if do_x87:
            line, code = sub_code(line, code, _X87_CALL_RE, lambda m: x87_map[m.group(1)])
            line, code = sub_code(line, code, re.compile(r"\bg_fp_top\b"), "NGB_FP_TOPV")
            for s in x87_state:
                line, code = sub_code(line, code, re.compile(r"\b%s\b" % s), "ngb_f_" + s[5:])
        if ret_s:
            line, code = sub_code(line, code, _RETURN_RE, "{ %s return; }" % ret_s)
        return line

    def rewrite_sync(line: str, code: str, rel_s: str) -> str:
        if rel_s:
            line, code = sub_code(line, code, _GOTO_RE, lambda m: "{ %s goto %s; }" % (rel_s, m.group(1)))
        return line

    out: List[str] = []
    indent = "    "
    for u in units:
        if u.kind != "code":
            out.extend(u.lines)
            continue
        if u is entry_unit:
            out.extend(u.lines)
            out.append(indent + " ".join(decl) + " /* ngb regpromote */")
            continue
        k = index_of[id(u)]
        if u.sync:
            ind = re.match(r"\s*", u.lines[0]).group(0)
            drop = {opts.fault_only} if opts.fault_only else set(regs)
            pub_s = pub_stmt(dirty_in[k] - drop) if opts.fault_drop_publish else pub_stmt(dirty_in[k])
            rel_s = rel_stmt(live_out[k] - drop) if opts.fault_drop_reload else rel_stmt(live_out[k])
            if pub_s:
                out.append(ind + pub_s)
            out.extend(rewrite_sync(ln, c, rel_s) for ln, c in zip(u.lines, u.codes))
            if rel_s:
                out.append(ind + rel_s)
        else:
            ret_s = pub_stmt(ret_pub[k])
            out.extend(rewrite_plain(ln, c, ret_s) for ln, c in zip(u.lines, u.codes))
    if entry_unit is None:
        out.insert(0, indent + " ".join(decl) + " /* ngb regpromote */")
    if end_dirty:
        out.append(indent + pub_stmt(end_dirty))
    return FuncResult(out, True, (bool(gprs), bool(xmms), do_x87, bool(mmxs)), len(sync_units))


# ---- files ----------------------------------------------------------------------------------------------------

def transform_text(text: str, pure: FrozenSet[str], lvalues: Dict[str, FrozenSet[int]], opts: Options,
                   stats: Stats) -> str:
    lines = text.split("\n")
    out: List[str] = []
    i, n = 0, len(lines)
    stats.mxcsr_sites += len(re.findall(r"/\*\s*(?:ldmxcsr|fxrstor)\b", text))
    while i < n:
        m = SIG_RE.match(lines[i])
        if not (m and i + 1 < n and lines[i + 1].strip() == "{"):
            out.append(lines[i])
            i += 1
            continue
        j = i + 2
        while j < n and lines[j] != "}":
            j += 1
        if j >= n:
            raise RegPromoteError("function %s has no closing brace at column 0" % m.group(1))
        body = lines[i + 2:j]
        stats.functions += 1
        if not any(re.match(r"\s*RECOMP_ENTRY\s*\(", b) for b in body[:3]):
            stats.skip("not a lifted function")
            out.extend(lines[i:j + 1])
            i = j + 1
            continue
        r = transform_function(m.group(1), body, pure, lvalues, opts)
        if r.promoted:
            stats.promoted += 1
            stats.gpr += r.classes[0]
            stats.xmm += r.classes[1]
            stats.x87 += r.classes[2]
            stats.mmx += r.classes[3]
            stats.sync_units += r.sync_units
        else:
            stats.skip(r.reason or "unknown")
        out.extend(lines[i:i + 2])
        out.extend(r.text)
        out.append(lines[j])
        i = j + 1
    return "\n".join(out)


def header_texts(gen_dir: str) -> List[str]:
    texts = []
    for name in sorted(os.listdir(gen_dir)):
        if name.endswith(".h"):
            with open(os.path.join(gen_dir, name), "r", encoding="utf-8", errors="replace") as fh:
                texts.append(fh.read())
    return texts


def apply(gen_dir: str, out_dir: str, opts: Optional[Options] = None, log=lambda m: None) -> dict:
    """Write a promoted copy of gen_dir into out_dir (headers and other files copied unchanged)."""
    opts = opts or Options()
    if os.path.abspath(gen_dir) == os.path.abspath(out_dir):
        raise RegPromoteError("output directory must differ from the lift (the lift is never edited)")
    pure, lvalues = pure_calls(header_texts(gen_dir))
    if opts.mmio_sync_all:
        pure = pure - GUARDED_MMIO
    stats = Stats()
    os.makedirs(out_dir, exist_ok=True)
    for name in sorted(os.listdir(gen_dir)):
        src = os.path.join(gen_dir, name)
        dst = os.path.join(out_dir, name)
        if os.path.isdir(src):
            continue
        if CHUNK_RE.match(name):
            with open(src, "r", encoding="utf-8", errors="replace") as fh:
                text = fh.read()
            new = transform_text(text, pure, lvalues, opts, stats)
            with open(dst + ".tmp", "w", encoding="utf-8") as fh:
                fh.write(new)
            os.replace(dst + ".tmp", dst)
        else:
            shutil.copy2(src, dst)
    d = stats.as_dict()
    log("regpromote: %(promoted)d of %(functions)d functions promoted (GPR %(gpr)d, XMM %(xmm)d, MMX %(mmx)d, x87 %(x87)d), "
        "%(sync_units)d sync statements; MXCSR writes in the lift: %(mxcsr_sites)d" % d)
    for k, v in d["skipped"].items():
        log("  unchanged: %d (%s)" % (v, k))
    return d
