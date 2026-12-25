#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Frame diff between two renderers' frame directories (docs/research/DEKO3D-SHIM.md: the deko3d stand-in against the
Vulkan renderer on the same deterministic route).

Each directory is what tools/host-boot --frames N --frames-dir <dir> writes (frame_NNNNNN.png, 8-bit RGB/RGBA). Frames
are paired by name; each pair is compared per pixel (max channel delta) and per 16x16 tile (mean delta), and a frame
passes when no more than --max-over pixels exceed --tol and no tile mean exceeds --tile-max. The report lists every
frame (pass/fail, max delta, pixels over, worst tile and where), frames only one side has, and a summary line.
--diff-dir writes a diff image for each failing frame (red = delta x 4). Frames are game-derived: both directories,
the diff images and the report stay local (under ~/ngb-local), never in the repository.

Usage: frame_diff.py <dir-a> <dir-b> [--tol 2] [--max-over 8] [--tile 16] [--tile-max 1.0] [--report out.json]
                     [--diff-dir <dir>]                                         exit 0 all pass, 1 any fail, 2 bad input
"""
import argparse
import json
import os
import re
import struct
import sys
import zlib
from typing import Dict, List, NamedTuple, Optional, Tuple

FRAME = re.compile(r"^frame_(\d+)\.png$")
PNG_SIG = b"\x89PNG\r\n\x1a\n"


class Image(NamedTuple):
    w: int
    h: int
    rgba: bytes   # w * h * 4


class FrameDiffError(Exception):
    pass


# ------------------------------------------------------------------------------------------------------- PNG codec


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def _unfilter(raw: bytes, w: int, h: int, bpp: int) -> bytearray:
    stride = w * bpp
    out = bytearray(stride * h)
    prev = bytearray(stride)
    at = 0
    for y in range(h):
        ft = raw[at]
        line = bytearray(raw[at + 1:at + 1 + stride])
        at += 1 + stride
        if len(line) != stride:
            raise FrameDiffError("truncated PNG data")
        if ft == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif ft == 3:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 255
        elif ft == 4:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                up_left = prev[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + _paeth(left, prev[i], up_left)) & 255
        elif ft != 0:
            raise FrameDiffError(f"PNG filter {ft}")
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return out


def decode_png(data: bytes) -> Image:
    """8-bit RGB or RGBA, not interlaced (what the harness and the overlay's PNG encoder write)."""
    if data[:8] != PNG_SIG:
        raise FrameDiffError("not a PNG")
    at, idat, w = 8, [], 0
    h = ctype = 0
    while at + 8 <= len(data):
        n, kind = struct.unpack_from(">I4s", data, at)
        body = data[at + 8:at + 8 + n]
        at += 12 + n
        if kind == b"IHDR":
            w, h, depth, ctype, _comp, _filt, interlace = struct.unpack(">IIBBBBB", body)
            if depth != 8 or ctype not in (2, 6) or interlace:
                raise FrameDiffError(f"PNG format not supported (depth {depth}, colour type {ctype}, interlace {interlace})")
        elif kind == b"IDAT":
            idat.append(body)
        elif kind == b"IEND":
            break
    if not w or not idat:
        raise FrameDiffError("PNG without IHDR or IDAT")
    bpp = 4 if ctype == 6 else 3
    px = _unfilter(zlib.decompress(b"".join(idat)), w, h, bpp)
    if bpp == 4:
        return Image(w, h, bytes(px))
    rgba = bytearray(w * h * 4)
    rgba[0::4], rgba[1::4], rgba[2::4] = px[0::3], px[1::3], px[2::3]
    rgba[3::4] = b"\xff" * (w * h)
    return Image(w, h, bytes(rgba))


def encode_png(img: Image) -> bytes:
    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)

    stride = img.w * 4
    raw = b"".join(b"\x00" + img.rgba[y * stride:(y + 1) * stride] for y in range(img.h))
    return (PNG_SIG + chunk(b"IHDR", struct.pack(">IIBBBBB", img.w, img.h, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


# ------------------------------------------------------------------------------------------------------- compare


class FrameResult(NamedTuple):
    name: str
    ok: bool
    max_delta: int
    over: int
    worst_tile: float
    worst_at: Tuple[int, int]
    size_mismatch: bool


def compare(a: Image, b: Image, tol: int, tile: int, max_over: int, tile_max: float, name: str = "",
            diff: Optional[bytearray] = None) -> FrameResult:
    """Colour channels only (alpha is the target format's business). `diff`, when given, gets the diff image."""
    if (a.w, a.h) != (b.w, b.h):
        return FrameResult(name, False, 255, a.w * a.h, 255.0, (0, 0), True)
    w, h = a.w, a.h
    tx, ty = (w + tile - 1) // tile, (h + tile - 1) // tile
    sums = [0] * (tx * ty)
    over = max_delta = 0
    pa, pb = a.rgba, b.rgba
    for y in range(h):
        row = y * w * 4
        trow = (y // tile) * tx
        for x in range(w):
            i = row + 4 * x
            d = max(abs(pa[i] - pb[i]), abs(pa[i + 1] - pb[i + 1]), abs(pa[i + 2] - pb[i + 2]))
            if d:
                sums[trow + x // tile] += d
                if d > max_delta:
                    max_delta = d
                if d > tol:
                    over += 1
            if diff is not None:
                diff[i] = min(255, d * 4)
                diff[i + 1] = diff[i + 2] = min(255, d)
                diff[i + 3] = 255
    worst, worst_i = 0.0, 0
    for i, s in enumerate(sums):
        tw = min(tile, w - (i % tx) * tile)
        th = min(tile, h - (i // tx) * tile)
        m = s / float(tw * th)
        if m > worst:
            worst, worst_i = m, i
    ok = over <= max_over and worst <= tile_max
    return FrameResult(name, ok, max_delta, over, round(worst, 3), ((worst_i % tx) * tile, (worst_i // tx) * tile), False)


def frames_in(d: str) -> Dict[str, str]:
    if not os.path.isdir(d):
        raise FrameDiffError(f"not a folder: {d}")
    return {n: os.path.join(d, n) for n in sorted(os.listdir(d)) if FRAME.match(n)}


def run(dir_a: str, dir_b: str, tol: int = 2, max_over: int = 8, tile: int = 16, tile_max: float = 1.0,
        diff_dir: Optional[str] = None) -> Dict[str, object]:
    fa, fb = frames_in(dir_a), frames_in(dir_b)
    both = [n for n in fa if n in fb]
    results: List[FrameResult] = []
    for n in both:
        with open(fa[n], "rb") as f:  # NOSONAR frames listed from a checked folder
            ia = decode_png(f.read())
        with open(fb[n], "rb") as f:  # NOSONAR frames listed from a checked folder
            ib = decode_png(f.read())
        diff = bytearray(ia.w * ia.h * 4) if diff_dir and (ia.w, ia.h) == (ib.w, ib.h) else None
        r = compare(ia, ib, tol, tile, max_over, tile_max, n, diff)
        results.append(r)
        if diff_dir and not r.ok and diff is not None:
            with open(os.path.join(diff_dir, n.replace(".png", "-diff.png")), "wb") as f:  # NOSONAR checked folder
                f.write(encode_png(Image(ia.w, ia.h, bytes(diff))))
    failed = [r for r in results if not r.ok]
    return {
        "compared": len(results),
        "passed": len(results) - len(failed),
        "failed": len(failed),
        "first_fail": failed[0].name if failed else "",
        "only_a": [n for n in fa if n not in fb],
        "only_b": [n for n in fb if n not in fa],
        "max_delta": max((r.max_delta for r in results), default=0),
        "settings": {"tol": tol, "max_over": max_over, "tile": tile, "tile_max": tile_max},
        "frames": [r._asdict() for r in results],
    }


def checked_dir(p: str) -> str:
    rp = os.path.realpath(os.path.expanduser(p)) if isinstance(p, str) and p and "\0" not in p else ""
    if not rp or not os.path.isdir(rp):
        raise FrameDiffError(f"not a folder: {p}")
    return rp


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("dir_a")
    ap.add_argument("dir_b")
    ap.add_argument("--tol", type=int, default=2)
    ap.add_argument("--max-over", type=int, default=8)
    ap.add_argument("--tile", type=int, default=16)
    ap.add_argument("--tile-max", type=float, default=1.0)
    ap.add_argument("--report", metavar="OUT.json")
    ap.add_argument("--diff-dir")
    a = ap.parse_args(argv)
    try:
        diff_dir = checked_dir(a.diff_dir) if a.diff_dir else None
        rep = run(checked_dir(a.dir_a), checked_dir(a.dir_b), a.tol, a.max_over, max(1, a.tile), a.tile_max, diff_dir)
        if a.report:
            out = os.path.realpath(a.report)
            if not os.path.isdir(os.path.dirname(out)):
                raise FrameDiffError(f"report folder missing: {out}")
            with open(out, "w", encoding="utf-8") as f:  # NOSONAR folder checked above
                json.dump(rep, f, indent=1)
    except (FrameDiffError, OSError, zlib.error) as e:
        print(f"frame-diff: {e}", file=sys.stderr)
        return 2
    for fr in rep["frames"]:
        if not fr["ok"]:
            print(f"frame-diff: FAIL {fr['name']} max={fr['max_delta']} over={fr['over']} worst_tile={fr['worst_tile']} "
                  f"at={fr['worst_at'][0]},{fr['worst_at'][1]}{' size' if fr['size_mismatch'] else ''}")
    status = "PASS" if rep["failed"] == 0 and rep["compared"] > 0 and not rep["only_a"] and not rep["only_b"] else "FAIL"
    print(f"frame-diff: {status} compared={rep['compared']} passed={rep['passed']} failed={rep['failed']} "
          f"only_a={len(rep['only_a'])} only_b={len(rep['only_b'])} max_delta={rep['max_delta']} first_fail={rep['first_fail'] or '-'}")
    return 0 if status == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
