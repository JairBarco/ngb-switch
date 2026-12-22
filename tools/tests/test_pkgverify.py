"""`ngb package --verify`, the INSTALL.txt / TEST-CHECKLIST.txt templates and the host loader dry run. Synthetic data
only: a made-up NRO, made-up game files, zlib frames for the format-only checks and real zstd (when present) for the
dry run, which needs make, a C++17 compiler and libzstd (CI sets NGB_REQUIRE_DRYRUN=1 so it cannot silently skip)."""
import contextlib
import io
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, package, paths, pkgverify, zpack  # noqa: E402
from tests.test_install import fake_nro  # noqa: E402
from tests.test_zpack import ZlibBackend  # noqa: E402

REQUIRE_DRYRUN = os.environ.get("NGB_REQUIRE_DRYRUN") == "1"
BIG = b"synthetic block of text for the loader " * 9000        # spans three 128 KiB blocks


class Base(unittest.TestCase):
    backend = ZlibBackend()

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-pkgv-")
        self.nro = fake_nro(os.path.join(self.tmp, "work", "build", "ngb-switch.nro"))
        self.game = os.path.join(self.tmp, "work", "game_files")
        os.makedirs(os.path.join(self.game, "Media", "Deep"))
        for rel, data in (("default.xbe", b"XBEH synthetic" * 50), ("Media/Stage.dat", BIG),
                          ("Media/Deep/b.txt", b"tiny"), ("Media/empty.bin", b"")):
            with open(os.path.join(self.game, rel), "wb") as fh:
                fh.write(data)
        self.pdir = os.path.join(self.tmp, "Test Package")
        self.cache = os.path.join(self.tmp, "cache")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def make(self, compress=True, backend=None, **kw):
        orig = zpack.find_backend
        zpack.find_backend = lambda which=None: backend or self.backend
        kw.setdefault("zpack_version", 1)  # these fixtures use a v1-only fake backend; v2 is in test_zpack_v2.py
        try:
            return package.assemble_console(self.pdir, self.nro, self.game, compress=compress, cache_dir=self.cache, **kw)
        finally:
            zpack.find_backend = orig

    def app(self, *rel):
        return os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch", *rel)

    def manifest(self):
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            return json.load(fh)


