"""Single source of truth for the project version: the `VERSION` file at the repository root.

Used by the Switch Makefile (NACP display version, -DNGB_VERSION_STR), the package MANIFEST.json, INSTALL.txt and
TEST-CHECKLIST.txt. The git short hash is passed to the Switch build as -DNGB_GIT_HASH ("unknown" without git).
"""
from __future__ import annotations

import os
import re
import subprocess
from typing import Optional

from . import paths

_VERSION_RE = re.compile(r"^\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?$")


def read_version(repo_root: Optional[str] = None) -> str:
    path = os.path.join(repo_root or paths.REPO_ROOT, "VERSION")
    with open(path, "r", encoding="utf-8") as fh:
        v = fh.read().strip()
    if not _VERSION_RE.match(v):
        raise ValueError("%s: %r is not MAJOR.MINOR.PATCH[-suffix]" % (path, v))
    return v


def git_short_hash(repo_root: Optional[str] = None) -> str:
    try:
        r = subprocess.run(["git", "-C", repo_root or paths.REPO_ROOT, "rev-parse", "--short=8", "HEAD"],
                           capture_output=True, text=True, timeout=20)
        h = r.stdout.strip()
        return h if r.returncode == 0 and re.fullmatch(r"[0-9a-f]{4,40}", h) else "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def build_id(repo_root: Optional[str] = None) -> str:
    return "ngb-switch %s (%s)" % (read_version(repo_root), git_short_hash(repo_root))
