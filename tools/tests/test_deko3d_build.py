# SPDX-License-Identifier: GPL-3.0-or-later
"""The opt-in deko3d backend in the Switch build (NGB_DEKO3D=1): the make argument and the shader-header step."""
import os
import sys
import tempfile
import types
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import switchbuild  # noqa: E402


def staged_tree(tmp):
    os.makedirs(os.path.join(tmp, "scripts"))
    for n in switchbuild.DKSH_SCRIPTS:
        with open(os.path.join(tmp, "scripts", n), "w", encoding="utf-8") as fh:
            fh.write("#\n")
    return tmp


class Deko3dBuild(unittest.TestCase):
    def test_make_args(self):
        self.assertFalse(any(a.startswith("NGB_DKSH_DIR") for a in switchbuild.make_args("/gen", "/toolkit", 4)))
        a = switchbuild.make_args("/gen", "/toolkit", 4, vulkan=True, spv="spv", dksh="dksh")
        self.assertIn("NGB_DKSH_DIR=dksh", a)
        self.assertIn("NGB_SPV_DIR=spv", a)

    def test_headers_generated_in_the_image(self):
        with tempfile.TemporaryDirectory() as tmp:
            tree = staged_tree(tmp)
            seen = []

            def run(cmd, **_kw):
                seen.append(cmd)
                os.makedirs(os.path.join(tree, switchbuild.DKSH_DIR))
                for h in switchbuild.DKSH_HEADERS:
                    with open(os.path.join(tree, switchbuild.DKSH_DIR, h), "w", encoding="utf-8") as fh:
                        fh.write("x")
                return types.SimpleNamespace(returncode=0, stdout="", stderr="")

            tc = switchbuild.Toolchain("docker", "", ["docker", "run", "--rm"], {})
            why = []
            self.assertEqual(switchbuild.generate_dksh(tree, {}, run, tc, None, why), switchbuild.DKSH_DIR)
            self.assertEqual(why, [])
            self.assertIn("/work/scripts/gen-pgraph-dksh.sh", seen[0])
            self.assertEqual(seen[0][-2:], ["/work/dksh", "/work"])

    def test_a_failed_step_leaves_the_backend_out(self):
        with tempfile.TemporaryDirectory() as tmp:
            tree = staged_tree(tmp)
            tc = switchbuild.Toolchain("native", "", [], {})
            why = []
            run = lambda cmd, **_kw: types.SimpleNamespace(returncode=3, stdout="", stderr="uam not found")  # noqa: E731
            self.assertIsNone(switchbuild.generate_dksh(tree, {}, run, tc, None, why))
            self.assertIn("uam not found", why[0])

    def test_missing_scripts(self):
        with tempfile.TemporaryDirectory() as tmp:
            why = []
            tc = switchbuild.Toolchain("native", "", [], {})
            self.assertIsNone(switchbuild.generate_dksh(tmp, {}, lambda *a, **k: None, tc, None, why))
            self.assertIn("missing", why[0])


if __name__ == "__main__":
    unittest.main()
