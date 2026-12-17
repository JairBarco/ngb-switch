"""The game build keys its object directory by renderer mode (a shared one reused stale CPU-mode objects in a
Vulkan package), and the NRO renderer reader treats any cpu evidence as cpu. Synthetic only."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import switchbuild  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


class ObjDir(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-objdir-")
        d = self.tmp
        for rel in ("libnx/switch_rules", "portlibs/switch/lib/pkgconfig/nxvk.pc", "portlibs/switch/lib/libzstd.a",
                    "spv/overlay_frag_spv.h"):
            os.makedirs(os.path.dirname(os.path.join(d, rel)), exist_ok=True)
            open(os.path.join(d, rel), "w").close()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def build_dir(self, spv):
        args = ["make", "-n", "APP=ngb-switch", "NGB_GEN_DIR=tests/fixtures/synthetic_lift", "NGB_VULKAN=1",
                "DEVKITPRO=" + self.tmp, "PORTLIBS=" + self.tmp + "/portlibs/switch", "LIBNX=" + self.tmp + "/libnx"]
        if spv:
            args.append("NGB_SPV_DIR=" + self.tmp + "/spv")
        r = subprocess.run(args, cwd=REPO, capture_output=True, text=True)
        for tok in r.stdout.split():
            if tok.startswith("build-game-vk"):
                return tok
        self.fail("no build dir in: %s %s" % (r.stdout, r.stderr))

    @unittest.skipUnless(shutil.which("make"), "make not installed")
    def test_cpu_and_gpu_renderer_builds_never_share_objects(self):
        cpu, gpu = self.build_dir(False), self.build_dir(True)
        self.assertNotEqual(cpu, gpu)
        self.assertEqual((cpu, gpu), ("build-game-vk-cpu", "build-game-vk-gpu"))


class NroRenderer(unittest.TestCase):
    def kind(self, *blobs):
        with tempfile.NamedTemporaryFile(delete=False) as fh:
            fh.write(b"NRO0" + b"\0".join(blobs))
        try:
            return switchbuild.nro_renderer(fh.name)
        finally:
            os.unlink(fh.name)

    def test_markers(self):
        self.assertEqual(self.kind(b"NGB-RENDERER:vulkan"), "vulkan")
        self.assertEqual(self.kind(b"NGB-RENDERER:cpu"), "cpu")
        self.assertIsNone(self.kind(b"nothing"))

    def test_any_cpu_evidence_wins_over_the_vulkan_marker(self):
        self.assertEqual(self.kind(b"NGB-RENDERER:vulkan", b"NGB-RENDERER:cpu"), "cpu")
        self.assertEqual(self.kind(b"NGB-RENDERER:vulkan", b"built without the Vulkan renderer (NGB_VULKAN=1)"), "cpu")


if __name__ == "__main__":
    unittest.main()
