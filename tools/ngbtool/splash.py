"""Boot splash background: the original look by default, or a validated private override (`--splash`, NGB_SPLASH).

An override is the player's private local choice (docs/DECISIONS_LOG.md, SPLASH-1); it is never committed or
distributed. At build time the image is cover-cropped to 16:9 and reduced to a 160x90 grid of colour cells, written as a
generated `src/present/splash_bg.inc` into the staged build tree only (run-length rectangles: x, y, w, r, g, b). The
splash draws each cell as a square of 8 px at 1280x720 and 12 px at 1920x1080, so handheld and docked use one asset.
Pillow is used when installed, else `sips` (macOS). Only the file name and SHA-256 go into MANIFEST.json.
"""
from __future__ import annotations

import hashlib
import os
import shutil
import struct
import subprocess
import tempfile
from typing import Dict, List, Optional, Tuple

GRID_W, GRID_H = 160, 90
MIN_W, MIN_H = 640, 360
MAX_BYTES = 40 * 1024 * 1024
INC_NAME = "splash_bg.inc"
QUANT = 0xF8   # 5 bits per channel: longer runs, smaller table


class SplashError(ValueError):
    pass


def image_info(data: bytes) -> Tuple[str, int, int]:
    """(format, width, height) from the header of a PNG, JPEG or BMP; SplashError for anything else."""
    if data[:8] == b"\x89PNG\r\n\x1a\n" and len(data) >= 24:
        return "png", struct.unpack(">I", data[16:20])[0], struct.unpack(">I", data[20:24])[0]
    if data[:2] == b"\xff\xd8":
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
            if 0xC0 <= m <= 0xCF and m not in (0xC4, 0xC8, 0xCC) and i + 9 <= len(data):
                return "jpeg", int.from_bytes(data[i + 7:i + 9], "big"), int.from_bytes(data[i + 5:i + 7], "big")
            i += 2 + int.from_bytes(data[i + 2:i + 4], "big")
        raise SplashError("no frame header found in the JPEG")
    if data[:2] == b"BM" and len(data) >= 26:
        return "bmp", struct.unpack("<i", data[18:22])[0], abs(struct.unpack("<i", data[22:26])[0])
    raise SplashError("not a PNG, JPEG or BMP image")


def validate(path: str) -> Tuple[str, int, int]:
    try:
        size = os.path.getsize(path)
        with open(path, "rb") as fh:
            head = fh.read(1 << 16)
    except OSError as e:
        raise SplashError("cannot read splash image %s: %s" % (path, e))
    if size > MAX_BYTES:
        raise SplashError("%s is %d MB; the limit is %d MB" % (os.path.basename(path), size >> 20, MAX_BYTES >> 20))
    fmt, w, h = image_info(head)
    if w < MIN_W or h < MIN_H:
        raise SplashError("%s is %dx%d; at least %dx%d is needed (it is shown at 1280x720 and 1920x1080)"
                          % (os.path.basename(path), w, h, MIN_W, MIN_H))
    return fmt, w, h


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _crop_box(w: int, h: int) -> Tuple[int, int, int, int]:
    """Centre crop to 16:9: (x, y, cw, ch)."""
    if w * 9 >= h * 16:
        cw, ch = h * 16 // 9, h
    else:
        cw, ch = w, w * 9 // 16
    return (w - cw) // 2, (h - ch) // 2, cw, ch


def _rgb_pillow(path: str) -> Optional[bytes]:
    try:
        from PIL import Image  # type: ignore
    except ImportError:
        return None
    try:
        im = Image.open(path).convert("RGB")
        x, y, cw, ch = _crop_box(*im.size)
        return im.crop((x, y, x + cw, y + ch)).resize((GRID_W, GRID_H), Image.LANCZOS).tobytes()
    except Exception as e:  # PIL raises many types for a broken image
        raise SplashError("could not read %s: %s" % (os.path.basename(path), e))


