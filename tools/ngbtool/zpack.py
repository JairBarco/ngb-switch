"""zpack: per-file block container for the `package` stage's `--game-files compress` mode (ADR 0020).

Each game file becomes one container with the same name. The game reads it through `ZpackVfs`
(src/kshim/zpack_vfs.hpp), which serves the original bytes with random access, so the path mapping is unchanged.
The format (version 1, all integers little-endian) is specified in docs/adr/0020-install-size.md, section
"Container format (version 1)"; version 2 (reference blocks: delta and dedupe against blocks of other files, ADR 0034)
is written by `pack_tree(..., version=2)` and read by every function below, v1 and v2 alike:

    header   96 bytes   magic "NGBZ", version, header size, codec, block shift, flags, block count,
                        original size, data offset, SHA-256 of the original file, CRC-32 of the block table,
                        24 reserved zero bytes, CRC-32 of header bytes 0..91
    table    16 bytes per block: u64 offset of the stored block in the container,
                        u32 stored length (bit 31 set = stored raw), u32 CRC-32 of the decoded block
    data     the stored blocks; each zstd block is one complete zstd frame, decodable on its own

Blocks are 128 KiB (block shift 17) except the last. A block is stored as zstd only if that saves at least 3 %;
otherwise it is stored raw. Identical blocks inside one file are stored once and share a table entry's offset.

This module is standalone (standard library only, plus a zstd backend), so `ngb build` can import it by file path
inside the hash-locked virtualenv from deps/zpack-requirements.txt when the current Python has no zstd. Backends,
in order: `compression.zstd` (Python 3.14+ standard library), `zstandard` (BSD-3-Clause), the `zstd` command-line
tool. All three wrap libzstd (BSD-3-Clause); see docs/ATTRIBUTION.md.

There is no command line of its own (decision ZPACK-1): packing is reached only through
`ngb build`/`ngb package --game-files compress`, which validate their input and output folders.
"""
from __future__ import annotations

import collections
import concurrent.futures
import fnmatch
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from typing import Callable, Dict, List, Optional, Tuple

MAGIC = b"NGBZ"
VERSION = 1                 # the layout `pack_file` writes
VERSION_2 = 2               # ADR 0034: 24-byte entries, reference and duplicate blocks, base table
DEFAULT_VERSION = 1
HEADER_SIZE = 96
ENTRY_SIZE = 16
ENTRY_SIZE_2 = 24
KIND_RAW, KIND_ZSTD, KIND_REF, KIND_DUP = 0, 1, 2, 3
SELF_SLOT = 0xFFFF
CHUNK = 2048                # fingerprint chunk (ADR 0034 5.1)
MIN_VOTES = 2
MAX_BASE_PATH = 1024
CODEC_ZSTD = 1
DEFAULT_SHIFT = 17          # 128 KiB blocks
MIN_SHIFT, MAX_SHIFT = 12, 24
DEFAULT_LEVEL = 19
RAW_FLAG = 0x80000000
LEN_MASK = 0x7FFFFFFF
MIN_SAVING_PCT = 3          # store compressed only if it saves at least this much
_HDR = struct.Struct("<4sHHBBHIQQ32sI24sI")
_ENT = struct.Struct("<QII")
_HDR2 = struct.Struct("<4sHHBBHIQQ32sIIIHH12sI")
_ENT2 = struct.Struct("<QIIBBHI")
_BASE_ROW = struct.Struct("<Q32sBBH")       # size, SHA-256, shift, reserved, path length; then the path
assert _HDR.size == HEADER_SIZE and _ENT.size == ENTRY_SIZE
assert _HDR2.size == HEADER_SIZE and _ENT2.size == ENTRY_SIZE_2 and _BASE_ROW.size == 44


class ZpackError(RuntimeError):
    pass


def crc32(b: bytes) -> int:
    return zlib.crc32(b) & 0xFFFFFFFF


# ---- zstd backends ----------------------------------------------------------------------------------------------

class Backend:
    """compress(data, level, prefix=None) -> one complete zstd frame; decompress(frame, size, prefix=None) -> exactly
    `size` bytes. `prefix` is raw content the frame is coded against (zstd "prefix", dictionary ID 0); the decoder must
    be given the same bytes (ADR 0034 section 6)."""
    name = "none"

    def compress(self, data: bytes, level: int, prefix: Optional[bytes] = None) -> bytes:
        raise NotImplementedError

    def decompress(self, frame: bytes, size: int, prefix: Optional[bytes] = None) -> bytes:
        raise NotImplementedError


class StdlibBackend(Backend):
    name = "compression.zstd"

    def __init__(self):
        from compression import zstd  # type: ignore  # Python 3.14+ (PEP 784)
        self._z = zstd

    def _prefix(self, prefix):
        return self._z.ZstdDict(prefix, is_raw=True).as_prefix if prefix else None

    def compress(self, data, level, prefix=None):
        return self._z.compress(data, level=level, zstd_dict=self._prefix(prefix))

    def decompress(self, frame, size, prefix=None):
        return self._z.decompress(frame, zstd_dict=self._prefix(prefix))


