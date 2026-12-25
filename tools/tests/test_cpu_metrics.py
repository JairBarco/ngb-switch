# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/perf/cpu-metrics and tools/perf/ab-run on synthetic profiler, flip-log and `sample` text."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
METRICS = os.path.join(ROOT, "tools", "perf", "cpu-metrics")
ABRUN = os.path.join(ROOT, "tools", "perf", "ab-run")

# Two 10 s scenes: guest CPU (lifted+shim+lock+mmio) 50 % of the first, 25 % of the second. Sample counts differ on
# purpose (the share, not the count, is what scales the scene's ms).
PROF = """PROF_CFG v=1 hz=1000 scene_ms=10000 top=30 key=pc64 src=pc max_bytes=65536
PROF s=1 t=0 ms=10000 samples=1000 nopc=0 cls=gameplay guest=lifted:400,shim:50,lock:30,mmio:20,vblank:500 render=idle:1000
HOT s=1 r=1 id=0x100 n=10
PROF s=2 t=10 ms=10000 samples=400 nopc=0 cls=fight guest=lifted:80,shim:10,io:300,lock:10 render=idle:400
PROF s=T t=0 ms=20000 samples=1400 nopc=0 cls=gameplay guest=lifted:480 render=idle:1400
PROF_END scenes=2 dropped=0 lost=0 bytes=1
"""

SAMPLE = """Analysis of sampling x (pid 1) every 1 millisecond
Call graph:
    100 Thread_1
Sort by top of stack, same collapsed (when >= 5):
        __semwait_signal  (in libsystem_kernel.dylib)        500
        ngb::dev::Nv2a::pull(unsigned int, unsigned int, unsigned int, bool)  (in ngb-host-boot)        30
        ngb::dev::MethodRecorder::method(ngb::dev::Nv2aMethod const&)  (in ngb-host-boot)        20
        swtch_pri  (in libsystem_kernel.dylib)        100
        sub_00010000  (in ngb-host-boot)        150

Binary Images:
       0x1 - 0x2 +ngb-host-boot (0) <x> /x
"""


def flips(intervals_ms, t0_ns=1_000_000_000):
    rows, t = ["shown_ns,done_ns,gs_frames,gs_ticks,ticks_now"], t0_ns
    rows.append(f"{t},{t},0,0,1")
    for i, d in enumerate(intervals_ms, 1):
        t += int(d * 1e6)
        rows.append(f"{t},{t},{i},{i},1")
    return "\n".join(rows) + "\n"


def write_run(d, intervals, sample=True):
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "prof.txt"), "w") as f:
        f.write(PROF)
    with open(os.path.join(d, "flip.csv"), "w") as f:
        f.write(flips(intervals))
    if sample:
        with open(os.path.join(d, "sample.txt"), "w") as f:
            f.write(SAMPLE)


def run(args):
    return subprocess.run([sys.executable, "-I", METRICS] + args, capture_output=True, text=True)


def fields(line):
    return dict(kv.split("=", 1) for kv in line.split() if "=" in kv)


