"""Stage 8 of RECOMP_PIPELINE.md (`ngb build` stage apply-annotations): the local hook split of gen/.

The same idea as ngbrecomp's `tools/take_d3d.py` (read at commit 7f884229, nothing copied), run on the player's
machine instead of committing its output:

- hooks.json: each hooked function's lifted body is moved out of its `gen/recomp_NNNN.c` chunk into
  `gen/hooks_orig.c`, renamed `ngb_orig_<VA>`. `gen/hooks_table.c` then defines the original symbol as a wrapper:
  `fallback: true` (the default) calls `int <hook>(void)` and runs the lifted body only when the hook returns 0;
  `fallback: false` calls `void <hook>(void)` and the lifted body is dropped. The wrapper keeps the symbol the
  lifter chose, so direct calls and the dispatch table (`recomp_dispatch.c`) reach the hook unchanged.
- manual_functions.json: hand-written replacements. stage lift already passed them to the toolkit as
  `--manual-functions`, so their bodies should be absent; any body still present is removed (counted, never kept).
- data.json: every entry becomes a row of `ngb_data_table` in `gen/hooks_table.c` (VA and name), so our own code
  (src/) can find a game variable or object by the name the annotation set gives it (`ngb_rt_data_va`), and declines
  its fast path when the name is absent. The VA stays in the local annotation set and the generated file.
- patches.json: op `call-hook-at-entry` inserts a call to `void <hook>(void)` at the top of the lifted body. The
  ops `replace-call` and `skip-function` are not applied yet and stop the stage with a clear message.
- MMIO classification (mmioclassify.py, ADR 0021 PERF-11): device-register accesses with a constant address (and,
  with a site list, every access in the functions that faulted) are rewritten to call the device bus directly.

Everything written here is derived from the game: it stays under the build folder and is never committed.
Re-running is safe: the chunks this stage edited are restored from pristine copies kept in `<state_dir>` first
(unless stage lift has rewritten them since), so the result depends only on the lift output and the annotations.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
from dataclasses import dataclass
from typing import Callable, Dict, List, Optional, Tuple

from . import annotations, mmioclassify

VERSION = 3
CHUNK_RE = re.compile(r"^recomp_\d{4}\.c$")
ORIGINAL_RE = re.compile(r"^ \* Original: 0x([0-9A-Fa-f]{8}) - 0x[0-9A-Fa-f]{8}\b")
SIG_RE = re.compile(r"^void ([A-Za-z_][A-Za-z0-9_]*)\(void\)\s*$")
FAILED_RE = re.compile(r"^/\* FAILED: ([A-Za-z_][A-Za-z0-9_]*) at 0x([0-9A-Fa-f]{8}) \*/$")
ORIG_FILE = "hooks_orig.c"
TABLE_FILE = "hooks_table.c"
MANIFEST = "manifest.json"
SUPPORTED_PATCH_OPS = ("call-hook-at-entry",)


class HookSplitError(RuntimeError):
    pass


@dataclass
class Block:
    """One lifted function inside a chunk: lines [start, end) of the chunk, including its header comment."""
    va: int
    name: str
    file: str
    start: int
    end: int
    open_brace: int     # index of the line holding the opening brace (or the one-line body of a failed stub)
    failed: bool


def _sha(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def _read(path: str) -> str:
    with open(path, "r", encoding="utf-8", newline="") as fh:
        return fh.read()


def _write(path: str, text: str) -> None:
    tmp = path + ".ngb-tmp"
    with open(tmp, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    os.replace(tmp, path)


def chunk_files(gen_dir: str) -> List[str]:
    return sorted(f for f in os.listdir(gen_dir) if CHUNK_RE.match(f))


def parse_chunk(name: str, lines: List[str]) -> List[Block]:
    """Find every lifted function in a chunk written by the toolkit's translate_batch_split.

    A translated function is `/**`, ` * <name>`, ` * Original: 0x<start> - 0x<end> ...`, more comment lines, ` */`,
    `void <name>(void)`, `{`, the body, and a `}` alone in column 0. A failed one is `/* FAILED: <name> at 0x<va> */`
    followed by a one-line definition. Anything that does not fit raises HookSplitError: guessing is worse than
    stopping, because a wrong cut breaks the build far from here.
    """
    blocks: List[Block] = []
    i, n = 0, len(lines)
    while i < n:
        line = lines[i].rstrip("\r\n")
        m = FAILED_RE.match(line)
        if m:
            if i + 1 >= n or not lines[i + 1].startswith("void %s(void)" % m.group(1)):
                raise HookSplitError("%s line %d: a FAILED marker without its one-line definition" % (name, i + 1))
            blocks.append(Block(int(m.group(2), 16), m.group(1), name, i, i + 2, i + 1, True))
            i += 2
            continue
        if line == "/**" and i + 2 < n and ORIGINAL_RE.match(lines[i + 2].rstrip("\r\n")):
            va = int(ORIGINAL_RE.match(lines[i + 2].rstrip("\r\n")).group(1), 16)
            fn = lines[i + 1].rstrip("\r\n")[3:].strip()
            j = i + 3
            while j < n and lines[j].rstrip("\r\n") != " */":
                j += 1
            sig = SIG_RE.match(lines[j + 1].rstrip("\r\n")) if j + 2 < n else None
            if not sig or sig.group(1) != fn or lines[j + 2].rstrip("\r\n") != "{":
                raise HookSplitError("%s line %d: function header at 0x%08X is not followed by `void %s(void)` "
                                     "and `{`; the toolkit's output layout changed" % (name, i + 1, va, fn))
            k = j + 3
            while k < n and lines[k].rstrip("\r\n") != "}":
                k += 1
            if k >= n:
                raise HookSplitError("%s: the function at 0x%08X has no closing `}` in column 0" % (name, va))
            blocks.append(Block(va, fn, name, i, k + 1, j + 2, False))
            i = k + 1
            continue
        i += 1
    return blocks


def _load(ann_dir: Optional[str], name: str) -> List[Dict]:
    if not ann_dir:
        return []
    p = os.path.join(ann_dir, name)
    if not os.path.isfile(p):
        return []
    problems = annotations.check_file(p)
    if problems:
        raise HookSplitError("%d problem(s) in %s, first: %s" % (len(problems), p, problems[0]))
    with open(p, "r", encoding="utf-8") as fh:
        return json.load(fh)


def restore(gen_dir: str, state_dir: str) -> int:
    """Undo an earlier run: put back pristine chunks that still hold what this stage wrote. Returns how many."""
    n = 0
    mp = os.path.join(state_dir, MANIFEST)
    try:
        with open(mp, "r", encoding="utf-8") as fh:
            man = json.load(fh)
    except (OSError, ValueError):
        man = {}
    for chunk, rec in sorted(man.get("chunks", {}).items()):
        if not CHUNK_RE.match(chunk):
            continue
        cur = os.path.join(gen_dir, chunk)
        pristine = os.path.join(state_dir, "pristine", chunk)
        if os.path.isfile(cur) and os.path.isfile(pristine) and _sha(_read(cur)) == rec.get("written_sha256"):
            _write(cur, _read(pristine))
            n += 1
        # otherwise stage lift rewrote the chunk after us: it is already pristine
    shutil.rmtree(os.path.join(state_dir, "pristine"), ignore_errors=True)
    for f in (mp,):
        try:
            os.unlink(f)
        except OSError:
            pass
    return n


def _orig_name(va: int) -> str:
    return "ngb_orig_%08X" % va


ORIG_NAME_RE = re.compile(r"^void ngb_orig_([0-9A-F]{8})\(void\)", re.M)


def va_is_moved(edit: Tuple[int, List[str]]) -> bool:
    """True for the one-line comment that replaces a hooked or hand-written body in its chunk."""
    return len(edit[1]) == 1 and edit[1][0].startswith("/* ") and ("hooked (" in edit[1][0] or
                                                                  "hand-written (" in edit[1][0])


def apply(gen_dir: str, ann_dir: Optional[str], state_dir: str,
          log: Callable[[str], None] = lambda m: None, mmio: Optional[mmioclassify.Options] = None) -> Dict:
    """Run the hook split and the MMIO classification. Returns counts only (no addresses or names), for the build
    log and state.json. mmio=None means mmioclassify.Options() (constant device addresses only)."""
    mmio = mmio if mmio is not None else mmioclassify.Options()
    if mmio.mode not in mmioclassify.MODES:
        raise HookSplitError("unknown MMIO classification mode %r (modes: %s)"
                             % (mmio.mode, ", ".join(mmioclassify.MODES)))
    if not os.path.isdir(gen_dir):
        raise HookSplitError("%s does not exist; run stage lift first" % gen_dir)
    os.makedirs(state_dir, exist_ok=True)
    restored = restore(gen_dir, state_dir)

    hooks = _load(ann_dir, "hooks.json")
    manual = _load(ann_dir, "manual_functions.json")
    patches = _load(ann_dir, "patches.json")
    data = [(int(d["va"], 16), d["name"]) for d in _load(ann_dir, "data.json")]
    names = [n for _, n in data]
    dup = sorted({n for n in names if names.count(n) > 1})
    if dup:
        raise HookSplitError("data.json names %r more than once; keep one entry per name" % dup[0])
    bad_ops = sorted({p["op"] for p in patches if p["op"] not in SUPPORTED_PATCH_OPS})
    if bad_ops:
        raise HookSplitError("patches.json uses op(s) %s, which apply-annotations does not apply yet (supported: "
                             "%s)" % (", ".join(bad_ops), ", ".join(SUPPORTED_PATCH_OPS)))
    hook_by_va: Dict[int, Dict] = {}
    for h in hooks:
        va = int(h["va"], 16)
        if va in hook_by_va:
            raise HookSplitError("hooks.json hooks 0x%08X twice; keep one entry per address" % va)
        hook_by_va[va] = h
    manual_vas = {int(m["va"], 16) for m in manual}
    clash = sorted(set(hook_by_va) & manual_vas)
    if clash:
        raise HookSplitError("%d address(es) are both hooked (hooks.json) and hand-written "
                             "(manual_functions.json), first 0x%08X; keep one" % (len(clash), clash[0]))
    entry_hooks: Dict[int, List[str]] = {}
    for p in patches:
        entry_hooks.setdefault(int(p["va"], 16), []).append(p["hook"])
    clash = sorted(set(entry_hooks) & manual_vas)
    if clash:
        raise HookSplitError("patches.json patches 0x%08X, which manual_functions.json replaces by hand-written "
                             "code; patch the hand-written code instead" % clash[0])

    chunks = chunk_files(gen_dir)
    if not chunks:
        raise HookSplitError("no recomp_NNNN.c chunks in %s; run stage lift again" % gen_dir)
    texts: Dict[str, List[str]] = {}
    index: Dict[int, Block] = {}
    failed = 0
    for c in chunks:
        lines = _read(os.path.join(gen_dir, c)).splitlines(keepends=True)
        texts[c] = lines
        for b in parse_chunk(c, lines):
            if b.va in index:
                raise HookSplitError("0x%08X is defined twice (%s and %s); run stage lift again"
                                     % (b.va, index[b.va].file, c))
            index[b.va] = b
            failed += b.failed

    missing = sorted(v for v in list(hook_by_va) + list(entry_hooks) if v not in index)
    if missing:
        raise HookSplitError("%d annotated address(es) have no lifted function in gen/, first 0x%08X: the "
                             "annotation set does not match this lift (wrong region, or discover missed it; add "
                             "it to functions.json)" % (len(missing), missing[0]))
    stale = sorted(v for v in mmio.site_vas if v not in index)
    if stale:
        raise HookSplitError("%d function(s) in the MMIO fault-site list (NGB_MMIO_SITES) have no lifted function in "
                             "gen/, first 0x%08X: the list was made from another lift; make it again from a run of "
                             "this one" % (len(stale), stale[0]))

    # Per chunk: replacement text for blocks, keyed by start line.
    edits: Dict[str, Dict[int, Tuple[int, List[str]]]] = {}
    orig_bodies: List[str] = []
    table: List[Tuple[int, str, str, str, bool]] = []
    counts = {"patched_entries": 0, "manual_removed": 0, "hooks": 0, "hooks_fallback": 0, "hooks_dropped": 0}

    for va in sorted(set(entry_hooks) | set(hook_by_va) | (manual_vas & set(index))):
        b = index[va]
        body = texts[b.file][b.start:b.end]
        if va in manual_vas:
            edits.setdefault(b.file, {})[b.start] = (b.end, [
                "/* %s: hand-written (manual_functions.json); lifted body removed by ngb apply-annotations */\n"
                % b.name])
            counts["manual_removed"] += 1
            continue
        if va in entry_hooks:
            if b.failed:
                raise HookSplitError("patches.json patches 0x%08X, whose translation failed; fix the lift first" % va)
            off = b.open_brace - b.start + 1
            calls = ["    %s();  /* patches.json call-hook-at-entry */\n" % h for h in entry_hooks[va]]
            protos = ["void %s(void);\n" % h for h in entry_hooks[va]]
            body = protos + body[:off] + calls + body[off:]
            counts["patched_entries"] += len(entry_hooks[va])
        if va in hook_by_va:
            h = hook_by_va[va]
            fallback = h.get("fallback", True)
            sig_old = "void %s(void)" % b.name
            renamed, done = [], False
            for ln in body:
                if not done and ln.startswith(sig_old):
                    ln = "void %s(void)" % _orig_name(va) + ln[len(sig_old):]
                    done = True
                renamed.append(ln)
            if not done:
                # Leaving the body under its old name would define the symbol twice (here and in the wrapper).
                raise HookSplitError("could not find `%s` in the lifted body of 0x%08X to rename it; the toolkit's "
                                     "output layout changed" % (sig_old, va))
            if fallback:
                orig_bodies.append("".join(renamed))
                counts["hooks_fallback"] += 1
            else:
                counts["hooks_dropped"] += 1
            table.append((va, b.name, h["symbol"], h["hook"], fallback))
            counts["hooks"] += 1
            edits.setdefault(b.file, {})[b.start] = (b.end, [
                "/* %s: hooked (%s); wrapper in %s, lifted body in %s */\n"
                % (b.name, h["hook"], TABLE_FILE, ORIG_FILE if fallback else "nothing (fallback: false)")])
        else:
            edits.setdefault(b.file, {})[b.start] = (b.end, body)

    # MMIO classification of every lifted body (hooked bodies were renamed above; their VA is still the block's).
    mc = mmioclassify.Counts()
    if mmio.active():
        for c in chunks:
            for b in parse_chunk(c, texts[c]):
                if b.failed:
                    continue
                cur = edits.get(c, {}).get(b.start)
                if cur is not None and va_is_moved(cur):
                    continue  # body moved to hooks_orig.c (rewritten below) or dropped
                body = cur[1] if cur is not None else texts[c][b.start:b.end]
                new = mmioclassify.rewrite_function("".join(body), b.va, mmio, mc)
                if cur is not None or new != "".join(body):
                    edits.setdefault(c, {})[b.start] = (b.end, [new])
        orig_bodies = [mmioclassify.rewrite_function(t, int(m.group(1), 16) if m else None, mmio, mc)
                       for t, m in ((t, ORIG_NAME_RE.search(t)) for t in orig_bodies)]
    if mc.direct or mc.guarded or mc.blocks:
        try:  # the accessors stand in for the generated header's macros: refuse a header of another shape
            mmioclassify.check_types_header(gen_dir)
        except ValueError as e:
            raise HookSplitError(str(e))
    counts.update(mmio_direct=mc.direct, mmio_guarded=mc.guarded, mmio_skipped=mc.skipped, mmio_blocks=mc.blocks, mmio_stack=mc.stack,
                  mmio_site_functions=mc.functions, mmio_site_list=len(mmio.site_vas))

    # Pristine copies and the manifest go first, so an interrupted run can always be undone.
    pristine_dir = os.path.join(state_dir, "pristine")
    os.makedirs(pristine_dir, exist_ok=True)
    new_texts: Dict[str, str] = {}
    for c, ed in edits.items():
        lines, out, i = texts[c], [], 0
        while i < len(lines):
            if i in ed:
                end, repl = ed[i]
                out.extend(repl)
                i = end
            else:
                out.append(lines[i])
                i += 1
        new_texts[c] = "".join(out)
        _write(os.path.join(pristine_dir, c), "".join(lines))
    with open(os.path.join(state_dir, MANIFEST), "w", encoding="utf-8") as fh:
        json.dump({"version": VERSION, "chunks": {c: {"written_sha256": _sha(t)} for c, t in new_texts.items()}},
                  fh, indent=1, sort_keys=True)
    for c, t in new_texts.items():
        _write(os.path.join(gen_dir, c), t)

    _write(os.path.join(gen_dir, ORIG_FILE), _orig_file(orig_bodies))
    _write(os.path.join(gen_dir, TABLE_FILE), _table_file(table, data))
    counts.update(data=len(data))
    counts.update(chunks=len(chunks), functions=len(index), failed_stubs=failed, chunks_modified=len(new_texts),
                  restored=restored, manual_listed=len(manual_vas),
                  manual_absent=len(manual_vas - set(index)))
    return counts


_BANNER = ("/* Generated on this machine by `ngb build` stage apply-annotations from the player's own lift.\n"
           " * Derived from the game: never commit, paste or share this file. */\n")


def _orig_file(bodies: List[str]) -> str:
    out = [_BANNER, "/* Lifted bodies of hooked functions, renamed ngb_orig_<VA>; hooks_table.c calls them when a\n"
                    " * hook declines the call. */\n",
           "#define RECOMP_GENERATED_CODE\n", '#include "recomp_funcs.h"\n', "#include <math.h>\n", "\n"]
    for b in bodies:
        out.append(b if b.endswith("\n") else b + "\n")
        out.append("\n")
    return "".join(out)


def _table_file(table: List[Tuple[int, str, str, str, bool]], data: List[Tuple[int, str]] = ()) -> str:
    out = [_BANNER, "/* hooks.json wrappers: each keeps the lifted symbol so direct calls and recomp_dispatch.c reach "
                    "the hook. */\n",
           "#define RECOMP_GENERATED_CODE\n", '#include "recomp_funcs.h"\n', "#include <stdint.h>\n", "\n",
           "typedef struct { uint32_t va; const char *symbol; void (*fn)(void); } ngb_hook_entry;\n", "\n"]
    for va, name, symbol, hook, fallback in table:
        if fallback:
            out.append("int %s(void);\nvoid %s(void);\n" % (hook, _orig_name(va)))
            out.append("void %s(void)  /* %s */\n{\n    if (!%s())\n        %s();\n}\n\n"
                       % (name, symbol, hook, _orig_name(va)))
        else:
            out.append("void %s(void);\n" % hook)
            out.append("void %s(void)  /* %s, no fallback */\n{\n    %s();\n}\n\n" % (name, symbol, hook))
    out.append("const ngb_hook_entry ngb_hook_table[] = {\n")
    for va, name, symbol, _, _ in table:
        out.append('    { 0x%08Xu, "%s", %s },\n' % (va, symbol, name))
    out.append("    { 0u, 0, 0 }\n};\nconst unsigned ngb_hook_count = %du;\n" % len(table))
    # data.json: names our code looks up at run time (ngb_rt_data_va); the runtime has an empty weak default.
    out.append("\ntypedef struct { uint32_t va; const char *name; } ngb_data_entry;\n"
               "const ngb_data_entry ngb_data_table[] = {\n")
    for va, name in sorted(data, key=lambda d: d[1]):
        out.append('    { 0x%08Xu, "%s" },\n' % (va, name))
    out.append("    { 0u, 0 }\n};\nconst unsigned ngb_data_count = %du;\n" % len(data))
    return "".join(out)
