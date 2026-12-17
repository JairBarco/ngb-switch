"""Run the pinned recompiler toolkit (deps/recompiler.lock) for `ngb build` stages discover and lift.

RECOMP_PIPELINE.md stages 6 and 7, ADR 0010. The toolkit is the Python package tree that `fetch-recompiler` put in
the cache (`<cache>/recompiler/<source>@<commit>/tools/...`). Its modules are run as `python -m tools.<name>` from
that folder, the same way ngbrecomp's `tools/pipeline.sh` does, with three differences:

- every output path is passed explicitly and lies under the build folder (`<out>/analysis/`, `<out>/gen/`); the
  toolkit's own defaults (`tools/*/output/` inside the toolkit tree) are never used;
- Python runs isolated (`-I -B`: no PYTHON* variables, no user site-packages, no current folder on sys.path), the
  toolkit folder is put on sys.path explicitly, and every PYTHON* and PIP_* variable is stripped from the child's
  environment as well; nothing is written as bytecode, so the cached toolkit tree stays byte-identical and
  `fetch-recompiler --verify` keeps passing;
- the toolkit's stdout and stderr go to a log file under `<out>/logs/`, never into this repository. Those logs are
  local: they can name game addresses and must never be pasted into an issue or PR.

Python for the toolkit (it needs 3.10+ and `capstone`):
- `NGB_TOOLKIT_PYTHON=/path/to/python` is used as given (no virtualenv, no checks): the developer owns it.
- Otherwise a Python 3.10+ is looked up on PATH (python3.13 ... python3.10, python3), then with `uv python find`,
  and a virtualenv is made once at `<cache>/venv/<source>@<commit12>/` with `deps/toolkit-requirements.txt`
  installed by `pip --isolated --require-hashes --only-binary=:all:` (every wheel hash is pinned; review nit (a)).
  With `--offline` the virtualenv must already exist.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
from typing import Callable, Dict, Iterable, List, Optional, Sequence, Tuple

from . import paths

MIN_PYTHON = (3, 10)
# capstone is BSD-3-Clause (https://github.com/capstone-engine/capstone). The toolkit's own setup installs it unpinned
# (`pip install capstone`, tools/README.md); we pin the release the founder's local run used, so two users get the
# same disassembler. Bump it in a reviewed PR.
REQUIREMENTS: Tuple[str, ...] = ("capstone==5.0.9",)
# The same requirement with the SHA-256 of every published wheel; pip refuses anything else (--require-hashes).
REQUIREMENTS_FILE = os.path.join(paths.REPO_ROOT, "deps", "toolkit-requirements.txt")
PY_CANDIDATES = ("python3.13", "python3.12", "python3.11", "python3.10", "python3.14", "python3")
LIFT_SPLIT = 250        # functions per generated .c file (ngbrecomp tools/pipeline.sh uses 250)


class ToolkitError(RuntimeError):
    pass


Runner = Callable[..., subprocess.CompletedProcess]


def clean_env(env: Dict[str, str]) -> Dict[str, str]:
    """A copy of env without PYTHON* and PIP_* variables, which could redirect imports or the package index."""
    return {k: v for k, v in env.items() if not (k.upper().startswith("PYTHON") or k.upper().startswith("PIP_"))}


def requirements_digest(path: str = REQUIREMENTS_FILE) -> str:
    import hashlib
    try:
        with open(path, "rb") as fh:
            return hashlib.sha256(fh.read()).hexdigest()
    except OSError:
        return "missing"


def python_version(py: str, run: Runner = subprocess.run) -> Optional[Tuple[int, int]]:
    try:
        r = run([py, "-I", "-c", "import sys; print('%d %d' % sys.version_info[:2])"], capture_output=True, text=True,
                timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    m = re.match(r"^(\d+) (\d+)\s*$", r.stdout or "")
    return (int(m.group(1)), int(m.group(2))) if r.returncode == 0 and m else None


def find_python(which: Callable[[str], Optional[str]] = shutil.which, run: Runner = subprocess.run) -> Optional[str]:
    """First Python >= MIN_PYTHON on PATH, else the one `uv python find` reports, else None."""
    seen = set()
    for name in PY_CANDIDATES:
        p = which(name)
        if not p or p in seen:
            continue
        seen.add(p)
        v = python_version(p, run)
        if v and v >= MIN_PYTHON:
            return p
    uv = which("uv")
    if uv:
        try:
            r = run([uv, "python", "find", ">=%d.%d" % MIN_PYTHON], capture_output=True, text=True, timeout=60)
            p = (r.stdout or "").strip()
            if r.returncode == 0 and p:
                v = python_version(p, run)
                if v and v >= MIN_PYTHON:
                    return p
        except (OSError, subprocess.SubprocessError):
            pass
    return None


def _venv_python(venv: str) -> str:
    return os.path.join(venv, "Scripts", "python.exe") if os.name == "nt" else os.path.join(venv, "bin", "python")


def ensure_python(cache_dir: str, tag: str, env: Dict[str, str], offline: bool, log: Callable[[str], None],
                  run: Runner = subprocess.run, which: Callable[[str], Optional[str]] = shutil.which,
                  requirements: str = REQUIREMENTS_FILE) -> str:
    """Return the interpreter that runs the toolkit, making its virtualenv if needed."""
    forced = env.get("NGB_TOOLKIT_PYTHON")
    if forced:
        log("toolkit python %s (NGB_TOOLKIT_PYTHON, used as given)" % forced)
        return forced
    venv = os.path.join(cache_dir, "venv", tag)
    py = _venv_python(venv)
    stamp = os.path.join(venv, "ngb-requirements.txt")
    if not os.path.isfile(requirements):
        raise ToolkitError("the hash-locked requirements file %s is missing; restore it from the repository"
                           % requirements)
    want = "\n".join(REQUIREMENTS) + "\nsha256 %s\n" % requirements_digest(requirements)
    try:
        with open(stamp, "r", encoding="utf-8") as fh:
            if fh.read() == want and os.path.isfile(py):
                log("toolkit python %s (virtualenv, %s)" % (py, ", ".join(REQUIREMENTS)))
                return py
    except OSError:
        pass
    if offline:
        raise ToolkitError("offline mode and the toolkit's virtualenv %s is missing or out of date; run once "
                           "online so it can install %s" % (venv, ", ".join(REQUIREMENTS)))
    base = find_python(which, run)
    if not base:
        raise ToolkitError("the toolkit needs Python %d.%d+ and none was found (looked for %s on PATH and asked "
                           "`uv python find`). Install one, or set NGB_TOOLKIT_PYTHON to an interpreter that "
                           "has %s" % (MIN_PYTHON + (", ".join(PY_CANDIDATES), ", ".join(REQUIREMENTS))))
    log("making the toolkit virtualenv %s from %s" % (venv, base))
    shutil.rmtree(venv, ignore_errors=True)
    os.makedirs(os.path.dirname(venv), exist_ok=True)
    child_env = clean_env(env)
    for cmd in ([base, "-I", "-m", "venv", venv],
                [py, "-I", "-m", "pip", "install", "--isolated", "--quiet", "--disable-pip-version-check",
                 "--no-input", "--require-hashes", "--only-binary=:all:", "-r", requirements]):
        r = run(cmd, capture_output=True, text=True, env=child_env)
        if r.returncode != 0:
            raise ToolkitError("`%s` failed (exit %d): %s" % (" ".join(cmd), r.returncode,
                                                             (r.stderr or r.stdout or "").strip()[-800:]))
    with open(stamp, "w", encoding="utf-8") as fh:
        fh.write(want)
    return py


# argv: <toolkit dir> <module> <args...>. Runs the module as __main__ with sys.argv[0] set as `-m` would.
RUN_MODULE = ("import runpy, sys; d = sys.argv[1]; m = sys.argv[2]; sys.path.insert(0, d); "
              "sys.argv = [m] + sys.argv[3:]; runpy.run_module(m, run_name='__main__', alter_sys=True)")


def run_module(py: str, toolkit_dir: str, module: str, args: Sequence[str], log_path: str,
               env: Dict[str, str], log: Callable[[str], None], run: Runner = subprocess.run) -> None:
    """Run `python -I -B` on tools.<module> (as `-m` would) inside the toolkit folder, output appended to log_path.

    -I drops the current folder from sys.path, so the toolkit folder is inserted explicitly by RUN_MODULE.
    """
    cmd = [py, "-I", "-B", "-c", RUN_MODULE, toolkit_dir, "tools." + module] + list(args)
    child_env = clean_env(env)
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    with open(log_path, "a", encoding="utf-8") as fh:
        fh.write("\n$ %s\n" % " ".join(cmd))
        fh.flush()
        r = run(cmd, cwd=toolkit_dir, env=child_env, stdout=fh, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        raise ToolkitError("toolkit step tools.%s failed with exit %d; its output is in %s (local only: it can "
                           "name game addresses, do not paste it publicly)" % (module, r.returncode, log_path))
    log("tools.%s ok" % module)


# ---- annotation seeds -----------------------------------------------------------------------------------------

def _load_list(path: str) -> List[Dict]:
    with open(path, "r", encoding="utf-8") as fh:
        doc = json.load(fh)
    if not isinstance(doc, list):
        raise ToolkitError("%s: expected a JSON list" % path)
    return doc


def seed_files(ann_dir: Optional[str], dest: str) -> List[str]:
    """Write the toolkit's `--seed-functions` files from our annotation set; return their paths.

    icall_targets.json already uses the toolkit's {start, ...} shape. functions.json ({va, ...}) is rewritten to
    [{start, note}]. Only addresses go across; names and ABI facts stay ours.
    """
    out: List[str] = []
    if not ann_dir or not os.path.isdir(ann_dir):
        return out
    os.makedirs(dest, exist_ok=True)
    for name, key in (("functions.json", "va"), ("icall_targets.json", "start")):
        src = os.path.join(ann_dir, name)
        if not os.path.isfile(src):
            continue
        seeds = [{"start": e[key], "note": "ngb annotation %s (%s)" % (name, e.get("source", "?"))}
                 for e in _load_list(src) if isinstance(e, dict) and isinstance(e.get(key), str)]
        p = os.path.join(dest, "seeds_" + name)
        with open(p, "w", encoding="utf-8") as fh:
            json.dump(seeds, fh, indent=1)
        out.append(p)
    return out


def manual_functions_file(ann_dir: Optional[str], dest: str) -> Optional[str]:
    """Write the toolkit's `--manual-functions` list (bare address strings) from manual_functions.json."""
    if not ann_dir:
        return None
    src = os.path.join(ann_dir, "manual_functions.json")
    if not os.path.isfile(src):
        return None
    vas = [e["va"] for e in _load_list(src) if isinstance(e, dict) and isinstance(e.get("va"), str)]
    os.makedirs(dest, exist_ok=True)
    p = os.path.join(dest, "manual_functions.json")
    with open(p, "w", encoding="utf-8") as fh:
        json.dump(vas, fh, indent=1)
    return p


