"""The per-title strings of the packaging tools, as data (Lex audit R05/R06, ADR 0048 game-ngb layer).

One JSON file (title_profile.json next to this module) holds the title name, author, forwarder names and seed, the
repository-relative icon and known-hashes paths. Generic stages read them through load(); a port of another title
supplies its own file. Text only, no game bytes, hashes or addresses (those stay in docs/known-hashes.md and the local
annotation set).
"""
from __future__ import annotations

import json
import os
from typing import Dict

from . import paths

DEFAULT_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "title_profile.json")
KEYS = ("title_name", "author", "nsp_name", "nro_path", "title_seed", "icon", "known_hashes")
REPO_PATH_KEYS = ("icon", "known_hashes")


class ProfileError(ValueError):
    pass


def load(path: str = DEFAULT_PATH) -> Dict[str, str]:
    """The profile as a dict with every key in KEYS a non-empty string; repo paths made absolute and kept inside the
    repository."""
    try:
        with open(path, "r", encoding="utf-8") as fh:
            raw = json.load(fh)
    except (OSError, ValueError) as e:
        raise ProfileError("title profile %s unreadable: %s" % (path, e))
    if not isinstance(raw, dict):
        raise ProfileError("title profile %s is not a JSON object" % path)
    out: Dict[str, str] = {}
    for k in KEYS:
        v = raw.get(k)
        if not isinstance(v, str) or not v.strip() or "\0" in v:
            raise ProfileError("title profile %s: %r must be a non-empty string" % (path, k))
        out[k] = v
    for k in REPO_PATH_KEYS:
        rel = out[k]
        if os.path.isabs(rel) or ".." in rel.replace("\\", "/").split("/"):
            raise ProfileError("title profile %s: %r must be a path inside the repository" % (path, k))
        out[k] = os.path.join(paths.REPO_ROOT, *rel.split("/"))
    return out
