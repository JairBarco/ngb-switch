"""Read-only XDVDFS (Xbox disc filesystem, ".xiso") reader in pure Python.

Written for this project from public descriptions of the format:
- https://xboxdevwiki.net/XDVDFS (sector size, volume descriptor, attribute flags);
- the directory-entry layout and full-dump partition offsets as documented by the extract-xiso tool's source
  (https://github.com/XboxDev/extract-xiso, read for facts only, commit 3f5b62cf; no code copied).

Layout facts used here:
- 2048-byte sectors. The volume descriptor is sector 32 of the XDVDFS partition (byte 0x10000): the magic
  "MICROSOFT*XBOX*MEDIA" (20 bytes), u32 root-directory sector, u32 root-directory size, u64 FILETIME, and the
  same magic again at byte 0x7EC of that sector.
- The partition starts at byte 0 in a trimmed image ("xiso"), or further in for a full disc image:
  0x18300000 (XGD1, original Xbox), 0x0FD90000 and 0x02080000 (later disc formats, accepted for completeness).
- A directory is a table of entries forming a binary search tree: u16 left offset and u16 right offset (in
  4-byte units from the start of the table, 0 = none), u32 start sector, u32 size, u8 attributes, u8 name
  length, then the name. Unused space is 0xFF; a table that starts with 0xFFFF is an empty directory.
  Attribute 0x10 marks a directory.

Every read is bounds-checked and the tree walk is guarded against loops, because the image is untrusted input.
Nothing is ever written to the image.
"""
from __future__ import annotations

import os
import shutil
import struct
from dataclasses import dataclass, field
from typing import BinaryIO, Dict, Iterator, List, Optional, Tuple

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
VOLUME_DESCRIPTOR_SECTOR = 32
MAGIC_TAIL_OFFSET = 0x7EC
PARTITION_OFFSETS = (
    (0, "xiso (game partition only)"),
    (0x18300000, "full disc image (XGD1)"),
    (0x0FD90000, "full disc image (XGD2 offset)"),
    (0x02080000, "full disc image (XGD3 offset)"),
)
ATTR_DIRECTORY = 0x10
ENTRY_HEADER = 14
MAX_ENTRIES = 200000        # far above any real disc; stops a crafted image from looping forever
MAX_DEPTH = 64
MAX_DIR_TABLE = 64 << 20
TRUNCATED_HINT = ("the image looks truncated (an incomplete copy or download): copy or dump it again and compare "
                  "its size with the original")


class XisoError(ValueError):
    """The input is not a readable XDVDFS image."""


@dataclass
class Entry:
    path: str          # POSIX-style relative path inside the image
    name: str
    is_dir: bool
    sector: int
    size: int
    attributes: int
    children: List["Entry"] = field(default_factory=list)


@dataclass
class Volume:
    partition_offset: int
    kind: str
    root_sector: int
    root_size: int
    filetime: int


def _read_at(fh: BinaryIO, offset: int, n: int, image_size: int, what: str) -> bytes:
    if offset < 0 or n < 0 or offset + n > image_size:
        raise XisoError("%s at byte 0x%X (+%d) is outside the image (%d bytes); %s"
                        % (what, offset, n, image_size, TRUNCATED_HINT))
    fh.seek(offset)
    b = fh.read(n)
    if len(b) != n:
        raise XisoError("short read of %s at byte 0x%X" % (what, offset))
    return b


def _image_size(fh: BinaryIO) -> int:
    fh.seek(0, os.SEEK_END)
    return fh.tell()


def find_volume(fh: BinaryIO) -> Volume:
    size = _image_size(fh)
    beyond = []
    for off, kind in PARTITION_OFFSETS:
        vd = off + VOLUME_DESCRIPTOR_SECTOR * SECTOR
        if vd + SECTOR > size:
            beyond.append(off)
            continue
        fh.seek(vd)
        sec = fh.read(SECTOR)
        if sec[:20] != MAGIC:
            continue
        if sec[MAGIC_TAIL_OFFSET:MAGIC_TAIL_OFFSET + 20] != MAGIC:
            raise XisoError("volume descriptor at byte 0x%X has the leading magic but not the trailing one "
                            "(truncated or damaged image)" % vd)
        root_sector, root_size, filetime = struct.unpack_from("<IIQ", sec, 20)
        return Volume(off, kind, root_sector, root_size, filetime)
    msg = ("no XDVDFS volume descriptor (MICROSOFT*XBOX*MEDIA) found at any known offset: "
           "this is not an Xbox disc image, or it is compressed/encrypted (unpack .7z/.zip first)")
    msg += _size_hint(size, beyond)
    raise XisoError(msg)


