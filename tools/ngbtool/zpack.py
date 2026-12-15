"""zpack: per-file block container for the `package` stage's `--game-files compress` mode (ADR 0020).

Each game file becomes one container with the same name. The game reads it through `ZpackVfs`
(src/kshim/zpack_vfs.hpp), which serves the original bytes with random access, so the path mapping is unchanged.
The format (version 1, all integers little-endian) is specified in docs/adr/0020-install-size.md, section
"Container format (version 1)":

    header   96 bytes   magic "NGBZ", version, header size, codec, block shift, flags, block count,
                        original size, data offset, SHA-256 of the original file, CRC-32 of the block table,
                        24 reserved zero bytes, CRC-32 of header bytes 0..91
    table    16 bytes per block: u64 offset of the stored block in the container,
                        u32 stored length (bit 31 set = stored raw), u32 CRC-32 of the decoded block
    data     the stored blocks; each zstd block is one complete zstd frame, decodable on its own

Blocks are 128 KiB (block shift 17) except the last. A block is stored as zstd only if that saves at least 3 %;
otherwise it is stored raw. Identical blocks inside one file are stored once and share a table entry's offset.

This module is standalone (standard library only, plus a zstd backend), so `ngb build` can run it as a script
inside the hash-locked virtualenv from deps/zpack-requirements.txt when the current Python has no zstd. Backends,
in order: `compression.zstd` (Python 3.14+ standard library), `zstandard` (BSD-3-Clause), the `zstd` command-line
tool. All three wrap libzstd (BSD-3-Clause); see docs/ATTRIBUTION.md.

Command line (local use on the player's own files; prints totals only):
    python zpack.py pack-tree SRC_DIR DST_DIR [--level 19] [--jobs N]
    python zpack.py pack SRC DST | unpack SRC DST | verify CONTAINER [ORIGINAL]
"""
from __future__ import annotations

import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import time
import zlib
from typing import Callable, Dict, List, Optional, Tuple

MAGIC = b"NGBZ"
VERSION = 1
HEADER_SIZE = 96
ENTRY_SIZE = 16
CODEC_ZSTD = 1
DEFAULT_SHIFT = 17          # 128 KiB blocks
MIN_SHIFT, MAX_SHIFT = 12, 24
DEFAULT_LEVEL = 19
RAW_FLAG = 0x80000000
LEN_MASK = 0x7FFFFFFF
MIN_SAVING_PCT = 3          # store compressed only if it saves at least this much
_HDR = struct.Struct("<4sHHBBHIQQ32sI24sI")
_ENT = struct.Struct("<QII")
assert _HDR.size == HEADER_SIZE and _ENT.size == ENTRY_SIZE


class ZpackError(RuntimeError):
    pass


def crc32(b: bytes) -> int:
    return zlib.crc32(b) & 0xFFFFFFFF


# ---- zstd backends ----------------------------------------------------------------------------------------------

class Backend:
    """compress(data, level) -> one complete zstd frame; decompress(frame, size) -> exactly `size` bytes."""
    name = "none"

    def compress(self, data: bytes, level: int) -> bytes:
        raise NotImplementedError

    def decompress(self, frame: bytes, size: int) -> bytes:
        raise NotImplementedError


class StdlibBackend(Backend):
    name = "compression.zstd"

    def __init__(self):
        from compression import zstd  # type: ignore  # Python 3.14+ (PEP 784)
        self._z = zstd

    def compress(self, data, level):
        return self._z.compress(data, level=level)

    def decompress(self, frame, size):
        return self._z.decompress(frame)


class ZstandardBackend(Backend):
    name = "zstandard"

    def __init__(self):
        import zstandard  # type: ignore
        self._m = zstandard

    def compress(self, data, level):
        # A compressor object is not thread-safe; make one per call (cheap next to level-19 work).
        return self._m.ZstdCompressor(level=level, write_checksum=False, write_content_size=True).compress(data)

    def decompress(self, frame, size):
        return self._m.ZstdDecompressor().decompress(frame, max_output_size=size)


