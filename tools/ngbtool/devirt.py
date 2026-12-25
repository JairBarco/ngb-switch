"""Devirtualised indirect calls: a post-lift C-to-C pass over gen/ (ADR 0030 item d).

The lift reaches every indirect call through the toolkit's generic dispatch: `RECOMP_ICALL_SAFE_AT(target, esp0,
site)` for a `call` through a register or memory, `RECOMP_ITAIL(target)` for an indirect tail jump. Both look the
target up at run time (the hook table, a 64 KiB cache, a binary search over every translated function, the kernel
tier: rt_gen_bridge.c). This pass gives each site a guarded direct form from a target set recorded on the player's
own run (`ngb icall-sites`, NGB_ICALL_SITES_OUT in the runtime):

    NGB_ICALL_SITE(site, 0u, t); NGB_DV_ARM(t, 0xAu, sub_A) NGB_DV_ARM(t, 0xBu, sub_B) RECOMP_ICALL_SAFE_AT(...);
    g_seh_ebp = ebp; { uint32_t _dv_t = (uint32_t)(x); NGB_ICALL_SITE(fn, k, _dv_t); NGB_DV_TARM(_dv_t, 0xAu, sub_A)
        NGB_DV_ITAIL(_dv_t); } return;

(the macros are in src/recomp_rt/ngb_gen_prelude.h). An arm compares the target with a recorded translated function
and calls it directly, so the compiler can inline it under LTO and a tail arm becomes a direct jump (the lifter's
`return;` follows the call); everything else, recorded or not, takes the unchanged generic path. Correctness never
depends on the recording: an arm fires only on equality with the guest address that the generic lookup maps to the
same symbol (recomp_dispatch.c; the hook table keeps the lifted symbol, hooksplit.py). Targets are armed only when
they are translated functions that were inside the code range every time they were seen; kernel thunks
(0xFE000000 and up) and unknown addresses stay generic.

Policy: a site gets arms when its recorded set has at most `max_arity` (default 4) distinct targets; they are tested
hottest first. With `poly_top` (NGB_DEVIRT_POLY=top) a site with more targets gets arms for its hottest `max_arity`
translated targets when they carry at least half of its recorded calls. Other polymorphic sites, sites never reached in the recording and sites whose targets are all
kernel thunks stay generic. Every site, armed or not, carries NGB_ICALL_SITE, so a build of this stage's output
records (`ngb icall-sites`) without the target set: the first run records, the second devirtualises.

Site keys: `site` is the guest address of the call instruction (tag 0) for RECOMP_ICALL_SAFE_AT; an indirect tail
jump has no address in the lift, so it is keyed by its function's guest address and its ordinal in that function
(tag 1, 2, ...). Both are stable for one lift.

The pass edits only whole recognised statements on their own line and keeps each site on one line, so register
promotion (regpromote.py, which runs after it) sees the same single sync statement it saw before. It is idempotent:
a line that already carries NGB_ICALL_SITE is left alone, and the output is a fresh directory derived from the
input only (with the same target set, the same bytes). Nothing here edits the lift in place (RECOMP-3); the output
is game-derived and stays under the build folder (the `ngb build` stage `devirtualise` is the only entry point).
"""
from __future__ import annotations

import os
import re
import shutil
from dataclasses import dataclass, field
from typing import Callable, Dict, Iterable, List, Optional, Tuple

VERSION = 1
HEADER = "# ngb-icall-sites 1"
MAX_ARITY = 4
KERNEL_BASE = 0xFE000000

CHUNK_RE = re.compile(r"^(recomp_\d{4}|hooks_orig)\.c$")
SIG_RE = re.compile(r"^(?:static\s+)?void\s+(?:sub|ngb_orig)_([0-9A-Fa-f]{8})\s*\(\s*void\s*\)\s*(?:\{.*)?$")
DISPATCH_RE = re.compile(r"\{\s*0x([0-9A-Fa-f]+)u?\s*,\s*\(recomp_func_t\)\s*([A-Za-z_]\w*)\s*\}")
HOOK_RE = re.compile(r"\{\s*0x([0-9A-Fa-f]+)u?\s*,\s*\"[^\"]*\"\s*,\s*([A-Za-z_]\w*)\s*\}")
SAFE_AT_RE = re.compile(r"RECOMP_ICALL_SAFE_AT\(\s*([A-Za-z_]\w*)\s*,\s*([^,()\s](?:[^,()]*[^,()\s])?)\s*,\s*0x([0-9A-Fa-f]+)u?\s*\);")
ITAIL_RE = re.compile(r"RECOMP_ITAIL\(")
IDENT_RE = re.compile(r"^[A-Za-z_]\w*$")


