# SPDX-License-Identifier: GPL-3.0-or-later
"""UNDER30 (docs/perf/UNDER30.md): scripts/under30-from-fliplog on a synthetic flip log, and scripts/diag-summary's
UNDER30 block and --charts-out. The sequence and the expected lines are the same as in tests/gfx/test_under30.cpp
(src/gfx/under30.hpp), so the console line and the offline calculator keep one definition. Synthetic data only."""
import csv
import json
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CALC = os.path.join(ROOT, "scripts", "under30-from-fliplog")
SUMMARY = os.path.join(ROOT, "scripts", "diag-summary")

# (class, frames, base interval us, jitter us, a 3+1 vblank pair every N frames): see tests/gfx/test_under30.cpp
SEGMENTS = [("loading", 30, 100000, 0, 0), ("gameplay", 750, 33333, 400, 40), ("gameplay", 300, 40000, 400, 0),
            ("menu", 720, 16667, 200, 0), ("gameplay", 1, 5000000, 0, 0), ("gameplay", 450, 33333, 300, 0),
            ("movie", 330, 33367, 100, 0)]

EXPECTED = """\
under30: cls=gameplay frames=1500 m1_pct=40.5 m1j_pct=78.8 p95_ms=40.7 p99_ms=50.0 win_under=1 win=2 judder_pm=20.77 judder=18 min=0.87 gaps=1 level=-
under30: cls=fight frames=0 class=n/a why=no_signal
under30: cls=menu frames=720 m1_pct=100.0 m1j_pct=100.0 p95_ms=16.8 p99_ms=16.8 win_under=0 win=1 judder_pm=0.00 judder=0 min=0.20 gaps=0 level=-
under30: cls=movie frames=330 m1_pct=35.5 m1j_pct=100.0 p95_ms=33.1 p99_ms=33.1 win_under=0 win=0 judder_pm=0.00 judder=0 min=0.18 gaps=0 level=-
under30: cls=loading frames=30 m1_pct=0.0 m1j_pct=0.0 p95_ms=98.8 p99_ms=98.8 win_under=0 win=0 judder_pm=0.00 judder=0 min=0.05 gaps=0 level=-
under30: cls=all frames=2580 m1_pct=56.0 m1j_pct=86.5 p95_ms=40.7 p99_ms=98.8 win_under=3 win=7 judder_pm=13.84 judder=18 min=1.30 gaps=1 win_mixed=4 level=-
"""
ALL_NO_CLASSES = ("under30: cls=all frames=2580 m1_pct=56.0 m1j_pct=86.5 p95_ms=40.7 p99_ms=98.8 win_under=3 win=7 judder_pm=13.84 "
                  "judder=18 min=1.30 gaps=1 win_mixed=0 level=-")


def synthetic():
    t, x = 1000000, 12345
    out = [(t, SEGMENTS[0][0])]
    for cls, n, base, jit, every in SEGMENTS:
        for k in range(n):
            if every and k % every == every - 2:
                dt = 50000
            elif every and k % every == every - 1:
                dt = 16667
            elif jit:
                x = (x * 6364136223846793005 + 1442695040888963407) & 0xFFFFFFFFFFFFFFFF
                dt = base + ((x >> 33) % (2 * jit + 1)) - jit
            else:
                dt = base
            t += dt
            out.append((t, cls))
    return out


def write_flip_log(path, with_cls):
    with open(path, "w") as f:
        f.write("shown_ns,done_ns,gs_frames,gs_ticks,ticks_now" + (",cls" if with_cls else "") + "\n")
        for i, (t, c) in enumerate(synthetic()):
            f.write("%d,%d,%d,%d,1" % (t * 1000, t * 1000 + 500, i, 2 * i) + (",%s" % c if with_cls else "") + "\n")


def run(script, args):
    return subprocess.run([sys.executable, "-I", script] + args, capture_output=True, text=True)


class Under30FromFlipLog(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def test_per_class_matches_the_cpp_unit(self):
        p = os.path.join(self.d, "flip.csv")
        write_flip_log(p, True)
        r = run(CALC, [p])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, EXPECTED)

    def test_without_classes_only_all(self):
        p = os.path.join(self.d, "flip.csv")
        write_flip_log(p, False)
        j = os.path.join(self.d, "u.json")
        r = run(CALC, [p, "--json", j])
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = r.stdout.splitlines()
        self.assertEqual(len(lines), 6)
        self.assertEqual(lines[0], "under30: cls=gameplay frames=0 class=n/a why=profiler_off")
        self.assertEqual(lines[-1], ALL_NO_CLASSES)
        with open(j) as f:
            data = json.load(f)
        self.assertEqual(list(data["classes"]), ["all"])
        self.assertEqual(data["classes"]["all"]["frames"], 2580)
        self.assertEqual(data["classes"]["all"]["win_under"], 3)

    def test_missing_column_and_file(self):
        p = os.path.join(self.d, "bad.csv")
        with open(p, "w") as f:
            f.write("a,b\n1,2\n")
        self.assertEqual(run(CALC, [p]).returncode, 2)
        self.assertEqual(run(CALC, [os.path.join(self.d, "none.csv")]).returncode, 2)

    def test_diag_summary_block_and_charts(self):
        log = os.path.join(self.d, "diag-001.txt")
        with open(log, "w") as f:
            f.write("BUILD abc123\n== periodic t=60s dock=handheld preset=balanced overclock=off ==\n")
            f.write(EXPECTED.replace("under30: ", "UNDER30 "))
        out_csv = os.path.join(self.d, "charts.csv")
        r = run(SUMMARY, ["--charts-out", out_csv, log])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("under 30 fps (UNDER30", r.stdout)
        self.assertIn("  gameplay  frames 1500 | m1 40.5 % (m1j 78.8 %) | p95 40.7 p99 50.0 ms | windows under 1 of 2 (50.0 %) | "
                      "judder 20.77/min (18) | 0.87 min | gaps 1 | stable30 -", r.stdout)
        self.assertIn("  fight     n/a (no_signal)", r.stdout)
        self.assertIn("| mixed windows 4", r.stdout)
        with open(out_csv, newline="") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual([x["cls"] for x in rows], ["gameplay", "menu", "movie", "loading", "all"])
        self.assertEqual(rows[0]["build"], "abc123")
        self.assertEqual(rows[-1]["win_under_pct"], "42.86")
        out_json = os.path.join(self.d, "charts.json")
        r = run(SUMMARY, ["--charts-out", out_json, log])
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(out_json) as f:
            data = json.load(f)
        self.assertEqual(data["under30"][0]["frames"], 1500)
        self.assertEqual(data["under30"][0]["p95_ms"], 40.7)

    def test_harness_lines_are_read_too(self):
        log = os.path.join(self.d, "harness.txt")
        with open(log, "w") as f:
            f.write(ALL_NO_CLASSES + "\n")
        r = run(SUMMARY, [log])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("  all       frames 2580 | m1 56.0 % (m1j 86.5 %)", r.stdout)

    def test_no_under30_lines_no_block(self):
        log = os.path.join(self.d, "plain.txt")
        with open(log, "w") as f:
            f.write("BUILD x\n")
        r = run(SUMMARY, [log])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("UNDER30", r.stdout)


if __name__ == "__main__":
    unittest.main()
