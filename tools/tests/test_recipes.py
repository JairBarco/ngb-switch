"""ngbtool.recipes: the NGBR recipe-list format the renderer reads (src/gfx/pipeline_cache.hpp), merge, packaging."""
import os
import shutil
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from ngbtool import forwarder as fw  # noqa: E402
from ngbtool import recipes as r  # noqa: E402
from ngbtool import titlensp as t  # noqa: E402


def slurp(p):
    with open(p, "rb") as fh:
        return fh.read()


def spit(p, data):
    with open(p, "wb") as fh:
        fh.write(data)


def req(i):
    """A synthetic request record (not a real pipeline state; only the format matters here)."""
    return struct.pack("<I", 1) + struct.pack("<I", i) + b"\0" * (r.REQ_BYTES - 8)


class Recipes(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb recipes ")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def write(self, name, recs):
        p = os.path.join(self.tmp, name)
        with open(p, "wb") as fh:
            fh.write(r.encode(recs))
        return p

    def test_round_trip_and_header(self):
        p = self.write("a.bin", [req(1) + struct.pack("<I", 5), req(2)])
        data = slurp(p)
        self.assertEqual(data[:4], b"NGBR")
        self.assertEqual(struct.unpack_from("<H", data, 4)[0], 1)
        self.assertEqual(r.read(p), [req(1) + struct.pack("<I", 5), req(2)])
        self.assertEqual(r.check(p), 2)

    def test_merge_dedupes_and_sums_uses_in_first_seen_order(self):
        a = self.write("a.bin", [req(1) + struct.pack("<I", 5), req(2) + struct.pack("<I", 1)])
        b = self.write("b.bin", [req(2) + struct.pack("<I", 3), req(3) + struct.pack("<I", 0), b"short"])
        recs, st = r.merge([a, b])
        self.assertEqual([x[:r.REQ_BYTES] for x in recs], [req(1), req(2), req(3)])
        self.assertEqual([struct.unpack("<I", x[r.REQ_BYTES:])[0] for x in recs], [5, 4, 0])
        self.assertEqual((st["records"], st["unique"], st["bad"]), (5, 3, 1))

    def test_damaged_lists_are_refused(self):
        p = self.write("a.bin", [req(1)])
        data = bytearray(slurp(p))
        data[-1] ^= 0xFF
        bad = os.path.join(self.tmp, "bad.bin")
        spit(bad, bytes(data))
        with self.assertRaises(r.RecipeError):
            r.read(bad)
        empty = self.write("empty.bin", [])
        with self.assertRaises(r.RecipeError):
            r.check(empty)

    def test_cli_merge(self):
        a = self.write("a.bin", [req(1)])
        b = self.write("b.bin", [req(1), req(2)])
        out = os.path.join(self.tmp, "out.bin")
        self.assertEqual(r.main(["merge", "-o", out, a, b, os.path.join(self.tmp, "missing.bin")]), 0)
        self.assertEqual(r.check(out), 2)

    def test_nsp_takes_the_package_list_only_with_game_data(self):
        pkg = os.path.join(self.tmp, "switch-sd", "switch", "ngb-switch")
        game = os.path.join(pkg, "game")
        os.makedirs(game)
        os.makedirs(os.path.join(pkg, "cache"))
        self.assertIsNone(t.shipped_recipes(game, None))
        lst = os.path.join(pkg, "cache", r.SHIPPED_NAME)
        with open(lst, "wb") as fh:
            fh.write(r.encode([req(1)]))
        self.assertEqual(os.path.realpath(t.shipped_recipes(game, None)), os.path.realpath(lst))
        self.assertIsNone(t.shipped_recipes(None, None))
        with self.assertRaises(fw.ForwarderError):
            t.shipped_recipes(None, lst)   # the public launcher never carries a list
        bad = os.path.join(self.tmp, "bad.bin")
        spit(bad, b"NGBR")
        with self.assertRaises(fw.ForwarderError):
            t.shipped_recipes(game, bad)


if __name__ == "__main__":
    unittest.main()
