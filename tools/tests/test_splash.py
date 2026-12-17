"""--splash: validation, conversion of a synthetic image, the default path unchanged, provenance. Synthetic only."""
import hashlib
import os
import shutil
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/tools")

from ngbtool import paths, splash, switchbuild  # noqa: E402

ROOT = paths.REPO_ROOT


def make_png(path, w, h, fn):
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        for x in range(w):
            raw += bytes(fn(x, y))

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as fh:
        fh.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                 + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b""))


def can_convert():
    try:
        import PIL  # noqa: F401
        return True
    except ImportError:
        return shutil.which("sips") is not None


class SplashTests(unittest.TestCase):
    def test_validation(self):
        with tempfile.TemporaryDirectory() as d:
            ok = os.path.join(d, "ok.png")
            make_png(ok, 640, 360, lambda x, y: (1, 2, 3))
            self.assertEqual(splash.validate(ok), ("png", 640, 360))
            small = os.path.join(d, "small.png")
            make_png(small, 320, 180, lambda x, y: (1, 2, 3))
            with self.assertRaises(splash.SplashError):
                splash.validate(small)
            junk = os.path.join(d, "junk.png")
            open(junk, "wb").write(b"not an image at all")
            with self.assertRaises(splash.SplashError):
                splash.validate(junk)
            with self.assertRaises(splash.SplashError):
                splash.validate(os.path.join(d, "missing.png"))

    def test_resolve(self):
        self.assertIsNone(splash.resolve(None, {}))
        self.assertEqual(splash.resolve(None, {"NGB_SPLASH": "/x/y.png"}), "/x/y.png")
        self.assertEqual(splash.resolve("/a.png", {"NGB_SPLASH": "/x/y.png"}), "/a.png")

    def test_runs_merge_and_cover_the_grid(self):
        rgb = bytes([200, 100, 50]) * (splash.GRID_W * splash.GRID_H)
        rs = splash.runs(rgb)
        self.assertEqual(len(rs), splash.GRID_H)   # one run per row
        self.assertEqual(rs[0], (0, 0, splash.GRID_W, 200 & 0xF8, 100 & 0xF8, 50 & 0xF8))
        # A change at x=10 splits the row into two runs.
        row = bytearray(rgb)
        for x in range(10, splash.GRID_W):
            row[x * 3:x * 3 + 3] = bytes([0, 0, 0])
        self.assertEqual([r[2] for r in splash.runs(bytes(row))[:2]], [10, splash.GRID_W - 10])

    def test_conversion_of_a_synthetic_image(self):
        if not can_convert():
            self.skipTest("neither Pillow nor sips")
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "wide.png")   # 4:3-ish wider than 16:9 is cropped; left half red, right half blue
            make_png(src, 800, 400, lambda x, y: (240, 16, 16) if x < 400 else (16, 16, 240))
            rgb = splash.to_grid(src)
            self.assertEqual(len(rgb), splash.GRID_W * splash.GRID_H * 3)
            mid = splash.GRID_H // 2
            left = rgb[(mid * splash.GRID_W + 5) * 3:][:3]
            right = rgb[(mid * splash.GRID_W + splash.GRID_W - 6) * 3:][:3]
            self.assertGreater(left[0], 200)
            self.assertLess(left[2], 60)
            self.assertGreater(right[2], 200)
            self.assertLess(right[0], 60)

    def test_prepare_writes_only_into_the_staged_tree_and_records_provenance(self):
        if not can_convert():
            self.skipTest("neither Pillow nor sips")
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "my private pic.png")
            make_png(src, 640, 360, lambda x, y: (10, 200, 30))
            tree = os.path.join(d, "tree")
            rec = splash.prepare(src, tree)
            self.assertEqual(rec["name"], "my private pic.png")
            self.assertEqual(rec["sha256"], hashlib.sha256(open(src, "rb").read()).hexdigest())
            self.assertNotIn("/", rec["name"])
            inc = open(os.path.join(tree, "src", "present", splash.INC_NAME)).read()
            self.assertIn("{0,0,160,", inc)
            self.assertEqual(rec["runs"], splash.GRID_H)

    def test_stage_tree_default_has_no_override_and_drops_a_stale_one(self):
        with tempfile.TemporaryDirectory() as d:
            tree = os.path.join(d, "tree")
            self.assertIsNone(switchbuild.stage_tree(ROOT, tree))
            inc = os.path.join(tree, "src", "present", splash.INC_NAME)
            self.assertFalse(os.path.exists(inc))
            # Never in the repo itself.
            self.assertFalse(os.path.exists(os.path.join(ROOT, "src", "present", splash.INC_NAME)))
            os.makedirs(os.path.dirname(inc), exist_ok=True)
            open(inc, "w").write("stale")
            self.assertIsNone(switchbuild.stage_tree(ROOT, tree))   # the src/ copy is replaced
            self.assertFalse(os.path.exists(inc))

    def test_stage_tree_rejects_a_bad_image_and_embeds_a_good_one(self):
        with tempfile.TemporaryDirectory() as d:
            bad = os.path.join(d, "bad.png")
            open(bad, "wb").write(b"zzzz")
            with self.assertRaises(splash.SplashError):
                switchbuild.stage_tree(ROOT, os.path.join(d, "t1"), splash=bad)
            if can_convert():
                good = os.path.join(d, "good.png")
                make_png(good, 640, 360, lambda x, y: (x % 256, y % 256, 90))
                rec = switchbuild.stage_tree(ROOT, os.path.join(d, "t2"), splash=good)
                self.assertTrue(os.path.isfile(os.path.join(d, "t2", "src", "present", splash.INC_NAME)))
                self.assertEqual(rec["grid"], "160x90")


if __name__ == "__main__":
    unittest.main()
