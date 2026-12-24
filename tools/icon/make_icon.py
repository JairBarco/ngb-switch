#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Draws the original ngb-switch NRO icon: 256x256 baseline JPEG, no EXIF, from code. Our own art only.

An abstract eight-point blade mark (a faceted star of our own design) over a dark background with crimson and steel
accents, and the letters "NGB". No game art, no publisher or developer logos.

    python3 tools/icon/make_icon.py [out.jpg]        (default: assets/icon/ngb-icon.jpg)

The picture is rasterised by this script (3x3 supersampled, pure Python, deterministic) into a PPM. The JPEG encoder is
Pillow when installed, else `sips` (macOS), else ImageMagick; the same encoder gives the same bytes every run.
"""
from __future__ import annotations

import math
import os
import shutil
import subprocess
import sys
import tempfile

SIZE = 256
SS = 3
W = SIZE * SS

BG_IN, BG_OUT = (30, 12, 20), (10, 10, 16)
CRIMSON, CRIMSON_DK = (190, 18, 44), (116, 10, 30)
STEEL, STEEL_LT, STEEL_DK = (150, 162, 180), (222, 230, 240), (78, 86, 102)


def polygon(cx, cy, r, n, rot=0.0):
    return [(cx + r * math.cos(rot + 2 * math.pi * i / n), cy + r * math.sin(rot + 2 * math.pi * i / n)) for i in range(n)]


class Canvas:
    def __init__(self):
        self.px = []
        c = W / 2.0
        for y in range(W):
            row = []
            for x in range(W):
                d = min(1.0, math.hypot(x - c, y - c * 0.9) / (W * 0.72))
                row.append(tuple(int(BG_IN[k] + (BG_OUT[k] - BG_IN[k]) * d) for k in range(3)))
            self.px.append(row)

    def fill(self, pts, color):
        """Even-odd scanline fill; pts are in 256-space and scaled up by SS."""
        p = [(x * SS, y * SS) for x, y in pts]
        n = len(p)
        ys = [q[1] for q in p]
        for y in range(max(0, int(math.floor(min(ys)))), min(W - 1, int(math.ceil(max(ys)))) + 1):
            yc = y + 0.5
            xs = []
            for i in range(n):
                (x0, y0), (x1, y1) = p[i], p[(i + 1) % n]
                if (y0 <= yc < y1) or (y1 <= yc < y0):
                    xs.append(x0 + (yc - y0) * (x1 - x0) / (y1 - y0))
            xs.sort()
            row = self.px[y]
            for a, b in zip(xs[0::2], xs[1::2]):
                for x in range(max(0, int(math.ceil(a - 0.5))), min(W, int(math.ceil(b - 0.5)))):
                    row[x] = color

    def fill_rings(self, rings, color):
        """Even-odd fill of several rings at once (outline plus holes)."""
        ps = [[(x * SS, y * SS) for x, y in r] for r in rings]
        ys = [q[1] for r in ps for q in r]
        for y in range(max(0, int(math.floor(min(ys)))), min(W - 1, int(math.ceil(max(ys)))) + 1):
            yc = y + 0.5
            xs = []
            for p in ps:
                for i in range(len(p)):
                    (x0, y0), (x1, y1) = p[i], p[(i + 1) % len(p)]
                    if (y0 <= yc < y1) or (y1 <= yc < y0):
                        xs.append(x0 + (yc - y0) * (x1 - x0) / (y1 - y0))
            xs.sort()
            row = self.px[y]
            for a, b in zip(xs[0::2], xs[1::2]):
                for x in range(max(0, int(math.ceil(a - 0.5))), min(W, int(math.ceil(b - 0.5)))):
                    row[x] = color

    def rect(self, x0, y0, x1, y1, color):
        self.fill([(x0, y0), (x1, y0), (x1, y1), (x0, y1)], color)

    def ppm(self):
        out = bytearray(b"P6\n%d %d\n255\n" % (SIZE, SIZE))
        for y in range(SIZE):
            for x in range(SIZE):
                acc = [0, 0, 0]
                for j in range(SS):
                    r = self.px[y * SS + j]
                    for i in range(SS):
                        c = r[x * SS + i]
                        acc[0] += c[0]; acc[1] += c[1]; acc[2] += c[2]
                out += bytes(v // (SS * SS) for v in acc)
        return bytes(out)


def draw_mark(cv, cx, cy, R):
    r = R * 0.30
    cv.fill(polygon(cx, cy, R * 1.06, 48), (22, 22, 30))                       # dark disc behind the mark
    ring = polygon(cx, cy, R * 1.0, 48)
    cv.fill(ring, STEEL_DK)
    cv.fill(polygon(cx, cy, R * 0.96, 48), (16, 16, 24))
    # eight-point star: long blades on the diagonals, short ones on the axes; each blade split into two facets
    for k in range(8):
        a = math.radians(22.5 + 45 * k)
        tip_r = R * (0.92 if k % 2 == 0 else 0.62)
        tip = (cx + tip_r * math.cos(a), cy + tip_r * math.sin(a))
        left = (cx + r * math.cos(a - math.radians(22.5)), cy + r * math.sin(a - math.radians(22.5)))
        right = (cx + r * math.cos(a + math.radians(22.5)), cy + r * math.sin(a + math.radians(22.5)))
        ctr = (cx, cy)
        long_blade = k % 2 == 0
        cv.fill([ctr, left, tip], STEEL_LT if long_blade else STEEL)
        cv.fill([ctr, tip, right], CRIMSON if long_blade else CRIMSON_DK)
    cv.fill(polygon(cx, cy, r * 0.95, 8, math.radians(22.5)), (16, 16, 24))     # hub
    cv.fill(polygon(cx, cy, r * 0.55, 32), CRIMSON)
    cv.fill(polygon(cx, cy, r * 0.22, 24), (16, 16, 24))


def letters(cv, x, y, h, t, color):
    w = h * 0.72
    gap = h * 0.34
    # N
    cv.rect(x, y, x + t, y + h, color)
    cv.rect(x + w - t, y, x + w, y + h, color)
    cv.fill([(x, y), (x + t * 1.2, y), (x + w, y + h), (x + w - t * 1.2, y + h)], color)
    # G
    gx = x + w + gap
    cv.rect(gx, y, gx + t, y + h, color)
    cv.rect(gx, y, gx + w, y + t, color)
    cv.rect(gx, y + h - t, gx + w, y + h, color)
    cv.rect(gx + w - t, y + h * 0.5, gx + w, y + h, color)
    cv.rect(gx + w * 0.5, y + h * 0.5, gx + w, y + h * 0.5 + t, color)
    # B: continuous straight stem, two bevelled bowls on the right (the upper one a little narrower), a waist between
    bx = gx + w + gap
    ym = y + h * 0.5
    cv.rect(bx, y, bx + t, y + h, color)
    for top, bot, xr in ((y, ym + t / 2, bx + w * 0.92), (ym - t / 2, y + h, bx + w)):
        co, ci = t * 0.9, t * 0.3
        outer = [(bx, top), (xr - co, top), (xr, top + co), (xr, bot - co), (xr - co, bot), (bx, bot)]
        hy0, hy1 = top + t, bot - t
        if top > y:
            hy0 = top + t
        if bot < y + h:
            hy1 = bot - t
        hole = [(bx + t, hy0), (xr - t - ci, hy0), (xr - t, hy0 + ci), (xr - t, hy1 - ci), (xr - t - ci, hy1), (bx + t, hy1)]
        cv.fill_rings([outer, hole], color)


def render_ppm() -> bytes:
    cv = Canvas()
    cv.rect(0, 0, SIZE, 6, CRIMSON_DK)                                         # top and bottom edge bars
    cv.rect(0, SIZE - 6, SIZE, SIZE, CRIMSON_DK)
    draw_mark(cv, 128, 106, 84)
    h, t = 38, 8
    total = 3 * h * 0.72 + 2 * h * 0.34
    letters(cv, (SIZE - total) / 2, 196, h, t, STEEL_LT)
    cv.rect((SIZE - total) / 2, 240, (SIZE + total) / 2, 243, CRIMSON)
    return cv.ppm()


def encode_jpeg(ppm: bytes, out: str) -> str:
    """Baseline JPEG, no EXIF. Returns the encoder used."""
    try:
        from PIL import Image  # type: ignore
        im = Image.frombytes("RGB", (SIZE, SIZE), ppm.split(b"255\n", 1)[1])
        im.save(out, "JPEG", quality=92, progressive=False, optimize=False, subsampling=0)
        return "pillow"
    except ImportError:
        pass
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "icon.ppm")
        with open(src, "wb") as fh:
            fh.write(ppm)
        sips = shutil.which("sips")
        if sips:
            subprocess.run([sips, "-s", "format", "jpeg", "-s", "formatOptions", "92", src, "--out", out],
                           check=True, capture_output=True)
            strip_exif(out)
            return "sips"
        for tool in (["magick"], ["convert"]):
            if shutil.which(tool[0]):
                subprocess.run(tool + [src, "-strip", "-quality", "92", "-interlace", "None", "-sampling-factor", "4:4:4",
                                       out], check=True, capture_output=True)
                return tool[0]
    raise SystemExit("need Pillow, `sips` or ImageMagick to encode the JPEG")


def strip_exif(path: str) -> None:
    """Drop APP1..APP15 and COM segments (EXIF, XMP, ICC kept out) so the file is the bare baseline JPEG."""
    with open(path, "rb") as fh:
        d = fh.read()
    out = bytearray(d[:2])
    i = 2
    while i + 4 <= len(d):
        if d[i] != 0xFF:
            break
        m = d[i + 1]
        ln = int.from_bytes(d[i + 2:i + 4], "big")
        if m == 0xDA:
            out += d[i:]
            break
        if not (0xE1 <= m <= 0xEF or m == 0xFE):
            out += d[i:i + 2 + ln]
        i += 2 + ln
    with open(path, "wb") as fh:
        fh.write(bytes(out))


SPLASH = 64      # the boot splash draws the mark as SPLASH x SPLASH colour blocks (src/present/splash_icon.inc)
SPLASH_STEP = 24  # channel quantisation, keeps the run count (and the file) small


def splash_inc(ppm: bytes) -> str:
    """The icon box-filtered to SPLASH x SPLASH, quantised, as {x, y, w, h, r, g, b} rectangles (runs merged
    horizontally, then stacked vertically). Our own art only; deterministic."""
    pix = ppm.split(b"255\n", 1)[1]
    k = SIZE // SPLASH
    grid = []
    for y in range(SPLASH):
        row = []
        for x in range(SPLASH):
            acc = [0, 0, 0]
            for j in range(k):
                for i in range(k):
                    o = ((y * k + j) * SIZE + x * k + i) * 3
                    for c in range(3):
                        acc[c] += pix[o + c]
            row.append(tuple(min(255, int(round(v / (k * k) / SPLASH_STEP)) * SPLASH_STEP) for v in acc))
        grid.append(row)
    runs = []   # [x, y, w, h, color]
    open_runs = {}
    for y in range(SPLASH):
        cur = {}
        x = 0
        while x < SPLASH:
            c = grid[y][x]
            w = 1
            while x + w < SPLASH and grid[y][x + w] == c:
                w += 1
            prev = open_runs.get((x, w, c))
            if prev is not None:
                prev[3] += 1
                cur[(x, w, c)] = prev
            else:
                r = [x, y, w, 1, c]
                runs.append(r)
                cur[(x, w, c)] = r
            x += w
        open_runs = cur
    out = ["// SPDX-License-Identifier: GPL-3.0-or-later",
           "// Generated by tools/icon/make_icon.py --splash-inc (the original ngb-switch mark, %dx%d blocks). Do not edit." % (SPLASH, SPLASH),
           "// {x, y, w, h, r, g, b} in a %dx%d grid; %d rectangles." % (SPLASH, SPLASH, len(runs))]
    for x, y, w, h, c in runs:
        out.append("{%d,%d,%d,%d,%d,%d,%d}," % (x, y, w, h, c[0], c[1], c[2]))
    return "\n".join(out) + "\n"


def checked_out(p: str) -> str:
    """The one place a command-line output path is validated: real absolute path, no NUL."""
    if not p.strip() or "\0" in p:
        raise SystemExit("make_icon: empty or invalid output path")
    return os.path.realpath(p)


def main(argv) -> None:
    if len(argv) > 2 and argv[1] == "--splash-inc":
        with open(checked_out(argv[2]), "w") as fh:  # NOSONAR validated by checked_out
            fh.write(splash_inc(render_ppm()))
        print("wrote %s" % argv[2])
        return
    out = argv[1] if len(argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "assets", "icon", "ngb-icon.jpg")
    out = checked_out(out)
    os.makedirs(os.path.dirname(out), exist_ok=True)  # NOSONAR validated by checked_out
    enc = encode_jpeg(render_ppm(), out)
    print("wrote %s (%d bytes, %s)" % (out, os.path.getsize(out), enc))


if __name__ == "__main__":
    main(sys.argv)
