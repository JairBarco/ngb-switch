"""NRO icon: the original `assets/icon/ngb-icon.jpg` by default, or a validated override (`--icon`, NGB_ICON).

An override is the player's private local choice (docs/DECISIONS_LOG.md); it is never committed or distributed.
The Switch homebrew menu wants a 256x256 baseline JPEG. Anything else is converted with Pillow, else `sips` (macOS).
"""
from __future__ import annotations

import os
import shutil
import subprocess
from typing import Optional, Tuple

from . import paths

DEFAULT_ICON = os.path.join(paths.REPO_ROOT, "assets", "icon", "ngb-icon.jpg")
SIZE = 256


class IconError(ValueError):
    pass


def jpeg_info(data: bytes) -> Tuple[int, int, bool]:
    """(width, height, progressive) from the JPEG's SOF marker; IconError when it is not a JPEG."""
    if data[:2] != b"\xff\xd8":
        raise IconError("not a JPEG (no SOI marker)")
    i = 2
    while i + 4 <= len(data):
        if data[i] != 0xFF:
            i += 1
            continue
        m = data[i + 1]
        if m == 0xFF:
            i += 1
            continue
        if m in (0xD8, 0x01) or 0xD0 <= m <= 0xD7:
            i += 2
            continue
        ln = int.from_bytes(data[i + 2:i + 4], "big")
        if m in (0xC0, 0xC1, 0xC2) and i + 9 <= len(data):
            return (int.from_bytes(data[i + 7:i + 9], "big"), int.from_bytes(data[i + 5:i + 7], "big"), m == 0xC2)
        i += 2 + ln
    raise IconError("no frame header found in the JPEG")


def is_valid(data: bytes) -> bool:
    try:
        w, h, prog = jpeg_info(data)
    except IconError:
        return False
    return (w, h) == (SIZE, SIZE) and not prog


def _convert(src: str, dst: str) -> None:
    try:
        from PIL import Image  # type: ignore
        im = Image.open(src).convert("RGB")
        w, h = im.size
        s = min(w, h)
        im = im.crop(((w - s) // 2, (h - s) // 2, (w - s) // 2 + s, (h - s) // 2 + s)).resize((SIZE, SIZE), Image.LANCZOS)
        im.save(dst, "JPEG", quality=92, progressive=False, optimize=False)
        return
    except ImportError:
        pass
    sips = shutil.which("sips")
    if not sips:
        raise IconError("%s is not a 256x256 baseline JPEG and neither Pillow nor `sips` is available to convert it" % src)
    tmp = dst + ".tmp.jpg"
    try:
        r = subprocess.run([sips, "-g", "pixelWidth", "-g", "pixelHeight", src], capture_output=True, text=True)
        dims = {l.split(":")[0].strip(): int(l.split(":")[1]) for l in r.stdout.splitlines() if ":" in l and "pixel" in l}
        s = min(dims["pixelWidth"], dims["pixelHeight"])
        subprocess.run([sips, "-s", "format", "jpeg", "-c", str(s), str(s), src, "--out", tmp],
                       capture_output=True, check=True)
        subprocess.run([sips, "-z", str(SIZE), str(SIZE), tmp, "--out", dst], capture_output=True, check=True)
    except (subprocess.SubprocessError, KeyError, ValueError, OSError) as e:
        raise IconError("could not convert %s with sips: %s" % (src, e))
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def prepare(path: str, dest: str) -> str:
    """Write a valid 256x256 baseline JPEG made from `path` to `dest` (a plain copy when it already is one)."""
    try:
        with open(path, "rb") as fh:
            data = fh.read()
    except OSError as e:
        raise IconError("cannot read icon %s: %s" % (path, e))
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    if is_valid(data):
        with open(dest, "wb") as fh:
            fh.write(data)
        return dest
    _convert(path, dest)
    with open(dest, "rb") as fh:
        if not is_valid(fh.read()):
            raise IconError("%s could not be turned into a 256x256 baseline JPEG" % path)
    return dest


def resolve(option: Optional[str], env) -> Optional[str]:
    """--icon, else NGB_ICON, else None (the original icon)."""
    p = option or env.get("NGB_ICON")
    return os.path.abspath(os.path.expanduser(p)) if p else None
