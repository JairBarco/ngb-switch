"""scripts/deliver-package.sh on a synthetic package and a fake ISO folder that holds extra files which must survive.
No game data, no real build; the bash script runs the real `ngb package --verify` on the synthetic package."""
import json
import os
import shutil
import subprocess
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import paths  # noqa: E402
from tests.test_pkgverify import Base  # noqa: E402

SCRIPT = os.path.join(paths.REPO_ROOT, "scripts", "deliver-package.sh")
HAVE_TOOLS = all(shutil.which(t) for t in ("bash", "zip", "unzip"))
PROV = {"vulkan": True, "renderer": "vulkan", "spv_sha256": "ab" * 32, "annotation_set": {"name": "set", "sha256": "cd" * 32},
        "game_speed": "on"}
KEEP = {"game.iso": b"disc image bytes", "icon.jpg": b"icon", "Photos/founder 1.jpg": b"photo", "notes.txt": b"mine",
        "ngb-switch-old.zip.bak": b"not a zip name we own", "switch-sd.keep": b"x", "switch-sd-notes/a.txt": b"y"}


@unittest.skipUnless(HAVE_TOOLS, "needs bash, zip and unzip")
class Deliver(Base):
    def setUp(self):
        super().setUp()
        with open(self.nro, "ab") as fh:
            fh.write(b"\0NGB-RENDERER:vulkan\0")
        self.make(compress=False, provenance=dict(PROV))
        self.iso = os.path.join(self.tmp, "ISO folder")
        os.makedirs(self.iso)
        for rel, data in KEEP.items():
            p = os.path.join(self.iso, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as fh:
                fh.write(data)
        os.makedirs(os.path.join(self.iso, "switch-sd", "old"))
        for n in ("INSTALL.txt", "TEST-CHECKLIST.txt", "MANIFEST.json", "ngb-switch-0.1.zip"):
            with open(os.path.join(self.iso, n), "w") as fh:
                fh.write("stale")
        self.set_manifest(smoke={"ok": True})

    def set_manifest(self, **kw):
        m = self.manifest()
        for k, v in kw.items():
            if v is None:
                m.pop(k, None)
            else:
                m[k] = v
        with open(os.path.join(self.pdir, "MANIFEST.json"), "w") as fh:
            json.dump(m, fh)

    def run_script(self, *extra, version="1.2.3"):
        return subprocess.run(["bash", SCRIPT, "--skip-deep", *extra, self.pdir, self.iso, version],
                              capture_output=True, text=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))

    def assert_kept(self):
        for rel, data in KEEP.items():
            with open(os.path.join(self.iso, rel), "rb") as fh:
                self.assertEqual(fh.read(), data, rel)

    def test_delivers_and_keeps_every_other_file(self):
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assert_kept()
        self.assertFalse(os.path.exists(os.path.join(self.iso, "switch-sd", "old")))
        self.assertFalse(os.path.exists(os.path.join(self.iso, "ngb-switch-0.1.zip")))
        self.assertTrue(os.path.isfile(os.path.join(self.iso, "ngb-switch-1.2.3.zip")))
        self.assertFalse(os.path.exists(os.path.join(self.pdir, "switch-sd")))
        for n in ("INSTALL.txt", "TEST-CHECKLIST.txt", "MANIFEST.json"):
            with open(os.path.join(self.iso, n)) as fh:
                self.assertNotEqual(fh.read(), "stale")
        self.assertIn(self.manifest_in(self.iso)["nro_sha256"], r.stdout)
        self.assertIn("zip sha256", r.stdout)
        self.assertIn("version 1.2.3", r.stdout)
        z = subprocess.run(["unzip", "-l", os.path.join(self.iso, "ngb-switch-1.2.3.zip")], capture_output=True, text=True)
        self.assertIn("switch/ngb-switch/ngb-switch.nro", z.stdout)
        self.assertNotIn("switch-sd/", z.stdout)
        leftovers = [n for n in os.listdir(self.tmp) if n.startswith(".deliver-scratch")]
        self.assertEqual(leftovers, [])

    @staticmethod
    def manifest_in(d):
        with open(os.path.join(d, "MANIFEST.json")) as fh:
            return json.load(fh)

    def test_dry_run_changes_nothing(self):
        r = self.run_script("--dry-run")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("would delete", r.stdout)
        self.assertTrue(os.path.isdir(os.path.join(self.iso, "switch-sd", "old")))
        self.assertTrue(os.path.isfile(os.path.join(self.iso, "ngb-switch-0.1.zip")))
        self.assertTrue(os.path.isdir(os.path.join(self.pdir, "switch-sd")))
        self.assert_kept()

    def refused(self, why):
        r = self.run_script()
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn(why, r.stderr)
        self.assertTrue(os.path.isdir(os.path.join(self.iso, "switch-sd", "old")))   # nothing touched
        self.assertTrue(os.path.isfile(os.path.join(self.iso, "ngb-switch-0.1.zip")))
        self.assert_kept()

    def test_refuses_without_smoke(self):
        self.set_manifest(smoke=None)
        self.refused("smoke")
        self.set_manifest(smoke={"ok": False})
        self.refused("smoke")

    def test_refuses_without_vulkan_or_annotation_set(self):
        m = self.manifest()
        m["provenance"]["renderer"] = "cpu"
        m["reproducibility"]["renderer"] = "cpu"
        self.set_manifest(provenance=m["provenance"], reproducibility=m["reproducibility"])
        self.refused("REFUSED")   # package --verify itself catches a CPU renderer
        m["provenance"]["renderer"] = "vulkan"
        m["provenance"].pop("annotation_set")
        self.set_manifest(provenance=m["provenance"])
        self.refused("annotation_set")

    def test_refuses_without_game_speed(self):
        # ADR 0040: a package whose smoke run did not see the game-speed controller on is never delivered.
        m = self.manifest()
        m["provenance"]["game_speed"] = "off"
        self.set_manifest(provenance=m["provenance"])
        self.refused("game_speed")

    def test_refuses_a_package_that_fails_verify(self):
        with open(os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch", "ngb-switch.nro"), "ab") as fh:
            fh.write(b"tampered")
        self.refused("verify failed")

    def test_refuses_low_free_space_and_bad_version(self):
        r = self.run_script("--min-free-gb", "999999999")
        self.assertEqual(r.returncode, 1)
        self.assertIn("free space", r.stderr)
        r = self.run_script(version="../x")
        self.assertEqual(r.returncode, 1)
        self.assert_kept()
        self.assertTrue(os.path.isdir(os.path.join(self.iso, "switch-sd", "old")))


if __name__ == "__main__":
    unittest.main()
