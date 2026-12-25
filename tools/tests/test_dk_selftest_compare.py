# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/dk_selftest_compare.py on synthetic self-test logs written here, in the console's line format
(src/platform/selftest.cpp): verdicts per mode, tight/loose levels, a crashed mode, M0's fallback, newer runs
replacing older ones, and the command line."""
import importlib.util
import io
import json
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = os.path.dirname(TOOLS)
_spec = importlib.util.spec_from_file_location("dk_selftest_compare", os.path.join(REPO, "scripts", "dk_selftest_compare.py"))
cmp = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cmp)


def mode_lines(mid, means, ahash=0x0F0F0F0F0F0F0F0F, result="pass", flips=(600, 1800), backend="", tiles=(4, 2)):
    out = [f"SELFTEST mode={mid} start backend=x route=1 checkpoints={len(flips)}"]
    if backend:
        out.append(f'SELFTEST mode={mid} gfx_backend="{backend}"')
    for f in flips:
        out.append(f"SELFTEST mode={mid} flip={f} size=1280x720 tiles=80x45 ahash={ahash:016x} means=00112233445566{f % 100:02x}")
        out.append(f"SELFTEST_TILES mode={mid} flip={f} tile=32 tiles={tiles[0]}x{tiles[1]} means=" + ",".join(str(m) for m in means))
    if result:
        out.append(f"SELFTEST mode={mid} end result={result} reads={len(flips)}")
    return out


REF = [10, 20, 30, 40, 50, 60, 70, 80]


class Compare(unittest.TestCase):
    def run_cmp(self, lines, **kw):
        modes, done = cmp.parse(["\n".join(lines)])
        lim = {"loose": 0.10, "loose_hash": 12, "tight": 0.02, "tight_hash": 4}
        return {r["mode"]: r for r in cmp.compare(modes, kw.get("ref", "M1"), kw.get("level", "loose"), 8, lim)}, done

    def test_chain(self):
        lines = (mode_lines("M0", [], result="pass", flips=(),
                            backend="requested=deko3d open=fail error=\"forced by NGB_GFX_DEKO3D_FAIL\" fallback=vulkan active=vulkan") +
                 mode_lines("M1", REF) +
                 mode_lines("M2", [11, 21, 31, 41, 51, 61, 71, 81]) +                     # within mean_tol: tight
                 mode_lines("M3", [10, 20, 30, 40, 50, 60, 70, 99], ahash=0x0F0F0F0F0F0F0FFF) +   # 1 tile of 8, 4 bits
                 mode_lines("M4", REF, result="", flips=(600,)) +                         # crashed after one checkpoint
                 ["SELFTEST chain=done results=M0=pass,M1=pass,M2=pass,M3=pass,M4=fail:crash-or-hang"])
        rows, done = self.run_cmp(lines)
        self.assertTrue(done.startswith("M0=pass"))
        self.assertEqual({m: r["verdict"] for m, r in rows.items()},
                         {"M0": "PASS", "M1": "PASS", "M2": "PASS", "M3": "FAIL", "M4": "FAIL"})
        self.assertEqual([c["level"] for c in rows["M2"]["checkpoints"]], ["tight", "tight"])
        self.assertEqual(rows["M3"]["worst_tiles_over"], 0.125)
        self.assertEqual(rows["M3"]["worst_hash"], 4)
        self.assertEqual(rows["M4"]["result"], "fail:crash-or-hang")
        self.assertEqual(rows["M4"]["missing"], [1800])
        # Loose limits wide enough for M3's one tile: it passes loose, not tight.
        modes, _ = cmp.parse(["\n".join(lines)])
        lim = {"loose": 0.2, "loose_hash": 12, "tight": 0.02, "tight_hash": 4}
        r = {x["mode"]: x for x in cmp.compare(modes, "M1", "loose", 8, lim)}
        self.assertEqual(r["M3"]["verdict"], "PASS")
        r = {x["mode"]: x for x in cmp.compare(modes, "M1", "tight", 8, lim)}
        self.assertEqual(r["M3"]["verdict"], "FAIL")

    def test_m0_without_fallback_and_newer_run_wins(self):
        lines = (mode_lines("M0", [], flips=(), backend="requested=deko3d active=deko3d") + mode_lines("M1", REF) +
                 mode_lines("M2", [200] * 8) + mode_lines("M2", REF))   # the newer M2 run replaces the bad one
        rows, _ = self.run_cmp(lines)
        self.assertEqual(rows["M0"]["verdict"], "FAIL")
        self.assertEqual(rows["M2"]["verdict"], "PASS")

    def test_size_mismatch_and_bad_input(self):
        rows, _ = self.run_cmp(mode_lines("M1", REF) + mode_lines("M2", [1, 2, 3, 4], tiles=(2, 2)))
        self.assertEqual(rows["M2"]["checkpoints"][0]["level"], "size")
        with self.assertRaises(cmp.CompareError):
            cmp.parse(["SELFTEST_TILES mode=M1 flip=1 tile=32 tiles=2x2 means=1,2,3"])
        with self.assertRaises(cmp.CompareError):
            self.run_cmp(mode_lines("M2", REF))   # no reference

    def test_cli_on_an_export_bundle(self):
        with tempfile.TemporaryDirectory() as t:
            bundle = os.path.join(t, "ngb-logs-20261225.txt")
            with open(bundle, "w") as f:
                f.write("=== selftest/selftest.log ===\n" + "\n".join(mode_lines("M1", REF) + mode_lines("M2", REF)) + "\n")
            js = os.path.join(t, "r.json")
            out = io.StringIO()
            with redirect_stdout(out):
                self.assertEqual(cmp.main([bundle, "--json", js]), 0)
            self.assertIn("| M2 | PASS |", out.getvalue())
            with open(js) as f:
                self.assertEqual(json.load(f)["ref"], "M1")
            with redirect_stdout(io.StringIO()):
                self.assertEqual(cmp.main([os.path.join(t, "missing.txt")]), 2)


if __name__ == "__main__":
    unittest.main()
