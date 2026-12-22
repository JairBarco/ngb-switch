"""`ngb io-prefetch-list` (ADR 0030 (m)): trace -> first-touch (file, block) list. Synthetic traces only."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, ioprefetch  # noqa: E402

BS = 1 << ioprefetch.DEFAULT_SHIFT

TRACE = """# ngb io trace v1
F 1 cache/partition0.img
F 2 game/a.bin
R 100 1 0 512 512 10 S
R 200 2 0 4096 4096 10 A
R 300 2 100 16 16 5 S
F 3 game/sub/b.bin
R 400 3 %d %d %d 7 A
R 500 2 %d 10 10 3 S
R 600 2 %d 10 0 3 S
""" % (BS - 4, 8, 8, 3 * BS, 9 * BS)


class BuildList(unittest.TestCase):
    def test_first_touch_order_spanning_blocks_and_skips(self):
        items = ioprefetch.build_list(TRACE.splitlines(True))
        # cache/ is not a game file; a read straddling a block boundary lists both blocks; re-reads are not repeated;
        # a read that got nothing (EOF) adds nothing.
        self.assertEqual(items, [("a.bin", 0), ("sub/b.bin", 0), ("sub/b.bin", 1), ("a.bin", 3)])

    def test_format_round_trips_through_the_runtime_format(self):
        text = ioprefetch.format_list([("a.bin", 0), ("sub/b.bin", 12)])
        lines = [l for l in text.splitlines() if not l.startswith("#")]
        self.assertEqual(lines, ["a.bin\t0", "sub/b.bin\t12"])

    def test_scene_marks_after_a_guest_time_gap(self):
        ms = 1000000
        trace = ("F 2 game/a.bin\nR %d 2 0 16 16 1 S\nR %d 2 0 16 16 1 S\nR %d 2 %d 16 16 1 S\nR %d 2 %d 16 16 1 S\n"
                 % (0, 5000 * ms, 5100 * ms, BS, 5200 * ms, 2 * BS))
        # The re-read at 5000 ms is not a first touch: the gap counts from 0 ms to the next new block at 5100 ms.
        items = ioprefetch.build_list(trace.splitlines(True), scene_gap_ms=1000)
        self.assertEqual(items, [("a.bin", 0), ioprefetch.SCENE, ("a.bin", 1), ("a.bin", 2)])
        self.assertEqual(ioprefetch.build_list(trace.splitlines(True)), [("a.bin", 0), ("a.bin", 1), ("a.bin", 2)])
        text = ioprefetch.format_list(items)
        self.assertIn("a.bin\t0\n#scene\na.bin\t1\n", text)

    def test_malformed_traces_fail(self):
        for bad in ("R 1 9 0 1 1 1 S\n", "F 1\n", "X 1\n", "F 1 game/a\nR 1 1 x 1 1 1 S\n"):
            with self.assertRaises(ioprefetch.TraceError):
                ioprefetch.build_list(bad.splitlines(True))


class Command(unittest.TestCase):
    def test_writes_outside_the_repo_and_refuses_inside(self):
        with tempfile.TemporaryDirectory() as d:
            tr = os.path.join(d, "t.trace")
            with open(tr, "w") as fh:
                fh.write(TRACE)
            out = os.path.join(d, "list.txt")
            self.assertEqual(cli.main(["io-prefetch-list", "--trace", tr, "--out", out]), 0)
            with open(out) as fh:
                self.assertIn("sub/b.bin\t1\n", fh.read())
        inside = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "list.txt")
        self.assertEqual(cli.main(["io-prefetch-list", "--trace", tr, "--out", inside]), 2)
        self.assertFalse(os.path.exists(inside))


if __name__ == "__main__":
    unittest.main()
