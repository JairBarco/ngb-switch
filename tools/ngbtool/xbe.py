"""Read-only parser for Xbox executable (XBE) headers.

Written for this project from the public description of the format
(https://xboxdevwiki.net/Xbe). It reads the image header, certificate,
section table, library-version table, TLS directory and kernel thunk table,
and never executes, modifies or writes the input.

Every read is bounds-checked: a truncated or hostile file raises XbeError
instead of returning garbage, because the user's file is untrusted input.
"""
from __future__ import annotations

import hashlib
import struct
from dataclasses import dataclass, field
from typing import List, Optional

MAGIC = b"XBEH"
HEADER_MIN_SIZE = 0x178  # last fixed field (logo bitmap size) ends here
SECTION_HEADER_SIZE = 56
LIBRARY_VERSION_SIZE = 16
CERT_MIN_SIZE = 0x1D0  # fields we read end at 0xD0; retail certs are 0x1D0+

# XOR keys that obfuscate the entry point and kernel thunk address (format facts).
ENTRY_XOR_RETAIL = 0xA8FC57AB
ENTRY_XOR_DEBUG = 0x94859D4B
THUNK_XOR_RETAIL = 0x5B6D40B6
THUNK_XOR_DEBUG = 0xEFB1F152

SECTION_WRITABLE = 0x1
SECTION_PRELOAD = 0x2
SECTION_EXECUTABLE = 0x4
SECTION_INSERTED_FILE = 0x8

REGION_NA = 0x1
REGION_JAPAN = 0x2
REGION_REST_OF_WORLD = 0x4
REGION_MANUFACTURING = 0x80000000

KERNEL_ORDINAL_FLAG = 0x80000000
MAX_SECTIONS = 4096
MAX_LIBRARIES = 1024
MAX_KERNEL_IMPORTS = 1024  # the kernel exports ~370 ordinals


class XbeError(ValueError):
    """The input is not a well-formed XBE (or is truncated)."""


@dataclass
class Section:
    name: str
    flags: int
    virtual_addr: int
    virtual_size: int
    raw_addr: int
    raw_size: int

    @property
    def executable(self) -> bool:
        return bool(self.flags & SECTION_EXECUTABLE)

    @property
    def writable(self) -> bool:
        return bool(self.flags & SECTION_WRITABLE)


@dataclass
class Library:
    name: str
    major: int
    minor: int
    build: int
    flags: int


@dataclass
class Certificate:
    size: int
    timestamp: int
    title_id: int
    title_name: str
    allowed_media: int
    game_region: int
    game_ratings: int
    disc_number: int
    version: int

    @property
    def title_id_hex(self) -> str:
        return "%08X" % self.title_id

    @property
    def regions(self) -> List[str]:
        out = []
        if self.game_region & REGION_NA:
            out.append("NA")
        if self.game_region & REGION_JAPAN:
            out.append("JP")
        if self.game_region & REGION_REST_OF_WORLD:
            out.append("ROW")
        if self.game_region & REGION_MANUFACTURING:
            out.append("MFG")
        return out


@dataclass
class Tls:
    raw_data_start: int
    raw_data_end: int
    tls_index_addr: int
    callbacks_addr: int
    zero_fill_size: int
    characteristics: int


@dataclass
class Xbe:
    base_address: int
    headers_size: int
    image_size: int
    image_header_size: int
    timestamp: int
    init_flags: int
    entry_point: int
    kernel_thunk_addr: int
    is_debug: bool
    certificate: Certificate
    sections: List[Section] = field(default_factory=list)
    libraries: List[Library] = field(default_factory=list)
    kernel_imports: List[int] = field(default_factory=list)  # ordinals, in thunk order
    tls: Optional[Tls] = None

    def section_at(self, va: int) -> Optional[Section]:
        for s in self.sections:
            if s.virtual_addr <= va < s.virtual_addr + max(s.virtual_size, 1):
                return s
        return None