VTABLE_METHODS = ("vtable_thunk", "vtable_scan", "vtable_ctor")
PAD_BYTE = 0xCC         # int3: the compiler's padding between functions


def vtable_padding_seeds(identified: Iterable[Dict], functions: Iterable[Dict],
                         byte_at: Callable[[int], Optional[int]]) -> List[Dict]:
    """Function starts that func_id found in a vtable but disasm did not discover, as `--seed-functions` entries.

    A virtual method that is reached only through its vtable has no direct call, so disasm can fold it into the
    padding run after the function before it, and the lift then has no body for it: every call through that vtable
    slot becomes an icall miss that skips the call and returns eax = 0, and the caller goes on with a wrong result.
    func_id still lists such a start (method vtable_*), but it also lists slots that point into the middle of code or
    at data. Only a start right after int3 padding is taken: the byte before it is 0xCC (padding, never the last byte
    of a function the compiler emitted) and its own first byte is not. `byte_at(va)` returns the byte at a VA inside
    an executable section, or None.
    """
    known = set()
    for f in functions:
        try:
            known.add(int(f["start"], 16))
        except (KeyError, TypeError, ValueError):
            continue
    out: Dict[int, Dict] = {}
    for f in identified:
        if not isinstance(f, dict) or f.get("method") not in VTABLE_METHODS:
            continue
        try:
            va = int(f["start"], 16)
        except (KeyError, TypeError, ValueError):
            continue
        if va in known or va in out:
            continue
        before, first = byte_at(va - 1), byte_at(va)
        if before == PAD_BYTE and first is not None and first != PAD_BYTE:
            out[va] = {"start": "0x%08X" % va, "note": "ngb discover: vtable start after int3 padding"}
    return [out[k] for k in sorted(out)]