def parse_bmp(data: bytes) -> bytes:
    """Top-down RGB bytes from a 24/32-bit uncompressed BMP (what `sips` writes)."""
    if data[:2] != b"BM":
        raise SplashError("sips wrote no BMP")
    off = struct.unpack("<I", data[10:14])[0]
    w, h = struct.unpack("<ii", data[18:26])
    bpp = struct.unpack("<H", data[28:30])[0]
    comp = struct.unpack("<I", data[30:34])[0]
    if bpp not in (24, 32) or comp not in (0, 3):
        raise SplashError("unsupported BMP from sips (%d bpp, compression %d)" % (bpp, comp))
    bottom_up = h > 0
    h = abs(h)
    bpx = bpp // 8
    stride = (w * bpx + 3) & ~3
    out = bytearray()
    for row in range(h):
        src = off + (h - 1 - row if bottom_up else row) * stride
        line = data[src:src + w * bpx]
        for i in range(w):
            b, g, r = line[i * bpx], line[i * bpx + 1], line[i * bpx + 2]
            out += bytes((r, g, b))
    return bytes(out)


def _rgb_sips(path: str, w: int, h: int) -> bytes:
    sips = shutil.which("sips")
    if not sips:
        raise SplashError("neither Pillow nor `sips` is available to convert the splash image")
    x, y, cw, ch = _crop_box(w, h)
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, "o.bmp")
        try:
            # --cropOffset is relative to the centred crop, so a plain -c on the centre does the job.
            subprocess.run([sips, "-s", "format", "bmp", "-c", str(ch), str(cw), path, "--out", os.path.join(d, "c.bmp")],
                           capture_output=True, check=True)
            subprocess.run([sips, "-z", str(GRID_H), str(GRID_W), os.path.join(d, "c.bmp"), "--out", out],
                           capture_output=True, check=True)
            with open(out, "rb") as fh:
                data = fh.read()
        except (subprocess.SubprocessError, OSError) as e:
            raise SplashError("could not convert %s with sips: %s" % (os.path.basename(path), e))
    rgb = parse_bmp(data)
    if len(rgb) != GRID_W * GRID_H * 3:
        raise SplashError("sips wrote a %d byte image, expected %d" % (len(rgb), GRID_W * GRID_H * 3))
    return rgb


def to_grid(path: str) -> bytes:
    """160x90 RGB (cover-cropped to 16:9) from the image at `path`."""
    _, w, h = validate(path)
    rgb = _rgb_pillow(path)
    if rgb is None:
        rgb = _rgb_sips(path, w, h)
    return rgb


def runs(rgb: bytes) -> List[Tuple[int, int, int, int, int, int]]:
    """Run-length rectangles (x, y, w, r, g, b) over the quantised grid; one row high each."""
    out: List[Tuple[int, int, int, int, int, int]] = []
    for y in range(GRID_H):
        x = 0
        while x < GRID_W:
            o = (y * GRID_W + x) * 3
            c = (rgb[o] & QUANT, rgb[o + 1] & QUANT, rgb[o + 2] & QUANT)
            x2 = x + 1
            while x2 < GRID_W:
                o2 = (y * GRID_W + x2) * 3
                if (rgb[o2] & QUANT, rgb[o2 + 1] & QUANT, rgb[o2 + 2] & QUANT) != c:
                    break
                x2 += 1
            out.append((x, y, x2 - x) + c)
            x = x2
    return out


def inc_text(rgb: bytes) -> str:
    rs = runs(rgb)
    lines = ["// Generated by ngbtool from the player's private --splash image. Never commit or distribute it.",
             "// {x, y, w, r, g, b} cells of a %dx%d grid; %d runs." % (GRID_W, GRID_H, len(rs))]
    lines += ["{%d,%d,%d,%d,%d,%d}," % r for r in rs]
    return "\n".join(lines) + "\n"


def prepare(path: str, tree: str) -> Dict:
    """Write src/present/splash_bg.inc under the staged build `tree` (after src/ is copied) and return the provenance
    record (file name and SHA-256 only, never the image)."""
    rgb = to_grid(path)
    text = inc_text(rgb)
    dst = os.path.join(tree, "src", "present", INC_NAME)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst, "w", encoding="utf-8") as fh:
        fh.write(text)
    return {"name": os.path.basename(path), "sha256": sha256_file(path), "runs": text.count("\n") - 2,
            "grid": "%dx%d" % (GRID_W, GRID_H)}


def clear(tree: str) -> None:
    """A build without an override must not pick up an earlier run's generated file."""
    p = os.path.join(tree, "src", "present", INC_NAME)
    if os.path.exists(p):
        os.unlink(p)


def resolve(option: Optional[str], env) -> Optional[str]:
    """--splash, else NGB_SPLASH, else None (the original art)."""
    p = option or env.get("NGB_SPLASH")
    return os.path.abspath(os.path.expanduser(p)) if p else None