class ZstandardBackend(Backend):
    name = "zstandard"

    def __init__(self):
        import zstandard  # type: ignore
        self._m = zstandard

    def _dict(self, prefix):
        return self._m.ZstdCompressionDict(prefix, dict_type=self._m.DICT_TYPE_RAWCONTENT) if prefix else None

    def compress(self, data, level, prefix=None):
        # A compressor object is not thread-safe; make one per call (cheap next to level-19 work).
        return self._m.ZstdCompressor(level=level, write_checksum=False, write_content_size=True,
                                      dict_data=self._dict(prefix)).compress(data)

    def decompress(self, frame, size, prefix=None):
        return self._m.ZstdDecompressor(dict_data=self._dict(prefix)).decompress(frame, max_output_size=size)


class CliBackend(Backend):
    name = "zstd-cli"

    def __init__(self, exe: str):
        self.exe = exe

    def _run(self, args: List[str], data: bytes, prefix: Optional[bytes] = None) -> bytes:
        tmp = None
        try:
            if prefix:      # slow fallback: the prefix goes through a temporary file (--patch-from)
                fd, tmp = tempfile.mkstemp(prefix="ngb-zpack-prefix-")
                with os.fdopen(fd, "wb") as fh:
                    fh.write(prefix)
                args = args + ["--patch-from=" + tmp]
            r = subprocess.run([self.exe, "-q", "-c"] + args, input=data, capture_output=True)
        finally:
            if tmp:
                try:
                    os.unlink(tmp)
                except OSError:
                    pass
        if r.returncode != 0:
            raise ZpackError("zstd command failed (exit %d): %s" % (r.returncode, r.stderr.decode(errors="replace")[-300:]))
        return r.stdout

    def compress(self, data, level, prefix=None):
        lv = ["--ultra", "-%d" % level] if level > 19 else ["-%d" % level]
        return self._run(lv + ["--no-check", "--stream-size=%d" % len(data)], data, prefix)

    def decompress(self, frame, size, prefix=None):
        return self._run(["-d"], frame, prefix)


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
              pool: Optional[concurrent.futures.Executor] = None, batch: int = 64, store_raw: bool = False) -> Tuple[int, int]:
    """Write the container for `src` to `dst`. Returns (original bytes, container bytes). store_raw: every block stored
    uncompressed (POLICY_RAW)."""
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
                enc = list(mapper(lambda r: None if r is None else ((r, True) if store_raw else _encode_block(backend, r, level)),
                                  todo))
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
    """A validated container header. `table` rows are (offset, stored length, CRC-32, kind, span, slot, base block)
    for both versions (v1: kind 0 raw or 1 zstd, the other fields 0); `bases` rows are (path, original size, SHA-256,
    block shift), in slot order (empty for v1)."""
    __slots__ = ("version", "flags", "codec", "shift", "count", "size", "data_off", "sha256", "table", "bases",
                 "base_table_len")


def _base_path_problem(path: str) -> Optional[str]:
    """The path rules of ADR 0034 2.3 (relative, '/'-separated, no empty, '.' or '..' component)."""
    raw = path.encode("utf-8", "surrogatepass")
    if not 1 <= len(raw) <= MAX_BASE_PATH:
        return "length outside 1..%d" % MAX_BASE_PATH
    if path.startswith("/") or "\\" in path:
        return "not a relative '/'-separated path"
    if any(c in ("", ".", "..") for c in path.split("/")):
        return "empty, '.' or '..' component"
    return None


def encode_bases(bases) -> bytes:
    out = bytearray()
    for path, size, sha, shift in bases:
        pb = path.encode("utf-8")
        row = _BASE_ROW.pack(size, sha, shift, 0, len(pb)) + pb
        out += row + b"\0" * (-len(row) % 8)
    return bytes(out)


def _parse_bases(buf: bytes, count: int) -> List[Tuple[str, int, bytes, int]]:
    rows = []
    pos = 0
    last = None
    for i in range(count):
        if pos + _BASE_ROW.size > len(buf):
            raise ZpackError("base table is truncated")
        size, sha, shift, res, n = _BASE_ROW.unpack_from(buf, pos)
        end = pos + _BASE_ROW.size + n
        padded = end + (-end % 8)
        if res or not 1 <= n <= MAX_BASE_PATH or padded > len(buf) or any(buf[end:padded]):
            raise ZpackError("base table row %d is malformed" % i)
        pb = buf[pos + _BASE_ROW.size:end]
        try:
            path = pb.decode("utf-8")
        except UnicodeDecodeError:
            raise ZpackError("base table row %d: path is not UTF-8" % i)
        why = _base_path_problem(path)
        if why:
            raise ZpackError("base table row %d: bad path (%s)" % (i, why))
        if last is not None and pb <= last:
            raise ZpackError("base table rows are not sorted by path")
        if not MIN_SHIFT <= shift <= MAX_SHIFT:
            raise ZpackError("base table row %d: bad block shift %d" % (i, shift))
        last = pb
        rows.append((path, size, bytes(sha), shift))
        pos = padded
    if pos != len(buf):
        raise ZpackError("base table has %d stray bytes" % (len(buf) - pos))
    return rows