class CliBackend(Backend):
    name = "zstd-cli"

    def __init__(self, exe: str):
        self.exe = exe

    def _run(self, args: List[str], data: bytes) -> bytes:
        r = subprocess.run([self.exe, "-q", "-c"] + args, input=data, capture_output=True)
        if r.returncode != 0:
            raise ZpackError("zstd command failed (exit %d): %s" % (r.returncode, r.stderr.decode(errors="replace")[-300:]))
        return r.stdout

    def compress(self, data, level):
        lv = ["--ultra", "-%d" % level] if level > 19 else ["-%d" % level]
        return self._run(lv + ["--no-check", "--stream-size=%d" % len(data)], data)

    def decompress(self, frame, size):
        return self._run(["-d"], frame)


def find_backend(which: Callable[[str], Optional[str]] = shutil.which) -> Optional[Backend]:
    for cls in (StdlibBackend, ZstandardBackend):
        try:
            return cls()
        except ImportError:
            pass
    exe = which("zstd")
    return CliBackend(exe) if exe else None


# ---- writer -----------------------------------------------------------------------------------------------------

def _encode_block(backend: Backend, raw: bytes, level: int) -> Tuple[bytes, bool]:
    c = backend.compress(raw, level)
    if len(c) * 100 <= len(raw) * (100 - MIN_SAVING_PCT):
        return c, False
    return raw, True


def pack_file(src: str, dst: str, backend: Backend, level: int = DEFAULT_LEVEL, shift: int = DEFAULT_SHIFT,
              pool: Optional[concurrent.futures.Executor] = None, batch: int = 64) -> Tuple[int, int]:
    """Write the container for `src` to `dst`. Returns (original bytes, container bytes)."""
    if not MIN_SHIFT <= shift <= MAX_SHIFT:
        raise ZpackError("block shift %d outside %d..%d" % (shift, MIN_SHIFT, MAX_SHIFT))
    bs = 1 << shift
    size = os.path.getsize(src)
    count = (size + bs - 1) // bs
    data_off = HEADER_SIZE + ENTRY_SIZE * count
    table: List[Tuple[int, int, int]] = []
    seen: Dict[bytes, Tuple[int, int]] = {}     # block digest -> (offset, stored length | flag)
    sha = hashlib.sha256()
    tmp = dst + ".zpack-tmp"
    mapper = pool.map if pool is not None else map
    try:
        with open(src, "rb") as fi, open(tmp, "wb") as fo:
            fo.write(b"\0" * data_off)
            pos = data_off
            done = 0
            while done < count:
                raws = []
                for _ in range(min(batch, count - done)):
                    b = fi.read(bs)
                    if not b:
                        raise ZpackError("%s shrank while it was being packed" % src)
                    raws.append(b)
                done += len(raws)
                todo = []
                keys = []
                for raw in raws:
                    sha.update(raw)
                    k = hashlib.blake2b(raw, digest_size=20).digest()
                    keys.append(k)
                    todo.append(raw if k not in seen else None)
                enc = list(mapper(lambda r: None if r is None else _encode_block(backend, r, level), todo))
                for raw, k, e in zip(raws, keys, enc):
                    if k in seen:
                        off, word = seen[k]
                    else:
                        stored, is_raw = e
                        off, word = pos, len(stored) | (RAW_FLAG if is_raw else 0)
                        fo.write(stored)
                        pos += len(stored)
                        seen[k] = (off, word)
                    table.append((off, word, crc32(raw)))
            if fi.read(1):
                raise ZpackError("%s grew while it was being packed" % src)
            tbl = b"".join(_ENT.pack(*t) for t in table)
            hdr = _HDR.pack(MAGIC, VERSION, HEADER_SIZE, CODEC_ZSTD, shift, 0, count, size, data_off, sha.digest(),
                            crc32(tbl), b"\0" * 24, 0)
            hdr = hdr[:92] + struct.pack("<I", crc32(hdr[:92]))
            fo.seek(0)
            fo.write(hdr)
            fo.write(tbl)
        os.replace(tmp, dst)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    return size, pos


# ---- reader -----------------------------------------------------------------------------------------------------

class Header:
    __slots__ = ("codec", "shift", "count", "size", "data_off", "sha256", "table")


