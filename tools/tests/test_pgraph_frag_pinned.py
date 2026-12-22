"""The generated fragment shaders every shipped pipeline is built from must not change by accident.

The pipeline seed shipped with a release (pipeline-seed.bin: the console driver's pipeline cache) and the cache epoch
on the card are keyed by the SPIR-V of pgraph.frag (the uber combiner) and pgraph_spec.frag (the specialised one).
Any change to their text invalidates the seed for every recipe (all specialised pipelines and their uber twins), and
the seed can only be regenerated on a console. This test pins the generated GLSL (the SPIR-V follows from it and the
pinned glslang). New shader features go in a separate variant used only by the draws that need it (as the bump-env
twin, make_pgraph_bump_frag.sh); update the hashes only in a PR that says the seed is being regenerated.
"""
import hashlib
import os
import shutil
import subprocess
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SH = os.path.join(REPO, "src", "pgraph", "shaders")
UBER = os.path.join(REPO, "src", "gfx", "shaders", "uber_combiner.frag")

PINNED = {
    "pgraph.frag": "607886322e416c98cccf0e3fc75c9a14d3fbfcd75de08be0d39ab54e7ad19eb1",
    "pgraph_spec.frag": "bb5d3144761be2b2e821cc817ac759e8008e37d775511a152213b74bd502a071",
}


def sha(path):
    with open(path, "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


@unittest.skipUnless(shutil.which("sh") and shutil.which("awk"), "needs sh and awk")
class PinnedFragmentShaders(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-frag-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        tex = os.path.join(SH, "pgraph_tex.glsl")
        run = lambda *a: subprocess.run(["sh", *a], check=True, cwd=self.tmp)  # noqa: E731
        run(os.path.join(SH, "make_pgraph_frag.sh"), UBER, tex, "pgraph.frag")
        run(os.path.join(SH, "make_spec_combiner.sh"), UBER, "spec_combiner.frag")
        run(os.path.join(SH, "make_pgraph_frag.sh"), "spec_combiner.frag", tex, "pgraph_spec.frag")
        run(os.path.join(SH, "make_pgraph_bump_frag.sh"), "pgraph.frag", os.path.join(SH, "pgraph_bump.glsl"),
            "pgraph_bump.frag")

    def test_shipped_fragment_shaders_are_unchanged(self):
        for name, want in PINNED.items():
            self.assertEqual(sha(os.path.join(self.tmp, name)), want,
                             name + " changed: this invalidates the shipped pipeline seed (see the module docstring)")

    def test_bump_twin_differs_only_by_the_bump_block(self):
        with open(os.path.join(self.tmp, "pgraph.frag")) as fh:
            base = fh.read().splitlines()
        with open(os.path.join(self.tmp, "pgraph_bump.frag")) as fh:
            bump = fh.read().splitlines()
        with open(os.path.join(SH, "pgraph_bump.glsl")) as fh:
            block = fh.read().splitlines()
        self.assertEqual(sha(os.path.join(self.tmp, "pgraph_bump.frag")) == PINNED["pgraph.frag"], False)
        # Every base line survives except the four t0-t3 macros; the additions are the UBO member and pgraph_bump.glsl.
        kept = [l for l in base if not l.startswith("#define ngb_in_t")]
        added = [l for l in bump if l not in set(kept)]
        self.assertEqual([l for l in kept if l not in set(bump)], [])
        self.assertEqual(len(base) - len(kept), 4)
        self.assertEqual(sum(1 for l in added if "vec4 ngb_bump[6];" in l), 1)
        self.assertTrue(all(l in block or "vec4 ngb_bump[6];" in l for l in added))


if __name__ == "__main__":
    unittest.main()