class DevirtError(RuntimeError):
    pass


# ---- the recorded target sets ----------------------------------------------------------------------------------

@dataclass
class Target:
    count: int = 0
    code: bool = True   # inside the code range every time it was seen


SiteKey = Tuple[int, int]               # (site or function VA, tag)
Sites = Dict[SiteKey, Dict[int, Target]]


def parse_sites(text: str) -> Sites:
    """Read a `# ngb-icall-sites 1` table (rt_runtime.cpp): `site tag target count flags` rows, hex addresses.
    Several tables may be concatenated (counts add, the code flag must hold in all)."""
    lines = text.splitlines()
    if not lines or lines[0].strip() != HEADER:
        raise DevirtError("not an indirect-call target-set file (first line must be %r)" % HEADER)
    out: Sites = {}
    for n, line in enumerate(lines[1:], 2):
        s = line.split("#", 1)[0].strip()
        if not s:
            continue
        parts = s.split()
        if len(parts) != 5:
            raise DevirtError("line %d: expected 'site tag target count flags', got %r" % (n, line))
        try:
            site, tag, tgt = int(parts[0], 16), int(parts[1]), int(parts[2], 16)
            count, flags = int(parts[3]), int(parts[4])
        except ValueError:
            raise DevirtError("line %d: not numbers: %r" % (n, line))
        t = out.setdefault((site, tag), {}).setdefault(tgt, Target(0, True))
        t.count += count
        t.code = t.code and bool(flags & 1)
    return out


def format_sites(sites: Sites) -> str:
    rows = [HEADER, "# Recorded by the ngb-switch runtime from your own run; names game code addresses. Local only: "
            "never commit or share.", "# site tag target count flags"]
    for (site, tag) in sorted(sites):
        for tgt in sorted(sites[(site, tag)]):
            t = sites[(site, tag)][tgt]
            rows.append("%08x %d %08x %d %d" % (site, tag, tgt, t.count, 1 if t.code else 0))
    return "\n".join(rows) + "\n"


def merge_sites(a: Sites, b: Sites) -> Sites:
    out: Sites = {}
    for src in (a, b):
        for key, targets in src.items():
            d = out.setdefault(key, {})
            for tgt, t in targets.items():
                m = d.setdefault(tgt, Target(0, True))
                m.count += t.count
                m.code = m.code and t.code
    return out


@dataclass
class Summary:
    sites: int = 0
    calls: int = 0
    mono_sites: int = 0
    mono_calls: int = 0
    low_arity_sites: int = 0    # 2..max_arity targets
    low_arity_calls: int = 0
    poly_sites: int = 0         # more than max_arity
    poly_calls: int = 0
    kernel_calls: int = 0       # calls whose target is a kernel thunk


def summarise(sites: Sites, max_arity: int = MAX_ARITY) -> Summary:
    s = Summary()
    for targets in sites.values():
        n = sum(t.count for t in targets.values())
        s.sites += 1
        s.calls += n
        s.kernel_calls += sum(t.count for v, t in targets.items() if v >= KERNEL_BASE)
        if len(targets) == 1:
            s.mono_sites += 1
            s.mono_calls += n
        elif len(targets) <= max_arity:
            s.low_arity_sites += 1
            s.low_arity_calls += n
        else:
            s.poly_sites += 1
            s.poly_calls += n
    return s


# ---- the lift's symbol map ---------------------------------------------------------------------------------------

