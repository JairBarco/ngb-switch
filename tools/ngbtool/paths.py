"""Where things live, and the walls that keep generated output out of any repository.

Rules (ADR 0010, RECOMP_PIPELINE.md section 2):
- Inputs are read from wherever the user keeps them.
- Every output (build work dir, recompiler cache, logs, the SD-card folder) must be outside this repository and
  outside any other git work tree. The check needs no git binary: it walks up looking for a `.git` entry.
"""
from __future__ import annotations

import os
from typing import Optional

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


class OutsideRepoError(ValueError):
    """An output path was inside this repository or another git work tree."""


def ngb_local(env=None) -> str:
    env = os.environ if env is None else env
    return os.path.abspath(os.path.expanduser(env.get("NGB_LOCAL") or "~/ngb-local"))


def default_cache_dir(env=None) -> str:
    env = os.environ if env is None else env
    if env.get("NGB_CACHE"):
        return os.path.abspath(os.path.expanduser(env["NGB_CACHE"]))
    return os.path.join(ngb_local(env), "cache")


def _real(path: str) -> str:
    """Resolve symlinks of the longest existing prefix, keep the rest as typed."""
    path = os.path.abspath(os.path.expanduser(path))
    head, tail = path, []
    while head and not os.path.exists(head):
        parent = os.path.dirname(head)
        if parent == head:
            break
        tail.append(os.path.basename(head))
        head = parent
    return os.path.join(os.path.realpath(head), *reversed(tail))


def is_within(path: str, root: str) -> bool:
    p, r = _real(path), _real(root)
    return p == r or p.startswith(r.rstrip(os.sep) + os.sep)


def enclosing_git_worktree(path: str) -> Optional[str]:
    """Return the nearest directory at or above `path` that holds a `.git` entry, if any."""
    d = _real(path)
    while True:
        if os.path.exists(os.path.join(d, ".git")):
            return d
        parent = os.path.dirname(d)
        if parent == d:
            return None
        d = parent


def require_outside_repo(path: str, what: str, repo_root: str = REPO_ROOT) -> str:
    """Return the absolute path, or raise OutsideRepoError if it is inside a repository."""
    ap = os.path.abspath(os.path.expanduser(path))
    if is_within(ap, repo_root):
        raise OutsideRepoError(
            "refusing %s %s: it is inside the ngb-switch repository (%s). Generated files and anything made "
            "from your disc must stay outside the repo; use a folder such as ~/ngb-local/build." % (what, ap, repo_root))
    wt = enclosing_git_worktree(ap)
    if wt:
        raise OutsideRepoError(
            "refusing %s %s: it is inside a git work tree (%s), where it could be committed by mistake. "
            "Use a folder that is not in any repository, such as ~/ngb-local/build." % (what, ap, wt))
    return ap
