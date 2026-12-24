"""`fetch-recompiler`: download the pinned recompiler toolkit into a cache outside the repository.

The lock file (`deps/recompiler.lock`, JSON) pins, per source: the repository, the commit, the URL of the source
tarball for that commit, the tarball's SHA-256, the subdirectory to keep, and a SHA-256 of the extracted tree
(`tree_sha256`, computed by `tree_digest()` below). ADR 0005 picks the toolkit; ADR 0010 describes this step.

Safety properties:
- Nothing is vendored: the cache defaults to `$NGB_LOCAL/cache` (`~/ngb-local/cache`) and a cache inside any git
  work tree is refused.
- Hash first, then unpack: the tarball is copied to a temporary file next to the cache entry while it is hashed
  (one archive of extra disk, capped at MAX_ARCHIVE_BYTES), and nothing is unpacked unless its SHA-256 matches the
  lock. Only then is the pinned subdirectory unpacked from that copy into a staging folder, which becomes the cache
  entry only if the tree's SHA-256 also matches; otherwise it is deleted. The temporary copy is always removed.
  For the ngbrecomp source this means the repository's other folders (which hold lifted game code, see ADR 0005) are
  never unpacked; they exist on disk only inside the compressed temporary copy, in the user's local cache, until
  fetch() returns.
- Archive members are checked one by one: no absolute paths, no `..`, symlinks must stay inside the tree, no
  device files. Python's tarfile extraction filters are not relied on (they need Python 3.12 or a late 3.9 patch).
- `--offline` (or `NGB_OFFLINE=1`) never touches the network: it verifies the cache or fails with a clear message.
"""
from __future__ import annotations

import contextlib
import hashlib
import json
import os
import posixpath
import shutil
import stat
import tarfile
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from typing import BinaryIO, Dict, List, Optional

from . import paths

DEFAULT_LOCK = os.path.join(paths.REPO_ROOT, "deps", "recompiler.lock")
MARKER = ".ngb-fetch.json"
MAX_TREE_BYTES = 2 << 30
MAX_ARCHIVE_BYTES = 2 << 30
MAX_MEMBERS = 100000
USER_AGENT = "ngb-switch-fetch/1"
SHA_LEN = 64


class FetchError(RuntimeError):
    """The toolkit could not be fetched or verified; the message says what to do."""


class OfflineError(FetchError):
    pass


@dataclass
class Source:
    name: str
    repo: str
    commit: str
    url: str
    archive_sha256: str
    archive_prefix: str
    subdir: str
    tree_sha256: Optional[str]
    licence: str = ""

    @property
    def dirname(self) -> str:
        return "%s@%s" % (self.name, self.commit[:12])


@dataclass
class Lock:
    path: str
    default: str
    sources: Dict[str, Source]

    def get(self, name: Optional[str]) -> Source:
        name = name or self.default
        if name not in self.sources:
            raise FetchError("source %r is not in %s (known: %s)" % (name, self.path, ", ".join(sorted(self.sources))))
        return self.sources[name]


def _hex(v, field, name, allow_none=False) -> Optional[str]:
    if v is None and allow_none:
        return None
    if not isinstance(v, str) or len(v) != SHA_LEN or any(c not in "0123456789abcdef" for c in v):
        raise FetchError("lock source %r: %s must be 64 lower-case hex digits" % (name, field))
    return v


