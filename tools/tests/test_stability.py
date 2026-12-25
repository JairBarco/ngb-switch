"""Stability suite helpers (ADR 0038): synthetic data only, no game files, no harness."""
import os
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "stability"))
import stability as st  # noqa: E402


def make_png(path, w, h, pix, ctype=2):
    bpp = 3 if ctype == 2 else 4
    raw = b"".join(b"\x00" + b"".join(bytes(pix(x, y))[:bpp] for x in range(w)) for y in range(h))

    def chunk(t, b):
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, ctype, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


class T(unittest.TestCase):
    def frame(self, pix, ctype=2):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "f.png")
            make_png(p, 128, 96, pix, ctype)
            w, h, bpp, rows = st.read_png(p)
            return st.frame_flags(st.frame_stats(w, h, bpp, rows, step=1))

    def test_black_and_solid_and_good(self):
        self.assertIn("black", self.frame(lambda x, y: (0, 0, 0, 255), 6))
        self.assertIn("blank", self.frame(lambda x, y: (200, 10, 10)))
        self.assertIn("solid", self.frame(lambda x, y: (200, 10, 10) if x < 126 else (1, 2, 3)))
        self.assertEqual(self.frame(lambda x, y: ((x * 4) % 256, (y * 5) % 256, (x * y) % 256)), [])

    def test_garbage(self):
        import random
        r = random.Random(1)
        noise = [[r.randrange(256) for _ in range(3)] for _ in range(128 * 96)]
        self.assertIn("garbage", self.frame(lambda x, y: noise[y * 128 + x]))

    def test_picker_is_seeded_and_covers_categories(self):
        cfg = st.load_scenes()
        a = [s["id"] for s in st.pick_scenes(cfg, 5, 5, 3600)]
        self.assertEqual(a, [s["id"] for s in st.pick_scenes(cfg, 5, 5, 3600)])
        self.assertGreaterEqual(len({s["category"] for s in st.pick_scenes(cfg, 5, 5, 3600)}), 3)
        self.assertTrue(all(s["status"] == "ready" for s in st.pick_scenes(cfg, 9, 99, 99999)))

    def test_fuzz_is_valid_input_script_text(self):
        import random
        text = st.fuzz_script(random.Random(3), {"fuzz_extra": ["start"]}, 10, 20)
        for line in text.strip().splitlines():
            at, hold, ctl = line.split()
            self.assertTrue(10000 <= int(at) < 20000 and 100 <= int(hold) <= 600 and ctl)
        self.assertEqual(text, st.fuzz_script(random.Random(3), {"fuzz_extra": ["start"]}, 10, 20))

    def test_fuzz_exclude_keeps_confirm_and_skip_out(self):
        import random
        sc = {"fuzz_exclude": ["a", "b", "x", "y", "start"], "fuzz_extra": ["start"]}
        text = st.fuzz_script(random.Random(7), sc, 0, 600)
        used = {c for line in text.split("\n") if line for c in line.split()[2].split("+")}
        self.assertTrue(used)
        self.assertFalse(used & {"a", "b", "x", "y", "start"})
        # the shipped menu and movie windows must not confirm or skip by chance
        ids = {s["id"]: s for s in st.load_scenes()["scenes"]}
        for sid in ("movie-intro", "menu-title"):
            self.assertTrue({"a", "start"} <= set(ids[sid].get("fuzz_exclude", [])), sid)

    def test_capture_vblanks_are_not_frame_cost(self):
        # rc11: a PNG dump / ref-diff interval puts 1.5 s of process CPU on a vblank the guest ran in 6 ms: the suite's own
        # work, not a frame (chapter1-walk "17.8 s frame" at 250 s). It is left out and counted; a slow frame the guest
        # itself pays for, and a plain render-heavy one, stay in.
        hdr = "guest_ms,guest_cpu_ns,process_cpu_ns,wall_ns,gs_frames,gs_ticks,flips,vblanks"
        rows = [hdr] + ["%d,6000000,9000000,1,0,0,%d,%d" % (i * 17, i, i) for i in range(1, 300)]
        rows[150] = "%d,6500000,1800000000,1,0,0,150,150" % (150 * 17)    # capture work: guest 6.5 ms, process 1.8 s
        rows[160] = "%d,45000000,50000000,1,0,0,160,160" % (160 * 17)     # a real slow guest frame (450 ms proxy)
        rows[170] = "%d,6000000,120000000,1,0,0,170,170" % (170 * 17)     # heavy render (120 ms host): kept
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "l.csv")
            open(p, "w").write("\n".join(rows))
            c = st.frame_cost(p, 0, 10 ** 6, 10.0)
            self.assertEqual(c["capture_excluded"], 1)
            self.assertAlmostEqual(c["max"], 1200.0, places=3)           # the render-heavy one, not 18000
            self.assertEqual(c["n"], 298)
            # a ref-diff window excludes its flips (and two after) whatever their CPU
            w = st.parse_flip_windows("100-101,200-200")
            self.assertEqual(w, [(100, 101), (200, 200)])
            c = st.frame_cost(p, 0, 10 ** 6, 10.0, w)
            self.assertEqual(c["capture_excluded"], 1 + 4 + 3)
            self.assertEqual(st.parse_flip_windows(""), [])
        self.assertTrue(st.is_capture_vblank(6_000_000, 1_500_000_000))
        self.assertFalse(st.is_capture_vblank(30_000_000, 1_500_000_000))   # the guest was busy too: a real frame
        self.assertFalse(st.is_capture_vblank(6_000_000, 100_000_000))

    def test_frame_cost_and_report_parse(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "l.csv")
            rows = ["guest_ms,guest_cpu_ns,process_cpu_ns"] + ["%d,1000000,1500000" % (i * 17) for i in range(1, 200)]
            rows.append("3400,9000000,9000000")
            open(p, "w").write("\n".join(rows))
            c = st.frame_cost(p, 0, 10 ** 6, 10.0)
            self.assertAlmostEqual(c["p50"], 15.0, places=3)   # (1.0 + 0.5) ms x 10
            self.assertAlmostEqual(c["max"], 90.0, places=3)
            self.assertGreaterEqual(c["spikes"], 1)
            # the harness now writes eight columns (wall_ns, gs_frames, gs_ticks, flips, vblanks after the first three)
            rows = ["guest_ms,guest_cpu_ns,process_cpu_ns,wall_ns,gs_frames,gs_ticks,flips,vblanks"] + [
                "%d,1000000,1500000,1,0,0,%d,%d" % (i * 17, i, i) for i in range(1, 200)]
            open(p, "w").write("\n".join(rows))
            self.assertAlmostEqual(st.frame_cost(p, 0, 10 ** 6, 10.0)["p50"], 15.0, places=3)
        r = st.parse_report("stage=stopped end=time-limit first_unimplemented=- guest_ms=5000\n"
                            "pgraph: frames=3 non_empty=2/3 texture_failures=0 flip_timeouts=1\n"
                            "mem: total_mib=1.0 total_peak_mib=812.5 heap=1/2\nmem_host: footprint_peak_mib=3000.0\n")
        self.assertEqual((r["end"], r["pg"]["flip_timeouts"], r["ledger_peak_mib"]), ("time-limit", 1, 812.5))
        g = st.parse_report("game_speed: mode=auto frames=9000 ticks=17900 wall_s=300.0 fps=30.00 speed=0.994 writes=3\n")
        self.assertEqual((g["game_speed_mode"], g["game_speed"]), ("auto", 0.994))
        cfg = st.load_scenes()
        gs = [s for s in cfg["scenes"] if s.get("min_game_speed")]
        self.assertTrue(gs and "--game-speed" in gs[0]["harness_args"])

    def test_summary_line_is_not_overwritten_by_detail_lines(self):
        r = st.parse_report("pgraph: frames=9 written=3 non_empty=0/3 draws=50 texture_failures=7 vertex_fetch_failures=9 "
                            "textures=0\npgraph: render_thread_ms transform=1.0 state=1.0 renderer=1.0 vertices=5\n"
                            "nv2a: words=1 flips=600 vblanks=601\nstage=stopped end=time-limit guest_ms=10000\n")
        self.assertEqual((r["pg"]["texture_failures"], r["pg"]["vertex_fetch_failures"], r["pg"]["textures"]), (7, 9, 0))
        self.assertEqual(r["flips"], 600)

    def test_frame_files_map_to_guest_time(self):
        self.assertEqual(st.frame_flip("/x/frame_015000.png"), 15000)
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "l.csv")
            # eight-column log from guest 250 s: flips column maps exactly; outside it the mean flip rate is used
            rows = ["guest_ms,guest_cpu_ns,process_cpu_ns,wall_ns,gs_frames,gs_ticks,flips,vblanks"] + [
                "%d,1,1,1,0,0,%d,%d" % (250000 + i * 1000, 14000 + i * 50, 14000 + i * 50) for i in range(30)]
            open(p, "w").write("\n".join(rows))
            to_s = st.flip_clock(p, {"flips": 6000, "guest_ms": 100000})
            self.assertAlmostEqual(to_s(14100), 252.0)
            self.assertAlmostEqual(to_s(600), 10.0)
            self.assertAlmostEqual(st.flip_clock(os.path.join(d, "none.csv"), {"flips": 6000, "guest_ms": 100000})(3000), 50.0)

    def test_runs_cheapest_group_first_and_keeps_options_apart(self):
        sc = [{"id": "gs", "category": "chapter", "status": "ready", "route": "g.txt", "est_wall_s": 330,
               "harness_args": ["--realtime"]},
              {"id": "walk", "category": "chapter", "status": "ready", "route": "g.txt", "est_wall_s": 200},
              {"id": "menu", "category": "menu", "status": "ready", "route": "none.txt", "est_wall_s": 60},
              {"id": "movie", "category": "movie", "status": "ready", "route": "none.txt", "est_wall_s": 60}]
        order = st.run_order(sc)
        self.assertEqual([[s["id"] for s in g] for _, g in order], [["menu", "movie"], ["walk"], ["gs"]])
        # the real-time scene is its own run, so the planner pays for it in full (not as an extension of g.txt)
        self.assertEqual({s["id"] for s in st.pick_scenes({"scenes": sc}, 1, 9, 400)} >= {"menu", "movie"}, True)
        self.assertEqual(len(st.pick_scenes({"scenes": sc}, 1, 9, 400)), 3)

    def test_renderer_starts_at_boot(self):
        # --frames-from-ms starts the renderer mid-run: it misses the boot-time texture and Kelvin/DMA state and
        # every frame after is blank. The suite must render from boot.
        seen = {}

        class P:
            pid = 0

            def __init__(self, cmd, **kw):
                seen["cmd"] = cmd

            def wait(self, timeout=None):
                return 0

        class O:
            binary = "hb"
            dur = staticmethod(lambda s: s["dur_s"])
        with tempfile.TemporaryDirectory() as d:
            route = os.path.join(d, "r.txt")
            open(route, "w").write("# r\n")
            old = (st.find_route, st.make_run_root, st.subprocess.Popen)
            st.find_route, st.make_run_root, st.subprocess.Popen = (lambda n: route), (lambda *a: None), P
            try:
                st.run_group(O(), "r.txt", [{"id": "s", "start_s": 250, "dur_s": 30, "est_wall_s": 200}], 1,
                             os.path.join(d, "g"), d, 600)
            finally:
                st.find_route, st.make_run_root, st.subprocess.Popen = old
        self.assertIn("--frames", seen["cmd"])
        self.assertNotIn("--frames-from-ms", seen["cmd"])


if __name__ == "__main__":
    unittest.main()