def _size_hint(size: int, beyond) -> str:
    """Extra words for a file that may be an incomplete copy of a disc image."""
    if size == 0:
        return ". The file is empty (0 bytes)"
    hints = []
    if size % SECTOR:
        hints.append("its size (%d bytes) is not a whole number of 2048-byte sectors" % size)
    if 0 in beyond:
        hints.append("it ends before byte 0x%X, where even a trimmed image has its volume descriptor"
                     % ((VOLUME_DESCRIPTOR_SECTOR + 1) * SECTOR))
    elif 0x18300000 in beyond and size >= 0x02080000:
        # Big enough to be part of a full disc image, too small to reach the XGD1 game partition.
        hints.append("it ends before byte 0x18300000, where the game partition of a full disc image starts")
    if not hints:
        return ""
    return ". Also, %s: %s" % ("; ".join(hints), TRUNCATED_HINT)


def is_xiso(path: str) -> bool:
    try:
        with open(path, "rb") as fh:
            find_volume(fh)
        return True
    except (OSError, XisoError):
        return False


class Image:
    """An open XDVDFS image. Use as a context manager."""

    def __init__(self, path: str):
        self.path = path
        self._fh = open(path, "rb")
        try:
            self.size = _image_size(self._fh)
            self.volume = find_volume(self._fh)
            self._count = 0
            self._tables = set()     # every directory table read so far, image-wide
            self.root = Entry("", "", True, self.volume.root_sector, self.volume.root_size, ATTR_DIRECTORY)
            self.root.children = self._read_dir(self.volume.root_sector, self.volume.root_size, "", 0, set())
        except BaseException:
            self._fh.close()
            raise

    def close(self):
        self._fh.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def _abs(self, sector: int) -> int:
        return self.volume.partition_offset + sector * SECTOR

    def _read_dir(self, sector: int, size: int, prefix: str, depth: int, seen_tables) -> List[Entry]:
        if depth > MAX_DEPTH:
            raise XisoError("directory nesting deeper than %d at %r" % (MAX_DEPTH, prefix))
        if size == 0:
            return []
        if size > MAX_DIR_TABLE:
            raise XisoError("directory table of %d bytes at %r is implausibly large" % (size, prefix))
        if sector in seen_tables:
            raise XisoError("directory loop: table at sector %d is reached twice" % sector)
        # An empty folder's table is all 0xFF. Some authoring tools point every empty folder at one such sector;
        # that is harmless (nothing to walk), so check for it before the shared-table rule below.
        first = _read_at(self._fh, self._abs(sector), 2, self.size, "directory table %r" % (prefix or "/"))
        if first == b"\xff\xff":
            return []
        if sector in self._tables:
            # Real images give every folder its own table. A table shared by sibling folders is not a loop, but
            # lets a small crafted image make the reader re-read one large table for each of MAX_ENTRIES folders.
            raise XisoError("directory table at sector %d is shared by two folders in %r" % (sector, prefix or "/"))
        self._tables.add(sector)
        seen_tables = seen_tables | {sector}
        table = _read_at(self._fh, self._abs(sector), size, self.size, "directory table %r" % (prefix or "/"))
        if table[:2] == b"\xff\xff":
            return []
        out: List[Entry] = []
        stack: List[int] = [0]
        visited = set()
        while stack:
            off = stack.pop()
            if off in visited:
                raise XisoError("directory tree loop in %r at offset 0x%X" % (prefix or "/", off))
            visited.add(off)
            if off + ENTRY_HEADER > len(table):
                raise XisoError("directory entry at offset 0x%X runs past its table in %r" % (off, prefix or "/"))
            left, right, esec, esize, attr, nlen = struct.unpack_from("<HHIIBB", table, off)
            if left == 0xFFFF:
                raise XisoError("padding where a directory entry was expected in %r" % (prefix or "/"))
            if nlen == 0 or off + ENTRY_HEADER + nlen > len(table):
                raise XisoError("bad file name length %d at offset 0x%X in %r" % (nlen, off, prefix or "/"))
            raw = table[off + ENTRY_HEADER:off + ENTRY_HEADER + nlen]
            name = raw.decode("latin-1")
            if name in (".", "..") or "/" in name or "\\" in name or "\x00" in name:
                raise XisoError("unsafe file name %r in %r" % (name, prefix or "/"))
            self._count += 1
            if self._count > MAX_ENTRIES:
                raise XisoError("more than %d entries: refusing a crafted image" % MAX_ENTRIES)
            path = name if not prefix else prefix + "/" + name
            is_dir = bool(attr & ATTR_DIRECTORY)
            e = Entry(path, name, is_dir, esec, esize, attr)
            # A zero-length file has no data; trimming tools may leave any sector number in it.
            if not is_dir and esize and self._abs(esec) + esize > self.size:
                raise XisoError("file %r (sector %d, %d bytes) runs past the end of the image (%d bytes); %s"
                                % (path, esec, esize, self.size, TRUNCATED_HINT))
            out.append(e)
            for child in (right, left):
                if child:
                    stack.append(child * 4)
            if is_dir:
                e.children = self._read_dir(esec, esize, path, depth + 1, seen_tables)
        out.sort(key=lambda x: x.name.lower())
        return out

    def walk(self) -> Iterator[Entry]:
        stack = list(reversed(self.root.children))
        while stack:
            e = stack.pop()
            yield e
            if e.is_dir:
                stack.extend(reversed(e.children))

    def find(self, path: str) -> Optional[Entry]:
        """Case-insensitive lookup, like the Xbox itself."""
        parts = [p for p in path.replace("\\", "/").split("/") if p]
        cur = self.root
        for p in parts:
            nxt = None
            for c in cur.children:
                if c.name.lower() == p.lower():
                    nxt = c
                    break
            if nxt is None:
                return None
            cur = nxt
        return cur

    def read_file(self, entry: Entry, max_bytes: Optional[int] = None) -> bytes:
        if entry.is_dir:
            raise XisoError("%r is a directory" % entry.path)
        if max_bytes is not None and entry.size > max_bytes:
            raise XisoError("%r is %d bytes, more than the %d allowed here" % (entry.path, entry.size, max_bytes))
        if entry.size == 0:
            return b""
        return _read_at(self._fh, self._abs(entry.sector), entry.size, self.size, repr(entry.path))

    def copy_file(self, entry: Entry, dest: str, chunk: int = 1 << 20) -> None:
        if entry.size == 0:
            open(dest, "wb").close()
            return
        start = self._abs(entry.sector)
        if start + entry.size > self.size:
            raise XisoError("file %r runs past the end of the image; %s" % (entry.path, TRUNCATED_HINT))
        self._fh.seek(start)
        left = entry.size
        with open(dest, "wb") as out:
            while left:
                b = self._fh.read(min(chunk, left))
                if not b:
                    raise XisoError("short read while copying %r" % entry.path)
                out.write(b)
                left -= len(b)

    def totals(self) -> Tuple[int, int, int]:
        files = dirs = nbytes = 0
        for e in self.walk():
            if e.is_dir:
                dirs += 1
            else:
                files += 1
                nbytes += e.size
        return files, dirs, nbytes


