"""Validators for the per-game annotation files (RECOMP_PIPELINE.md section 3) and `lint-annotations`.

An annotation set lives in `annotations/<region>-<version>/` and records facts *about* addresses: where a function
starts, what we call it, which ones we hook. It must never carry the game's bytes. The validators enforce that by
construction:
- every file has a closed schema: unknown keys are errors, so nothing can ride along in an extra field;
- addresses are "0x" hex strings of at most 8 digits; sizes and counts are bounded integers;
- free text is short, single-line, and may not look like encoded bytes (long hex or base64 runs);
- a function list dense enough to look like a per-instruction listing is rejected (a disassembly in disguise).
Lint needs no disc, no network and no toolchain, so CI can run it on every pull request.
"""
from __future__ import annotations

import json
import os
import re
from dataclasses import dataclass
from typing import Any, Callable, Dict, List, Optional, Tuple

from . import paths

VA_RE = re.compile(r"^0x[0-9A-Fa-f]{1,8}$")
IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_@?$]{0,127}$")
SET_NAME_RE = re.compile(r"^[a-z0-9]+(-[a-z0-9]+)*$")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
REPLACED_BY_RE = re.compile(r"^src/[A-Za-z0-9_./-]+\.(c|cc|cpp|h|hpp):[A-Za-z_][A-Za-z0-9_]*$")
HEXRUN_RE = re.compile(r"(?:[0-9A-Fa-f]{2}[\s,:]?){16,}")
B64RUN_RE = re.compile(r"[A-Za-z0-9+/]{48,}={0,2}")
MAX_TEXT = 300
MAX_SIZE = 16 << 20
MAX_ENTRIES = 200000
DENSE_MIN_ENTRIES = 32
DENSE_GAP = 4            # bytes; a function list where most neighbours are closer than this is instruction-level

SOURCES = ("feedback", "manual", "static-analysis", "xbsymboldatabase", "toolkit")
CALLING_CONVENTIONS = ("cdecl", "stdcall", "fastcall", "thiscall", "custom")
DATA_TYPES = ("u8", "u16", "u32", "s8", "s16", "s32", "f32", "f64", "ptr", "struct", "array")
PATCH_OPS = ("call-hook-at-entry", "replace-call", "skip-function")
REGIONS = ("NTSC-U", "PAL", "NTSC-J")

FILES = ("target.json", "functions.json", "icall_targets.json", "manual_functions.json", "hooks.json",
         "patches.json", "data.json")


@dataclass
class Problem:
    file: str
    where: str
    message: str

    def __str__(self):
        return "%s: %s: %s" % (self.file, self.where, self.message)


class _Ctx:
    def __init__(self, file: str):
        self.file = file
        self.problems: List[Problem] = []

    def err(self, where: str, msg: str):
        self.problems.append(Problem(self.file, where, msg))


def _va(ctx, where, v) -> Optional[int]:
    if not isinstance(v, str) or not VA_RE.match(v):
        ctx.err(where, "address must be a hex string like \"0x00011000\" (at most 8 digits), got %r" % (v,))
        return None
    return int(v, 16)


def _text(ctx, where, v, required=False):
    if v is None:
        if required:
            ctx.err(where, "is required")
        return
    if not isinstance(v, str):
        ctx.err(where, "must be a string")
        return
    if len(v) > MAX_TEXT or "\n" in v or "\r" in v:
        ctx.err(where, "free text must be one line of at most %d characters" % MAX_TEXT)
    if HEXRUN_RE.search(v) or B64RUN_RE.search(v):
        ctx.err(where, "looks like encoded bytes (a long hex or base64 run); annotations hold facts about "
                       "addresses, never the game's bytes")


def _ident(ctx, where, v, required=False):
    if v is None:
        if required:
            ctx.err(where, "is required")
        return
    if not isinstance(v, str) or not IDENT_RE.match(v):
        ctx.err(where, "must be a C-style identifier, got %r" % (v,))


def _int(ctx, where, v, lo, hi, required=False):
    if v is None:
        if required:
            ctx.err(where, "is required")
        return
    if isinstance(v, bool) or not isinstance(v, int) or not lo <= v <= hi:
        ctx.err(where, "must be an integer in [%d, %d], got %r" % (lo, hi, v))


