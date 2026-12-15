"""Recognise the layouts a player may hand us and get `default.xbe` out of each.

Supported:
- a folder holding `default.xbe` at its top (an extracted disc), or a folder holding exactly one disc image;
- a `default.xbe` file;
- an XDVDFS image (`.iso`, `.xiso`, any name: detected by content), trimmed or full-disc;
- the trivial redump-style case: a `.cue` naming one data track in MODE1/2048 whose `.bin` is a plain image.
Anything else (archives, multi-track or raw-sector bin/cue, compressed formats) stops with a clear message.
"""
from __future__ import annotations

import os
import re
from dataclasses import dataclass
from typing import Optional

from . import xbe as xbe_mod
from . import xiso

MAX_XBE_BYTES = 128 << 20       # the Xbox has 64 MB of RAM; anything larger is not a real default.xbe
ARCHIVE_EXT = (".7z", ".zip", ".rar", ".gz", ".xz", ".bz2", ".tar", ".cso", ".chd", ".zst")
IMAGE_EXT = (".iso", ".xiso", ".bin", ".img")


class InputError(ValueError):
    """The input cannot be used; the message says what to do."""


@dataclass
class Input:
    kind: str           # "folder", "xbe", "image"
    path: str           # what the user gave, made absolute
    xbe_path: Optional[str] = None     # for folder / xbe
    image_path: Optional[str] = None   # for image
    detail: str = ""

    def read_xbe(self) -> bytes:
        if self.kind == "image":
            with xiso.Image(self.image_path) as img:
                e = img.find("default.xbe")
                if e is None or e.is_dir:
                    raise InputError("the disc image %s has no default.xbe at its root" % self.image_path)
                return img.read_file(e, MAX_XBE_BYTES)
        size = os.path.getsize(self.xbe_path)
        if size > MAX_XBE_BYTES:
            raise InputError("%s is %d bytes: too large to be an Xbox executable" % (self.xbe_path, size))
        with open(self.xbe_path, "rb") as fh:
            return fh.read()


def _parse_cue(cue: str) -> str:
    # utf-8-sig: cue sheets written by Windows tools often start with a byte-order mark, which would otherwise hide
    # the first FILE line. CRLF line endings are handled by the patterns (\s matches \r).
    with open(cue, "r", encoding="utf-8-sig", errors="replace") as fh:
        text = fh.read(1 << 16)
    files = re.findall(r'^\s*FILE\s+(?:"([^"]+)"|(\S+))\s+(\S+)\s*$', text, re.M | re.I)
    tracks = re.findall(r"^\s*TRACK\s+\d+\s+(\S+)", text, re.M | re.I)
    if len(files) != 1 or len(tracks) != 1:
        raise InputError("%s lists %d file(s) and %d track(s); only a single-track data .cue is supported. "
                         "Convert it to a plain .iso first." % (cue, len(files), len(tracks)))
    quoted, bare, ftype = files[0]
    if ftype.upper() != "BINARY":
        raise InputError("%s names a %s file; only BINARY (a plain sector dump) is supported. Convert it to a "
                         "plain .iso first." % (cue, ftype))
    if tracks[0].upper() != "MODE1/2048":
        raise InputError("%s uses track mode %s; only MODE1/2048 (plain 2048-byte sectors) is supported. "
                         "Convert it to a plain .iso first." % (cue, tracks[0]))
    # The .bin is looked up next to the .cue by its base name only (a cue written on Windows may carry a
    # backslash path, and one written elsewhere may differ in letter case from the file on disk).
    name = (quoted or bare).replace("\\", "/").rsplit("/", 1)[-1]
    folder = os.path.dirname(cue)
    binp = os.path.join(folder, name)
    if not os.path.isfile(binp):
        same = [n for n in os.listdir(folder) if n.lower() == name.lower()
                and os.path.isfile(os.path.join(folder, n))]
        if len(same) == 1:
            binp = os.path.join(folder, same[0])
    return binp


def classify(path: str) -> Input:
    ap = os.path.abspath(os.path.expanduser(path))
    if not os.path.exists(ap):
        raise InputError("%s does not exist" % ap)
    if os.path.isdir(ap):
        cand = os.path.join(ap, "default.xbe")
        if os.path.isfile(cand):
            return Input("folder", ap, xbe_path=cand, detail="extracted disc folder")
        for name in os.listdir(ap):
            if name.lower() == "default.xbe" and os.path.isfile(os.path.join(ap, name)):
                return Input("folder", ap, xbe_path=os.path.join(ap, name), detail="extracted disc folder")
        images = [n for n in sorted(os.listdir(ap)) if n.lower().endswith(IMAGE_EXT + (".cue",))
                  and os.path.isfile(os.path.join(ap, n))]
        cues = [n for n in images if n.lower().endswith(".cue")]
        if cues:
            images = cues
        if len(images) == 1:
            inner = classify(os.path.join(ap, images[0]))
            inner.path = ap
            return inner
        if len(images) > 1:
            raise InputError("%s holds several disc images (%s); pass the one you want" % (ap, ", ".join(images)))
        raise InputError("no default.xbe directly inside %s, and no disc image there either. Point --input at "
                         "the folder that contains default.xbe, or at your .iso" % ap)
    low = ap.lower()
    if low.endswith(ARCHIVE_EXT):
        raise InputError("%s is an archive or compressed image; unpack it with your archive tool first, then "
                         "pass the .iso or the extracted folder" % ap)
    if low.endswith(".cue"):
        binp = _parse_cue(ap)
        if not os.path.isfile(binp):
            raise InputError("%s names %s, which does not exist" % (ap, binp))
        try:
            with open(binp, "rb") as fh:
                vol = xiso.find_volume(fh)
        except xiso.XisoError as e:
            raise InputError("%s (named by %s) is not a plain Xbox disc image: %s" % (binp, ap, e))
        return Input("image", ap, image_path=binp, detail="single-track .cue/.bin, " + vol.kind)
    with open(ap, "rb") as fh:
        head = fh.read(4)
    if head == xbe_mod.MAGIC:
        return Input("xbe", ap, xbe_path=ap, detail="Xbox executable")
    try:
        with open(ap, "rb") as fh:
            vol = xiso.find_volume(fh)
    except xiso.XisoError as e:
        raise InputError("%s is neither an Xbox executable nor an Xbox disc image: %s" % (ap, e))
    return Input("image", ap, image_path=ap, detail=vol.kind)
