# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/frame-budget on synthetic diag lines: per-scene critical path, vsync rounding, classes, factors."""
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPT = os.path.join(ROOT, "scripts", "frame-budget")

LOG = """BUILD test
== periodic t=60s dock=handheld preset=balanced overclock=off ==
RENDER_PHASES flips=600 per_flip busy_ms=5.00 state_ms=1.00 draws=40 submits=1.0 gpu_ms=2.00
== periodic t=120s dock=handheld preset=balanced overclock=off ==
RENDER_PHASES flips=1800 per_flip busy_ms=25.00 state_ms=2.00 draws=350 submits=1.0 gpu_ms=16.00
PROF s=1 t=0 ms=10000 samples=5000 nopc=0 guest=shim:100,flip:2000,vblank:2900 render=idle:4500,parse:300,vertex:100,record:100 frames=600 frame=16.8/16.8/17.0 gframe=16.8/16.8/17.0 guest_cpu=2.0/3.0/3.0 pusher=0.0/0.0/0.0 render=1.0/1.5/2.0 gpu_wait=1.0/1.0/1.0 vblank=12.0/13.0/13.0
PROF s=2 t=60 ms=10000 samples=5000 nopc=0 guest=lifted:100,shim:500,flip:4400 render=idle:1250,parse:2150,vertex:950,record:600,wait:50 frames=600 frame=16.8/17.0/17.2 gframe=33.5/83.3/83.3 guest_cpu=4.8/13.0/14.2 pusher=0.0/0.0/0.0 render=7.8/16.0/16.2 gpu_wait=0.2/19.0/19.2 vblank=0.0/0.0/0.0
PROF s=3 t=70 ms=10000 samples=5000 nopc=0 guest=object:4000,shim:1000 render=idle:5000 frames=600 frame=16.8/16.8/17.0 gframe=300.0/300.0/300.0 guest_cpu=0.2/0.2/0.2 pusher=0.0/0.0/0.0 render=0.2/0.2/0.2 gpu_wait=0.0/0.0/0.0 vblank=0.0/0.0/0.0
PROF s=T t=0 ms=30000 samples=15000 nopc=0 guest=lifted:100 render=idle:100
"""


def run(args):
    return subprocess.run([sys.executable, "-I", SCRIPT] + args, capture_output=True, text=True)


class FrameBudget(unittest.TestCase):
    def setUp(self):
        fd, self.path = tempfile.mkstemp(suffix=".txt")
        with os.fdopen(fd, "w") as f:
            f.write(LOG)

    def tearDown(self):
        os.unlink(self.path)

    def rows(self, args=()):
        r = run(list(args) + [self.path])
        self.assertEqual(r.returncode, 0, r.stderr)
        return {int(l.split()[0]): l.split() for l in r.stdout.splitlines() if l[:5].strip().isdigit()}, r.stdout

    def test_menu_scene_fits_one_vsync(self):
        rows, _ = self.rows()
        self.assertEqual(rows[1][2], "menu")
        self.assertEqual(rows[1][-2], "16.7")   # model
        self.assertEqual(rows[1][-1], "0.0")    # miss

    def test_gameplay_is_render_bound_and_rounds_to_two_vsyncs(self):
        rows, _ = self.rows()
        self.assertEqual(rows[2][2], "gameplay-heavy")
        # render CPU: (2150+950+600)/5000 of 10 s over 10000/33.5 game frames = 24.8 ms; GPU 16 from the t=120 block
        self.assertAlmostEqual(float(rows[2][5]), 24.8, delta=0.1)
        self.assertEqual(rows[2][6], "16.0")
        self.assertEqual(rows[2][-2], "33.3")
        self.assertEqual(rows[2][-1], "0.0")

    def test_render_factor_pushes_gameplay_over_budget(self):
        rows, _ = self.rows(["--render-factor", "1.5"])
        self.assertEqual(rows[2][-2], "50.0")
        self.assertEqual(rows[2][-1], "16.7")

    def test_loading_and_class_summary(self):
        rows, out = self.rows()
        self.assertEqual(rows[3][2], "loading")
        self.assertIn("per class", out)
        self.assertIn("gameplay-heavy  n=1", out)

    def test_split_what_if_takes_the_larger_thread(self):
        # decode thread: parse+vertex 3100/5000; record thread: record 600/5000 -> 3100 of 5000: 20.8 ms per game frame
        rows, _ = self.rows(["--split"])
        self.assertAlmostEqual(float(rows[2][5]), 20.8, delta=0.1)
        self.assertEqual(rows[2][-2], "33.3")

    def test_split_run_reads_the_record_thread_zones(self):
        line = ("PROF s=4 t=80 ms=10000 samples=5000 nopc=0 guest=lifted:100,shim:500,flip:4400 "
                "render=idle:2500,parse:2000,vertex:500 record=idle:1000,record:3500,submit:500 frames=600 "
                "frame=16.8/17.0/17.2 gframe=33.5/40.0/50.0 guest_cpu=4.8/13.0/14.2 pusher=0.0/0.0/0.0 "
                "render=7.8/16.0/16.2 gpu_wait=0.2/19.0/19.2 vblank=0.0/0.0/0.0\n")
        with open(self.path, "a") as f:
            f.write(line)
        rows, _ = self.rows()
        # the record thread is the slower one: 4000/5000 of 10 s over 10000/33.5 game frames = 26.8 ms
        self.assertAlmostEqual(float(rows[4][5]), 26.8, delta=0.1)

    def test_no_args_prints_usage(self):
        r = run([])
        self.assertEqual(r.returncode, 2)


if __name__ == "__main__":
    unittest.main()