def parse_lock(text: str, path: str = "<lock>") -> Lock:
    try:
        doc = json.loads(text)
    except ValueError as e:
        raise FetchError("%s is not valid JSON: %s" % (path, e))
    if not isinstance(doc, dict) or doc.get("schema") != 1 or not isinstance(doc.get("sources"), dict):
        raise FetchError("%s: expected {\"schema\": 1, \"default\": ..., \"sources\": {...}}" % path)
    sources = {}
    for name, s in doc["sources"].items():
        if not isinstance(s, dict):
            raise FetchError("lock source %r must be an object" % name)
        commit = s.get("commit", "")
        if not isinstance(commit, str) or len(commit) != 40 or any(c not in "0123456789abcdef" for c in commit):
            raise FetchError("lock source %r: commit must be a full 40-digit lower-case SHA-1" % name)
        url = s.get("url", "")
        if not isinstance(url, str) or not (url.startswith("https://") or url.startswith("file://")):
            raise FetchError("lock source %r: url must be https:// (or file:// for tests)" % name)
        if commit not in url:
            raise FetchError("lock source %r: the url does not name the pinned commit" % name)
        subdir = s.get("subdir", "")
        if not isinstance(subdir, str) or subdir.startswith("/") or ".." in subdir.split("/"):
            raise FetchError("lock source %r: bad subdir" % name)
        prefix = s.get("archive_prefix", "")
        if not isinstance(prefix, str) or not prefix.endswith("/") or ".." in prefix.split("/"):
            raise FetchError("lock source %r: archive_prefix must end with '/'" % name)
        sources[name] = Source(name=name, repo=str(s.get("repo", "")), commit=commit, url=url,
                               archive_sha256=_hex(s.get("archive_sha256"), "archive_sha256", name),
                               archive_prefix=prefix, subdir=subdir.strip("/"),
                               tree_sha256=_hex(s.get("tree_sha256"), "tree_sha256", name, allow_none=True),
                               licence=str(s.get("licence", "")))
    default = doc.get("default")
    if default not in sources:
        raise FetchError("%s: default %r is not one of the sources" % (path, default))
    return Lock(path, default, sources)


def load_lock(path: str = DEFAULT_LOCK) -> Lock:
    try:
        with open(path, "r", encoding="utf-8") as fh:
            return parse_lock(fh.read(), path)
    except OSError as e:
        raise FetchError("cannot read the lock file %s: %s" % (path, e))


def tree_digest(root: str) -> str:
    """SHA-256 over a sorted manifest of the tree: kind, path, executable bit, content hash or link target."""
    lines: List[str] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        rel_dir = os.path.relpath(dirpath, root)
        for d in list(dirnames):
            p = os.path.join(dirpath, d)
            rel = posixpath.normpath(posixpath.join(rel_dir.replace(os.sep, "/"), d))
            if os.path.islink(p):
                lines.append("L %s %s" % (rel, os.readlink(p)))
                dirnames.remove(d)
            else:
                lines.append("D %s" % rel)
        for f in sorted(filenames):
            if rel_dir == "." and f == MARKER:
                continue
            p = os.path.join(dirpath, f)
            rel = posixpath.normpath(posixpath.join(rel_dir.replace(os.sep, "/"), f))
            if os.path.islink(p):
                lines.append("L %s %s" % (rel, os.readlink(p)))
                continue
            h = hashlib.sha256()
            with open(p, "rb") as fh:
                for b in iter(lambda: fh.read(1 << 20), b""):
                    h.update(b)
            x = "x" if os.stat(p).st_mode & stat.S_IXUSR else "-"
            lines.append("F %s %s %s" % (rel, x, h.hexdigest()))
    lines.sort()
    return hashlib.sha256(("\n".join(lines) + "\n").encode("utf-8")).hexdigest()


class _HashingReader:
    def __init__(self, fh: BinaryIO):
        self.fh = fh
        self.h = hashlib.sha256()
        self.n = 0

    def read(self, n: int = -1) -> bytes:
        b = self.fh.read(n)
        self.h.update(b)
        self.n += len(b)
        return b

    def drain(self):
        while self.read(1 << 16):
            pass


def _open_stream(src: Source, archive: Optional[str]):
    if archive:
        return open(archive, "rb")
    req = urllib.request.Request(src.url, headers={"User-Agent": USER_AGENT})
    try:
        return urllib.request.urlopen(req, timeout=60)
    except (urllib.error.URLError, OSError) as e:
        raise FetchError("download of %s failed: %s. Check the network, or use --archive with a tarball you "
                         "downloaded yourself (it is verified against the same SHA-256)" % (src.url, e))


