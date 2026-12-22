# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/vsync-model on synthetic frame times: the 30 lock shows frames on even vblanks, a late frame waits for the
next wake and the frame before it stays, a burst keeps only the newest frame, the grace window shows a slightly late
frame on time once armed, and the command line writes the under30-from-fliplog input format. Synthetic numbers only."""
import csv
import importlib.machinery
import importlib.util
import os
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPT = os.path.join(ROOT, "scripts", "vsync-model")
_loader = importlib.machinery.SourceFileLoader("vsync_model", SCRIPT)
_spec = importlib.util.spec_from_loader("vsync_model", _loader)
vm = importlib.util.module_from_spec(_spec)
_loader.exec_module(vm)
VB = vm.VBLANK_NS


def frames(ms_list):
    return [(int(m * 1e6), "gameplay") for m in ms_list]


def intervals(shown):
    return [round((b[0] - a[0]) / VB) for a, b in zip(shown, shown[1:])]


class VsyncModelTest(unittest.TestCase):
    def test_steady_30_is_two_vblanks_each(self):
        shown, _ = vm.model(frames([k * 33.0 for k in range(20)]), interval=2)
        self.assertTrue(all(i == 2 for i in intervals(shown)))

    def test_late_frame_waits_for_the_next_wake(self):
        # frame 3 is 2 ms late: shown one vblank later (3 vblanks after the previous one), the cadence then resumes
        ms = [0, 33.0, 66.0, 101.4, 133.0, 166.0]
        shown, _ = vm.model(frames(ms), interval=2)
        self.assertIn(3, intervals(shown))

    def test_burst_keeps_only_the_newest(self):
        shown, _ = vm.model(frames([0, 33.0, 60.0, 62.0, 66.0, 100.0]), interval=2)
        self.assertEqual(len(shown), 4)   # 60 and 62 are dropped: 66 is the newest at the 66.7 wake

    def test_grace_shows_a_slightly_late_frame_on_time(self):
        ms = [0, 33.0, 66.0, 101.4, 133.0, 166.0]
        shown, st = vm.model(frames(ms), interval=2, grace_ms=4)
        self.assertTrue(all(i == 2 for i in intervals(shown)))
        self.assertEqual(st["grace_hits"], 1)

    def test_grace_needs_the_cadence_first(self):
        shown, st = vm.model(frames([0, 36.0, 70.0]), interval=2, grace_ms=4)
        self.assertEqual(st["grace_hits"], 0)

    def test_command_line_writes_under30_input(self):
        with tempfile.TemporaryDirectory() as d:
            inp, out = os.path.join(d, "in.csv"), os.path.join(d, "out.csv")
            with open(inp, "w", newline="") as f:
                w = csv.writer(f)
                w.writerow(["shown_ns", "done_ns", "cls"])
                for k in range(10):
                    w.writerow([k * 33_000_000, k * 33_000_000, "fight"])
            self.assertEqual(vm.main(["--grace-ms", "2", inp, out]), 0)
            rows = list(csv.DictReader(open(out)))
            self.assertEqual(len(rows), 10)
            self.assertEqual(rows[0]["cls"], "fight")
            self.assertEqual(vm.main([os.path.join(d, "missing.csv"), out]), 2)


if __name__ == "__main__":
    unittest.main()