class Verify(Base):
    def _with_marker(self, kind):
        with open(self.nro, "ab") as fh:
            fh.write(b"\0NGB-RENDERER:" + kind.encode() + b"\0")

    def test_vulkan_package_on_the_cpu_renderer_is_refused(self):
        with self.assertRaises(package.PackageError) as cm:
            self.make(provenance={"vulkan": True, "renderer": "cpu"})
        self.assertIn("CPU reference renderer", str(cm.exception))
        with self.assertRaises(package.PackageError):
            self.make(provenance={"vulkan": True, "renderer": None})      # an rc3 style build

    def test_vulkan_package_needs_marker_and_spv_hash(self):
        with self.assertRaises(package.PackageError) as cm:
            self.make(provenance={"vulkan": True, "renderer": "vulkan", "spv_sha256": "ab" * 32})
        self.assertIn("marker", str(cm.exception))
        self._with_marker("vulkan")
        with self.assertRaises(package.PackageError) as cm:
            self.make(provenance={"vulkan": True, "renderer": "vulkan"})
        self.assertIn("spv_sha256", str(cm.exception))
        self.make(provenance={"vulkan": True, "renderer": "vulkan", "spv_sha256": "ab" * 32})
        m = self.manifest()
        self.assertEqual(m["reproducibility"]["renderer"], "vulkan")
        self.assertEqual(m["reproducibility"]["spv_sha256"], "ab" * 32)
        self.assertEqual(pkgverify.verify(self.pdir), [])

    def test_verify_flags_a_cpu_package_and_the_override_builds_it(self):
        old = os.environ.get("NGB_ALLOW_CPU_RENDERER")
        os.environ["NGB_ALLOW_CPU_RENDERER"] = "1"
        try:
            self.make(provenance={"vulkan": True, "renderer": "cpu"})
        finally:
            if old is None:
                del os.environ["NGB_ALLOW_CPU_RENDERER"]
            else:
                os.environ["NGB_ALLOW_CPU_RENDERER"] = old
        self.assertTrue(any("CPU reference renderer" in p for p in pkgverify.verify(self.pdir)))

    def test_smoke_fails_a_cpu_package_before_building_anything(self):
        from ngbtool import smoke
        old = os.environ.pop("NGB_ALLOW_CPU_RENDERER", None)
        os.environ["NGB_ALLOW_CPU_RENDERER"] = "1"
        try:
            self.make(provenance={"vulkan": True, "renderer": "cpu"})
        finally:
            del os.environ["NGB_ALLOW_CPU_RENDERER"]
            if old is not None:
                os.environ["NGB_ALLOW_CPU_RENDERER"] = old
        out = []
        rc = smoke.run_smoke(self.pdir, self.tmp, 1, env={}, say=out.append,
                             build_fn=lambda *a, **k: self.fail("harness built"))
        self.assertEqual(rc, 1)
        self.assertIn("smoke FAIL", out[0])

    def test_good_packages_pass(self):
        for compress in (True, False):
            self.make(compress=compress)
            self.assertEqual(pkgverify.verify(self.pdir), [])
        self.make(compress=True)
        self.assertEqual(pkgverify.verify(self.pdir), [])

    def test_shipped_recipe_list_goes_to_cache_and_verifies(self):
        from ngbtool import recipes
        lst = os.path.join(self.tmp, "list.bin")
        with open(lst, "wb") as fh:
            fh.write(recipes.encode([b"\1" + b"\0" * (recipes.REQ_BYTES - 1)]))
        rep = self.make(recipes=lst)
        self.assertEqual(rep.shader_recipes, 1)
        self.assertTrue(os.path.isfile(self.app("cache", recipes.SHIPPED_NAME)))
        self.assertEqual(self.manifest()["shader_recipes"], 1)
        self.assertEqual(pkgverify.verify(self.pdir), [])
        with open(self.app("cache", recipes.SHIPPED_NAME), "r+b") as fh:   # damaged after packaging
            fh.seek(40)
            fh.write(b"\xff")
        self.assertTrue(any("shader recipe list" in p or "hash" in p for p in pkgverify.verify(self.pdir)))
        with open(lst, "wb") as fh:
            fh.write(b"junk")
        with self.assertRaises(package.PackageError):
            self.make(recipes=lst)

    def test_merged_recipe_lists_and_pipeline_seed(self):
        # rc10.1: the Mac list and a console's recipes.bin merge at 1x (a 2x duplicate of a Mac recipe counts once), and a
        # console's pipelines.bin ships as cache/pipeline-seed.bin, verified by its NGBP header.
        from ngbtool import recipes
        base = b"\1" + b"\0" * (recipes.REQ_BYTES - 1)
        at2x = base[:recipes.SAMPLES_AT] + struct.pack("<I", 2) + base[recipes.SAMPLES_AT + 4:]
        other = b"\2" + b"\0" * (recipes.REQ_BYTES - 1)
        mac, con = os.path.join(self.tmp, "mac.bin"), os.path.join(self.tmp, "console.bin")
        with open(mac, "wb") as fh:
            fh.write(recipes.encode([base]))
        with open(con, "wb") as fh:
            fh.write(recipes.encode([at2x, other]))
        payload = struct.pack("<QQI", 1, 2, 8) + b"blobdata"
        seed = os.path.join(self.tmp, "pipelines.bin")
        with open(seed, "wb") as fh:
            fh.write(b"NGB" + b"P" + struct.pack("<HHQIIQ", 1, 0, len(payload), 1, zlib.crc32(payload) & 0xFFFFFFFF, 0) + payload)
        rep = self.make(recipes=[mac, con], pipeline_seed=seed)
        self.assertEqual(rep.shader_recipes, 2)
        self.assertEqual(rep.pipeline_seed, os.path.getsize(seed))
        self.assertEqual(self.manifest()["pipeline_seed"], os.path.getsize(seed))
        self.assertTrue(os.path.isfile(self.app("cache", recipes.SEED_NAME)))
        self.assertEqual(pkgverify.verify(self.pdir), [])
        with open(self.app("cache", recipes.SEED_NAME), "r+b") as fh:   # damaged after packaging
            fh.seek(40)
            fh.write(b"\xff")
        self.assertTrue(any("pipeline cache seed" in p or "hash" in p for p in pkgverify.verify(self.pdir)))
        with open(seed, "wb") as fh:
            fh.write(b"NGBR" + b"\0" * 40)   # a recipe list is not a seed
        with self.assertRaises(package.PackageError):
            self.make(recipes=[mac], pipeline_seed=seed)

    def test_manifest_lists_every_file_with_hashes_only(self):
        self.make()
        m = self.manifest()
        self.assertEqual(m["manifest_version"], 2)
        paths_ = [e["path"] for e in m["file_list"]]
        self.assertNotIn("ngb-switch.nro", paths_)
        self.assertIn("switch-sd/switch/ngb-switch/ngb-switch.nro", paths_)
        self.assertFalse(os.path.exists(os.path.join(self.pdir, "ngb-switch.nro")))
        self.assertIn("TEST-CHECKLIST.txt", paths_)
        self.assertIn("switch-sd/switch/ngb-switch/game/Media/Stage.dat", paths_)
        by = {e["path"]: e for e in m["file_list"]}
        st = by["switch-sd/switch/ngb-switch/game/Media/Stage.dat"]
        self.assertEqual(st["original_size"], len(BIG))
        self.assertEqual(set(st), {"path", "size", "sha256", "original_size", "original_sha256"})
        self.assertNotIn("original_size", by["switch-sd/switch/ngb-switch/game/default.xbe"])
        for k in ("nro_sha256", "repo_commit", "toolkit_commit", "toolchain", "toolchain_image", "toolchain_image_id"):
            self.assertIn(k, m["reproducibility"])
        self.assertNotIn(BIG[:40].decode(), json.dumps(m))

    def test_reproducibility_provenance_recorded(self):
        self.make(provenance={"toolkit_commit": "c0ffee", "toolchain": "docker", "toolchain_image": "img:1",
                              "toolchain_image_id": "sha256:" + "ab" * 32})
        r = self.manifest()["reproducibility"]
        self.assertEqual((r["toolkit_commit"], r["toolchain_image"]), ("c0ffee", "img:1"))
        self.assertTrue(r["toolchain_image_id"].startswith("sha256:"))

    def expect(self, needle, **kw):
        problems = pkgverify.verify(self.pdir, **kw)
        self.assertTrue(any(needle in p for p in problems), "%r not in %r" % (needle, problems))
        return problems

    def test_missing_dirs_and_files(self):
        self.make()
        os.rmdir(self.app("logs"))
        os.remove(self.app("settings.toml"))
        self.expect("missing directory switch-sd/switch/ngb-switch/logs")
        self.expect("missing file switch-sd/switch/ngb-switch/settings.toml")
        self.expect("missing: switch-sd/switch/ngb-switch/settings.toml")

    def test_tampered_file(self):
        self.make()
        with open(self.app("game", "Media", "Deep", "b.txt"), "r+b") as fh:
            fh.write(b"X")
        p = self.expect("sha256 differs: switch-sd/switch/ngb-switch/game/Media/Deep/b.txt")
        self.assertTrue(all("b.txt" in x for x in p), p)
        with open(self.app("game", "Media", "Deep", "b.txt"), "ab") as fh:
            fh.write(b"more")
        self.expect("size differs")

    def test_extra_file_and_nro_mismatch(self):
        self.make()
        with open(self.app("extra.bin"), "wb") as fh:
            fh.write(b"x")
        self.expect("not in the manifest: switch-sd/switch/ngb-switch/extra.bin")
        with open(self.app("ngb-switch.nro"), "ab") as fh:
            fh.write(b"!")
        self.expect("does not match nro_sha256")
        with open(os.path.join(self.pdir, "ngb-switch.nro"), "wb") as fh:
            fh.write(b"stale")
        self.expect("stale top-level ngb-switch.nro")

    def test_settings_not_default(self):
        self.make()
        with open(self.app("settings.toml"), "a") as fh:
            fh.write("\n# edited\n")
        self.expect("settings.toml is not the default")

    def test_zpack_checks(self):
        self.make()
        fp = self.app("game", "Media", "Stage.dat")
        with open(fp, "r+b") as fh:                     # break the header checksum
            fh.seek(10)
            fh.write(b"\xff")
        self.expect("zpack switch-sd/switch/ngb-switch/game/Media/Stage.dat")

    def test_zpack_size_vs_manifest(self):
        self.make()
        m = self.manifest()
        for e in m["file_list"]:
            if e["path"].endswith("Stage.dat"):
                e["original_size"] += 1
        with open(os.path.join(self.pdir, "MANIFEST.json"), "w") as fh:
            json.dump(m, fh)
        self.expect("decodes to %d bytes, the manifest says %d" % (len(BIG), len(BIG) + 1))

    def test_default_xbe_must_be_raw_and_nro_needs_marker(self):
        self.make()
        m = self.manifest()
        fake_nro(self.nro, zpack_reader=False)
        shutil.copyfile(self.nro, self.app("ngb-switch.nro"))
        m["nro_sha256"] = package._sha256(self.nro)
        m["nro_bytes"] = os.path.getsize(self.nro)
        for e in m["file_list"]:
            if e["path"].endswith("ngb-switch.nro"):
                e["sha256"], e["size"] = m["nro_sha256"], m["nro_bytes"]
        with open(os.path.join(self.pdir, "MANIFEST.json"), "w") as fh:
            json.dump(m, fh)
        self.expect("no NGB-ZPACK-READER v1 marker")

    def test_deep_decodes_every_block(self):
        self.make()
        orig = zpack.find_backend
        zpack.find_backend = lambda which=None: self.backend
        try:
            self.assertEqual(pkgverify.verify(self.pdir, deep=True), [])
            # flip a byte inside the stored data of the big file: the header still validates, the deep check does not
            fp = self.app("game", "Media", "Stage.dat")
            with open(fp, "r+b") as fh:
                fh.seek(os.path.getsize(fp) - 5)
                b = fh.read(1)
                fh.seek(os.path.getsize(fp) - 5)
                fh.write(bytes([b[0] ^ 0xFF]))
            self.assertEqual([p for p in pkgverify.verify(self.pdir) if "zpack" in p], [])
            self.expect("zpack switch-sd/switch/ngb-switch/game/Media/Stage.dat", deep=True)
        finally:
            zpack.find_backend = orig

    def test_cli_exit_codes(self):
        self.make()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["package", "--verify", "--package-dir", self.pdir]), 0)
        self.assertIn("package OK", out.getvalue())
        os.remove(self.app("settings.toml"))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["package", "--verify", "--package-dir", self.pdir]), 1)
        self.assertIn("problem(s)", out.getvalue())
        self.assertIn("settings.toml", out.getvalue())
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertNotEqual(cli.main(["package", "--verify"]), 0)
            self.assertNotEqual(cli.main(["package", "--deep"]), 0)

    def test_not_a_package(self):
        os.makedirs(self.pdir)
        self.assertTrue(pkgverify.verify(self.pdir)[0].startswith("MANIFEST.json missing"))


