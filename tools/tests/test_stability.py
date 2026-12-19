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


if __name__ == "__main__":
    unittest.main()
