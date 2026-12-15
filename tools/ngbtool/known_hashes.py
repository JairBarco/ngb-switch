"""Known-good input hashes and the verify-input check.

The list lives in docs/known-hashes.md as a Markdown table so people can read
and review it. It holds hashes only, never bytes from the game. Rows whose
hash cell is not 64 hex digits (for example "TODO: founder to supply") are
treated as not yet populated and never match anything.
"""
from __future__ import annotations

import hashlib
import os
import re
from dataclasses import dataclass
from typing import List, Optional

from . import xbe as xbe_mod

SHA256_RE = re.compile(r"^[0-9a-fA-F]{64}$")
TITLE_ID_RE = re.compile(r"^[0-9a-fA-F]{8}$")
REQUIRED_COLUMNS = ("Region", "Version", "File", "Size (bytes)", "SHA-256", "Sections SHA-256", "Title ID")


@dataclass
class KnownEntry:
    region: str
    version: str
    file: str
    size: Optional[int]
    sha256: Optional[str]           # None when not yet supplied
    sections_sha256: Optional[str]  # None when not yet supplied
    title_id: Optional[str]
    line: int

    @property
    def populated(self) -> bool:
        return self.sha256 is not None or self.sections_sha256 is not None


def _cells(line: str) -> List[str]:
    s = line.strip()
    if s.startswith("|"):
        s = s[1:]
    if s.endswith("|"):
        s = s[:-1]
    return [c.strip().strip("`").strip() for c in s.split("|")]


def parse_table(text: str) -> List[KnownEntry]:
    """Parse the first Markdown table whose header has all REQUIRED_COLUMNS."""
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if not line.lstrip().startswith("|"):
            continue
        header = _cells(line)
        if not all(col in header for col in REQUIRED_COLUMNS):
            continue
        idx = {col: header.index(col) for col in header}
        entries = []
        for j in range(i + 2, len(lines)):  # skip the |---| separator row
            row = lines[j]
            if not row.lstrip().startswith("|"):
                break
            cells = _cells(row)
            if len(cells) < len(header):
                cells += [""] * (len(header) - len(cells))

            def get(col):
                return cells[idx[col]]

            sha = get("SHA-256")
            sec = get("Sections SHA-256")
            tid = get("Title ID")
            size = get("Size (bytes)").replace(",", "").replace("_", "")
            entries.append(KnownEntry(
                region=get("Region"), version=get("Version"), file=get("File"),
                size=int(size) if size.isdigit() else None,
                sha256=sha.lower() if SHA256_RE.match(sha) else None,
                sections_sha256=sec.lower() if SHA256_RE.match(sec) else None,
                title_id=tid.upper() if TITLE_ID_RE.match(tid) else None,
                line=j + 1))
        return entries
    raise ValueError("no known-hashes table with columns %s found" % ", ".join(REQUIRED_COLUMNS))


def load(path: str) -> List[KnownEntry]:
    with open(path, "r", encoding="utf-8") as fh:
        return parse_table(fh.read())


def sha256_file(path: str, chunk: int = 1 << 20) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        while True:
            b = fh.read(chunk)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


# Result codes (also the CLI exit codes)
MATCH = 0             # whole-file hash matches a known-good entry
MISMATCH = 1          # hashes known, input matches none of them
ERROR = 2             # unreadable input, bad arguments
UNVERIFIABLE = 3      # the hash list has no populated rows yet
SECTIONS_MATCH = 4    # header differs but every section matches a known entry


@dataclass
class VerifyResult:
    code: int
    path: str
    size: int
    sha256: str
    sections_sha256: Optional[str]
    title_id: Optional[str]
    title_name: Optional[str]
    regions: List[str]
    matched: Optional[KnownEntry]
    messages: List[str]


def resolve_input(path: str) -> str:
    """Accept a default.xbe file or a folder holding one (an extracted disc)."""
    if os.path.isdir(path):
        cand = os.path.join(path, "default.xbe")
        if os.path.isfile(cand):
            return cand
        raise FileNotFoundError("no default.xbe directly inside %s (extract the disc image first)" % path)
    if not os.path.isfile(path):
        raise FileNotFoundError("%s does not exist" % path)
    return path


def inside_git_worktree(path: str) -> Optional[str]:
    """Return the enclosing git work tree root, if any (no git binary needed)."""
    d = os.path.dirname(os.path.abspath(path))
    while True:
        if os.path.exists(os.path.join(d, ".git")):
            return d
        parent = os.path.dirname(d)
        if parent == d:
            return None
        d = parent


def verify(path: str, entries: List[KnownEntry]) -> VerifyResult:
    path = resolve_input(path)
    size = os.path.getsize(path)
    digest = sha256_file(path)
    msgs: List[str] = []
    sec_digest = title_id = title_name = None
    regions: List[str] = []

    repo = inside_git_worktree(path)
    if repo:
        msgs.append("warning: the input is inside a git work tree (%s). Keep game files outside any "
                    "repository, e.g. under ~/ngb-local/." % repo)

    with open(path, "rb") as fh:
        head = fh.read(4)
    if head == xbe_mod.MAGIC:
        with open(path, "rb") as fh:
            data = fh.read()
        try:
            x = xbe_mod.parse(data)
            sec_digest = xbe_mod.sections_sha256(x, data)
            title_id = x.certificate.title_id_hex
            title_name = x.certificate.title_name
            regions = x.certificate.regions
        except xbe_mod.XbeError as e:
            msgs.append("warning: XBE header could not be parsed: %s" % e)
    else:
        msgs.append("note: the file does not start with XBEH; it is not an Xbox executable. "
                    "Disc images must be extracted first (see docs/architecture/USER_BUILD_FLOW.md).")

    populated = [e for e in entries if e.populated]

    def result(code, matched=None):
        return VerifyResult(code, path, size, digest, sec_digest, title_id, title_name, regions, matched, msgs)

    for e in populated:
        if e.sha256 and e.sha256 == digest:
            return result(MATCH, e)
    if sec_digest:
        for e in populated:
            if e.sections_sha256 and e.sections_sha256 == sec_digest:
                msgs.append("the header/certificate differs from the known file but every section matches "
                            "(a re-packed or patched image); code generation will be identical")
                return result(SECTIONS_MATCH, e)
    if not populated:
        msgs.append("the known-hashes list has no populated rows yet (TODO: founder to supply); "
                    "the input cannot be verified")
        return result(UNVERIFIABLE)
    same_title = [e for e in populated if title_id and e.title_id == title_id]
    if same_title:
        msgs.append("same title ID as a known entry but different bytes: another version or region, "
                    "or a modified/corrupted dump")
    return result(MISMATCH)