def parse(buf_head: bytes, read_table: Callable[[int, int], bytes], container_size: int) -> Header:
    """Validate a container header and its table. Mirrors ZpackVfs's checks (src/kshim/zpack_vfs.cpp)."""
    if len(buf_head) < HEADER_SIZE:
        raise ZpackError("truncated header")
    f = _HDR.unpack(buf_head[:HEADER_SIZE])
    magic, ver, hsize, codec, shift, flags, count, size, data_off, sha, tcrc, reserved, hcrc = f
    if magic != MAGIC:
        raise ZpackError("bad magic")
    if crc32(buf_head[:92]) != hcrc:
        raise ZpackError("header checksum mismatch")
    if ver != VERSION or hsize != HEADER_SIZE:
        raise ZpackError("unsupported version %d / header size %d" % (ver, hsize))
    if codec != CODEC_ZSTD or flags != 0 or reserved != b"\0" * 24:
        raise ZpackError("unsupported codec %d or flags %#x" % (codec, flags))
    if not MIN_SHIFT <= shift <= MAX_SHIFT:
        raise ZpackError("bad block shift %d" % shift)
    bs = 1 << shift
    if count != (size + bs - 1) // bs:
        raise ZpackError("block count %d does not match size %d" % (count, size))
    if data_off < HEADER_SIZE + ENTRY_SIZE * count or data_off > container_size:
        raise ZpackError("bad data offset")
    tbl = read_table(HEADER_SIZE, ENTRY_SIZE * count)
    if len(tbl) != ENTRY_SIZE * count:
        raise ZpackError("truncated block table")
    if crc32(tbl) != tcrc:
        raise ZpackError("block table checksum mismatch")
    entries = []
    for i in range(count):
        off, word, bcrc = _ENT.unpack_from(tbl, i * ENTRY_SIZE)
        n = word & LEN_MASK
        want = min(bs, size - i * bs)
        if off < data_off or off + n > container_size:
            raise ZpackError("block %d lies outside the container" % i)
        if (n != want) if word & RAW_FLAG else not 0 < n < want:
            raise ZpackError("block %d has a bad stored length" % i)
        entries.append((off, word, bcrc))
    h = Header()
    h.codec, h.shift, h.count, h.size, h.data_off, h.sha256, h.table = codec, shift, count, size, data_off, sha, entries
    return h


class Reader:
    def __init__(self, path: str, backend: Backend):
        self.fh = open(path, "rb")
        self.backend = backend
        try:
            csize = os.fstat(self.fh.fileno()).st_size
            self.h = parse(self.fh.read(HEADER_SIZE), self._pread, csize)
        except BaseException:
            self.fh.close()
            raise
        self.size = self.h.size

    def _pread(self, off: int, n: int) -> bytes:
        self.fh.seek(off)
        return self.fh.read(n)

    def close(self):
        self.fh.close()

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()

    def block(self, i: int) -> bytes:
        bs = 1 << self.h.shift
        want = min(bs, self.size - i * bs)
        off, word, bcrc = self.h.table[i]
        stored = self._pread(off, word & LEN_MASK)
        if len(stored) != word & LEN_MASK:
            raise ZpackError("block %d is truncated" % i)
        try:
            out = stored if word & RAW_FLAG else self.backend.decompress(stored, want)
        except ZpackError:
            raise
        except Exception as e:      # each backend raises its own error type for a bad frame
            raise ZpackError("block %d does not decode: %s" % (i, e))
        if len(out) != want or crc32(out) != bcrc:
            raise ZpackError("block %d is corrupt (size or CRC-32 mismatch)" % i)
        return out

    def read(self, off: int, n: int) -> bytes:
        if off >= self.size or n <= 0:
            return b""
        n = min(n, self.size - off)
        bs = 1 << self.h.shift
        out = bytearray()
        i = off // bs
        while len(out) < n:
            b = self.block(i)
            s = (off + len(out)) - i * bs
            out += b[s:s + n - len(out)]
            i += 1
        return bytes(out)


def is_container(path: str) -> bool:
    try:
        with open(path, "rb") as fh:
            return fh.read(4) == MAGIC
    except OSError:
        return False


