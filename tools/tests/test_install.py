"""`ngb install` and `ngb package --package-dir`: the console package (synthetic data only: a made-up NRO, a synthetic
XDVDFS image, the synthetic toolkit and a fake wrapper toolchain written into a temp folder)."""
import contextlib
import io
import json
import os
import shutil
import stat
import sys
import tempfile
import unittest
import unittest.mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, cli, install, package, zpack  # noqa: E402
from tests import synthetic_toolkit as tk, synthetic_xbe as sxbe, synthetic_xiso as sx  # noqa: E402
from tests.test_build import EMPTY_ROW, HEADER  # noqa: E402


def fake_nro(path, zpack_reader=True):
    """NRO0 magic at 0x10, filler, and (like a game NRO built with the zpack reader) the marker string."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as fh:
        fh.write(b"\0" * 16 + b"NRO0" + b"synthetic test executable\0" * 64)
        if zpack_reader:
            fh.write(b"x" * 70000 + package.ZPACK_MARKER + b"\0")   # past the first read chunk boundary is fine too
    return path


HAVE_ZSTD = zpack.find_backend() is not None


class ConsolePackage(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-cpkg-")
        self.nro = fake_nro(os.path.join(self.tmp, "work", "build", "ngb-switch.nro"))
        self.game = os.path.join(self.tmp, "work", "game_files")
        os.makedirs(os.path.join(self.game, "media"))
        for rel, data in (("default.xbe", b"XBEH synthetic" * 10),
                          ("media/a.bin", b"synthetic block " * 20000),
                          ("media/b.txt", b"tiny")):
            with open(os.path.join(self.game, rel), "wb") as fh:
                fh.write(data)
        self.pdir = os.path.join(self.tmp, "My Package")      # spaces, like the founder's folder
        self.cache = os.path.join(self.tmp, "cache")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def make(self, **kw):
        kw.setdefault("cache_dir", self.cache)
        kw.setdefault("compress", False)
        return package.assemble_console(self.pdir, self.nro, self.game, **kw)

    def app(self, *rel):
        return os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch", *rel)

    def test_profile_flag_in_settings_and_texts(self):
        self.make()
        txt = open(self.app("settings.toml")).read()
        self.assertIn("\nprofile = true\n", txt)
        for n in ("INSTALL.txt", "TEST-CHECKLIST.txt"):
            self.assertIn("Profiling is ON in this test build", open(os.path.join(self.pdir, n)).read())

    def test_no_profile_ships_the_defaults(self):
        self.make(profile=False)
        with open(self.app("settings.toml"), "rb") as a, open(package.DEFAULT_SETTINGS, "rb") as b:
            self.assertEqual(a.read(), b.read())
        self.assertIn("Profiling is off", open(os.path.join(self.pdir, "INSTALL.txt")).read())

    def test_layout_uncompressed(self):
        rep = self.make()
        self.assertEqual(sorted(os.listdir(self.pdir)), ["INSTALL.txt", "MANIFEST.json", "TEST-CHECKLIST.txt", "switch-sd"])
        for d in ("saves", "cache", "logs"):
            self.assertEqual(os.listdir(self.app(d)), [])
        with open(self.app("settings.toml"), "rb") as a, open(package.DEFAULT_SETTINGS, "rb") as b:
            self.assertEqual(a.read(), b.read().replace(b"profile = false", b"profile = true", 1))   # test builds profile
        with open(self.app("game", "media", "a.bin"), "rb") as fh:
            self.assertEqual(fh.read(), b"synthetic block " * 20000)
        self.assertFalse(rep.compressed)
        self.assertEqual(rep.game_files, 3)
        self.assertEqual(rep.files, 7)       # nro, settings.toml, two licence files, three game files (switch-sd/ only)
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            m = json.load(fh)
        self.assertEqual(m["kind"], package.CONSOLE_KIND)
        self.assertEqual(m["game_files"], "copy")
        self.assertEqual(m["sd_files"], 7)
        with open(os.path.join(self.pdir, "INSTALL.txt")) as fh:
            text = fh.read()
        for needle in ("Minus + R", "application mode", "game_language", "layout_preset", "Performance, Balanced",
                       "30 lock", "saves/", "boot-ui.log", "do not share"):
            self.assertIn(needle, text)
        self.assertIn("hold R", text)
        self.assertEqual([n for n in os.listdir(self.pdir) if n.startswith(".ngb-package")], [])

    @unittest.skipUnless(HAVE_ZSTD, "no zstd backend on this machine")
    def test_compressed_keeps_default_xbe_raw(self):
        rep = self.make(compress=True)
        self.assertTrue(rep.compressed)
        self.assertFalse(zpack.is_container(self.app("game", "default.xbe")))
        self.assertTrue(zpack.is_container(self.app("game", "media", "a.bin")))
        be = zpack.find_backend()
        zpack.verify_file(self.app("game", "media", "a.bin"), be, os.path.join(self.game, "media", "a.bin"))
        self.assertLess(rep.game_stored_bytes, rep.game_original_bytes)
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            m = json.load(fh)
        self.assertEqual(m["game_files"], "zpack")
        self.assertEqual(m["game_compression"]["kept_raw"], 1)

    def test_nro_without_reader_falls_back_to_copies(self):
        fake_nro(self.nro, zpack_reader=False)
        rep = self.make(compress=True)
        self.assertFalse(rep.compressed)
        self.assertTrue(any("no zpack reader" in w for w in rep.warnings))
        self.assertFalse(zpack.is_container(self.app("game", "media", "a.bin")))

    def test_marker_detection(self):
        self.assertTrue(package.nro_reads_zpack(self.nro))
        fake_nro(self.nro, zpack_reader=False)
        self.assertFalse(package.nro_reads_zpack(self.nro))

    def test_other_files_kept_and_rerun_replaces(self):
        os.makedirs(self.pdir)
        with open(os.path.join(self.pdir, "my-disc.iso"), "wb") as fh:
            fh.write(b"not a real image")
        self.make()
        os.remove(os.path.join(self.game, "media", "b.txt"))
        self.make()
        self.assertTrue(os.path.isfile(os.path.join(self.pdir, "my-disc.iso")))
        self.assertFalse(os.path.exists(self.app("game", "media", "b.txt")))

    def test_foreign_switch_sd_refused(self):
        os.makedirs(os.path.join(self.pdir, "switch-sd", "switch"))
        with self.assertRaises(package.PackageError) as cm:
            self.make()
        self.assertIn("not written by `ngb package`", str(cm.exception))
        self.assertTrue(os.path.isdir(os.path.join(self.pdir, "switch-sd", "switch")))

    def test_foreign_owned_names_refused(self):
        os.makedirs(self.pdir)
        for name in ("INSTALL.txt", "TEST-CHECKLIST.txt", "MANIFEST.json", "ngb-switch.nro"):
            with open(os.path.join(self.pdir, name), "w") as fh:
                fh.write("the player's own file")
            with self.assertRaises(package.PackageError):
                self.make()
            with open(os.path.join(self.pdir, name)) as fh:
                self.assertEqual(fh.read(), "the player's own file")
            os.remove(os.path.join(self.pdir, name))
        self.make()

    def test_package_dir_inside_game_files_refused(self):
        self.pdir = os.path.join(self.game, "pkg")
        with self.assertRaises(package.PackageError):
            self.make()
        self.assertFalse(os.path.exists(self.pdir))

    def test_inside_git_work_tree_refused(self):
        repo = os.path.join(self.tmp, "somerepo")
        os.makedirs(os.path.join(repo, ".git"))
        self.pdir = os.path.join(repo, "pkg")
        with self.assertRaises(Exception) as cm:
            self.make()
        self.assertIn("git work tree", str(cm.exception))
        self.assertFalse(os.path.exists(self.pdir))

    def test_package_cli_with_env_dir(self):
        work = os.path.join(self.tmp, "work")
        ann = os.path.join(self.tmp, "ann", "synthetic-1")
        os.makedirs(ann)
        with open(os.path.join(ann, "functions.json"), "w") as fh:
            fh.write("[]")
        with open(os.path.join(work, "state.json"), "w") as fh:
            json.dump({"schema": build.STATE_SCHEMA, "stages": {"lint-annotations": {"outputs": {"set": ann}}}}, fh)
        env = dict(os.environ, NGB_PACKAGE_DIR=self.pdir, NGB_CACHE=self.cache)
        out = io.StringIO()
        with unittest.mock.patch.dict(os.environ, env, clear=True), contextlib.redirect_stdout(out):
            code = cli.main(["package", "--out", work, "--no-compress"])
        self.assertEqual(code, 0, out.getvalue())
        self.assertIn("switch-sd", out.getvalue())
        self.assertTrue(os.path.isfile(self.app("ngb-switch.nro")))
        err = io.StringIO()
        with unittest.mock.patch.dict(os.environ, {}, clear=True), contextlib.redirect_stderr(err):
            self.assertEqual(cli.main(["package", "--out", work, "--no-compress"]), build.EXIT_USAGE)


FAKE_WRAPPER = r'''#!%s
import os, sys
args = sys.argv[1:]
if args and args[0] == "make":
    args = args[1:]
v = dict(a.split("=", 1) for a in args if "=" in a)
n = len([f for f in os.listdir(v["NGB_GEN_DIR"]) if f.endswith(".c")])
with open("ngb-switch.nro", "wb") as fh:
    fh.write(b"\0" * 16 + b"NRO0" + ("lifted %%d files " %% n).encode() + b"NGB-ZPACK-READER v1\0")
with open(os.environ["FAKE_COUNT"], "a") as fh:
    fh.write("build\n")
'''


class Install(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-inst-")
        with open(os.path.join(self.tmp, "disc.iso"), "wb") as fh:
            fh.write(sx.build(sx.sample_tree(sxbe.build())))
        self.hashes = os.path.join(self.tmp, "hashes.md")
        with open(self.hashes, "w") as fh:
            fh.write(HEADER + EMPTY_ROW)
        archive = os.path.join(self.tmp, tk.archive_name())
        sha = tk.build_tarball(archive, extra=tk.fake_toolkit_members())
        self.lock = tk.write_lock(os.path.join(self.tmp, "recompiler.lock"), tk.lock_doc(archive, sha))
        self.src = os.path.join(self.tmp, "repo")
        os.makedirs(os.path.join(self.src, "src", "switch"))
        with open(os.path.join(self.src, "Makefile"), "w") as fh:
            fh.write("# synthetic: compiles $(NGB_GEN_DIR)/*.c\n")
        with open(os.path.join(self.src, "src", "switch", "main.c"), "w") as fh:
            fh.write("int main(void) { return 0; }\n")
        self.wrapper = os.path.join(self.tmp, "wrapper")
        with open(self.wrapper, "w") as fh:
            fh.write(FAKE_WRAPPER % sys.executable)
        os.chmod(self.wrapper, os.stat(self.wrapper).st_mode | stat.S_IXUSR)
        self.count = os.path.join(self.tmp, "builds.txt")
        self.pdir = os.path.join(self.tmp, "package")
        self.ann = os.path.join(self.tmp, "annotations")
        os.makedirs(os.path.join(self.ann, "synthetic-1"))
        with open(os.path.join(self.ann, "synthetic-1", "functions.json"), "w") as fh:
            fh.write('[{"va": "0x00011000", "name": "entry", "source": "manual"}]')
        with open(os.path.join(self.ann, "synthetic-1", "target.json"), "w") as fh:
            fh.write('{"region": "NTSC-U", "version": "v1", "sha256_row": "TODO"}')

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def opts(self, **kw):
        base = dict(input=os.path.join(self.tmp, "disc.iso"), out=os.path.join(self.tmp, "work"), hashes=self.hashes,
                    lock=self.lock, cache=os.path.join(self.tmp, "cache"), accept_unknown=True, vulkan=False,
                    annotations_root=os.path.join(self.tmp, "annotations"), annotation_set="synthetic-1", switch_src=self.src,
                    env={"NGB_LOCAL": os.path.join(self.tmp, "local"), "NGB_TOOLKIT_PYTHON": sys.executable,
                         "NGB_SWITCH_TOOLCHAIN": "wrapper", "NGB_SWITCH_BUILD_WRAPPER": self.wrapper,
                         "FAKE_COUNT": self.count, "PATH": os.environ.get("PATH", "")})
        base.update(kw)
        return build.Options(**base)

    def run_install(self, compress=False, **kw):
        out = io.StringIO()
        with unittest.mock.patch.dict(os.environ, {"FAKE_COUNT": self.count}):
            code = install.run(self.opts(**kw), self.pdir, compress=compress, out=out, smoke_seconds=0)
        return code, out.getvalue()

    def test_install_end_to_end_then_reuses_the_build(self):
        code, text = self.run_install()
        self.assertEqual(code, 0, text)
        app = os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch")
        self.assertTrue(os.path.isfile(os.path.join(app, "ngb-switch.nro")))
        self.assertTrue(os.path.isfile(os.path.join(app, "game", "default.xbe")))
        self.assertTrue(os.path.isfile(os.path.join(app, "game", "media", "intro.txt")))
        self.assertTrue(os.path.isfile(os.path.join(self.pdir, "INSTALL.txt")))
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "work", "dist")))   # dist/ is not made by install
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            prov = json.load(fh)["provenance"]
        self.assertIn(tk.COMMIT, json.dumps(prov))
        self.assertNotIn("input_sha256", prov)   # the XBE hash stays out of the package
        self.assertIsNone(prov["splash_override"])   # default build: the original art
        code, text = self.run_install()
        self.assertEqual(code, 0, text)
        self.assertIn("switch-build: up to date, skipped", text)
        with open(self.count) as fh:
            self.assertEqual(fh.read().count("build"), 1)

    def test_install_records_the_splash_override_by_name_and_hash_only(self):
        import hashlib
        import shutil as _sh
        try:
            import PIL  # noqa: F401
        except ImportError:
            if not _sh.which("sips"):
                self.skipTest("neither Pillow nor sips")
        from tests.test_splash import make_png
        img = os.path.join(self.tmp, "private", "mine.png")
        os.makedirs(os.path.dirname(img))
        make_png(img, 640, 360, lambda x, y: (30, 60, 90))
        code, text = self.run_install(splash=img)
        self.assertEqual(code, 0, text)
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            raw = fh.read()
        rec = json.loads(raw)["provenance"]["splash_override"]
        self.assertEqual(rec["name"], "mine.png")
        self.assertEqual(rec["sha256"], hashlib.sha256(open(img, "rb").read()).hexdigest())
        self.assertNotIn(os.path.dirname(img), raw)   # the path stays out, only the basename

    @unittest.skipUnless(HAVE_ZSTD, "no zstd backend on this machine")
    def test_install_compresses_by_request(self):
        code, text = self.run_install(compress=True)
        self.assertEqual(code, 0, text)
        game = os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch", "game")
        self.assertFalse(zpack.is_container(os.path.join(game, "default.xbe")))
        self.assertTrue(zpack.is_container(os.path.join(game, "media", "intro.txt")))

    def test_dry_run_writes_nothing(self):
        code, text = self.run_install(dry_run=True)
        self.assertEqual(code, 0, text)
        self.assertIn("console package", text)
        self.assertNotIn("[11] package", text)
        self.assertFalse(os.path.exists(self.pdir))
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "work")))

    def test_package_dir_in_repo_refused_before_building(self):
        repo = os.path.join(self.tmp, "r")
        os.makedirs(os.path.join(repo, ".git"))
        self.pdir = os.path.join(repo, "pkg")
        code, text = self.run_install()
        self.assertEqual(code, build.EXIT_REFUSED, text)
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "work")))

    def test_cli_requires_a_package_dir(self):
        err = io.StringIO()
        with unittest.mock.patch.dict(os.environ, {}, clear=True), contextlib.redirect_stderr(err):
            code = cli.main(["install", "--input", os.path.join(self.tmp, "disc.iso")])
        self.assertEqual(code, build.EXIT_USAGE)
        self.assertIn("--package-dir", err.getvalue())

if __name__ == "__main__":
    unittest.main()
