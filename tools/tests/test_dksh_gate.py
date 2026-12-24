# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/dksh_gate.py, the offline DKSH compile gate, without uam: a fake compiler stands in for it (CI's devkitA64
job runs the gate with the real uam). The shaders are the repository's own; the recipe lists are made here."""
import importlib.util
import json
import os
import stat
import struct
import sys
import tempfile
import unittest

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)

from ngbtool import recipes  # noqa: E402

_spec = importlib.util.spec_from_file_location("dksh_gate", os.path.join(REPO, "scripts", "dksh_gate.py"))
gate = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(gate)


def dksh(stage="frag", gprs=8, scratch=0, code=256):
    ptype = {v: k for k, v in gate.DKSH_TYPES.items()}[stage]
    control = struct.pack("<4s5I", b"DKSH", 24, 256, code, 24, 1) + struct.pack("<6I", ptype, 48, gprs, 0, 0, scratch)
    return control + b"\0" * (256 - len(control)) + b"\0" * code


class FakeUam:
    """Accepts every shader unless its text contains `reject`; reports the stage it was asked for."""

    def __init__(self, reject=None, scratch=0):
        self.reject, self.scratch, self.seen = reject, scratch, []

    def compile(self, stage, path):
        with open(path, encoding="utf-8") as f:
            text = f.read()
        self.seen.append((stage, text))
        if self.reject and self.reject in text:
            raise gate.GateError("uam rejected it: synthetic error")
        return dksh(stage, scratch=self.scratch if "ngb_bump" in text else 0)


class Dksh(unittest.TestCase):
    def test_parse(self):
        info = gate.parse_dksh(dksh("vert", gprs=38, scratch=22528, code=512))
        self.assertEqual(info, gate.DkshInfo("vert", 38, 22528, 512))

    def test_malformed(self):
        for bad in (b"", b"XXXX" + dksh()[4:], dksh()[:-4], dksh(gprs=0)):
            with self.assertRaises(gate.GateError):
                gate.parse_dksh(bad)


class Permutations(unittest.TestCase):
    def test_ff_variants(self):
        v = gate.ff_variants()
        self.assertEqual(len(v), 2 * 7 * 2 * 2 + 1)
        self.assertEqual(v[-1], {0: "-1", 1: "-1", 2: "-1", 3: "-1"})
        self.assertEqual(gate.ff_spec_of_key(gate.ff_variant_key(1, 6, 1, 0)), {0: "1", 1: "6", 2: "1", 3: "0"})
        self.assertIsNone(gate.ff_spec_of_key(3 << 30))   # the unspecialised FF pipeline
        self.assertIsNone(gate.ff_spec_of_key(0))         # pre-transformed draws

    def test_combiner_cover(self):
        sets = gate.synthetic_combiner_sets()
        self.assertEqual(len(set(sets)), 120)
        self.assertEqual({s[0] for s in sets}, set(range(1, 9)))
        self.assertTrue(all(len(s) == gate.SPEC_COUNT for s in sets))
        stage0 = 3
        words = {s[stage0] for s in sets}
        self.assertEqual({w & 15 for w in words}, set(gate.IN_REGS))
        self.assertEqual({(w >> 4) & 15 for w in words}, set(gate.IN_MAPS))
        self.assertEqual({w >> 8 for w in words}, set(gate.IN_CHANS))
        rgb_out = {s[3 + 16 * 7 + 11] for s in sets}
        self.assertEqual({w & 15 for w in rgb_out}, set(gate.OUT_MODES))
        self.assertEqual({w >> 4 for w in rgb_out}, set(gate.RGB_OUT_FLAGS))
        self.assertEqual({s[2] for s in sets}, set(gate.FINAL_FLAGS))

    def test_recipe_list_round_trip(self):
        sets = gate.synthetic_combiner_sets()[:5]
        with tempfile.TemporaryDirectory() as t:
            p = os.path.join(t, "recipes.bin")
            recipes.write_atomic(p, recipes.encode(gate.synthetic_recipe_records(sets)))
            got_sets, got_ff = gate.recipe_permutations([p, p])
        self.assertEqual(got_sets, sets)
        self.assertEqual(len(got_ff), 5)