def extract(image_path: str, dest: str, progress=None) -> Dict[str, int]:
    """Unpack every file of the image under `dest` (created). Returns counts. Never writes outside `dest`."""
    os.makedirs(dest, exist_ok=True)
    root = os.path.realpath(dest)
    files = dirs = nbytes = 0
    with Image(image_path) as img:
        _, _, total = img.totals()
        if total > img.size:
            # File extents of a real image never overlap, so their sizes add up to less than the image. A crafted
            # image can point many entries at the same bytes and fill the disk ("zip bomb"): refuse before writing.
            raise XisoError("the files add up to %d bytes, more than the %d-byte image: overlapping extents in a "
                            "damaged or crafted image" % (total, img.size))
        for e in img.walk():
            target = os.path.realpath(os.path.join(root, *e.path.split("/")))
            if not (target == root or target.startswith(root + os.sep)):
                raise XisoError("entry %r would land outside the destination" % e.path)
            if e.is_dir:
                os.makedirs(target, exist_ok=True)
                dirs += 1
                continue
            os.makedirs(os.path.dirname(target), exist_ok=True)
            tmp = target + ".part"
            img.copy_file(e, tmp)
            os.replace(tmp, target)
            files += 1
            nbytes += e.size
            if progress:
                progress(e)
    return {"files": files, "dirs": dirs, "bytes": nbytes}


def copy_tree(src: str, dest: str) -> Dict[str, int]:
    """Copy an already-extracted game folder (no symlinks followed outside it)."""
    files = dirs = nbytes = 0
    src = os.path.realpath(src)
    for dirpath, dirnames, filenames in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        out_dir = dest if rel == "." else os.path.join(dest, rel)
        os.makedirs(out_dir, exist_ok=True)
        dirs += rel != "."
        for f in filenames:
            sp = os.path.join(dirpath, f)
            if os.path.islink(sp):
                continue
            shutil.copyfile(sp, os.path.join(out_dir, f))
            files += 1
            nbytes += os.path.getsize(sp)
    return {"files": files, "dirs": dirs, "bytes": nbytes}
