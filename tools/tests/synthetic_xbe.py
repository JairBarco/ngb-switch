"""Builds a tiny synthetic XBE in memory for tests.

Every byte here is authored by this project: an invented title ID and name,
a five-byte function (push ebp; mov ebp, esp; pop ebp; ret) and a made-up
kernel thunk table. It contains no game code or data, and tests never write
it into the repository.
"""
from __future__ import annotations

import struct
from typing import List, Optional, Sequence

BASE = 0x00010000
TEXT_VA = 0x00011000
RDATA_VA = 0x00012000
TEXT_BYTES = bytes([0x55, 0x89, 0xE5, 0x5D, 0xC3])  # push ebp; mov ebp,esp; pop ebp; ret

ENTRY_XOR_RETAIL = 0xA8FC57AB
ENTRY_XOR_DEBUG = 0x94859D4B
THUNK_XOR_RETAIL = 0x5B6D40B6
THUNK_XOR_DEBUG = 0xEFB1F152

CERT_OFF = 0x178
CERT_SIZE = 0x1D0
SECT_OFF = CERT_OFF + CERT_SIZE  # 0x348
HEADERS_SIZE = 0x400
TEXT_RAW = 0x400
RDATA_RAW = 0x420


def build(title_id: int = 0x4E470001, title_name: str = "SYNTHETIC TEST", region: int = 0x1,
          version: int = 1, debug: bool = False, ordinals: Sequence[int] = (1, 49, 187),
          text: bytes = TEXT_BYTES, tls: bool = True, header_padding: bytes = b"") -> bytes:
    names = [b".text\x00", b".rdata\x00"]
    names_off = SECT_OFF + 2 * 56
    name_offs = [names_off, names_off + len(names[0])]
    lib_off = names_off + sum(len(n) for n in names)
    lib_off = (lib_off + 3) & ~3

    thunk_table = b"".join(struct.pack("<I", 0x80000000 | o) for o in ordinals) + b"\x00" * 4
    tls_va = RDATA_VA + 0x30
    rdata = bytearray(0x48)
    rdata[0:len(thunk_table)] = thunk_table
    if tls:
        struct.pack_into("<6I", rdata, 0x30, RDATA_VA + 0x40, RDATA_VA + 0x44, RDATA_VA + 0x44, 0, 0, 0)

    total = RDATA_RAW + len(rdata)
    buf = bytearray(total)
    entry_key = ENTRY_XOR_DEBUG if debug else ENTRY_XOR_RETAIL
    thunk_key = THUNK_XOR_DEBUG if debug else THUNK_XOR_RETAIL

    buf[0:4] = b"XBEH"
    # 0x004..0x104: 256-byte signature, left zero (unsigned synthetic image)
    struct.pack_into("<I", buf, 0x104, BASE)
    struct.pack_into("<I", buf, 0x108, HEADERS_SIZE)
    struct.pack_into("<I", buf, 0x10C, 0x3000)            # image size
    struct.pack_into("<I", buf, 0x110, 0x178)             # image header size
    struct.pack_into("<I", buf, 0x114, 0x40000000)        # timestamp
    struct.pack_into("<I", buf, 0x118, BASE + CERT_OFF)
    struct.pack_into("<I", buf, 0x11C, 2)                 # sections
    struct.pack_into("<I", buf, 0x120, BASE + SECT_OFF)
    struct.pack_into("<I", buf, 0x124, 0)                 # init flags
    struct.pack_into("<I", buf, 0x128, TEXT_VA ^ entry_key)
    struct.pack_into("<I", buf, 0x12C, tls_va if tls else 0)
    struct.pack_into("<I", buf, 0x158, RDATA_VA ^ thunk_key)
    struct.pack_into("<I", buf, 0x160, 1)                 # library versions
    struct.pack_into("<I", buf, 0x164, BASE + lib_off)

    # Certificate
    struct.pack_into("<III", buf, CERT_OFF, CERT_SIZE, 0x40000000, title_id)
    tn = title_name.encode("utf-16-le")[:78]
    buf[CERT_OFF + 0x0C:CERT_OFF + 0x0C + len(tn)] = tn
    struct.pack_into("<IIIII", buf, CERT_OFF + 0x9C, 0x2, region, 0, 0, version)
    if header_padding:  # bytes in the certificate's reserved tail, to vary the header only
        end = CERT_OFF + CERT_SIZE
        buf[end - len(header_padding):end] = header_padding

    # Section headers: flags, va, vsize, raw, rsize, name addr, refcount, head/tail page refs, digest
    def sect(i, flags, va, vsize, raw, rsize):
        struct.pack_into("<9I", buf, SECT_OFF + i * 56, flags, va, vsize, raw, rsize,
                         BASE + name_offs[i], 0, 0, 0)

    sect(0, 0x2 | 0x4, TEXT_VA, len(text), TEXT_RAW, len(text))   # preload | executable
    sect(1, 0x2, RDATA_VA, len(rdata), RDATA_RAW, len(rdata))      # preload
    o = names_off
    for n in names:
        buf[o:o + len(n)] = n
        o += len(n)
    buf[lib_off:lib_off + 8] = b"XAPILIB\x00"
    struct.pack_into("<HHHH", buf, lib_off + 8, 1, 0, 5849, 0)

    assert len(text) <= RDATA_RAW - TEXT_RAW
    buf[TEXT_RAW:TEXT_RAW + len(text)] = text
    buf[RDATA_RAW:RDATA_RAW + len(rdata)] = rdata
    return bytes(buf)