def parse(buf_head: bytes, read_table: Callable[[int, int], bytes], container_size: int) -> Header:
    """Validate a container header, block table and base table (both versions). Mirrors ZpackVfs's checks
    (src/kshim/zpack_vfs.cpp). `read_table(offset, n)` reads n bytes of the container at offset."""
    if len(buf_head) < HEADER_SIZE:
        raise ZpackError("truncated header")
    magic, ver, hsize = struct.unpack_from("<4sHH", buf_head, 0)
    if magic != MAGIC:
        raise ZpackError("bad magic")
    if crc32(buf_head[:92]) != struct.unpack_from("<I", buf_head, 92)[0]:
        raise ZpackError("header checksum mismatch")
    if ver not in (VERSION, VERSION_2) or hsize != HEADER_SIZE:
        raise ZpackError("unsupported version %d / header size %d" % (ver, hsize))
    if ver == VERSION:
        (_, _, _, codec, shift, flags, count, size, data_off, sha, tcrc, reserved, _) = _HDR.unpack(buf_head[:HEADER_SIZE])
        esize, btlen, bcrc, bcount = ENTRY_SIZE, 0, 0, 0
        if flags != 0 or reserved != b"\0" * 24:
            raise ZpackError("unsupported codec %d or flags %#x" % (codec, flags))
    else:
        (_, _, _, codec, shift, flags, count, size, data_off, sha, tcrc, btlen, bcrc, bcount, esize, reserved,
         _) = _HDR2.unpack(buf_head[:HEADER_SIZE])
        if esize != ENTRY_SIZE_2:
            raise ZpackError("unsupported block entry size %d" % esize)
        if flags & ~1 or reserved != b"\0" * 12:
            raise ZpackError("unsupported flags %#x or reserved bytes are not zero" % flags)
    if codec != CODEC_ZSTD:
        raise ZpackError("unsupported codec %d or flags %#x" % (codec, flags))
    if not MIN_SHIFT <= shift <= MAX_SHIFT:
        raise ZpackError("bad block shift %d" % shift)
    bs = 1 << shift
    if count != (size + bs - 1) // bs:
        raise ZpackError("block count %d does not match size %d" % (count, size))
    if data_off < HEADER_SIZE + esize * count + btlen or data_off > container_size:
        raise ZpackError("bad data offset")
    tbl = read_table(HEADER_SIZE, esize * count)
    if len(tbl) != esize * count:
        raise ZpackError("truncated block table")
    if crc32(tbl) != tcrc:
        raise ZpackError("block table checksum mismatch")
    bases: List[Tuple[str, int, bytes, int]] = []
    if ver == VERSION_2:
        if (btlen == 0) != (bcount == 0) or btlen % 8 or (btlen == 0 and bcrc != 0):
            raise ZpackError("bad base table length or count")
        if btlen:
            bt = read_table(HEADER_SIZE + esize * count, btlen)
            if len(bt) != btlen:
                raise ZpackError("truncated base table")
            if crc32(bt) != bcrc:
                raise ZpackError("base table checksum mismatch")
            bases = _parse_bases(bt, bcount)
            for b in bases:
                if b[3] != shift:
                    raise ZpackError("base %s has a different block shift" % b[0])
    rows = []
    has_ref = False
    for i in range(count):
        if ver == VERSION:
            off, word, bcrc_i = _ENT.unpack_from(tbl, i * esize)
            n = word & LEN_MASK
            kind = KIND_RAW if word & RAW_FLAG else KIND_ZSTD
            span = slot = blk = 0
        else:
            off, n, bcrc_i, kind, span, slot, blk = _ENT2.unpack_from(tbl, i * esize)
        want = min(bs, size - i * bs)
        if kind > KIND_DUP:
            raise ZpackError("block %d has an unknown kind %d" % (i, kind))
        if kind in (KIND_RAW, KIND_ZSTD):
            if span or slot or blk:
                raise ZpackError("block %d: reference fields set on a plain block" % i)
        else:
            has_ref = True
            if span != (1 if kind == KIND_REF else 0):
                raise ZpackError("block %d has a bad span %d" % (i, span))
            if slot != SELF_SLOT and slot >= len(bases):
                raise ZpackError("block %d names base slot %d of %d" % (i, slot, len(bases)))
            if slot == SELF_SLOT and blk >= count:
                raise ZpackError("block %d: self reference past the block count" % i)
        if kind == KIND_DUP:
            if off or n:
                raise ZpackError("block %d is a duplicate but has stored bytes" % i)
        else:
            if off < data_off or off + n > container_size:
                raise ZpackError("block %d lies outside the container" % i)
            if (n != want) if kind == KIND_RAW else not 0 < n < want:
                raise ZpackError("block %d has a bad stored length" % i)
        rows.append((off, n, bcrc_i, kind, span, slot, blk))
    if ver == VERSION_2:
        if bool(flags & 1) != has_ref:
            raise ZpackError("flags do not match the reference blocks")
        for i, (off, n, crc_i, kind, span, slot, blk) in enumerate(rows):
            if kind >= KIND_REF and slot == SELF_SLOT:
                t = rows[blk]
                if t[3] >= KIND_REF:
                    raise ZpackError("block %d: reference to a reference (block %d)" % (i, blk))
                if kind == KIND_DUP and (min(bs, size - blk * bs) != min(bs, size - i * bs) or t[2] != crc_i):
                    raise ZpackError("block %d: duplicate differs from its target in length or CRC-32" % i)
    h = Header()
    h.version, h.flags, h.codec, h.shift, h.count, h.size, h.data_off, h.sha256 = ver, flags, codec, shift, count, size, data_off, sha
    h.table, h.bases, h.base_table_len = rows, bases, btlen
    return h