class Texts(Base):
    def test_texts_come_from_templates_and_are_filled(self):
        self.make()
        with open(os.path.join(self.pdir, "TEST-CHECKLIST.txt"), newline="") as fh:
            chk = fh.read()
        with open(os.path.join(self.pdir, "INSTALL.txt"), newline="") as fh:
            ins = fh.read()
        m = self.manifest()
        for t in (chk, ins):
            self.assertIn(m["nro_sha256"], t)
            self.assertIn(str(m["nro_bytes"]), t)
            self.assertNotRegex(t, r"@[A-Z_]+@")
        for needle in ("First start", "Clocks", "Shaders", "Sound", "Flicker", "Stops", "OC_CLOCKS", "OC_RATES", "OC_SOC",
                       "PREWARM", "APU_VOICES", "out-of-memory", "boot-ui.log", "diag-NNN.txt", "logs/", "Overclock",
                       "NEVER send saves/", "First-time setup finished", "start Ninja Gaiden Black again", "rsync -rtv",
                       "application mode", "Minus+R", "A/B recipes", "First-time setup complete",
                       "NGB_APU_VP=guest", "NGB_DYN_RES=0", "NGB_OC_PROBE=1"):
            self.assertIn(needle, chk)
        # every ngb-env.txt key the build reads is in the A/B recipes section, with the diag lines to read
        recipes = chk[chk.index("A/B recipes (one ngb-env.txt key per run)"):]
        for key in ("NGB_PREWARM_PHASE=0", "NGB_PREWARM_GUEST_CORE=0", "NGB_PUSHER=sync", "NGB_PGRAPH_GPU_VP=0", "NGB_PGRAPH_BC=0", "NGB_PGRAPH_SYNC_UBER=1",
                    "NGB_PACE_PHASE_LOCK=1", "NGB_PACE_GRACE_MS=4", "grace_hits_s", "NGB_APU_PACE=guest", "NGB_APU_PACE=wall", "NGB_APU_BINS=front", "NGB_APU_LISTS=2d",
                    "NGB_APU_LISTS=no3d", "NGB_APU_LISTS=nomp", "NGB_APU_SCALAR=1", "NGB_APU_VP=guest", "NGB_APU_REVERB=1", "NGB_APU_SRC=linear", "NGB_GAME_SPEED_BACKOFF=0", "GAME_SPEED_BACKOFF",
                    "APU_VOICES", "skipped_draws", "HITCH"):
            self.assertIn(key, recipes)
        for needle in ("rsync -rtv", "Finder", "hold R", "application mode", "Minus + R", "layout_preset", "xbox",
                       "classic", "Graphics presets", "saves/", "logs/", "boot-ui.log", "package --verify",
                       "TEST-CHECKLIST.txt", "NEVER send", "First-time setup finished", "Ninja Gaiden Black again",
                       "unzip", "Hold Y", "Overclock is Off by default", "skip_intro", "boot-stage.txt", "boot.log",
                       "diag-NNN.txt", "game/"):
            self.assertIn(needle, ins.replace("Hold R", "hold R"))

    def test_overclock_line_follows_the_settings_source(self):
        # this build has the opt-in overclock setting (src/settings); an empty settings dir does not, and one that mentions it does
        self.assertTrue(package.overclock_in_build())
        empty = os.path.join(self.tmp, "settings-empty")
        os.makedirs(empty)
        self.assertFalse(package.overclock_in_build(empty))
        d = os.path.join(self.tmp, "settings")
        os.makedirs(d)
        with open(os.path.join(d, "x.toml"), "w") as fh:
            fh.write("overclock = false\n")
        self.assertTrue(package.overclock_in_build(d))
        a = package.render_texts("t", 1, "ab", True, False)["TEST-CHECKLIST.txt"]
        b = package.render_texts("t", 1, "ab", True, True)["TEST-CHECKLIST.txt"]
        self.assertIn("not in this build", a)
        self.assertIn("Off by default", b)
        self.assertIn("test Mild then Boosted; confirm restore after exit", b)

    def test_licence_files_ship_and_are_required(self):
        self.make()
        for name in package.LEGAL_FILES:
            self.assertTrue(os.path.isfile(self.app(package.LEGAL_DIR, name)))
        with open(self.app(package.LEGAL_DIR, "NOTICES.txt"), encoding="utf-8") as fh:
            txt = fh.read()
        for needle in ("libnx", "NXVK", "zstd", "hacBrewPack", "GPL"):
            self.assertIn(needle, txt)
        os.remove(self.app(package.LEGAL_DIR, "NOTICES.txt"))
        self.assertTrue(any("licence file" in p for p in pkgverify.verify(self.pdir)))

    def test_required_layout_matches_the_runtime_source(self):
        """The directories verify demands are the ones the NRO resolves (path_map.cpp, boot main, main.cpp)."""
        with open(os.path.join(paths.REPO_ROOT, "src", "platform", "path_map.cpp"), encoding="utf-8") as fh:
            pm = fh.read()
        self.assertIn('prefix = "game"', pm)
        self.assertIn('prefix = "saves"', pm)
        self.assertIn('"cache/Z"', pm)
        with open(os.path.join(paths.REPO_ROOT, "src", "platform", "path_map.hpp"), encoding="utf-8") as fh:
            self.assertIn('"sdmc:/switch/ngb-switch"', fh.read())
        with open(os.path.join(paths.REPO_ROOT, "src", "switch", "main.cpp"), encoding="utf-8") as fh:
            mc = fh.read()
        self.assertIn("sdmc:/switch/ngb-switch/settings.toml", mc)
        self.assertIn("sdmc:/switch/ngb-switch/logs", mc)
        self.assertEqual(package.REQUIRED_DIRS, ("game", "saves", "cache", "logs"))
        self.assertEqual(package.APP_DIR, ("switch", "ngb-switch"))


