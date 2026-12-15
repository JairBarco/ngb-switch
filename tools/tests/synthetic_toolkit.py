"""A synthetic "toolkit" tarball and lock file for fetch tests (all bytes authored here, built in a temp folder).

The archive mimics a GitHub source tarball: one top folder `<repo>-<commit>/`, the kept subdirectory, and a
sibling folder `src/` that stands in for content that must never be unpacked.
"""
from __future__ import annotations

import hashlib
import io
import json
import os
import tarfile
from typing import Dict, Optional
from urllib.request import pathname2url

COMMIT = "0123456789abcdef0123456789abcdef01234567"
PREFIX = "toolkit-%s/" % COMMIT


def _add(tf: tarfile.TarFile, name: str, data: Optional[bytes] = None, mode: int = 0o644,
         kind: bytes = tarfile.REGTYPE, link: str = ""):
    ti = tarfile.TarInfo(name)
    ti.mtime = 1700000000
    ti.mode = mode
    ti.type = kind
    if kind == tarfile.DIRTYPE:
        ti.mode = 0o755
        tf.addfile(ti)
    elif kind == tarfile.SYMTYPE:
        ti.linkname = link
        tf.addfile(ti)
    else:
        data = data or b""
        ti.size = len(data)
        tf.addfile(ti, io.BytesIO(data))


def archive_name() -> str:
    return "toolkit-%s.tar.gz" % COMMIT