def _enum(ctx, where, v, allowed, required=False):
    if v is None:
        if required:
            ctx.err(where, "is required")
        return
    if v not in allowed:
        ctx.err(where, "must be one of %s, got %r" % (", ".join(allowed), v))


def _keys(ctx, where, obj, required, optional) -> bool:
    if not isinstance(obj, dict):
        ctx.err(where, "must be an object")
        return False
    for k in obj:
        if k not in required and k not in optional:
            ctx.err(where, "unknown key %r (allowed: %s)" % (k, ", ".join(list(required) + list(optional))))
    for k in required:
        if k not in obj:
            ctx.err(where, "missing key %r" % k)
    return True


def _list(ctx, doc) -> List[Any]:
    if not isinstance(doc, list):
        ctx.err("top level", "must be a JSON array")
        return []
    if len(doc) > MAX_ENTRIES:
        ctx.err("top level", "more than %d entries" % MAX_ENTRIES)
        return []
    return doc


def _dupes(ctx, vas: List[Tuple[int, str]], what="address"):
    seen: Dict[int, str] = {}
    for va, where in vas:
        if va in seen:
            ctx.err(where, "duplicate %s 0x%08X (first at %s)" % (what, va, seen[va]))
        else:
            seen[va] = where


def _density(ctx, vas: List[int]):
    if len(vas) < DENSE_MIN_ENTRIES:
        return
    s = sorted(set(vas))
    gaps = [b - a for a, b in zip(s, s[1:])]
    close = sum(g < DENSE_GAP for g in gaps)
    if close * 2 > len(gaps):
        ctx.err("top level", "%d of %d neighbouring addresses are under %d bytes apart: this reads like a "
                             "per-instruction listing, which is a disassembly and must not be published"
                % (close, len(gaps), DENSE_GAP))


def check_target(ctx, doc):
    if not _keys(ctx, "top level", doc, ("region", "version", "sha256_row"), ("title_id", "note")):
        return
    _enum(ctx, "region", doc.get("region"), REGIONS)
    if not isinstance(doc.get("version"), str) or not doc.get("version"):
        ctx.err("version", "must be a non-empty string")
    row = doc.get("sha256_row")
    if row is not None and not (isinstance(row, str) and (SHA_RE.match(row) or row == "TODO")):
        ctx.err("sha256_row", "must be the 64-hex SHA-256 of the known-hashes row, or \"TODO\"")
    tid = doc.get("title_id")
    if tid is not None and not (isinstance(tid, str) and re.match(r"^[0-9A-F]{8}$", tid)):
        ctx.err("title_id", "must be 8 upper-case hex digits")
    _text(ctx, "note", doc.get("note"))


def check_functions(ctx, doc):
    vas = []
    for i, e in enumerate(_list(ctx, doc)):
        w = "[%d]" % i
        if not _keys(ctx, w, e, ("va", "source"), ("size", "name", "cc", "params", "note")):
            continue
        va = _va(ctx, w + ".va", e.get("va"))
        if va is not None:
            vas.append((va, w))
        _int(ctx, w + ".size", e.get("size"), 1, MAX_SIZE)
        _ident(ctx, w + ".name", e.get("name"))
        _enum(ctx, w + ".cc", e.get("cc"), CALLING_CONVENTIONS)
        _int(ctx, w + ".params", e.get("params"), 0, 64)
        _enum(ctx, w + ".source", e.get("source"), SOURCES, required=True)
        _text(ctx, w + ".note", e.get("note"))
    _dupes(ctx, vas)
    _density(ctx, [v for v, _ in vas])


def check_icall_targets(ctx, doc):
    vas = []
    for i, e in enumerate(_list(ctx, doc)):
        w = "[%d]" % i
        if not _keys(ctx, w, e, ("start", "source"), ("flags", "seen", "note")):
            continue
        va = _va(ctx, w + ".start", e.get("start"))
        if va is not None:
            vas.append((va, w))
        _int(ctx, w + ".flags", e.get("flags"), 0, 0xFFFFFFFF)
        _int(ctx, w + ".seen", e.get("seen"), 0, 1 << 40)
        _enum(ctx, w + ".source", e.get("source"), SOURCES, required=True)
        _text(ctx, w + ".note", e.get("note"))
    _dupes(ctx, vas)
    _density(ctx, [v for v, _ in vas])


