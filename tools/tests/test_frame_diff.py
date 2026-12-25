# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/frame_diff.py on synthetic frames made here: the PNG codec (every filter type, RGB and RGBA), the per-pixel
and per-tile thresholds, pairing by name, and the command line."""
import importlib.util
import io
import json
import os
import struct
import sys
import tempfile
import unittest
import zlib
from contextlib import redirect_stdout

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = os.path.dirname(TOOLS)
_spec = importlib.util.spec_from_file_location("frame_diff", os.path.join(REPO, "scripts", "frame_diff.py"))
fd = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fd)


def image(w, h, f):
    px = bytearray()
    for y in range(h):
        for x in range(w):
            px += bytes(f(x, y))
    return fd.Image(w, h, bytes(px))


def gradient(x, y):
    return (x * 7 & 255, y * 5 & 255, (x + y) * 3 & 255, 255)


def png_filtered(img, filters, rgb=False):
    """A PNG with the given filter type per row (the encoder only writes type 0)."""
    bpp = 3 if rgb else 4
    stride = img.w * bpp
    rows = []
    for y in range(img.h):
        src = img.rgba[y * img.w * 4:(y + 1) * img.w * 4]
        rows.append(bytes(b for i, b in enumerate(src) if not rgb or i % 4 != 3))
    raw = bytearray()
    prev = bytes(stride)
    for y, line in enumerate(rows):
        ft = filters[y % len(filters)]
        out = bytearray(stride)
        for i in range(stride):
            left = line[i - bpp] if i >= bpp else 0
            up = prev[i]
            ul = prev[i - bpp] if i >= bpp else 0
            pred = {0: 0, 1: left, 2: up, 3: (left + up) >> 1, 4: fd._paeth(left, up, ul)}[ft]
            out[i] = (line[i] - pred) & 255
        raw += bytes([ft]) + out
        prev = line

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)

    return (fd.PNG_SIG + chunk(b"IHDR", struct.pack(">IIBBBBB", img.w, img.h, 8, 2 if rgb else 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b""))


class Codec(unittest.TestCase):
    def test_round_trip(self):
        img = image(37, 21, gradient)
        self.assertEqual(fd.decode_png(fd.encode_png(img)), img)

    def test_every_filter_rgb_and_rgba(self):
        img = image(19, 11, gradient)
        for rgb in (False, True):
            got = fd.decode_png(png_filtered(img, [0, 1, 2, 3, 4], rgb))
            self.assertEqual(got, img, f"rgb={rgb}")

    def test_rejects(self):
        for bad in (b"nope", fd.PNG_SIG + b"\0" * 8):
            with self.assertRaises(fd.FrameDiffError):
                fd.decode_png(bad)


class Compare(unittest.TestCase):
    def test_thresholds(self):
        a = image(32, 32, gradient)
        self.assertTrue(fd.compare(a, a, 2, 16, 8, 1.0).ok)
        # Three pixels off by 50 in one tile: under max_over, and the tile mean 150/256 is under 1.0.
        px = bytearray(a.rgba)
        for x in (1, 2, 3):
            px[4 * (40 + x)] ^= 50
        b = fd.Image(32, 32, bytes(px))
        r = fd.compare(a, b, 2, 16, 8, 1.0)
        self.assertTrue(r.ok)
        self.assertEqual((r.max_delta, r.over, r.worst_at), (50, 3, (0, 0)))
        self.assertFalse(fd.compare(a, b, 2, 16, 2, 1.0).ok)       # more pixels over than allowed
        self.assertFalse(fd.compare(a, b, 2, 16, 8, 0.5).ok)       # the tile mean over its limit
        # A uniform delta of 1 everywhere: within tol, but every tile mean is 1.0.
        c = fd.Image(32, 32, bytes(v if i % 4 == 3 else min(255, v + 1) for i, v in enumerate(a.rgba)))
        self.assertTrue(fd.compare(a, c, 2, 16, 8, 1.0).ok)
        self.assertFalse(fd.compare(a, c, 2, 16, 8, 0.9).ok)

    def test_alpha_ignored_and_size(self):
        a = image(8, 8, gradient)
        b = fd.Image(8, 8, bytes(0 if i % 4 == 3 else v for i, v in enumerate(a.rgba)))
        self.assertEqual(fd.compare(a, b, 0, 16, 0, 0.0).max_delta, 0)
        self.assertTrue(fd.compare(a, image(8, 9, gradient), 2, 16, 8, 1.0).size_mismatch)


class Cli(unittest.TestCase):
    def test_dirs(self):
        with tempfile.TemporaryDirectory() as t:
            da, db, dd = (os.path.join(t, n) for n in ("a", "b", "d"))
            for d in (da, db, dd):
                os.mkdir(d)
            img = image(16, 16, gradient)
            bad = fd.Image(16, 16, bytes(255 - v if i % 4 != 3 else v for i, v in enumerate(img.rgba)))
            for n, (ia, ib) in {"frame_000001.png": (img, img), "frame_000002.png": (img, bad)}.items():
                with open(os.path.join(da, n), "wb") as f:
                    f.write(fd.encode_png(ia))
                with open(os.path.join(db, n), "wb") as f:
                    f.write(fd.encode_png(ib))
            with open(os.path.join(da, "frame_000003.png"), "wb") as f:
                f.write(fd.encode_png(img))
            with open(os.path.join(db, "notes.txt"), "w") as f:
                f.write("not a frame")
            rep = os.path.join(t, "r.json")
            out = io.StringIO()
            with redirect_stdout(out):
                rc = fd.main([da, db, "--report", rep, "--diff-dir", dd])
            self.assertEqual(rc, 1)
            with open(rep) as f:
                r = json.load(f)
            self.assertEqual((r["compared"], r["passed"], r["failed"], r["first_fail"]), (2, 1, 1, "frame_000002.png"))
            self.assertEqual(r["only_a"], ["frame_000003.png"])
            self.assertEqual(os.listdir(dd), ["frame_000002-diff.png"])
            self.assertIn("FAIL compared=2", out.getvalue())
            os.remove(os.path.join(da, "frame_000003.png"))
            os.remove(os.path.join(db, "frame_000002.png"))
            os.remove(os.path.join(da, "frame_000002.png"))
            with redirect_stdout(io.StringIO()):
                self.assertEqual(fd.main([da, db]), 0)
                self.assertEqual(fd.main([da, os.path.join(t, "missing")]), 2)


if __name__ == "__main__":
    unittest.main()