def unpack_file(src: str, dst: str, backend: Backend) -> int:
    with Reader(src, backend) as r, open(dst, "wb") as fo:
        sha = hashlib.sha256()
        for i in range(r.h.count):
            b = r.block(i)
            sha.update(b)
            fo.write(b)
        if sha.digest() != r.h.sha256:
            raise ZpackError("SHA-256 of the decoded file does not match the header")
        return r.size


def verify_file(container: str, backend: Backend, original: Optional[str] = None) -> str:
    """Decode every block, check the CRCs and the whole-file SHA-256 (and against `original` if given)."""
    with Reader(container, backend) as r:
        sha = hashlib.sha256()
        for i in range(r.h.count):
            sha.update(r.block(i))
        if sha.digest() != r.h.sha256:
            raise ZpackError("SHA-256 of the decoded file does not match the header")
    if original is not None:
        h = hashlib.sha256()
        with open(original, "rb") as fh:
            for b in iter(lambda: fh.read(1 << 20), b""):
                h.update(b)
        if h.digest() != sha.digest():
            raise ZpackError("decoded file differs from the original")
    return sha.hexdigest()


# ---- trees ------------------------------------------------------------------------------------------------------

def pack_tree(src_root: str, dst_root: str, backend: Backend, level: int = DEFAULT_LEVEL,
              jobs: Optional[int] = None, shift: int = DEFAULT_SHIFT) -> Dict:
    """Pack every regular file under src_root into the same relative path under dst_root. Totals only."""
    t0 = time.monotonic()
    files = orig = stored = 0
    jobs = jobs or os.cpu_count() or 1
    src_root = os.path.realpath(src_root)
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        for dirpath, dirnames, filenames in os.walk(src_root):
            dirnames.sort()
            rel = os.path.relpath(dirpath, src_root)
            out = dst_root if rel == "." else os.path.join(dst_root, rel)
            os.makedirs(out, exist_ok=True)
            for f in sorted(filenames):
                sp = os.path.join(dirpath, f)
                if os.path.islink(sp):
                    continue
                a, b = pack_file(sp, os.path.join(out, f), backend, level, shift, pool)
                files += 1
                orig += a
                stored += b
    return {"files": files, "original_bytes": orig, "stored_bytes": stored, "seconds": round(time.monotonic() - t0, 1),
            "backend": backend.name, "level": level, "block_shift": shift}


# ---- hash-locked virtualenv fallback ----------------------------------------------------------------------------

REQUIREMENTS_FILE = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
                                 "deps", "zpack-requirements.txt")