class Reader:
    """Reads one container. `root` is the game root (the folder the packer was run on, `game/` in a package): needed
    only for v2 containers that name base files."""

    def __init__(self, path: str, backend: Backend, root: Optional[str] = None):
        self.path = path
        self.root = root
        self.fh = open(path, "rb")
        self.backend = backend
        self._bases: Dict[int, "Reader"] = {}
        try:
            csize = os.fstat(self.fh.fileno()).st_size
            self.h = parse(self.fh.read(HEADER_SIZE), self._pread, csize)
        except BaseException:
            self.fh.close()
            raise
        self.rows = self.h.table
        if self.h.version == VERSION:      # v1 callers read (offset, length | RAW_FLAG, crc) triples from r.h.table
            self.h.table = [(o, n | (RAW_FLAG if k == KIND_RAW else 0), c) for o, n, c, k, _, _, _ in self.rows]
        self.size = self.h.size

    def _pread(self, off: int, n: int) -> bytes:
        self.fh.seek(off)
        return self.fh.read(n)

    def close(self):
        for b in self._bases.values():
            b.close()
        self._bases = {}
        self.fh.close()

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()

    def _want(self, i: int) -> int:
        bs = 1 << self.h.shift
        return min(bs, self.size - i * bs)

    def _frame(self, i: int, prefix: Optional[bytes] = None) -> bytes:
        off, n, bcrc, kind, _, _, _ = self.rows[i]
        want = self._want(i)
        stored = self._pread(off, n)
        if len(stored) != n:
            raise ZpackError("block %d is truncated" % i)
        try:
            if kind == KIND_RAW:
                out = stored
            elif prefix is None:
                out = self.backend.decompress(stored, want)
            else:
                out = self.backend.decompress(stored, want, prefix)
        except ZpackError:
            raise
        except Exception as e:      # each backend raises its own error type for a bad frame
            raise ZpackError("block %d does not decode: %s" % (i, e))
        if len(out) != want or crc32(out) != bcrc:
            raise ZpackError("block %d is corrupt (size or CRC-32 mismatch)" % i)
        return out

    def _base_reader(self, slot: int) -> "Reader":
        r = self._bases.get(slot)
        if r is not None:
            return r
        path, size, sha, shift = self.h.bases[slot]
        if self.root is None:
            raise ZpackError("%s refers to base %s: pass the game root to read it" % (self.path, path))
        fp = os.path.join(self.root, *path.split("/"))
        if os.path.realpath(fp) == os.path.realpath(self.path):
            raise ZpackError("base %s is the container itself" % path)
        try:
            r = Reader(fp, self.backend)
        except OSError as e:
            raise ZpackError("base %s cannot be opened: %s" % (path, e))
        except ZpackError as e:
            raise ZpackError("base %s is not a usable container: %s" % (path, e))
        if (r.h.size, r.h.sha256, r.h.shift) != (size, sha, shift):
            r.close()
            raise ZpackError("base %s does not match what %s was packed against (size, SHA-256 or block shift)"
                             % (path, os.path.basename(self.path)))
        self._bases[slot] = r
        return r

    def _plain_target(self, slot: int, blk: int) -> bytes:
        """Decoded bytes of the (plain) block a reference or duplicate names."""
        r = self if slot == SELF_SLOT else self._base_reader(slot)
        if blk >= r.h.count:
            raise ZpackError("base block %d is past the end of the base" % blk)
        if r.rows[blk][3] >= KIND_REF:
            raise ZpackError("reference to a reference (block %d of %s)" % (blk, "this container" if r is self else r.path))
        return r._frame(blk)

    def block(self, i: int) -> bytes:
        off, n, bcrc, kind, _, slot, blk = self.rows[i]
        if kind <= KIND_ZSTD:
            return self._frame(i)
        base = self._plain_target(slot, blk)
        if kind == KIND_REF:
            return self._frame(i, base)
        if len(base) != self._want(i) or crc32(base) != bcrc:
            raise ZpackError("block %d: duplicate differs from its base block" % i)
        return base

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


def read_header(path: str) -> Header:
    """Parse and validate a container's header and block table (no decoding). Raises ZpackError."""
    with open(path, "rb") as fh:
        csize = os.fstat(fh.fileno()).st_size

        def pread(off: int, n: int) -> bytes:
            fh.seek(off)
            return fh.read(n)

        return parse(pread(0, HEADER_SIZE), pread, csize)


def is_container(path: str) -> bool:
    try:
        with open(path, "rb") as fh:
            return fh.read(4) == MAGIC
    except OSError:
        return False


