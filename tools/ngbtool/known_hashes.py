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
    version_num: Optional[int] = None       # certificate version, when the Version cell is a number
    region_flags: Optional[int] = None      # certificate game-region bit mask ("Region flags" column)
    timestamp: Optional[int] = None         # certificate timestamp ("XBE timestamp" column)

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

            def opt_int(col):
                if col not in idx:
                    return None
                v = get(col).replace(",", "").replace("_", "")
                try:
                    return int(v, 0)
                except ValueError:
                    return None
            entries.append(KnownEntry(
                region=get("Region"), version=get("Version"), file=get("File"),
                size=int(size) if size.isdigit() else None,
                sha256=sha.lower() if SHA256_RE.match(sha) else None,
                sections_sha256=sec.lower() if SHA256_RE.match(sec) else None,
                title_id=tid.upper() if TITLE_ID_RE.match(tid) else None,
                line=j + 1,
                version_num=opt_int("Version"),
                region_flags=opt_int("Region flags"),
                timestamp=opt_int("XBE timestamp")))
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
    header: Optional[dict] = None             # version facts read from the XBE header (see identify())
    identified: Optional[KnownEntry] = None   # row the header facts point at, even when the hash differs
    source: str = "xbe"                       # "xbe" or "image" (read from inside a disc image)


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


def header_facts(x: "xbe_mod.Xbe") -> dict:
    """Version facts from the XBE header and certificate: never file bytes, only numbers."""
    c = x.certificate
    return {"title_id": c.title_id_hex, "title_name": c.title_name, "regions": c.regions,
            "region_flags": c.game_region, "version": c.version, "disc_number": c.disc_number,
            "cert_timestamp": c.timestamp, "image_timestamp": x.timestamp,
            "build": "debug" if x.is_debug else "retail"}


def identify(facts: Optional[dict], entries: List[KnownEntry]) -> Optional[KnownEntry]:
    """The row whose header facts match (title ID, then every populated version/region/timestamp cell)."""
    if not facts:
        return None
    best = None
    for e in entries:
        if not e.title_id or e.title_id != facts["title_id"]:
            continue
        if e.version_num is not None and e.version_num != facts["version"]:
            continue
        if e.region_flags is not None and e.region_flags != facts["region_flags"]:
            continue
        if e.timestamp is not None and e.timestamp != facts["cert_timestamp"]:
            continue
        best = e
        break
    return best


def _read_input(path: str):
    """Return (resolved_path, data, source, note). Accepts default.xbe, a folder holding it or one disc image, a
    disc image (trimmed or full) and a single-track .cue; `note` explains why a non-XBE file is not an image."""
    from . import inputs, xiso
    if os.path.isdir(path) or path.lower().endswith(".cue"):
        # The same rules as xbe-info and build (folder with default.xbe or exactly one image, .cue/.bin).
        try:
            inp = inputs.classify(path)
        except inputs.InputError as e:
            raise FileNotFoundError(str(e))
        if inp.kind == "image":
            try:
                return inp.image_path, inp.read_xbe(), "image", None
            except inputs.InputError as e:
                raise FileNotFoundError(str(e))
        path = inp.xbe_path
    note = None
    if os.path.isfile(path):
        with open(path, "rb") as fh:
            head = fh.read(4)
        if head != xbe_mod.MAGIC:
            try:
                with open(path, "rb") as fh:
                    xiso.find_volume(fh)
            except xiso.XisoError as e:
                note = str(e)
            else:
                # Errors from inside a found image (no default.xbe, damaged tree, truncation) are real errors.
                with xiso.Image(path) as img:
                    e = img.find("default.xbe")
                    if e is None or e.is_dir:
                        raise FileNotFoundError("the disc image %s has no default.xbe at its root" % path)
                    return path, img.read_file(e, 128 << 20), "image", None
    path = resolve_input(path)
    if os.path.getsize(path) > (128 << 20):
        raise ValueError("%s is larger than any Xbox executable and is not an Xbox disc image: %s" % (path, note))
    with open(path, "rb") as fh:
        return path, fh.read(), "xbe", note


def verify(path: str, entries: List[KnownEntry]) -> VerifyResult:
    path, data, source, why_not_image = _read_input(path)
    size = len(data)
    digest = hashlib.sha256(data).hexdigest()
    msgs: List[str] = []
    sec_digest = title_id = title_name = None
    regions: List[str] = []
    facts = None

    repo = inside_git_worktree(path)
    if repo:
        msgs.append("warning: the input is inside a git work tree (%s). Keep game files outside any "
                    "repository, e.g. under ~/ngb-local/." % repo)
    if source == "image":
        msgs.append("note: default.xbe was read from inside the disc image (no extraction needed for this check)")

    if data[:4] == xbe_mod.MAGIC:
        try:
            x = xbe_mod.parse(data)
            sec_digest = xbe_mod.sections_sha256(x, data)
            facts = header_facts(x)
            title_id, title_name, regions = facts["title_id"], facts["title_name"], facts["regions"]
        except xbe_mod.XbeError as e:
            msgs.append("warning: XBE header could not be parsed: %s" % e)
    else:
        msgs.append("note: the file does not start with XBEH; it is not an Xbox executable.")
        if why_not_image:
            msgs.append("note: it is not a readable Xbox disc image either: %s" % why_not_image)

    populated = [e for e in entries if e.populated]
    identified = identify(facts, entries)

    def result(code, matched=None):
        return VerifyResult(code, path, size, digest, sec_digest, title_id, title_name, regions, matched, msgs,
                            facts, identified, source)

    for e in populated:
        if e.sha256 and e.sha256 == digest:
            return result(MATCH, e)
    if sec_digest:
        for e in populated:
            if e.sections_sha256 and e.sections_sha256 == sec_digest:
                msgs.append("the header/certificate differs from the known file but every section matches "
                            "(a re-packed or patched image); code generation will be identical")
                return result(SECTIONS_MATCH, e)
    if identified:
        msgs.append("the header identifies this as %s %s (title ID, version, region flags and timestamp agree "
                    "with that row), but the bytes differ" % (identified.region, identified.version))
    if not populated:
        msgs.append("the known-hashes list has no populated rows yet (TODO: founder to supply); "
                    "the input cannot be verified")
        return result(UNVERIFIABLE)
    same_title = [e for e in populated if title_id and e.title_id == title_id]
    if same_title:
        msgs.append("same title ID as a known entry but different bytes: another version or region, "
                    "or a modified/corrupted dump")
    return result(MISMATCH)


def unknown_advice(code: int, is_xbe: bool) -> str:
    """The one-paragraph 'not in the list' explanation printed for MISMATCH and UNVERIFIABLE."""
    if not is_xbe:
        return ("This is not an Xbox executable, so it cannot be built. --accept-unknown does not apply.")
    return ("This executable is not in docs/known-hashes.md. The annotations and hooks were written for the "
            "exact executables listed there; another version, region or a modified dump may fail to build or "
            "misbehave. To continue anyway, at your own risk, re-run with --accept-unknown.")


def accepted(code: int, accept_unknown: bool, is_xbe: bool) -> bool:
    """Whether later stages may run on this verdict."""
    if code in (MATCH, SECTIONS_MATCH):
        return True
    return accept_unknown and is_xbe and code in (MISMATCH, UNVERIFIABLE)
