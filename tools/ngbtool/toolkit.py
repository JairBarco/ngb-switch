"""Run the pinned recompiler toolkit (deps/recompiler.lock) for `ngb build` stages discover and lift.

RECOMP_PIPELINE.md stages 6 and 7, ADR 0010. The toolkit is the Python package tree that `fetch-recompiler` put in
the cache (`<cache>/recompiler/<source>@<commit>/tools/...`). Its modules are run as `python -m tools.<name>` from
that folder, the same way ngbrecomp's `tools/pipeline.sh` does, with three differences:

- every output path is passed explicitly and lies under the build folder (`<out>/analysis/`, `<out>/gen/`); the
  toolkit's own defaults (`tools/*/output/` inside the toolkit tree) are never used;
- Python runs with `-B` and `PYTHONDONTWRITEBYTECODE=1`, so the cached toolkit tree stays byte-identical and
  `fetch-recompiler --verify` keeps passing;
- the toolkit's stdout and stderr go to a log file under `<out>/logs/`, never into this repository. Those logs are
  local: they can name game addresses and must never be pasted into an issue or PR.

Python for the toolkit (it needs 3.10+ and `capstone`):
- `NGB_TOOLKIT_PYTHON=/path/to/python` is used as given (no virtualenv, no checks): the developer owns it.
- Otherwise a Python 3.10+ is looked up on PATH (python3.13 ... python3.10, python3), then with `uv python find`,
  and a virtualenv is made once at `<cache>/venv/<source>@<commit12>/` with the pinned REQUIREMENTS installed.
  With `--offline` the virtualenv must already exist.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
from typing import Callable, Dict, Iterable, List, Optional, Sequence, Tuple

MIN_PYTHON = (3, 10)
# capstone is BSD-3-Clause (https://github.com/capstone-engine/capstone). The toolkit's own setup installs it unpinned
# (`pip install capstone`, tools/README.md); we pin the release the founder's local run used, so two users get the
# same disassembler. Bump it in a reviewed PR.
REQUIREMENTS: Tuple[str, ...] = ("capstone==5.0.9",)
PY_CANDIDATES = ("python3.13", "python3.12", "python3.11", "python3.10", "python3.14", "python3")
LIFT_SPLIT = 250        # functions per generated .c file (ngbrecomp tools/pipeline.sh uses 250)


class ToolkitError(RuntimeError):
    pass


Runner = Callable[..., subprocess.CompletedProcess]


def python_version(py: str, run: Runner = subprocess.run) -> Optional[Tuple[int, int]]:
    try:
        r = run([py, "-c", "import sys; print('%d %d' % sys.version_info[:2])"], capture_output=True, text=True,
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
                  run: Runner = subprocess.run, which: Callable[[str], Optional[str]] = shutil.which) -> str:
    """Return the interpreter that runs the toolkit, making its virtualenv if needed."""
    forced = env.get("NGB_TOOLKIT_PYTHON")
    if forced:
        log("toolkit python %s (NGB_TOOLKIT_PYTHON, used as given)" % forced)
        return forced
    venv = os.path.join(cache_dir, "venv", tag)
    py = _venv_python(venv)
    stamp = os.path.join(venv, "ngb-requirements.txt")
    want = "\n".join(REQUIREMENTS) + "\n"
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
    for cmd in ([base, "-m", "venv", venv],
                [py, "-m", "pip", "install", "--quiet", "--disable-pip-version-check"] + list(REQUIREMENTS)):
        r = run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise ToolkitError("`%s` failed (exit %d): %s" % (" ".join(cmd), r.returncode,
                                                             (r.stderr or r.stdout or "").strip()[-800:]))
    with open(stamp, "w", encoding="utf-8") as fh:
        fh.write(want)
    return py


def run_module(py: str, toolkit_dir: str, module: str, args: Sequence[str], log_path: str,
               env: Dict[str, str], log: Callable[[str], None], run: Runner = subprocess.run) -> None:
    """Run `python -B -m tools.<module> args...` inside the toolkit folder, output appended to log_path."""
    cmd = [py, "-B", "-m", "tools." + module] + list(args)
    child_env = dict(env)
    child_env["PYTHONDONTWRITEBYTECODE"] = "1"
    child_env.pop("PYTHONPATH", None)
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