def unpack_file(src: str, dst: str, backend: Backend, root: Optional[str] = None) -> int:
    with Reader(src, backend, root) as r, open(dst, "wb") as fo:
        sha = hashlib.sha256()
        for i in range(r.h.count):
            b = r.block(i)
            sha.update(b)
            fo.write(b)
        if sha.digest() != r.h.sha256:
            raise ZpackError("SHA-256 of the decoded file does not match the header")
        return r.size


def verify_file(container: str, backend: Backend, original: Optional[str] = None, root: Optional[str] = None) -> str:
    """Decode every block, check the CRCs and the whole-file SHA-256 (and against `original` if given). `root` is the
    game root a v2 container's base files are resolved against."""
    with Reader(container, backend, root) as r:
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


# ---- v2 writer (ADR 0034) ---------------------------------------------------------------------------------------

def _read_block(path: str, idx: int, bs: int) -> bytes:
    with open(path, "rb") as fh:
        fh.seek(idx * bs)
        return fh.read(bs)


def _chunk_hashes(raw: bytes) -> List[int]:
    """BLAKE2b-64 of each 2 KiB-aligned 2 KiB chunk of a block, skipping chunks of one repeated byte (5.1.3)."""
    out = []
    for o in range(0, len(raw) - CHUNK + 1, CHUNK):
        c = raw[o:o + CHUNK]
        if c.count(c[:1]) == CHUNK:
            continue
        out.append(int.from_bytes(hashlib.blake2b(c, digest_size=8).digest(), "little"))
    return out


class _V2State:
    """What the packer remembers between the files of one tree (all decisions are made in file and block order)."""

    def __init__(self, backend: Backend, level: int, shift: int, pool):
        self.backend, self.level, self.shift, self.pool = backend, level, shift, pool
        self.blk_index: Dict[Tuple[bytes, int], Tuple[str, int]] = {}   # (digest, length) -> (path, block): plain blocks
        self.chunk_index: Dict[int, int] = {}                           # chunk hash -> first plain block id
        self.blocks: List[Tuple[str, str, int]] = []                    # block id -> (source file, path, block index)
        self.plain: Dict[int, bool] = {}                                # block id -> stored as kind 0 or 1
        self.files: Dict[str, Tuple[int, bytes, int]] = {}              # path -> (size, SHA-256, shift)
        self.refs = self.dups = 0
        self.base_files: set = set()


def _trial(backend: Backend, level: int, raw: bytes, cand_src: str, cand_idx: int, bs: int, plain_len: int):
    """Compress `raw` against the decoded candidate block as prefix; the frame if it is worth a reference, else None."""
    frame = backend.compress(raw, level, _read_block(cand_src, cand_idx, bs))
    if 0 < len(frame) < len(raw) and plain_len - len(frame) >= bs >> 5:
        return frame
    return None


def _prep(args):
    raw, backend, level = args
    return _encode_block(backend, raw, level), _chunk_hashes(raw)