def check_manual_functions(ctx, doc):
    vas = []
    for i, e in enumerate(_list(ctx, doc)):
        w = "[%d]" % i
        if not _keys(ctx, w, e, ("va", "replaced_by", "reason"), ()):
            continue
        va = _va(ctx, w + ".va", e.get("va"))
        if va is not None:
            vas.append((va, w))
        rb = e.get("replaced_by")
        if not isinstance(rb, str) or not REPLACED_BY_RE.match(rb):
            ctx.err(w + ".replaced_by", "must look like \"src/<path>.c:<symbol>\", got %r" % (rb,))
        _text(ctx, w + ".reason", e.get("reason"), required=True)
    _dupes(ctx, vas)


def check_hooks(ctx, doc):
    vas = []
    for i, e in enumerate(_list(ctx, doc)):
        w = "[%d]" % i
        if not _keys(ctx, w, e, ("va", "symbol", "hook"), ("fallback", "note")):
            continue
        va = _va(ctx, w + ".va", e.get("va"))
        if va is not None:
            vas.append((va, w))
        _ident(ctx, w + ".symbol", e.get("symbol"), required=True)
        _ident(ctx, w + ".hook", e.get("hook"), required=True)
        if "fallback" in e and not isinstance(e["fallback"], bool):
            ctx.err(w + ".fallback", "must be true or false")
        _text(ctx, w + ".note", e.get("note"))
    _dupes(ctx, vas, "hooked address")


def check_patches(ctx, doc):
    for i, e in enumerate(_list(ctx, doc)):
        w = "[%d]" % i
        if not _keys(ctx, w, e, ("va", "op"), ("target", "hook", "note")):
            continue
        _va(ctx, w + ".va", e.get("va"))
        op = e.get("op")
        _enum(ctx, w + ".op", op, PATCH_OPS, required=True)
        if op == "replace-call":
            _va(ctx, w + ".target", e.get("target"))
        elif "target" in e:
            ctx.err(w + ".target", "only used by op \"replace-call\"")
        if op in ("call-hook-at-entry", "replace-call"):
            _ident(ctx, w + ".hook", e.get("hook"), required=True)
        _text(ctx, w + ".note", e.get("note"))


def check_data(ctx, doc):
    vas = []
    for i, e in enumerate(_list(ctx, doc)):
        w = "[%d]" % i
        if not _keys(ctx, w, e, ("va", "type", "name"), ("count", "note")):
            continue
        va = _va(ctx, w + ".va", e.get("va"))
        if va is not None:
            vas.append((va, w))
        _enum(ctx, w + ".type", e.get("type"), DATA_TYPES, required=True)
        _ident(ctx, w + ".name", e.get("name"), required=True)
        _int(ctx, w + ".count", e.get("count"), 1, 1 << 20)
        _text(ctx, w + ".note", e.get("note"))
    _dupes(ctx, vas)


CHECKERS: Dict[str, Callable] = {
    "target.json": check_target, "functions.json": check_functions, "icall_targets.json": check_icall_targets,
    "manual_functions.json": check_manual_functions, "hooks.json": check_hooks, "patches.json": check_patches,
    "data.json": check_data,
}


def check_document(name: str, doc: Any, label: Optional[str] = None) -> List[Problem]:
    ctx = _Ctx(label or name)
    CHECKERS[name](ctx, doc)
    return ctx.problems


def check_file(path: str) -> List[Problem]:
    name = os.path.basename(path)
    if name not in CHECKERS:
        return [Problem(path, "file", "unexpected file in an annotation set (allowed: %s)" % ", ".join(FILES))]
    try:
        with open(path, "rb") as fh:
            raw = fh.read()
    except OSError as e:
        return [Problem(path, "file", str(e))]
    if len(raw) > 32 << 20:
        return [Problem(path, "file", "larger than 32 MB")]
    try:
        doc = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as e:
        return [Problem(path, "file", "not valid UTF-8 JSON: %s" % e)]
    return check_document(name, doc, path)