def _toolchain_ok():
    import shutil as sh
    return bool(sh.which("make") and (sh.which("c++") or sh.which("g++") or sh.which("clang++"))
                and zpack.find_backend() is not None
                and any(os.path.exists(d + "/include/zstd.h") for d in ("/opt/homebrew", "/usr/local", "/usr")))


@unittest.skipUnless(_toolchain_ok() or REQUIRE_DRYRUN, "needs make, a C++ compiler, libzstd and a zstd encoder")
class DryRun(Base):
    backend = None

    def setUp(self):
        super().setUp()
        self.backend = zpack.find_backend()
        self.assertIsNotNone(self.backend)

    def build_dir(self):
        return os.path.join(self.tmp, "cache")

    def test_dry_run_reads_the_layout_through_the_loader(self):
        for compress in (True, False):
            self.make(compress=compress, backend=self.backend)
            out = []
            problems = pkgverify.dry_run(self.pdir, self.build_dir(), say=out.append)
            self.assertEqual(problems, [], problems)
            self.assertTrue(any("files opened and read" in x for x in out))

    def test_dry_run_fails_on_a_corrupt_block(self):
        self.make(backend=self.backend)
        fp = self.app("game", "Media", "Stage.dat")
        with open(fp, "r+b") as fh:
            fh.seek(os.path.getsize(fp) - 5)
            b = fh.read(1)
            fh.seek(os.path.getsize(fp) - 5)
            fh.write(bytes([b[0] ^ 0xFF]))
        problems = pkgverify.dry_run(self.pdir, self.build_dir())
        self.assertTrue(any("Stage.dat" in p and "dry run" in p for p in problems), problems)

    def test_cli_verify_dry_run(self):
        self.make(backend=self.backend)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = cli.main(["package", "--verify", "--dry-run", "--package-dir", self.pdir, "--cache", self.build_dir()])
        self.assertEqual(code, 0, out.getvalue())
        self.assertIn("package OK", out.getvalue())