def _pack_file_v2(st: _V2State, src: str, rel: str, dst: str, batch: int = 64, policy: Optional[str] = None) -> Tuple[int, int]:
    """Write the v2 container for `src` (tree path `rel`) to `dst`. Returns (original bytes, container bytes).
    policy POLICY_INDEPENDENT / POLICY_RAW: no block names another file or a prefix (every block decodes on its own;
    same-file duplicates still share bytes), and with POLICY_RAW every block is stored uncompressed."""
    alone = policy in (POLICY_INDEPENDENT, POLICY_RAW)
    shift, bs, backend, level, pool = st.shift, 1 << st.shift, st.backend, st.level, st.pool
    mapper = pool.map if pool is not None else map
    size = os.path.getsize(src)
    count = (size + bs - 1) // bs
    rows: List[list] = []        # [offset in data, stored, crc, kind, span, base path | None, base block]
    seen: Dict[Tuple[bytes, int], int] = {}      # block digest -> first block of this file with it (any kind)
    own_plain: List[Tuple[Tuple[bytes, int], int]] = []
    sha = hashlib.sha256()
    tmp, dtmp = dst + ".zpack-tmp", dst + ".zpack-data"
    pos = 0
    try:
        with open(src, "rb") as fi, open(dtmp, "wb") as fd:
            done = 0
            while done < count:
                raws = []
                for _ in range(min(batch, count - done)):
                    b = fi.read(bs)
                    if not b:
                        raise ZpackError("%s shrank while it was being packed" % src)
                    raws.append(b)
                first = done
                done += len(raws)
                # 1. classify (sequential): same-file duplicate, other-file duplicate, or a block to encode
                cls: List[tuple] = []
                for k, raw in enumerate(raws):
                    sha.update(raw)
                    key = (hashlib.blake2b(raw, digest_size=20).digest(), len(raw))
                    if key in seen:
                        cls.append(("same", seen[key]))
                    elif key in st.blk_index and not alone:
                        cls.append(("dup", st.blk_index[key]))
                        seen[key] = first + k
                    else:
                        cls.append(("enc", key))
                        seen[key] = first + k
                enc_ix = [k for k, c in enumerate(cls) if c[0] == "enc"]
                prepped = dict(zip(enc_ix, mapper(_prep, [(raws[k], backend, level) for k in enc_ix])))
                if policy == POLICY_RAW:
                    prepped = {k: ((raws[k], True), h) for k, (_, h) in prepped.items()}
                # 2. decide (sequential, in block order): candidate by chunk votes, trial compress on the pool
                ids: Dict[int, int] = {}
                by_id: Dict[int, int] = {}
                cand_of: Dict[int, int] = {}
                inserted: Dict[int, List[int]] = {}
                trials: Dict[int, object] = {}
                for k in enc_ix:
                    bid = len(st.blocks)
                    ids[k] = bid
                    by_id[bid] = k
                    st.blocks.append((src, rel, first + k))
                    (stored, is_raw), hashes = prepped[k]
                    votes = collections.Counter()
                    for h in hashes:
                        t = st.chunk_index.get(h)
                        if t is not None:
                            votes[t] += 1
                    cand = None
                    if votes and not alone:
                        cand, n = min(votes.items(), key=lambda kv: (-kv[1], kv[0]))
                        if n < MIN_VOTES:
                            cand = None
                    if cand is not None:
                        # a candidate of this very batch may still be a trial: wait for it, reject it if it became a ref
                        kk = by_id.get(cand)
                        if kk is not None and kk in trials and trials[kk].result() is not None:
                            cand = None
                        if cand is not None and st.plain.get(cand, True) is False:
                            cand = None
                    if cand is not None:
                        csrc, _, cidx = st.blocks[cand]
                        cand_of[k] = cand
                        trials[k] = pool.submit(_trial, backend, level, raws[k], csrc, cidx, bs, len(stored)) \
                            if pool is not None else _Done(_trial(backend, level, raws[k], csrc, cidx, bs, len(stored)))
                    mine = inserted.setdefault(k, [])
                    for h in hashes:
                        if h not in st.chunk_index:
                            st.chunk_index[h] = bid
                            mine.append(h)
                # 3. settle: which trials won; keep the chunk index to plain blocks only
                won = {k: f.result() for k, f in trials.items()}
                lost_any = False
                for k in enc_ix:
                    if won.get(k) is not None:
                        st.plain[ids[k]] = False
                        for h in inserted[k]:
                            del st.chunk_index[h]
                        lost_any = True
                    else:
                        st.plain[ids[k]] = True
                if lost_any:   # a chunk a reference held may still be in a later plain block of this batch
                    for k in enc_ix:
                        if st.plain[ids[k]]:
                            for h in prepped[k][1]:
                                st.chunk_index.setdefault(h, ids[k])
                # 4. emit in block order
                for k, raw in enumerate(raws):
                    c = cls[k]
                    crc = crc32(raw)
                    if c[0] == "same":
                        rows.append(list(rows[c[1]]))
                    elif c[0] == "dup":
                        rows.append([0, 0, crc, KIND_DUP, 0, c[1][0], c[1][1]])
                        st.dups += 1
                    else:
                        frame = won.get(k)
                        if frame is not None:
                            cand = st.blocks[cand_of[k]]
                            rows.append([pos, len(frame), crc, KIND_REF, 1, cand[1], cand[2]])
                            fd.write(frame)
                            pos += len(frame)
                            st.refs += 1
                        else:
                            stored, is_raw = prepped[k][0]
                            rows.append([pos, len(stored), crc, KIND_RAW if is_raw else KIND_ZSTD, 0, None, 0])
                            fd.write(stored)
                            pos += len(stored)
                            own_plain.append((c[1], first + k))
            if fi.read(1):
                raise ZpackError("%s grew while it was being packed" % src)
        # base table: distinct other files, sorted by path; own path means a self reference
        base_paths = sorted({r[5] for r in rows if r[5] is not None and r[5] != rel})
        slot_of = {p: i for i, p in enumerate(base_paths)}
        bases = [(p, st.files[p][0], st.files[p][1], st.files[p][2]) for p in base_paths]
        bt = encode_bases(bases)
        data_off = HEADER_SIZE + ENTRY_SIZE_2 * count + len(bt)
        tbl = bytearray()
        has_ref = False
        for off, n, crc, kind, span, bpath, bblk in rows:
            slot = 0
            if kind >= KIND_REF:
                has_ref = True
                slot = SELF_SLOT if bpath == rel else slot_of[bpath]
            tbl += _ENT2.pack(0 if kind == KIND_DUP else off + data_off, n, crc, kind, span, slot, bblk)
        hdr = _HDR2.pack(MAGIC, VERSION_2, HEADER_SIZE, CODEC_ZSTD, shift, 1 if has_ref else 0, count, size, data_off,
                         sha.digest(), crc32(bytes(tbl)), len(bt), crc32(bt) if bt else 0, len(bases), ENTRY_SIZE_2,
                         b"\0" * 12, 0)
        hdr = hdr[:92] + struct.pack("<I", crc32(hdr[:92]))
        with open(tmp, "wb") as fo, open(dtmp, "rb") as fd:
            fo.write(hdr)
            fo.write(tbl)
            fo.write(bt)
            shutil.copyfileobj(fd, fo, 1 << 20)
        os.replace(tmp, dst)
        os.unlink(dtmp)
    except BaseException:
        for p in (tmp, dtmp):
            try:
                os.unlink(p)
            except OSError:
                pass
        raise
    # the file is final: its plain blocks become candidates for later files, and it may now be named as a base
    st.files[rel] = (size, sha.digest(), shift)
    for key, idx in own_plain:
        st.blk_index.setdefault(key, (rel, idx))
    for r in rows:
        if r[3] >= KIND_REF and r[5] != rel:
            st.base_files.add(r[5])
    return size, data_off + pos