class Gate(unittest.TestCase):
    def test_jobs_cover_every_shader(self):
        with tempfile.TemporaryDirectory() as work:
            jobs = gate.jobs_for(REPO, work, [])
        names = {j.name for j in jobs}
        for d in ("src/pgraph/shaders", "src/gfx/shaders"):
            for f in os.listdir(os.path.join(REPO, d)):
                if f.endswith((".vert", ".frag")):
                    self.assertIn(f"{d}/{f}", names)
        for g in ("pgraph.frag", "pgraph_spec.frag", "pgraph_bump.frag"):
            self.assertIn(g, names)
        self.assertEqual(sum(n.startswith("ff:") for n in names), 57)
        self.assertEqual(sum(n.startswith("combiner:") for n in names), 120)

    def test_pass_and_recipes_add_only_new_sets(self):
        new = tuple([3] + [4095] * (gate.SPEC_COUNT - 1))  # 4095: outside every synthetic domain
        with tempfile.TemporaryDirectory() as t:
            p = os.path.join(t, "recipes.bin")
            recs = gate.synthetic_recipe_records(gate.synthetic_combiner_sets() + [new])
            recipes.write_atomic(p, recipes.encode(recs))
            uam = FakeUam()
            rep = gate.gate(REPO, [p], uam, 4)
        self.assertEqual(rep["rejected"], [])
        self.assertEqual(rep["jobs"]["recipe-combiner"], 1)
        self.assertNotIn("recipe-ff", rep["jobs"])
        self.assertEqual(rep["compiled"], len(uam.seen))
        # The text uam sees is the deko3d dialect, with the constants in place.
        spec = [t for s, t in uam.seen if "const int kNgbSc5 = 4095;" in t]
        self.assertEqual(len(spec), 1)
        self.assertTrue(all(t.startswith("#version 460") or "\n#version 460" in t for _, t in uam.seen))
        self.assertFalse(any("push_constant" in t or "constant_id" in t for _, t in uam.seen))

    def test_reject_and_budget(self):
        rep = gate.gate(REPO, [], FakeUam(reject="ngb_bump_sample", scratch=4096), 2, max_scratch=1024)
        self.assertEqual([r["name"] for r in rep["rejected"]], ["pgraph_bump.frag"])
        self.assertEqual(rep["budget"], [])
        rep = gate.gate(REPO, [], FakeUam(scratch=4096), 2, max_scratch=1024)
        self.assertEqual(rep["budget"], ["pgraph_bump.frag: 4096 B per-warp scratch > budget 1024"])
        self.assertEqual(rep["max_scratch_shader"], "pgraph_bump.frag")

    def test_main_with_a_uam_stand_in(self):
        with tempfile.TemporaryDirectory() as t:
            fake = os.path.join(t, "uam")
            blob = os.path.join(t, "blob.dksh")
            with open(blob, "wb") as f:
                f.write(dksh("frag"))
            vblob = os.path.join(t, "vblob.dksh")
            with open(vblob, "wb") as f:
                f.write(dksh("vert"))
            with open(fake, "w", encoding="utf-8") as f:
                f.write("#!/bin/sh\n# uam -s <stage> -o <out> <src>\n"
                        f'if [ "$2" = vert ]; then cp "{vblob}" "$4"; else cp "{blob}" "$4"; fi\n')
            os.chmod(fake, os.stat(fake).st_mode | stat.S_IXUSR)
            rep_path, syn = os.path.join(t, "r.json"), os.path.join(t, "syn.bin")
            old = os.environ.get("UAM")
            os.environ["UAM"] = fake
            try:
                rc = gate.main(["--tree", REPO, "--report", rep_path, "--write-synthetic-recipes", syn, "--jobs", "4"])
                self.assertEqual(rc, 0)
                with open(rep_path, encoding="utf-8") as f:
                    rep = json.load(f)
                self.assertEqual(rep["compiled"], 16 + 57 + 120)
                self.assertEqual(len(recipes.read(syn)), 121)
                os.environ["UAM"] = os.path.join(t, "missing-uam")
                self.assertEqual(gate.main(["--tree", REPO, "--jobs", "2"]), 1)
            finally:
                if old is None:
                    os.environ.pop("UAM", None)
                else:
                    os.environ["UAM"] = old


if __name__ == "__main__":
    unittest.main()