def _req_digest(path: str = REQUIREMENTS_FILE) -> str:
    with open(path, "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


def ensure_venv(cache_dir: str, offline: bool, log: Callable[[str], None] = lambda s: None,
                run=subprocess.run) -> str:
    """Make (once) <cache>/venv/zpack-<digest12>/ with deps/zpack-requirements.txt; return its python."""
    venv = os.path.join(cache_dir, "venv", "zpack-" + _req_digest()[:12])
    py = os.path.join(venv, "Scripts", "python.exe") if os.name == "nt" else os.path.join(venv, "bin", "python")
    stamp = os.path.join(venv, "ngb-zpack-ok")
    if os.path.isfile(stamp) and os.path.isfile(py):
        return py
    if offline:
        raise ZpackError("offline mode and no zstd encoder: install the zstd command line tool, use Python 3.14+, "
                         "or run once online so %s can be installed into %s" % (REQUIREMENTS_FILE, venv))
    log("making the zpack virtualenv %s (zstandard, hash-locked)" % venv)
    shutil.rmtree(venv, ignore_errors=True)
    os.makedirs(os.path.dirname(venv), exist_ok=True)
    env = {k: v for k, v in os.environ.items() if not (k.upper().startswith("PYTHON") or k.upper().startswith("PIP_"))}
    for cmd in ([sys.executable, "-m", "venv", venv],
                [py, "-m", "pip", "install", "--isolated", "--quiet", "--disable-pip-version-check",
                 "--require-hashes", "--only-binary=:all:", "-r", REQUIREMENTS_FILE]):
        r = run(cmd, capture_output=True, text=True, env=env)
        if r.returncode != 0:
            raise ZpackError("`%s` failed (exit %d): %s" % (" ".join(cmd), r.returncode,
                                                           (r.stderr or r.stdout or "").strip()[-800:]))
    with open(stamp, "w") as fh:
        fh.write("ok\n")
    return py


def pack_tree_any(src_root: str, dst_root: str, cache_dir: str, offline: bool = False, level: int = DEFAULT_LEVEL,
                  log: Callable[[str], None] = lambda s: None) -> Dict:
    """pack_tree with the first backend found here, else inside the hash-locked virtualenv (as a subprocess)."""
    be = find_backend()
    if be is not None:
        log("zpack: zstd backend %s, level %d" % (be.name, level))
        return pack_tree(src_root, dst_root, be, level)
    py = ensure_venv(cache_dir, offline, log)
    log("zpack: zstd backend zstandard (virtualenv %s), level %d" % (os.path.dirname(os.path.dirname(py)), level))
    src_root, dst_root = os.path.realpath(src_root), os.path.realpath(dst_root)
    os.makedirs(dst_root, exist_ok=True)
    r = subprocess.run([py, "-I", "-B", os.path.abspath(__file__), "pack-tree", src_root, dst_root,
                        "--level", str(level), "--json"], capture_output=True, text=True,
                       cwd=os.path.commonpath([src_root, dst_root]))
    if r.returncode != 0:
        raise ZpackError("zpack in the virtualenv failed (exit %d): %s" % (r.returncode, (r.stderr or "")[-800:]))
    return json.loads(r.stdout.strip().splitlines()[-1])


def confined(path: str, root: str) -> str:
    """Resolve `path` and require it to lie inside `root`. The command line only touches files below its current
    folder, so a mistyped or injected argument cannot reach elsewhere."""
    if "\0" in path:
        raise ZpackError("path contains a NUL byte")
    base = os.path.realpath(root)
    real = os.path.realpath(os.path.join(base, path))
    if os.path.commonpath([base, real]) != base:
        raise ZpackError("%s is outside the current folder %s; run zpack from a folder that contains it" % (path, base))
    return real


def main(argv: Optional[List[str]] = None) -> int:
    import argparse
    p = argparse.ArgumentParser(prog="zpack", description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("pack-tree")
    s.add_argument("src")
    s.add_argument("dst")
    s.add_argument("--level", type=int, default=DEFAULT_LEVEL)
    s.add_argument("--jobs", type=int)
    s.add_argument("--json", action="store_true")
    for name in ("pack", "unpack"):
        s = sub.add_parser(name)
        s.add_argument("src")
        s.add_argument("dst")
        s.add_argument("--level", type=int, default=DEFAULT_LEVEL)
    s = sub.add_parser("verify")
    s.add_argument("container")
    s.add_argument("original", nargs="?")
    a = p.parse_args(argv)
    be = find_backend()
    if be is None:
        print("no zstd backend: use Python 3.14+, install the zstd tool, or pip install --require-hashes -r %s"
              % REQUIREMENTS_FILE, file=sys.stderr)
        return 2
    try:
        root = os.getcwd()
        if a.cmd == "verify":
            container = confined(a.container, root)
            original = confined(a.original, root) if a.original else None
            print("ok sha256 %s" % verify_file(container, be, original))
            return 0
        src = confined(a.src, root)
        dst = confined(a.dst, root)
        if a.cmd == "pack-tree":
            r = pack_tree(src, dst, be, a.level, a.jobs)
            print(json.dumps(r) if a.json else
                  "%d file(s): %d -> %d bytes in %.1f s (%s, level %d)" % (r["files"], r["original_bytes"],
                                                                            r["stored_bytes"], r["seconds"],
                                                                            r["backend"], r["level"]))
        elif a.cmd == "pack":
            with concurrent.futures.ThreadPoolExecutor() as pool:
                print("%d -> %d bytes" % pack_file(src, dst, be, a.level, pool=pool))
        else:
            print("%d bytes" % unpack_file(src, dst, be))
    except (OSError, ZpackError) as e:
        print("zpack: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