def symbol_map(gen: str) -> Dict[int, str]:
    """Guest address -> the symbol the generic lookup returns: recomp_dispatch.c, overridden by gen/hooks_table.c
    (whose entries keep the lifted symbol; read anyway, so a hook under another name is never bypassed)."""
    out: Dict[int, str] = {}
    path = os.path.join(gen, "recomp_dispatch.c")
    if os.path.isfile(path):  # without it no target can be armed (every site keeps the generic path)
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            for m in DISPATCH_RE.finditer(fh.read()):
                out[int(m.group(1), 16)] = m.group(2)
    hooks = os.path.join(gen, "hooks_table.c")
    if os.path.isfile(hooks):
        with open(hooks, "r", encoding="utf-8", errors="replace") as fh:
            for m in HOOK_RE.finditer(fh.read()):
                va = int(m.group(1), 16)
                if va:
                    out[va] = m.group(2)
    return out


# ---- the rewrite -------------------------------------------------------------------------------------------------

@dataclass
class Options:
    max_arity: int = MAX_ARITY
    # Polymorphic sites (more than max_arity targets): arm their hottest max_arity translated targets when those
    # carry at least poly_min_share of the site's recorded calls (NGB_DEVIRT_POLY=top); off keeps them generic.
    poly_top: bool = False
    poly_min_share: float = 0.5


@dataclass
class Stats:
    call_sites: int = 0          # RECOMP_ICALL_SAFE_AT sites in the lift
    tail_sites: int = 0          # RECOMP_ITAIL sites
    call_sites_armed: int = 0
    tail_sites_armed: int = 0
    arms: int = 0
    unseen: int = 0              # sites with no recorded target
    poly: int = 0                # more than max_arity recorded targets, left generic
    poly_armed: int = 0          # more than max_arity, hottest targets armed (poly_top)
    no_translated: int = 0       # every recorded target is a kernel thunk, outside code, or not in the dispatch table
    recorded_calls: int = 0      # calls in the recording on sites of this lift
    armed_calls: int = 0         # of those, calls whose target got an arm (static coverage estimate)
    already: int = 0             # lines that already carried NGB_ICALL_SITE (idempotence)
    files_changed: int = 0
    unmatched_sites: int = 0     # recorded sites not found in this lift (a stale table)

    def as_dict(self) -> Dict:
        return dict(self.__dict__)


def _arms(sites: Sites, key: SiteKey, syms: Dict[int, str], opts: Options, st: Stats) -> List[Tuple[int, str]]:
    targets = sites.get(key)
    if not targets:
        st.unseen += 1
        return []
    n = sum(t.count for t in targets.values())
    st.recorded_calls += n
    arms = [(va, syms[va]) for va, t in sorted(targets.items(), key=lambda kv: (-kv[1].count, kv[0]))
            if va < KERNEL_BASE and t.code and va in syms]
    if len(targets) > opts.max_arity:
        arms = arms[:opts.max_arity]
        if not opts.poly_top or sum(targets[va].count for va, _ in arms) < opts.poly_min_share * n:
            st.poly += 1
            return []
        st.poly_armed += 1
    if not arms:
        st.no_translated += 1
        return []
    st.armed_calls += sum(targets[va].count for va, _ in arms)
    st.arms += len(arms)
    return arms


def _balanced(text: str, start: int) -> int:
    """Index just past the parenthesis that closes the one at text[start - 1]."""
    depth = 1
    i = start
    while i < len(text):
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return -1