class CpuMetrics(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_full_window(self):
        # 500 flips over 20 s: the whole profiler run. Guest = 5000 + 2500 ms over 500 flips = 15 ms each.
        d = os.path.join(self.tmp, "r")
        write_run(d, [40.0] * 250 + [30.0] * 50 + [42.5] * 200)
        r = run(["run", d, "--json", os.path.join(self.tmp, "m.json")])
        self.assertEqual(r.returncode, 0, r.stderr)
        f = fields(r.stdout)
        self.assertEqual(f["flips"], "500")
        self.assertEqual(f["m2_pct"], "10.00")             # only the 30 ms ones are <= 34
        self.assertEqual(f["m3_pct"], "25.00")             # 50 pusher of 200 active (500 + 100 idle removed)
        with open(os.path.join(self.tmp, "m.json")) as fh:
            m = json.load(fh)
        self.assertAlmostEqual(m["window_s"], 20.0, places=1)
        self.assertAlmostEqual(m["m1_ms"], 7500.0 / 500, places=2)
        self.assertAlmostEqual(m["over50_pct"], 0.0)

    def test_from_s_narrows_to_the_second_scene(self):
        d = os.path.join(self.tmp, "r")
        write_run(d, [40.0] * 500, sample=False)
        r = run(["run", d, "--from-s", "10"])
        self.assertEqual(r.returncode, 0, r.stderr)
        f = fields(r.stdout)
        self.assertEqual(f["m3_pct"], "n/a")
        self.assertEqual(f["flips"], "250")
        self.assertEqual(f["m1_ms"], "10.000")             # 2500 ms of guest CPU over 250 flips

    def test_flips_before_the_profiler_are_left_out(self):
        # 20.5 s of flips, aligned at the end: the first 0.5 s (12 intervals of 40 ms) falls before the profiler
        # started; the 20 ms one at the end plus 500 of 40 ms end inside it.
        d = os.path.join(self.tmp, "r")
        write_run(d, [40.0] * 512 + [20.0], sample=False)
        f = fields(run(["run", d]).stdout)
        self.assertEqual(f["window_s"], "20.0")
        self.assertEqual(f["flips"], "501")

    def test_zones_option(self):
        d = os.path.join(self.tmp, "r")
        write_run(d, [40.0] * 500, sample=False)
        r = run(["run", d, "--zones", "lifted"])
        self.assertEqual(fields(r.stdout)["m1_ms"], "12.000")   # (4000 + 2000) / 500

    def test_report_counters(self):
        d = os.path.join(self.tmp, "r")
        write_run(d, [40.0] * 500, sample=False)
        with open(os.path.join(d, "report"), "w") as f:
            f.write("stage=stopped\n"
                    "nv2a: words=10 device_waits=23 device_wait_timeouts=0 device_hold_releases=4 device_wait_ms=1044 x=1\n"
                    "pusher: mode=sync lock_wait_ms=76.5 lock_max_us=3.0\n"
                    "pgraph: waits flip_waits=9 flip_wait_ms=653.4 full_waits=0\n")
        f = fields(run(["run", d]).stdout)
        self.assertEqual((f["dev_wait_ms"], f["dev_waits"], f["hold_releases"]), ("1044", "23", "4"))
        self.assertEqual((f["lock_wait_ms"], f["flip_wait_ms"]), ("76", "653"))
        r = run(["ab", "--a", d, d, d, "--b", d, d, d])
        self.assertIn("ab dev_wait_ms A=1044.000", r.stdout)
        self.assertNotIn("dev_wait_flip_ms", f)   # a report from before the C2 split has no split fields

    def test_report_device_wait_split(self):
        d = os.path.join(self.tmp, "s")
        write_run(d, [40.0] * 500, sample=False)
        with open(os.path.join(d, "report"), "w") as f:
            f.write("nv2a: words=10 device_waits=23 device_hold_releases=4 device_wait_ms=1044 idle_jump_ms=5 "
                    "device_wait_decode_ms=100 device_wait_flip_ms=800 device_wait_uber_ms=120 device_wait_submit_ms=24\n")
        f = fields(run(["run", d]).stdout)
        self.assertEqual(f["dev_wait_ms"], "1044")   # the total is not confused with the split fields
        self.assertEqual((f["dev_wait_decode_ms"], f["dev_wait_flip_ms"], f["dev_wait_uber_ms"], f["dev_wait_submit_ms"]),
                         ("100", "800", "120", "24"))
        r = run(["ab", "--a", d, d, d, "--b", d, d, d])
        self.assertIn("ab dev_wait_flip_ms A=800.000", r.stdout)

    def test_report_decode_split_and_cpu_time(self):
        d = os.path.join(self.tmp, "s2")
        write_run(d, [40.0] * 500, sample=False)
        with open(os.path.join(d, "report"), "w") as f:
            f.write("nv2a: words=10 device_waits=23 device_hold_releases=4 device_wait_ms=1000 idle_jump_ms=5 "
                    "device_wait_decode_ms=300 device_wait_flip_ms=400 device_wait_uber_ms=20 device_wait_submit_ms=30 "
                    "device_wait_lock_ms=150 device_wait_reserve_ms=0 device_wait_idle_ms=100\n"
                    "pusher: mode=async lock_wait_ms=5.0 run_wall_ms=900 run_cpu_ms=640\n")
        f = fields(run(["run", d]).stdout)
        self.assertEqual((f["dev_wait_lock_ms"], f["dev_wait_reserve_ms"], f["dev_wait_idle_ms"]), ("150", "0", "100"))
        self.assertEqual((f["pusher_run_wall_ms"], f["pusher_run_cpu_ms"]), ("900", "640"))
        self.assertEqual(f["lock_wait_ms"], "5")   # run_wall_ms does not shadow lock_wait_ms
        r = run(["ab", "--a", d, d, d, "--b", d, d, d])
        self.assertIn("ab dev_wait_lock_ms A=150.000", r.stdout)

    def test_bad_inputs_exit_2(self):
        d = os.path.join(self.tmp, "r")
        os.makedirs(d)
        self.assertEqual(run(["run", d]).returncode, 2)
        with open(os.path.join(d, "prof.txt"), "w") as f:
            f.write(PROF)
        with open(os.path.join(d, "flip.csv"), "w") as f:
            f.write("t_us\n1\n2\n")
        self.assertEqual(run(["run", d]).returncode, 2)

    def test_ab_verdicts(self):
        a, b = [], []
        for i, (ja, jb) in enumerate([(40.0, 30.0), (40.2, 30.1), (39.9, 29.9)]):
            da, db = os.path.join(self.tmp, f"a{i}"), os.path.join(self.tmp, f"b{i}")
            write_run(da, [ja] * 500)
            write_run(db, [jb] * 600)
            a.append(da)
            b.append(db)
        r = run(["ab", "--a"] + a + ["--b"] + b)
        self.assertEqual(r.returncode, 0, r.stderr)
        rows = {l.split()[1]: fields(l) for l in r.stdout.splitlines() if l.startswith("ab ")}
        self.assertEqual(rows["m2_pct"]["verdict"], "gain")
        self.assertEqual(rows["mean_flip_ms"]["verdict"], "gain")
        self.assertEqual(rows["m1_ms"]["verdict"], "gain")   # same guest ms over more flips
        self.assertEqual(rows["m3_pct"]["verdict"], "noise")
        r = run(["ab", "--a"] + a[:2] + ["--b"] + b[:2])
        self.assertIn("verdict=n<3", r.stdout)


class AbRun(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_interleaves_and_summarizes(self):
        # The fake run script writes a synthetic run; B's flips are shorter, so B wins M2.
        fake = os.path.join(self.tmp, "fake-run.py")
        with open(fake, "w") as f:
            f.write("import sys, os\n"
                    f"sys.path.insert(0, {os.path.dirname(os.path.abspath(__file__))!r})\n"
                    "import test_cpu_metrics as t\n"
                    "out, bin_ = sys.argv[1], sys.argv[2]\n"
                    "t.write_run(out, [30.0 if bin_ == 'B' else 40.0] * 500, sample=False)\n"
                    "open(os.path.join(os.path.dirname(out), 'order'), 'a').write(os.path.basename(out) + '\\n')\n")
        out = os.path.join(self.tmp, "ab")
        r = subprocess.run(["bash", ABRUN, "--n", "3", "--out", out, "--name", "t", "A", "B", "--",
                            sys.executable, fake, "{out}", "{bin}"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        with open(os.path.join(out, "order")) as f:
            self.assertEqual(f.read().split(), ["t-a1", "t-b1", "t-b2", "t-a2", "t-a3", "t-b3"])
        self.assertIn("ab m2_pct", r.stdout)
        with open(os.path.join(out, "ab.json")) as f:
            self.assertEqual(json.load(f)["ab"]["m2_pct"]["verdict"], "gain")

    def test_usage_error(self):
        r = subprocess.run(["bash", ABRUN, "A", "B"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 2)


if __name__ == "__main__":
    unittest.main()