def build_tarball(path: str, extra: Optional[Dict[str, bytes]] = None, symlink: Optional[str] = None) -> str:
    """Write a .tar.gz at `path` and return its SHA-256."""
    with tarfile.open(path, "w:gz") as tf:
        _add(tf, PREFIX, kind=tarfile.DIRTYPE)
        _add(tf, PREFIX + "README.md", b"top-level readme\n")
        _add(tf, PREFIX + "src", kind=tarfile.DIRTYPE)
        _add(tf, PREFIX + "src/never_unpacked.c", b"/* stands in for files that must not reach the disk */\n")
        _add(tf, PREFIX + "kit", kind=tarfile.DIRTYPE)
        _add(tf, PREFIX + "kit/LICENSE", b"MIT-style synthetic licence text\n")
        _add(tf, PREFIX + "kit/tools", kind=tarfile.DIRTYPE)
        _add(tf, PREFIX + "kit/tools/run.py", b"print('synthetic')\n", mode=0o755)
        _add(tf, PREFIX + "kit/tools/data", kind=tarfile.DIRTYPE)
        _add(tf, PREFIX + "kit/tools/data/table.txt", b"1 2 3\n")
        _add(tf, PREFIX + "kit/tools/alias", kind=tarfile.SYMTYPE, link="data/table.txt")
        if symlink:
            _add(tf, PREFIX + "kit/escape", kind=tarfile.SYMTYPE, link=symlink)
        for name, data in (extra or {}).items():
            _add(tf, name, data)
    with open(path, "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


def lock_doc(archive_path: str, archive_sha: str, tree_sha: Optional[str] = None, subdir: str = "kit") -> dict:
    return {
        "schema": 1,
        "default": "kit",
        "sources": {
            "kit": {
                "repo": "https://example.invalid/toolkit",
                "commit": COMMIT,
                "url": "file://" + pathname2url(os.path.abspath(archive_path)),   # name it archive_name() so it holds the commit
                "archive_sha256": archive_sha,
                "archive_prefix": PREFIX,
                "subdir": subdir,
                "tree_sha256": tree_sha,
            }
        },
    }


def write_lock(path: str, doc: dict) -> str:
    with open(path, "w") as fh:
        json.dump(doc, fh)
    return path


# ---- a fake toolkit with the module layout and command lines of xboxrecomp's tools/ (all code authored here) ----
# Each `python -m tools.<name>` parses the same flags the real module takes for the calls `ngb build` makes, checks
# it runs from the toolkit folder with bytecode writing off, and writes small made-up JSON / C files where told.

_FAKE_COMMON = b'''import argparse, json, os, sys

def c_function(va):
    # The layout of a function in the toolkit's chunks (tools/recomp translate_function), with a made-up body.
    return ("/**\\n * sub_%08X\\n * Original: 0x%08X - 0x%08X (16 bytes, 4 insns)\\n * CC: cdecl, 0 params, "
            "returns int_or_void\\n * Frame: fpo_leaf\\n */\\nvoid sub_%08X(void)\\n{\\n    g_fake_calls++;\\n"
            "    if (g_fake_calls) {\\n        g_fake_calls--;\\n    }\\n    return;\\n}\\n\\n" % (va, va, va + 16, va))

def start(name):
    if not os.path.isfile(os.path.join("tools", name, "__main__.py")):
        sys.exit("fake toolkit: not run from the toolkit folder")
    if not sys.flags.dont_write_bytecode:
        sys.exit("fake toolkit: bytecode writing is on")
    if not sys.flags.isolated:
        sys.exit("fake toolkit: not run with python -I")
    leaked = [k for k in os.environ if k.upper().startswith(("PYTHON", "PIP_"))]
    if leaked:
        sys.exit("fake toolkit: PYTHON*/PIP_* variables reached the toolkit: %s" % ",".join(sorted(leaked)))
    if os.environ.get("NGB_FAKE_FAIL") == name:
        sys.exit("fake toolkit: %s told to fail" % name)

def dump(path, doc):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w") as fh:
        json.dump(doc, fh)
'''

_FAKE_MAIN = {
    "xbe_parser": b'''from tools._fake import *
start("xbe_parser")
p = argparse.ArgumentParser(); p.add_argument("xbe"); p.add_argument("--json", required=True)
a = p.parse_args()
assert open(a.xbe, "rb").read(4) == b"XBEH"
dump(a.json, {"sections": []})
''',
    "disasm": b'''from tools._fake import *
start("disasm")
p = argparse.ArgumentParser(); p.add_argument("xbe"); p.add_argument("--force", action="store_true")
p.add_argument("--analysis-json", required=True); p.add_argument("-o", dest="out", required=True)
p.add_argument("--seed-functions", action="append", default=[])
a = p.parse_args()
assert os.path.isfile(a.analysis_json)
starts = {0x11000, 0x11040}
for s in a.seed_functions:
    starts |= {int(e["start"], 16) for e in json.load(open(s))}
funcs = [{"start": "0x%08X" % v, "size": 16} for v in sorted(starts)]
dump(os.path.join(a.out, "functions.json"), funcs)
for n in ("xrefs.json", "strings.json", "labels.json", "summary.json"):
    dump(os.path.join(a.out, n), {})
''',
    "func_id": b'''from tools._fake import *
start("func_id")
p = argparse.ArgumentParser(); p.add_argument("xbe")
for f in ("--functions", "--strings", "--xrefs"): p.add_argument(f, required=True)
p.add_argument("-o", dest="out", required=True)
a = p.parse_args()
funcs = json.load(open(a.functions))
dump(os.path.join(a.out, "identified_functions.json"), [dict(f, category="unknown") for f in funcs])
''',
    "abi_analysis": b'''from tools._fake import *
start("abi_analysis")
p = argparse.ArgumentParser(); p.add_argument("xbe")
for f in ("--disasm-dir", "--func-id-dir", "--output-dir"): p.add_argument(f, required=True)
a = p.parse_args()
funcs = json.load(open(os.path.join(a.disasm_dir, "functions.json")))
dump(os.path.join(a.output_dir, "abi_functions.json"), [{"start": f["start"], "calling_convention": "cdecl"} for f in funcs])
''',
    "recomp": b'''from tools._fake import *
start("recomp")
p = argparse.ArgumentParser(); p.add_argument("xbe"); p.add_argument("--all", action="store_true")
p.add_argument("--split", type=int, required=True); p.add_argument("-o", dest="out", required=True)
for f in ("--gen-dir", "--disasm-dir", "--func-id-dir", "--abi-dir", "--icall-sites"): p.add_argument(f, required=True)
p.add_argument("--manual-functions")
a = p.parse_args()
funcs = json.load(open(os.path.join(a.disasm_dir, "functions.json")))
manual = set(json.load(open(a.manual_functions))) if a.manual_functions else set()
todo = [f["start"] for f in funcs if f["start"] not in manual]
os.makedirs(a.gen_dir, exist_ok=True)
files = []
for i in range(0, len(todo), a.split):
    path = os.path.join(a.gen_dir, "recomp_%04d.c" % (i // a.split))
    with open(path, "w") as fh:
        for va in todo[i:i + a.split]:
            fh.write(c_function(int(va, 16)))
    files.append(path)
open(os.path.join(a.gen_dir, "recomp_funcs.h"), "w").write("/* fake */\\n")
dump(os.path.join(a.out, "summary.json"), {"translated": len(todo), "total": len(todo), "failed": 0,
     "total_lines": len(todo), "num_chunks": len(files), "files": files, "manual": len(manual)})
''',
}


def fake_toolkit_members() -> Dict[str, bytes]:
    """Tarball members (under PREFIX + "kit/") for a toolkit that `ngb build` discover and lift can run."""
    m = {PREFIX + "kit/tools/__init__.py": b"", PREFIX + "kit/tools/_fake.py": _FAKE_COMMON}
    for name, src in _FAKE_MAIN.items():
        m[PREFIX + "kit/tools/%s/__init__.py" % name] = b""
        m[PREFIX + "kit/tools/%s/__main__.py" % name] = src
    return m