def check_set(set_dir: str) -> List[Problem]:
    problems: List[Problem] = []
    name = os.path.basename(os.path.normpath(set_dir))
    if not SET_NAME_RE.match(name):
        problems.append(Problem(set_dir, "folder", "set names are lower-case words joined by '-', e.g. ntsc-u-v1"))
    entries = sorted(os.listdir(set_dir))
    if "target.json" not in entries:
        problems.append(Problem(set_dir, "folder", "missing target.json (which known-hashes row this set is for)"))
    for f in entries:
        p = os.path.join(set_dir, f)
        if f.startswith(".") or f == "README.md":
            continue
        if os.path.isdir(p):
            problems.append(Problem(p, "folder", "annotation sets are flat; no subfolders"))
            continue
        problems.extend(check_file(p))
    return problems


def default_root() -> str:
    return os.path.join(paths.REPO_ROOT, "annotations")


def lint(targets: List[str]) -> Tuple[int, int, List[Problem]]:
    """Lint annotation sets, single files, or a root of sets. Returns (sets, files, problems)."""
    sets = files = 0
    problems: List[Problem] = []
    for t in targets:
        if os.path.isfile(t):
            files += 1
            problems.extend(check_file(t))
        elif os.path.isdir(t):
            children = [os.path.join(t, c) for c in sorted(os.listdir(t))]
            if any(os.path.basename(c) in CHECKERS for c in children):
                sets += 1
                files += sum(os.path.basename(c) in CHECKERS for c in children)
                problems.extend(check_set(t))
            else:
                for c in children:
                    if os.path.isdir(c) and not os.path.basename(c).startswith("."):
                        sets += 1
                        files += sum(f in CHECKERS for f in os.listdir(c))
                        problems.extend(check_set(c))
        elif t == default_root():
            continue    # no annotation sets yet: nothing to lint
        else:
            problems.append(Problem(t, "path", "does not exist"))
    return sets, files, problems


def digest(set_dir: Optional[str]) -> str:
    """A stable hash of an annotation set, for the build driver's stage fingerprints."""
    import hashlib
    h = hashlib.sha256()
    if set_dir and os.path.isdir(set_dir):
        for f in sorted(os.listdir(set_dir)):
            p = os.path.join(set_dir, f)
            if os.path.isfile(p):
                h.update(f.encode() + b"\0")
                with open(p, "rb") as fh:
                    h.update(fh.read())
    return h.hexdigest()


# ---- the annotation guard (PKG-6) --------------------------------------------------------------------------------
# The console package rc1 was built without NGB_ANNOTATIONS_ROOT: lint-annotations only printed "no annotation set",
# the lift ran on the toolkit's own discovery and crashed with SIGBUS 0.26 s after boot. A game NRO or a console
# package is therefore only produced when an annotation set applies to the input.

class AnnotationsRequired(Exception):
    """No (non-empty) annotation set applies to the input."""


def guard_message(set_dir: Optional[str], why: str) -> str:
    return ("%s. A game NRO or console package built without the annotation set for this input does not boot (the "
            "lift crashes with SIGBUS shortly after start). Point NGB_ANNOTATIONS_ROOT at the folder that holds the "
            "set%s (docs/FINAL_BUILD.md section 4: export NGB_ANNOTATIONS_ROOT=\"$HOME/ngb-local/annotations\"). "
            "Developers working on the synthetic lift can pass --allow-no-annotations to `ngb build`; "
            "it is never accepted for a console package." % (why, " (%s)" % set_dir if set_dir else ""))


def set_files(set_dir: Optional[str]) -> List[str]:
    """The annotation files of a set (names only), sorted; [] when the folder is missing or has none."""
    if not set_dir or not os.path.isdir(set_dir):
        return []
    return sorted(f for f in os.listdir(set_dir) if f in FILES and os.path.isfile(os.path.join(set_dir, f)))


def describe(set_dir: Optional[str]) -> Dict[str, Any]:
    """Name, file names and content hash of an annotation set (never its contents). Raises AnnotationsRequired when
    the set is missing or has no annotation file."""
    files = set_files(set_dir)
    if not files:
        raise AnnotationsRequired(guard_message(
            set_dir, "no annotation set applies to this input" if not set_dir or not os.path.isdir(set_dir)
            else "the annotation set %s is empty (none of %s)" % (set_dir, ", ".join(FILES))))
    return {"name": os.path.basename(os.path.normpath(set_dir)), "files": files, "sha256": digest(set_dir)}