def _spool(stream, path: str):
    """Copy `stream` to `path` while hashing it; return (sha256 hex, byte count)."""
    h = hashlib.sha256()
    n = 0
    with open(path, "wb") as out:
        while True:
            b = stream.read(1 << 16)
            if not b:
                break
            n += len(b)
            if n > MAX_ARCHIVE_BYTES:
                raise FetchError("the archive is larger than %d bytes" % MAX_ARCHIVE_BYTES)
            h.update(b)
            out.write(b)
    return h.hexdigest(), n


def _safe_rel(name: str, src: Source) -> Optional[str]:
    """Map an archive member to a path inside the kept subtree, None to skip it, or raise if unsafe."""
    if name.startswith("/") or "\\" in name:
        raise FetchError("unsafe archive member %r" % name)
    parts = name.split("/")
    if ".." in parts:
        raise FetchError("unsafe archive member %r" % name)
    keep = src.archive_prefix + (src.subdir + "/" if src.subdir else "")
    norm = name.rstrip("/") + "/"
    if not norm.startswith(keep):
        return None
    return norm[len(keep):].strip("/")


def _inside(dest_real: str, path: str) -> bool:
    """True if `path`, with every existing symlink resolved, stays inside the real destination folder."""
    p = os.path.realpath(path)
    return p == dest_real or p.startswith(dest_real + os.sep)


def _extract(reader: _HashingReader, src: Source, dest: str) -> int:
    total = 0
    count = 0
    dest_real = os.path.realpath(dest)
    with tarfile.open(fileobj=reader, mode="r|*") as tf:
        for m in tf:
            count += 1
            if count > MAX_MEMBERS:
                raise FetchError("archive has more than %d members" % MAX_MEMBERS)
            rel = _safe_rel(m.name, src)
            if rel is None:
                continue        # outside the kept subdirectory: never written to disk
            target = os.path.join(dest, *rel.split("/")) if rel else dest
            # The lexical checks above do not see symlinks created by earlier members: "a/b" -> ".." makes
            # "a/b/c" live at the top of the tree, so a later "a/b/c" -> "../.." would escape. Every write is
            # therefore checked against the real (symlink-resolved) parent, and an existing link is never
            # written through. The archive hash is verified before this runs; these checks still hold for a
            # hostile archive that matches its pin (defence in depth).
            if rel and (not _inside(dest_real, os.path.dirname(target)) or os.path.islink(target)):
                raise FetchError("archive member %r would be written through a symlink or outside the toolkit "
                                 "tree" % m.name)
            if m.isdir():
                os.makedirs(target, exist_ok=True)
            elif m.isfile():
                total += m.size
                if total > MAX_TREE_BYTES:
                    raise FetchError("archive subtree is larger than %d bytes" % MAX_TREE_BYTES)
                os.makedirs(os.path.dirname(target), exist_ok=True)
                f = tf.extractfile(m)
                with open(target, "wb") as out:
                    shutil.copyfileobj(f, out)
                os.chmod(target, 0o755 if m.mode & 0o111 else 0o644)
            elif m.issym():
                link = m.linkname
                resolved = posixpath.normpath(posixpath.join(posixpath.dirname(rel), link))
                if link.startswith("/") or resolved == ".." or resolved.startswith("../") or \
                        not _inside(dest_real, os.path.join(os.path.dirname(target), link)):
                    raise FetchError("symlink %r -> %r points outside the toolkit tree" % (m.name, link))
                os.makedirs(os.path.dirname(target), exist_ok=True)
                os.symlink(link, target)  # NOSONAR link and target checked by _inside above
            else:
                raise FetchError("archive member %r has an unsupported type (hard link or device)" % m.name)
        if count == 0:
            raise FetchError("the archive is empty")
    reader.drain()
    return total


def cache_entry(src: Source, cache_dir: str) -> str:
    return os.path.join(cache_dir, "recompiler", src.dirname)