class ImageId(unittest.TestCase):
    def test_image_id_from_docker_inspect(self):
        from types import SimpleNamespace as NS
        from ngbtool import switchbuild
        tc = switchbuild.Toolchain("docker", "x", ["docker", "run"], {})
        calls = []

        def run(cmd, **kw):
            calls.append(cmd)
            return NS(returncode=0, stdout="sha256:" + "cd" * 32 + "\n")

        self.assertEqual(switchbuild._image_id(tc, "img:1", {}, run), "sha256:" + "cd" * 32)
        self.assertEqual(calls[0], ["docker", "image", "inspect", "--format", "{{.Id}}", "img:1"])
        self.assertIsNone(switchbuild._image_id(tc, "img:1", {}, lambda *a, **k: NS(returncode=1, stdout="")))
        self.assertIsNone(switchbuild._image_id(switchbuild.Toolchain("native", "x", [], {}), None, {}, run))


class Pick(unittest.TestCase):
    def test_sample_has_xbe_smallest_largest(self):
        files = [{"path": pkgverify.GAME + "/default.xbe", "size": 5}] + \
                [{"path": pkgverify.GAME + "/f%02d.bin" % i, "size": 10 + i, "original_size": 100 + i} for i in range(40)]
        s = [e["path"].rsplit("/", 1)[1] for e in pkgverify.pick_sample(files, 8)]
        self.assertEqual(s[0], "default.xbe")
        self.assertIn("f00.bin", s)
        self.assertIn("f39.bin", s)
        self.assertLessEqual(len(s), 8)


if __name__ == "__main__":
    unittest.main()