class _Reader:
    def __init__(self, data: bytes):
        self.data = data

    def u32(self, off: int) -> int:
        if off < 0 or off + 4 > len(self.data):
            raise XbeError("read of 4 bytes at 0x%X is outside the file (%d bytes)" % (off, len(self.data)))
        return struct.unpack_from("<I", self.data, off)[0]

    def u16(self, off: int) -> int:
        if off < 0 or off + 2 > len(self.data):
            raise XbeError("read of 2 bytes at 0x%X is outside the file" % off)
        return struct.unpack_from("<H", self.data, off)[0]

    def bytes(self, off: int, n: int) -> bytes:
        if off < 0 or off + n > len(self.data):
            raise XbeError("read of %d bytes at 0x%X is outside the file" % (n, off))
        return self.data[off:off + n]

    def cstr(self, off: int, max_len: int = 64) -> str:
        if off < 0 or off >= len(self.data):
            raise XbeError("string at 0x%X is outside the file" % off)
        end = self.data.find(b"\x00", off, off + max_len)
        if end < 0:
            end = min(off + max_len, len(self.data))
        return self.data[off:end].decode("ascii", errors="replace")


def _decode(raw: int, retail_key: int, debug_key: int, base: int, size: int):
    """Return (value, is_debug): the decode that lands inside the image wins."""
    retail = (raw ^ retail_key) & 0xFFFFFFFF
    debug = (raw ^ debug_key) & 0xFFFFFFFF
    if base <= retail < base + size:
        return retail, False
    if base <= debug < base + size:
        return debug, True
    return retail, False


def parse(data: bytes) -> Xbe:
    """Parse XBE bytes. Raises XbeError on anything malformed."""
    if len(data) < HEADER_MIN_SIZE:
        raise XbeError("file is %d bytes, smaller than an XBE header (0x%X)" % (len(data), HEADER_MIN_SIZE))
    if data[:4] != MAGIC:
        raise XbeError("missing XBEH magic: not an Xbox executable")
    r = _Reader(data)
    base = r.u32(0x104)
    headers_size = r.u32(0x108)
    image_size = r.u32(0x10C)
    image_header_size = r.u32(0x110)
    timestamp = r.u32(0x114)
    cert_addr = r.u32(0x118)
    num_sections = r.u32(0x11C)
    section_headers_addr = r.u32(0x120)
    init_flags = r.u32(0x124)
    entry_raw = r.u32(0x128)
    tls_addr = r.u32(0x12C)
    thunk_raw = r.u32(0x158)
    num_libraries = r.u32(0x160)
    libraries_addr = r.u32(0x164)

    if headers_size > len(data):
        raise XbeError("header size 0x%X exceeds the file size" % headers_size)
    if num_sections == 0 or num_sections > MAX_SECTIONS:
        raise XbeError("implausible section count %d" % num_sections)
    if num_libraries > MAX_LIBRARIES:
        raise XbeError("implausible library count %d" % num_libraries)

    def hdr_off(va: int, what: str, size: int) -> int:
        """Header-area VA -> file offset (the headers are mapped at the base address)."""
        off = va - base
        if va < base or off + size > headers_size:
            raise XbeError("%s at VA 0x%08X is outside the headers" % (what, va))
        return off

    entry, is_debug = _decode(entry_raw, ENTRY_XOR_RETAIL, ENTRY_XOR_DEBUG, base, image_size)
    thunk_key = THUNK_XOR_DEBUG if is_debug else THUNK_XOR_RETAIL
    kernel_thunk_addr = (thunk_raw ^ thunk_key) & 0xFFFFFFFF

    # Certificate
    c = hdr_off(cert_addr, "certificate", 0xB0)
    cert = Certificate(
        size=r.u32(c + 0x00),
        timestamp=r.u32(c + 0x04),
        title_id=r.u32(c + 0x08),
        title_name=r.bytes(c + 0x0C, 80).decode("utf-16-le", errors="replace").split("\x00", 1)[0],
        allowed_media=r.u32(c + 0x9C),
        game_region=r.u32(c + 0xA0),
        game_ratings=r.u32(c + 0xA4),
        disc_number=r.u32(c + 0xA8),
        version=r.u32(c + 0xAC),
    )

    # Sections
    sh = hdr_off(section_headers_addr, "section table", num_sections * SECTION_HEADER_SIZE)
    sections = []
    for i in range(num_sections):
        o = sh + i * SECTION_HEADER_SIZE
        name_addr = r.u32(o + 20)
        name = r.cstr(hdr_off(name_addr, "section name", 1), 32) if name_addr else ""
        s = Section(
            name=name,
            flags=r.u32(o + 0),
            virtual_addr=r.u32(o + 4),
            virtual_size=r.u32(o + 8),
            raw_addr=r.u32(o + 12),
            raw_size=r.u32(o + 16),
        )
        if s.raw_addr + s.raw_size > len(data):
            raise XbeError("section %r raw data (0x%X + 0x%X) runs past the end of the file"
                           % (s.name, s.raw_addr, s.raw_size))
        sections.append(s)

    # Library versions
    libraries = []
    if num_libraries and libraries_addr:
        lo = hdr_off(libraries_addr, "library table", num_libraries * LIBRARY_VERSION_SIZE)
        for i in range(num_libraries):
            o = lo + i * LIBRARY_VERSION_SIZE
            libraries.append(Library(
                name=r.bytes(o, 8).split(b"\x00", 1)[0].decode("ascii", errors="replace"),
                major=r.u16(o + 8), minor=r.u16(o + 10), build=r.u16(o + 12), flags=r.u16(o + 14)))

    xbe = Xbe(base_address=base, headers_size=headers_size, image_size=image_size,
              image_header_size=image_header_size, timestamp=timestamp, init_flags=init_flags,
              entry_point=entry, kernel_thunk_addr=kernel_thunk_addr, is_debug=is_debug,
              certificate=cert, sections=sections, libraries=libraries)

    # TLS directory (optional)
    if tls_addr:
        t = va_to_file_offset(xbe, tls_addr, 24)
        xbe.tls = Tls(*(r.u32(t + 4 * k) for k in range(6)))

    # Kernel thunk table: u32 entries (0x80000000 | ordinal), zero-terminated.
    if kernel_thunk_addr:
        t = va_to_file_offset(xbe, kernel_thunk_addr, 4)
        for k in range(MAX_KERNEL_IMPORTS + 1):
            v = r.u32(t + 4 * k)
            if v == 0:
                break
            if not v & KERNEL_ORDINAL_FLAG:
                raise XbeError("kernel thunk entry %d (0x%08X) is not an ordinal import" % (k, v))
            xbe.kernel_imports.append(v & ~KERNEL_ORDINAL_FLAG & 0xFFFFFFFF)
        else:
            raise XbeError("kernel thunk table has no terminator")
    return xbe


