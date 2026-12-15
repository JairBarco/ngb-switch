"""Builds a tiny synthetic XDVDFS image in memory for tests.

Every byte is authored here: invented file names and contents (the default.xbe inside is the synthetic XBE from
synthetic_xbe.py). Directory tables are written as balanced binary trees, so both left and right links are
exercised, and an empty folder is written the way real images do it (a table that is all 0xFF).
Tests write the image to a temporary folder only, never into the repository.
"""
from __future__ import annotations

import struct
from typing import Dict, List, Tuple, Union

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
Tree = Dict[str, Union[bytes, "Tree"]]


def _entry_len(name: str) -> int:
    return (14 + len(name.encode("latin-1")) + 3) & ~3


class _Builder:
    def __init__(self):
        self.img = bytearray(34 * SECTOR)   # sectors 0-31 unused, 32 volume descriptor, 33 layout tool sector
        self.next = 34

    def alloc(self, nbytes: int) -> int:
        sec = self.next
        n = max(1, (nbytes + SECTOR - 1) // SECTOR)
        self.next += n
        need = self.next * SECTOR
        if len(self.img) < need:
            self.img.extend(b"\x00" * (need - len(self.img)))
        return sec

    def dir_table(self, tree: Tree) -> Tuple[int, int]:
        names = sorted(tree, key=str.lower)
        if not names:
            sec = self.alloc(SECTOR)
            self.img[sec * SECTOR:(sec + 1) * SECTOR] = b"\xff" * SECTOR
            return sec, SECTOR
        # pre-order layout of a balanced BST over the sorted names
        order: List[Tuple[str, int, int]] = []     # (name, left index, right index) in pre-order

        def pre(lo, hi) -> int:
            if lo > hi:
                return -1
            mid = (lo + hi) // 2
            idx = len(order)
            order.append((names[mid], -1, -1))
            left = pre(lo, mid - 1)
            right = pre(mid + 1, hi)
            order[idx] = (names[mid], left, right)
            return idx

        pre(0, len(names) - 1)
        offsets, off = [], 0
        for name, _, _ in order:
            ln = _entry_len(name)
            if off // SECTOR != (off + ln - 1) // SECTOR:   # entries never cross a sector boundary
                off = (off // SECTOR + 1) * SECTOR
            offsets.append(off)
            off += ln
        size = ((off + SECTOR - 1) // SECTOR) * SECTOR
        table = bytearray(b"\xff" * size)
        children = {}
        for name in names:                       # allocate children first so their sectors are known
            v = tree[name]
            if isinstance(v, dict):
                children[name] = self.dir_table(v) + (0x10,)
            elif not v:
                children[name] = (0, 0, 0x20)       # zero-length file: no data sector
            else:
                sec = self.alloc(len(v))
                self.img[sec * SECTOR:sec * SECTOR + len(v)] = v
                children[name] = (sec, len(v), 0x20)
        tsec = self.alloc(size)
        for i, (name, left, right) in enumerate(order):
            sec, sz, attr = children[name]
            raw = name.encode("latin-1")
            struct.pack_into("<HHIIBB", table, offsets[i], offsets[left] // 4 if left >= 0 else 0,
                             offsets[right] // 4 if right >= 0 else 0, sec, sz, attr, len(raw))
            table[offsets[i] + 14:offsets[i] + 14 + len(raw)] = raw
        self.img[tsec * SECTOR:tsec * SECTOR + size] = table
        return tsec, size


def build(tree: Tree, partition_offset: int = 0) -> bytes:
    """Return the image bytes. With partition_offset, the bytes are meant to be written at that file offset."""
    b = _Builder()
    root_sec, root_size = b.dir_table(tree)
    vd = 32 * SECTOR
    b.img[vd:vd + 20] = MAGIC
    struct.pack_into("<IIQ", b.img, vd + 20, root_sec, root_size, 0x01C0000000000000)
    b.img[vd + 0x7EC:vd + 0x7EC + 20] = MAGIC
    return bytes(b.img)


def sample_tree(xbe: bytes) -> Tree:
    """A small disc-shaped tree: default.xbe at the root, nested folders, an empty folder, many siblings."""
    return {
        "default.xbe": xbe,
        "media": {
            "intro.txt": b"synthetic file one\n",
            "deep": {"level3": {"note.bin": bytes(range(256)) * 9}},   # 2304 bytes: spans two sectors
        },
        "empty": {},
        # 50 siblings with long names: the directory table needs two sectors
        "sound": {("track_with_a_long_name_%03d.dat" % i): (b"%d" % i if i % 10 == 0 else b"")
                  for i in range(50)},
        "ZeroLength.dat": b"",
    }