def verify_cached(src: Source, cache_dir: str) -> Optional[str]:
    """Return the cached tree path if it is present and its tree hash matches the lock, else None."""
    d = cache_entry(src, cache_dir)
    try:
        with open(os.path.join(d, MARKER), "r", encoding="utf-8") as fh:
            marker = json.load(fh)
    except (OSError, ValueError):
        return None
    if marker.get("commit") != src.commit or marker.get("archive_sha256") != src.archive_sha256:
        return None
    want = src.tree_sha256 or marker.get("tree_sha256")
    if not want or tree_digest(d) != want:
        return None
    return d


def fetch(src: Source, cache_dir: str, offline: bool = False, archive: Optional[str] = None,
          log=print) -> str:
    """Make sure the pinned toolkit is in the cache and verified; return its path."""
    cache_dir = paths.require_outside_repo(cache_dir, "the recompiler cache")
    ok = verify_cached(src, cache_dir)
    if ok:
        log("ok: %s is cached and verified at %s" % (src.dirname, ok))
        return ok
    final = cache_entry(src, cache_dir)
    if offline and not archive:
        raise OfflineError(
            "offline mode: the pinned recompiler %s (commit %s) is not in the cache at %s, or the cached copy "
            "does not verify. Run `tools/ngb fetch-recompiler` once with network access, or pass --archive "
            "<tarball> with the file from %s" % (src.name, src.commit, final, src.url))
    os.makedirs(os.path.dirname(final), exist_ok=True)
    staging = os.path.join(os.path.dirname(final), ".staging-%s-%d" % (src.dirname, os.getpid()))
    spool = os.path.join(os.path.dirname(final), ".download-%s-%d" % (src.dirname, os.getpid()))
    shutil.rmtree(staging, ignore_errors=True)
    log("fetching %s at %s from %s" % (src.name, src.commit[:12], archive or src.url))
    try:
        # 1. Copy and hash. Nothing is unpacked from an archive whose hash does not match the lock.
        stream = _open_stream(src, archive)
        try:
            got, _ = _spool(stream, spool)
        except OSError as e:
            raise FetchError("download of %s failed: %s" % (archive or src.url, e))
        finally:
            stream.close()
        if got != src.archive_sha256:
            raise FetchError("SHA-256 mismatch for %s: expected %s, got %s. The download was discarded before "
                             "anything was unpacked; it may be corrupted, or the host changed the archive. Do not "
                             "edit the lock to make this pass without review." % (src.url, src.archive_sha256, got))
        # 2. Unpack the verified copy (still member by member, with the path and symlink checks).
        os.makedirs(staging)
        with open(spool, "rb") as fh:
            reader = _HashingReader(fh)
            try:
                nbytes = _extract(reader, src, staging)
            except (tarfile.TarError, EOFError, OSError) as e:
                raise FetchError("could not read the archive: %s" % e)
        if reader.h.hexdigest() != got:  # the copy changed between hashing and unpacking
            raise FetchError("the downloaded archive changed while it was unpacked; try again")
        tree = tree_digest(staging)
        if src.tree_sha256 and tree != src.tree_sha256:
            raise FetchError("tree SHA-256 mismatch for %s/%s: expected %s, got %s. The extraction was discarded."
                             % (src.name, src.subdir or ".", src.tree_sha256, tree))
        with open(os.path.join(staging, MARKER), "w", encoding="utf-8") as fh:
            json.dump({"name": src.name, "repo": src.repo, "commit": src.commit, "url": src.url,
                       "archive_sha256": got, "tree_sha256": tree, "subdir": src.subdir,
                       "archive_bytes": reader.n, "tree_bytes": nbytes,
                       "fetched_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}, fh, indent=2)
        if os.path.exists(final):
            shutil.rmtree(final)
        os.replace(staging, final)
    except BaseException:
        shutil.rmtree(staging, ignore_errors=True)
        raise
    finally:
        with contextlib.suppress(OSError):
            os.remove(spool)
    log("ok: %s verified (archive %s, tree %s) at %s" % (src.dirname, got[:16], tree[:16], final))
    return final
