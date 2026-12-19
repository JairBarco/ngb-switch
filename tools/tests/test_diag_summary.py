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

    def test_game_fps_lines_and_tick_timeline(self):
        text = GOOD.replace("EXIT rc=0", (
            "GUEST_FPS windows=6 mean_fps=35.7 b<10=2 b<20=0 b<30=1 b<45=0 b<55=0 b>=55=3 idle=1 worst=t31:5.0,t61:24.0\n"
            "WAITS flip_wait_ms=900 flip_waits=50 flip_timeouts=3 full_wait_ms=10 full_waits=2 vblank_waited_ms=5 reanchors=7 "
            "guest_vblanks=99\n"
            "NGB_HELLO GUEST_STATS guest_fps=24.0 guest_frame_ms=41.7 flips=240 flip_wait_ms=120 full_wait_ms=0 "
            "vblank_waited_ms=0 reanchors=118 cpu_pct_guest=99 cpu_pct_render=60 cpu_pct_presenter=12\n"
            "GAME_SPEED windows=6 mean_fps=59.4 b<10=0 b<20=0 b<30=0 b<45=1 b<55=0 b>=55=5 idle=1 worst=t31:40.0 (ticks/s)\n"
            "NGB_HELLO GUEST_STATS guest_fps=30.0 guest_frame_ms=33.3 speed_pct=100 ticks_per_frame=2 flips=300 flip_wait_ms=0 "
            "full_wait_ms=0 vblank_waited_ms=0 reanchors=0 cpu_pct_guest=90 cpu_pct_render=50 cpu_pct_presenter=12\n"
            "NGB_HELLO GUEST_STATS guest_fps=5.0 guest_frame_ms=200.0 speed_pct=33 ticks_per_frame=4 flips=50 flip_wait_ms=500 full_wait_ms=0 "
            "vblank_waited_ms=0 reanchors=40 cpu_pct_guest=70 cpu_pct_render=99 cpu_pct_presenter=12\n"
            "EXIT rc=0"))
        out = ds.render(ds.parse("diag-002.txt", text))
        self.assertIn("game fps (10 s windows): windows=6 mean_fps=35.7", out)
        self.assertIn("min 5.0 mean 19.7 fps", out)
        self.assertIn("game speed (10 s windows, ticks/s, 60 = real time): mean 99%", out)
        self.assertIn("game speed per 10 s: min 33% mean 66% (ticks per frame now 4)", out)
        self.assertIn("flip_wait 500 ms", out)
        self.assertIn("cpu% guest/render/presenter 70/99/12", out)
        self.assertIn("guest waits (cumulative): flip_wait_ms=900", out)
        text2 = GOOD.replace("EXIT rc=0", (
            "RENDER_PHASES none\n"
            "RENDER_PHASES flips=1800 per_flip busy_ms=8.10 transform_ms=0.50 draw_ms=5.00 fence_ms=1.20 draws=160 submits=8.0\n"
            "PUSHER mode=async fallbacks=0 fallback_reason=none runaways=0 lock_contended=12 lock_max_us=40.0\n"
            "EXIT rc=0"))
        out2 = ds.render(ds.parse("diag-003.txt", text2))
        self.assertIn("render thread per flip (last block): flips=1800 busy_ms=8.10", out2)
        self.assertIn("pusher: mode=async fallbacks=0", out2)
        # Older logs: the timeline comes from boot-ui.log TICK lines (one a second), the last boot only.
        ticks = ["STAGE Start t=0 old boot", "TICK t=1000 guest flips 5", "STAGE Start t=0 new boot"]
        f = 0
        for sec in range(1, 32):
            f += 60 if sec <= 20 else 5
            ticks.append("TICK t=%d guest flips %d" % (sec * 1000, f))
        out = ds.render(ds.parse("boot-ui.log", "\n".join(ticks)))
        self.assertIn("from TICK lines): windows=3 ", out)
        self.assertIn("b<10=1 ", out)
        self.assertIn("worst=t21:5.0,t11:54.5,t1:60.0", out)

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

    def test_audio_line_and_boot_log_audio_stats(self):
        text = GOOD.replace("FRAMES preset=Balanced mode=docked n=1000", (
            "AUDIO vp_pace=wall secs=60.0 underruns=3 underruns_per_s=0.05 latency_ms=97.3 fill_ms=55.0 fill_avg_ms=60.0 "
            "fill_min_ms=20.0 fill_max_ms=100.0 target_ms=60.0 drift_ppm=-120 concealed_ms=12.0 dropped_ms=0.0 starts=4 "
            "out_frames=2880000 nonsilent=2000000 vp_frames=90000 vp_skipped=0 sink_dropped=0\n"
            "FRAMES preset=Balanced mode=docked n=1000"))
        out = ds.render(ds.parse("diag-002.txt", text))
        self.assertIn("audio: 0.05 underruns/s (3 in 60.0s) | latency 97.3 ms | fill avg 60.0 ms (min 20.0, max 100.0, "
                      "target 60.0) | drift -120 ppm | vp wall | concealed 12.0 ms", out)
        self.assertNotIn("SOUND BREAKS UP", out)
        bad = text.replace("underruns_per_s=0.05", "underruns_per_s=32.90")
        self.assertIn("SOUND BREAKS UP", ds.render(ds.parse("diag-003.txt", bad)))
        log = ("[  1.0s] NGB_HELLO AUDIO audout 48000 Hz stereo, core 2 priority 0x2b\n"
               "[835.0s] NGB_HELLO AUDIO_STATS vp_frames=642948 dropped=0 out_frames=20574336 nonsilent=13665813 "
               "mix_us_per_block=46.5 ring_underruns=27451 sink_dropped=0\n")
        self.assertIn("audio: ring_underruns 27451, out_frames 20574336", ds.render(ds.parse("boot-ui.log", log)))
        self.assertIn("audio: not logged", ds.render(ds.parse("diag-004.txt", "BUILD x\n")))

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

    def test_pc64_bucket_names_every_function_it_overlaps(self):
        # A 64-byte bucket over 8-byte kernel stubs (synthetic names): all of them, one name per address (resolve()'s
        # pick among aliases), in address order.
        syms = [(0x1000, "big"), (0x2000, "stub_a"), (0x2000, "stub_a2"), (0x2008, "stub_b"), (0x2010, "stub_c"),
                (0x2040, "next")]
        self.assertEqual(ds.resolve_bucket(syms, 0x2000, 64), ["stub_a2", "stub_b", "stub_c"])
        self.assertEqual(ds.resolve_bucket(syms, 0x1040, 64), ["big"])
        self.assertEqual(ds.resolve_bucket(syms, 0x2000, 0), ["stub_a2"])
        merged = ds.merge_hot([(0x2000, 5), (0x1040, 3)], syms, 64)
        self.assertEqual(merged, [("stub_a2 | stub_b | stub_c", 5), ("big", 3)])

    def test_game_speed_backoff_line(self):
        txt = GOOD.replace("EXIT rc=0", "GAME_SPEED_BACKOFF on=1 backoffs=4 down_need=360 frames_at=45:100,90:50,180:50,360:800\nEXIT rc=0")
        out = ds.render(ds.parse("x", txt))
        self.assertIn("game speed backoff: on | retries (backoffs) 4 | step-down threshold now 360 frames", out)
        self.assertIn("360 80%", out)
        off = ds.render(ds.parse("x", GOOD.replace("EXIT rc=0", "GAME_SPEED_BACKOFF on=0 backoffs=0 down_need=0 frames_at=45:0,90:0,180:0,360:0\nEXIT rc=0")))
        self.assertIn("game speed backoff: off (NGB_GAME_SPEED_BACKOFF=0)", off)


if __name__ == "__main__":
    unittest.main()