class _Done:
    """A finished future (the no-pool path)."""

    def __init__(self, v):
        self.v = v

    def result(self):
        return self.v


def _test_corrupt_v2(container: str, field: str, value) -> str:
    """Test helper (tools/tests/test_zpack_v2.py): a copy of `container` with one field of entry 0 or of the base table
    changed and every checksum recomputed, so the field itself is what a reader must reject. Returns the copy's path.
    field: slot, block, kind, span, dup_stored (entry 0); base_path (row 0 of the base table); point_at_ref (entry 0
    becomes a self reference to a block that is itself a reference). Not used by the packer."""
    with open(container, "rb") as fh:
        raw = fh.read()
    (_, _, _, codec, shift, flags, count, size, data_off, sha, _, btlen, _, bcount, _, _, _) = _HDR2.unpack(raw[:HEADER_SIZE])
    ents = [list(_ENT2.unpack_from(raw, HEADER_SIZE + ENTRY_SIZE_2 * i)) for i in range(count)]
    bt0 = HEADER_SIZE + ENTRY_SIZE_2 * count
    bases = []
    pos = bt0
    for _ in range(bcount):
        bsz, bsha, bshift, _r, n = _BASE_ROW.unpack_from(raw, pos)
        bases.append([raw[pos + 44:pos + 44 + n].decode(), bsz, bsha, bshift])
        pos += (44 + n + 7) & ~7
    data = raw[data_off:]
    e0 = ents[0]          # [offset, stored, crc, kind, span, slot, block]
    if field == "slot":
        e0[5] = value
    elif field == "block":
        e0[6] = value
    elif field == "kind":
        e0[3] = value
    elif field == "span":
        e0[4] = value
    elif field == "dup_stored":
        e0[3], e0[4], e0[1] = KIND_DUP, 0, value
    elif field == "base_path":
        bases[0][0] = value.decode()
    elif field == "point_at_ref":
        victim = next(i for i in range(1, count) if ents[i][3] == KIND_REF)
        e0[5], e0[6] = SELF_SLOT, victim
    else:
        raise ValueError(field)
    bt = b""
    for p, bsz, bsha, bshift in bases:
        pb = p.encode()
        row = _BASE_ROW.pack(bsz, bsha, bshift, 0, len(pb)) + pb
        bt += row + b"\0" * (-len(row) % 8)
    new_off = HEADER_SIZE + ENTRY_SIZE_2 * count + len(bt)
    tbl = b"".join(_ENT2.pack(0 if e[3] == KIND_DUP else e[0] - data_off + new_off, *e[1:]) for e in ents)
    hdr = _HDR2.pack(MAGIC, VERSION_2, HEADER_SIZE, codec, shift, flags, count, size, new_off, sha, crc32(tbl), len(bt),
                     crc32(bt) if bt else 0, len(bases), ENTRY_SIZE_2, b"\0" * 12, 0)
    hdr = hdr[:92] + struct.pack("<I", crc32(hdr[:92]))
    fd, out = tempfile.mkstemp(prefix="corrupt-", suffix=".zpack", dir=os.path.dirname(os.path.abspath(container)))
    with os.fdopen(fd, "wb") as fh:
        fh.write(hdr + tbl + bt + data)
    return out


# ---- trees ------------------------------------------------------------------------------------------------------

POLICY_INDEPENDENT = "independent"   # every block decodes on its own (no reference to another file or a prefix)
POLICY_RAW = "raw"                   # independent and stored uncompressed (no decode at all; byte-identical either way)
POLICIES = (POLICY_INDEPENDENT, POLICY_RAW)


def parse_policy(text: str) -> List[Tuple[str, str]]:
    """RC12 5.1 latency policy file: one rule per line, `<independent|raw> <glob>` (relative tree path, '/', matched
    case-insensitively with fnmatch), '#' comments. The first matching rule wins. Local only: the globs name game files."""
    rules = []
    for n, line in enumerate(text.splitlines(), 1):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split(None, 1)
        if len(parts) != 2 or parts[0] not in POLICIES:
            raise ZpackError("latency policy line %d: expected '<independent|raw> <glob>'" % n)
        rules.append((parts[0], parts[1].strip().replace("\\", "/").lower()))
    return rules


def policy_for(rules, relf: str) -> Optional[str]:
    low = relf.lower()
    for pol, glob in rules:
        if fnmatch.fnmatchcase(low, glob):
            return pol
    return None


