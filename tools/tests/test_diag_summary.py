"""scripts/diag-summary on synthetic log text (the formats of src/platform/diag_log and src/switch/boot/main.cpp)."""
import importlib.machinery
import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import paths  # noqa: E402

SCRIPT = os.path.join(paths.REPO_ROOT, "scripts", "diag-summary")
_loader = importlib.machinery.SourceFileLoader("diag_summary", SCRIPT)
_spec = importlib.util.spec_from_loader("diag_summary", _loader)
ds = importlib.util.module_from_spec(_spec)
_loader.exec_module(ds)

GOOD = """DIAG ngb-switch diagnostics, one file per run; counters only, no game data
BUILD ngb-switch 0.9.0-rc4 (abc1234)
SYSTEM firmware=19.0.1 launch=application dock=docked preset=Balanced overclock=Off relaunch=1
MEM_BUDGET plan: heap 3200 MiB limit, textures 512 MiB
RENDERER vulkan backend=vulkan-nx
STAGE guest-boot t=1200 xbe loaded
WAIT ready-gate renderer by thread t3 for 6 s
STALL game-load 12 s, last: reading Media/x
RELAUNCH count=1
movie kernels: on
== periodic t=60s dock=docked preset=Balanced overclock=Off ==
MEM mem: total_mib=900.0 total_peak_mib=950.5 guest_window=100.0/100.0 heap=300.0/420.0 textures=80.0/120.0 used_mib=1000.0 used_peak_mib=1100
GPU tex_mb=70.0 tex_peak_mb=100.0 tex_budget_mb=512.0 tex_evicted=3 device_peak_mb=640.0 hits=10 misses=2 hit_rate=0.833
IO reads=100 stalls=2
FRAMES preset=Balanced mode=docked n=1000 mean=16.70 p95=17.10 p99=20.50 max=45.00 b<16.7=1
== exit t=120s dock=docked preset=Balanced overclock=Off ==
MEM mem: total_mib=900.0 total_peak_mib=980.5 guest_window=100.0/100.0 heap=300.0/450.0 textures=80.0/130.0 used_mib=1000.0 used_peak_mib=1150
GPU tex_mb=70.0 tex_peak_mb=130.0 tex_budget_mb=512.0 tex_evicted=5 device_peak_mb=650.0 hits=10 misses=2 hit_rate=0.9
FRAMES preset=Balanced mode=docked n=2000 mean=16.80 p95=17.20 p99=21.00 max=48.00 b<16.7=1
FRAMES preset=Performance mode=handheld n=500 mean=33.10 p95=34.00 p99=40.00 max=90.00 b<16.7=0
EXIT rc=0 frames=2500
"""
CRASH = GOOD.replace("EXIT rc=0 frames=2500\n", (
    "CRASH data abort (desc 0x101) translation fault (unmapped) read esr 0x96000005 addr 0x10 [host] pc+0x1a2b3c "
    "lr 0x7100aa (lr+0x1a2000) module 0x7100000000 thread guest build ngb-switch 0.9.0-rc4 at host pc 0x71001a2b3c after 61.5s\n"))


class DiagSummary(unittest.TestCase):
    def test_good_run(self):
        out = ds.render(ds.parse("diag-001.txt", GOOD))
        for needle in ("ngb-switch 0.9.0-rc4", "firmware 19.0.1", "launch application", "dock docked", "preset Balanced",
                       "renderer vulkan", "movie kernels ON", "Balanced", "2000", "16.80", "17.20", "21.00", "48.00",
                       "Performance", "handheld", "heap 450", "textures 130", "GPU textures: peak 130.0 MB of budget 512.0",
                       "stalls: 1", "WAIT lines: 1", "RELAUNCH count=1", "CRASH: none", "EXIT rc=0 frames=2500",
                       "memory budget: plan"):
            self.assertIn(needle, out)
        self.assertNotIn("OVER BUDGET", out)
        self.assertLessEqual(len(out.splitlines()), 30)

    def test_frames_use_the_latest_cumulative_line(self):
        r = ds.parse("x", GOOD)
        self.assertEqual(r.frames[("Balanced", "docked")]["n"], "2000")

    def test_crash_line_fields(self):
        out = ds.render(ds.parse("diag-002.txt", CRASH))
        self.assertIn("CRASH: data abort", out)
        self.assertIn("class translation fault (unmapped) read", out)
        self.assertIn("module 0x7100000000", out)
        self.assertIn("pc 0x1a2b3c", out)
        self.assertIn("lr 0x1a2000", out)
        self.assertIn("after 61.5s", out)
        self.assertIn("no EXIT line", out)

    def test_short_crash_line_and_over_budget(self):
        t = GOOD.replace("tex_peak_mb=130.0", "tex_peak_mb=600.0") + "CRASH out of memory (operator new) at unknown pc after 3.0s\n"
        out = ds.render(ds.parse("x", t))
        self.assertIn("OVER BUDGET", out)
        self.assertIn("CRASH: out of memory (operator new)", out)
        self.assertIn("after 3.0s", out)

    def test_missing_pieces_and_garbage_do_not_fail(self):
        out = ds.render(ds.parse("empty.txt", "\x00garbage\n\nBUILD only\n== bad ==\n"))
        self.assertIn("build only", out)
        self.assertIn("frame times: none logged", out)
        self.assertIn("movie kernels not logged", out)
        self.assertIn("first-boot / relaunch: none", out)

    def test_first_boot_setup_exit(self):
        t = GOOD + "SETUP_DONE First-time setup finished: start Ninja Gaiden Black again\nEXIT reason=first-boot-setup-done\n"
        out = ds.render(ds.parse("x", t))
        self.assertIn("SETUP_DONE First-time setup finished", out)

    def test_cli_runs_isolated_with_several_files_and_a_missing_one(self):
        with tempfile.TemporaryDirectory() as d:
            a, b = os.path.join(d, "diag-001.txt"), os.path.join(d, "diag-002.txt")
            for p, t in ((a, GOOD), (b, CRASH)):
                with open(p, "w") as fh:
                    fh.write(t)
            r = subprocess.run([sys.executable, "-I", SCRIPT, a, b], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("diag-001.txt", r.stdout)
            self.assertIn("CRASH: data abort", r.stdout)
            r = subprocess.run([sys.executable, "-I", SCRIPT, os.path.join(d, "none.txt")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 2)


if __name__ == "__main__":
    unittest.main()