def va_to_file_offset(xbe: Xbe, va: int, size: int = 1) -> int:
    """Map a guest VA to a file offset via the headers or a section's raw data."""
    if xbe.base_address <= va and va + size <= xbe.base_address + xbe.headers_size:
        return va - xbe.base_address
    for s in xbe.sections:
        if s.virtual_addr <= va and va + size <= s.virtual_addr + s.raw_size:
            return s.raw_addr + (va - s.virtual_addr)
    raise XbeError("VA 0x%08X is not backed by file data" % va)


def sections_sha256(xbe: Xbe, data: bytes) -> str:
    """SHA-256 over every section's raw bytes in table order, with each name and size.

    Unlike the whole-file hash it ignores the header and certificate, which a re-packed
    or "media patched" image may change while the code and data stay identical.
    """
    h = hashlib.sha256()
    for s in xbe.sections:
        h.update(s.name.encode("ascii", errors="replace") + b"\x00")
        h.update(struct.pack("<I", s.raw_size))
        h.update(data[s.raw_addr:s.raw_addr + s.raw_size])
    return h.hexdigest()


def summary(xbe: Xbe) -> dict:
    """A JSON-friendly description. Contains addresses and sizes only, never file bytes."""
    c = xbe.certificate
    return {
        "base_address": "0x%08X" % xbe.base_address,
        "entry_point": "0x%08X" % xbe.entry_point,
        "build": "debug" if xbe.is_debug else "retail",
        "kernel_thunk_addr": "0x%08X" % xbe.kernel_thunk_addr,
        "image_size": xbe.image_size,
        "certificate": {
            "title_id": c.title_id_hex,
            "title_name": c.title_name,
            "regions": c.regions,
            "game_region": "0x%08X" % c.game_region,
            "disc_number": c.disc_number,
            "version": c.version,
        },
        "sections": [
            {"name": s.name, "va": "0x%08X" % s.virtual_addr, "virtual_size": s.virtual_size,
             "raw_offset": "0x%X" % s.raw_addr, "raw_size": s.raw_size,
             "flags": "0x%X" % s.flags, "executable": s.executable}
            for s in xbe.sections
        ],
        "libraries": ["%s %d.%d.%d" % (l.name, l.major, l.minor, l.build) for l in xbe.libraries],
        "kernel_imports": xbe.kernel_imports,
        "tls": None if xbe.tls is None else {"callbacks_addr": "0x%08X" % xbe.tls.callbacks_addr},
    }
