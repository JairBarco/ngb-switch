import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, package, paths  # noqa: E402


def fake_nro(path):
    """16 bytes of zeros, the NRO0 magic, then filler: enough for the magic check. Authored here."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as fh:
        fh.write(b"\0" * 16 + b"NRO0" + b"synthetic test executable\0" * 4)
    return path


class Package(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-pkg-")
        self.work = os.path.join(self.tmp, "work")
        self.nro = fake_nro(os.path.join(self.work, "build", "ngb-switch.nro"))
        g = os.path.join(self.work, "game_files")
        os.makedirs(os.path.join(g, "media"))
        for rel, data in (("default.xbe", b"synthetic"), ("media/a.bin", b"1234")):
            with open(os.path.join(g, rel), "wb") as fh:
                fh.write(data)
        self.game = g

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_layout(self):
        rep = package.assemble(self.work, provenance={"input_sha256": "ab" * 32})
        app = os.path.join(self.work, "dist", "sd", "switch", "ngb-switch")
        self.assertEqual(rep.sd_root, os.path.join(self.work, "dist", "sd"))
        self.assertTrue(os.path.isfile(os.path.join(app, "ngb-switch.nro")))
        self.assertTrue(os.path.isfile(os.path.join(app, "game", "default.xbe")))
        self.assertTrue(os.path.isfile(os.path.join(app, "game", "media", "a.bin")))
        for d in ("saves", "cache", "logs"):
            self.assertEqual(os.listdir(os.path.join(app, d)), [])
        self.assertFalse(os.path.exists(os.path.join(app, "ngb-switch.toml")))  # created by the game on first run
        with open(os.path.join(self.work, "dist", "MANIFEST.json")) as fh:
            m = json.load(fh)
        self.assertEqual(m["files"], 3)
        self.assertEqual(m["provenance"]["input_sha256"], "ab" * 32)
        with open(os.path.join(self.work, "dist", "README.txt")) as fh:
            self.assertIn("Do not share", fh.read())
        # rebuilding replaces dist atomically, no temp folders left
        package.assemble(self.work)
        self.assertEqual(sorted(os.listdir(self.work)), ["build", "dist", "game_files"])

    def test_link_and_skip(self):
        package.assemble(self.work, game_mode="link")
        a = os.path.join(self.work, "dist", "sd", "switch", "ngb-switch", "game", "media", "a.bin")
        self.assertEqual(os.stat(a).st_ino, os.stat(os.path.join(self.game, "media", "a.bin")).st_ino)
        rep = package.assemble(self.work, game_mode="skip", game_files=os.path.join(self.tmp, "none"))
        self.assertEqual(rep.files, 1)
        with self.assertRaises(package.PackageError):
            package.assemble(self.work, game_mode="move")

    def test_errors(self):
        with self.assertRaisesRegex(package.PackageError, "not a Switch homebrew"):
            bad = os.path.join(self.tmp, "bad.nro")
            with open(bad, "wb") as fh:
                fh.write(b"\0" * 64)
            package.assemble(self.work, nro=bad)
        with self.assertRaisesRegex(package.PackageError, "has not produced it"):
            package.assemble(self.work, nro=os.path.join(self.tmp, "missing.nro"))
        with self.assertRaisesRegex(package.PackageError, "no default.xbe"):
            package.assemble(self.work, game_files=os.path.join(self.tmp, "nothing"))
        with self.assertRaises(paths.OutsideRepoError):
            package.assemble(os.path.join(paths.REPO_ROOT, "out-test"))
        self.assertFalse(os.path.exists(os.path.join(paths.REPO_ROOT, "out-test")))

    def test_sd_name_rules(self):
        self.assertIsNone(package.check_sd_name("default.xbe"))
        for bad in ("a:b", "q?", "trail.", "trail ", "x" * 256, "", "tab\tname"):
            self.assertIsNotNone(package.check_sd_name(bad), bad)
        with open(os.path.join(self.game, "Media.BIN"), "wb") as fh:
            fh.write(b"x")
        with open(os.path.join(self.game, "media", "A.BIN"), "wb") as fh:
            fh.write(b"x")
        if len(os.listdir(os.path.join(self.game, "media"))) < 2:
            self.skipTest("case-insensitive filesystem cannot hold the collision")
        with self.assertRaisesRegex(package.PackageError, "differ only by case"):
            package.assemble(self.work)

    def test_cli(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["package", "--out", self.work]), 0)
        self.assertIn("root of your SD card", out.getvalue())
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cli.main(["package", "--out", os.path.join(self.tmp, "empty")]), 1)
            self.assertEqual(cli.main(["package", "--out", paths.REPO_ROOT]), 5)


if __name__ == "__main__":
    unittest.main()