def rewrite_lines(lines: List[str], sites: Sites, syms: Dict[int, str], opts: Options, st: Stats,
                  seen: Optional[set] = None) -> List[str]:
    """Rewrite one chunk's lines (without trailing newlines)."""
    out: List[str] = []
    fn_va: Optional[int] = None
    tail_k = 0
    for line in lines:
        m = SIG_RE.match(line)
        if m:
            fn_va, tail_k = int(m.group(1), 16), 0
        if "NGB_ICALL_SITE(" in line:
            st.already += 1
            if "NGB_DV_ITAIL(" in line:
                tail_k += 1
            out.append(line)
            continue
        sm = SAFE_AT_RE.search(line)
        if sm and line.count("RECOMP_ICALL_SAFE_AT(") == 1:
            st.call_sites += 1
            t, site = sm.group(1), int(sm.group(3), 16)
            key = (site, 0)
            if seen is not None:
                seen.add(key)
            arms = _arms(sites, key, syms, opts, st)
            if arms:
                st.call_sites_armed += 1
            pre = "NGB_ICALL_SITE(0x%08Xu, 0u, %s); " % (site, t)
            pre += "".join("NGB_DV_ARM(%s, 0x%08Xu, %s) " % (t, va, sym) for va, sym in arms)
            line = line[:sm.start()] + pre + line[sm.start():]
            out.append(line)
            continue
        tm = ITAIL_RE.search(line)
        if tm and line.count("RECOMP_ITAIL(") == 1 and fn_va is not None:
            end = _balanced(line, tm.end())
            if end < 0 or not line[end:].lstrip().startswith(";"):
                out.append(line)
                continue
            semi = line.index(";", end) + 1
            st.tail_sites += 1
            tail_k += 1
            expr = line[tm.end():end - 1].strip()
            key = (fn_va, tail_k)
            if seen is not None:
                seen.add(key)
            arms = _arms(sites, key, syms, opts, st)
            if arms:
                st.tail_sites_armed += 1
            if IDENT_RE.match(expr):
                t, decl = expr, ""
            else:
                t, decl = "_dv_t", "uint32_t _dv_t = (uint32_t)(%s); " % expr
            body = "{ %sNGB_ICALL_SITE(0x%08Xu, %du, %s); " % (decl, fn_va, tail_k, t)
            body += "".join("NGB_DV_TARM(%s, 0x%08Xu, %s) " % (t, va, sym) for va, sym in arms)
            body += "NGB_DV_ITAIL(%s); }" % t
            line = line[:tm.start()] + body + line[semi:]
            out.append(line)
            continue
        out.append(line)
    return out


def apply(gen: str, out: str, sites: Optional[Sites], opts: Optional[Options] = None,
          log: Callable[[str], None] = lambda m: None) -> Dict:
    """Write the devirtualised copy of `gen` into `out` (a fresh directory). Returns the stats as a dict."""
    opts = opts or Options()
    sites = sites or {}
    if os.path.realpath(gen) == os.path.realpath(out):
        raise DevirtError("the devirtualise output must not be the lift itself (%s)" % gen)
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(out)
    syms = symbol_map(gen)
    st = Stats()
    seen: set = set()
    for name in sorted(os.listdir(gen)):
        src = os.path.join(gen, name)
        dst = os.path.join(out, name)
        if os.path.isdir(src):
            continue
        if not CHUNK_RE.match(name):
            shutil.copy2(src, dst)
            continue
        with open(src, "r", encoding="utf-8", errors="surrogateescape", newline="") as fh:
            text = fh.read()
        nl = "\r\n" if "\r\n" in text else "\n"
        lines = text.split(nl)
        new = rewrite_lines(lines, sites, syms, opts, st, seen)
        if new != lines:
            st.files_changed += 1
        with open(dst, "w", encoding="utf-8", errors="surrogateescape", newline="") as fh:
            fh.write(nl.join(new))
        shutil.copystat(src, dst)
        os.utime(dst, None)
    st.unmatched_sites = len([k for k in sites if k not in seen])
    d = st.as_dict()
    total = st.call_sites + st.tail_sites
    log("devirtualise: %d indirect-call and %d indirect tail-jump sites; %d + %d armed with %d direct arm(s) "
        "(at most %d targets per site, %d polymorphic sites armed); %d unseen in the recording, %d with more targets, %d with no translated "
        "target; %s of recorded calls covered by arms; %d recorded sites not in this lift"
        % (st.call_sites, st.tail_sites, st.call_sites_armed, st.tail_sites_armed, st.arms, opts.max_arity,
           st.poly_armed,
           st.unseen, st.poly, st.no_translated,
           ("%.1f %%" % (100.0 * st.armed_calls / st.recorded_calls)) if st.recorded_calls else "n/a",
           st.unmatched_sites))
    d["sites"] = total
    return d


def load_sites(path: str) -> Sites:
    with open(path, "r", encoding="utf-8") as fh:
        return parse_sites(fh.read())
