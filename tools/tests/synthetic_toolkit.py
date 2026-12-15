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