# `call dword ptr [reg*4 + 0x<table>]` in the toolkit's disasm listing: a call through a table of function pointers
# indexed by a number (an opcode handler table, a callback array). Only `call`: an indexed `jmp` is a switch whose
# table points at labels inside one function, not at function starts.
CALL_TABLE_RE = re.compile(r"\bcall\s+dword ptr \[e[a-z]{2}\*4 \+ 0x([0-9a-fA-F]+)\]")
CALL_TABLE_MAX = 1024   # entries walked per table at most


def call_tables(asm_lines: Iterable[str]) -> List[int]:
    """Table addresses of every indexed indirect call (`call dword ptr [reg*4 + 0xT]`) in disasm listing lines."""
    out = set()
    for line in asm_lines:
        m = CALL_TABLE_RE.search(line)
        if m:
            out.add(int(m.group(1), 16))
    return sorted(out)


def call_table_seeds(tables: Iterable[int], functions: Iterable[Dict], read32: Callable[[int], Optional[int]],
                     byte_at: Callable[[int], Optional[int]], max_entries: int = CALL_TABLE_MAX) -> List[Dict]:
    """Entries of indexed call tables that disasm did not discover, as `--seed-functions` entries.

    A handler that is only ever reached as `call [reg*4 + table]` has no direct call, so disasm can fold it into the
    int3 padding after the function before it (the same gap as vtable_padding_seeds, without relying on func_id to
    classify the table as a vtable). Each table is walked from its first entry while the dword points into an
    executable section (`byte_at` not None), at most max_entries; the same padding rule as vtable_padding_seeds keeps
    only real function starts. `read32(va)` reads a dword from any section's file bytes, or None.
    """
    known = set()
    for f in functions:
        try:
            known.add(int(f["start"], 16))
        except (KeyError, TypeError, ValueError):
            continue
    out: Dict[int, Dict] = {}
    for t in tables:
        for i in range(max_entries):
            va = read32(t + 4 * i)
            if va is None or byte_at(va) is None:
                break
            if va in known or va in out:
                continue
            if byte_at(va - 1) == PAD_BYTE and byte_at(va) != PAD_BYTE:
                out[va] = {"start": "0x%08X" % va, "note": "ngb discover: indexed call-table entry after int3 padding"}
    return [out[k] for k in sorted(out)]


def count_json_list(path: str) -> int:
    try:
        with open(path, "r", encoding="utf-8") as fh:
            doc = json.load(fh)
    except (OSError, ValueError):
        return -1
    return len(doc) if isinstance(doc, (list, dict)) else -1


def find_file_ci(folder: str, name: str) -> Optional[str]:
    """`folder/name`, matching the file name case-insensitively (disc file systems ignore case)."""
    exact = os.path.join(folder, name)
    if os.path.isfile(exact):
        return exact
    try:
        for f in os.listdir(folder):
            if f.lower() == name.lower() and os.path.isfile(os.path.join(folder, f)):
                return os.path.join(folder, f)
    except OSError:
        pass
    return None


def prune_stale(gen_dir: str, keep: Iterable[str], pattern: str = r"^recomp_\d+\.c$") -> int:
    """Delete generated chunk files a previous, larger lift left behind; return how many."""
    keep_names = {os.path.basename(k) for k in keep}
    n = 0
    rx = re.compile(pattern)
    for f in os.listdir(gen_dir):
        if rx.match(f) and f not in keep_names:
            os.unlink(os.path.join(gen_dir, f))
            n += 1
    return n