def pack_tree(src_root: str, dst_root: str, backend: Backend, level: int = DEFAULT_LEVEL,
              jobs: Optional[int] = None, shift: int = DEFAULT_SHIFT, keep_raw: Tuple[str, ...] = (),
              version: int = VERSION, policy: Tuple[Tuple[str, str], ...] = ()) -> Dict:
    """Pack every regular file under src_root into the same relative path under dst_root. Totals only.

    keep_raw: relative paths ('/'-separated, compared case-insensitively) copied as they are instead of packed, for
    files the console reads outside the VFS (default.xbe: the boot loader and the save-path setup read it directly).
    version 1 (default) writes one independent container per file; version 2 (ADR 0034) lets a block name a block of
    an earlier file or of its own file (delta and dedupe) and writes the v2 layout for every file, so one tree has one
    version. The output depends only on the input, the level, the backend and libzstd, never on `jobs`.
    policy: (POLICY_*, glob) rules (parse_policy) for latency-critical files: independent blocks, or raw storage."""
    if version not in (VERSION, VERSION_2):
        raise ZpackError("unsupported zpack version %r" % (version,))
    if not MIN_SHIFT <= shift <= MAX_SHIFT:
        raise ZpackError("block shift %d outside %d..%d" % (shift, MIN_SHIFT, MAX_SHIFT))
    t0 = time.monotonic()
    files = orig = stored = raw_files = policy_files = 0
    raw_set = {k.replace(os.sep, "/").lower() for k in keep_raw}
    jobs = jobs or os.cpu_count() or 1
    src_root = os.path.realpath(src_root)
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        st = _V2State(backend, level, shift, pool) if version == VERSION_2 else None
        for dirpath, dirnames, filenames in os.walk(src_root):
            dirnames.sort()
            rel = os.path.relpath(dirpath, src_root)
            out = dst_root if rel == "." else os.path.join(dst_root, rel)
            os.makedirs(out, exist_ok=True)
            for f in sorted(filenames):
                sp = os.path.join(dirpath, f)
                if os.path.islink(sp):
                    continue
                relf = (f if rel == "." else os.path.join(rel, f)).replace(os.sep, "/")
                if relf.lower() in raw_set:
                    shutil.copyfile(sp, os.path.join(out, f))
                    a = b = os.path.getsize(sp)
                    raw_files += 1
                else:
                    pol = policy_for(policy, relf)
                    policy_files += pol is not None
                    if st is not None:
                        a, b = _pack_file_v2(st, sp, relf, os.path.join(out, f), policy=pol)
                    else:
                        a, b = pack_file(sp, os.path.join(out, f), backend, level, shift, pool, store_raw=pol == POLICY_RAW)
                files += 1
                orig += a
                stored += b
    res = {"files": files, "original_bytes": orig, "stored_bytes": stored, "seconds": round(time.monotonic() - t0, 1),
           "backend": backend.name, "level": level, "block_shift": shift, "kept_raw": raw_files,
           "zpack_version": version, "policy_files": policy_files}
    if st is not None:
        res.update({"ref_blocks": st.refs, "dup_blocks": st.dups, "base_files": len(st.base_files)})
    return res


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
                  log: Callable[[str], None] = lambda s: None, keep_raw: Tuple[str, ...] = (),
                  version: int = VERSION, policy: Tuple[Tuple[str, str], ...] = ()) -> Dict:
    """pack_tree with the first backend found here, else inside the hash-locked virtualenv (as a subprocess).
    NGB_ZPACK_POLICY=<file> (local packaging knob, off by default) supplies the latency policy (parse_policy) when the
    caller passes none: `ngb install` / `ngb package` then store the listed files with independent or raw blocks."""
    keep_raw = tuple(str(k) for k in keep_raw)
    if not policy and os.environ.get("NGB_ZPACK_POLICY"):
        path = os.environ["NGB_ZPACK_POLICY"]
        try:
            with open(path, "r", encoding="utf-8") as fh:
                policy = tuple(parse_policy(fh.read()))
        except OSError as e:
            raise ZpackError("NGB_ZPACK_POLICY: cannot read %s (%s)" % (path, e))
        log("zpack: latency policy %s: %d rule(s)" % (path, len(policy)))
    be = find_backend()
    if be is not None:
        log("zpack: zstd backend %s, level %d, version %d" % (be.name, level, version))
        return pack_tree(src_root, dst_root, be, level, keep_raw=keep_raw, version=version, policy=tuple(policy))
    py = ensure_venv(cache_dir, offline, log)
    log("zpack: zstd backend zstandard (virtualenv %s), level %d" % (os.path.dirname(os.path.dirname(py)), level))
    # The child imports this file by path and calls pack_tree; the folders travel inside the code string (repr),
    # already validated by the package stage, so the child parses no arguments.
    code = ("import json, sys; sys.path.insert(0, %r); import zpack; "
            "print(json.dumps(zpack.pack_tree(%r, %r, zpack.find_backend(), %d, keep_raw=%r, version=%d, policy=%r)))"
            % (os.path.dirname(os.path.abspath(__file__)), os.path.realpath(src_root), os.path.realpath(dst_root),
               int(level), keep_raw, int(version), tuple((str(a), str(b)) for a, b in policy)))
    r = subprocess.run([py, "-I", "-B", "-c", code], capture_output=True, text=True)
    if r.returncode != 0:
        raise ZpackError("zpack in the virtualenv failed (exit %d): %s" % (r.returncode, (r.stderr or "")[-800:]))
    return json.loads(r.stdout.strip().splitlines()[-1])
