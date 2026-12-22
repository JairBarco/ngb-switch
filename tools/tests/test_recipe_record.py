"""`ngb recipes record` (ngbtool.recipe_record): routes, merge and dedupe of the recorded lists, the NGBR format of the
output, package update, missing harness, and the `ngb install --record-recipes` wiring (off by default). Synthetic data
only: made-up request records and a fake harness run; the real harness never runs here."""
import contextlib
import io
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
import unittest.mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, install, package, paths, pkgverify, recipes as r, recipe_record as rr, smoke  # noqa: E402


def req(i):
    """A synthetic request record (only the format matters), at 2x so the 1x normalisation shows."""
    b = bytearray(struct.pack("<I", 1) + struct.pack("<I", i) + b"\0" * (r.REQ_BYTES - 8))
    struct.pack_into("<I", b, r.SAMPLES_AT, 2)
    return bytes(b)


def uses(rec):
    return struct.unpack("<I", rec[r.REQ_BYTES:])[0]


class Routes(unittest.TestCase):
    def test_route_ms_from_last_press_relative_and_repeat(self):
        self.assertEqual(rr.route_ms("# comment 999999\n100000 500 a\n"), 100500 + rr.ROUTE_TAIL_MS)
        self.assertEqual(rr.route_ms("90000 100 start\n+5000 200 a\n+1000 100 down # 777777\n"),
                         96100 + rr.ROUTE_TAIL_MS)
        self.assertEqual(rr.route_ms("repeat 1000 100 a 120000\n"), 120100 + rr.ROUTE_TAIL_MS)

    def test_route_ms_bounds(self):
        self.assertEqual(rr.route_ms("# no input\n"), rr.MIN_ROUTE_MS)
        self.assertEqual(rr.route_ms("5000000 100 a\n"), rr.MAX_ROUTE_MS)

    def test_find_routes(self):
        d = tempfile.mkdtemp(prefix="ngb routes ")
        self.addCleanup(shutil.rmtree, d)
        for n in ("b.txt", "a.txt", "notes.md"):
            open(os.path.join(d, n), "w").close()
        self.assertEqual([os.path.basename(p) for p in rr.find_routes(d)], ["a.txt", "b.txt"])
        self.assertEqual([os.path.basename(p) for p in rr.find_routes(d, ["b", "a.txt"])], ["b.txt", "a.txt"])
        with self.assertRaises(rr.RecordError):
            rr.find_routes(d, ["missing"])
        with self.assertRaises(rr.RecordError):
            rr.find_routes(os.path.join(d, "nope"))
        empty = os.path.join(d, "empty")
        os.mkdir(empty)
        with self.assertRaises(rr.RecordError):
            rr.find_routes(empty)


class Record(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb record ")
        self.addCleanup(shutil.rmtree, self.tmp)
        self.gen = os.path.join(self.tmp, "gen")
        self.game = os.path.join(self.tmp, "game_files")
        os.makedirs(self.gen)
        os.makedirs(self.game)
        with open(os.path.join(self.gen, "f.c"), "w") as fh:
            fh.write("int x;\n")
        with open(os.path.join(self.game, "default.xbe"), "wb") as fh:
            fh.write(b"XBEH")
        self.stages = {"extract": {"outputs": {"game_files": self.game}},
                       "apply-annotations": {"outputs": {"gen": self.gen}}}
        self.cache = os.path.join(self.tmp, "cache")
        self.routes = []
        for n in ("one", "two"):
            p = os.path.join(self.tmp, n + ".txt")
            with open(p, "w") as fh:
                fh.write("1000 100 start\n")
            self.routes.append(p)
        self.exe = os.path.join(self.tmp, "ngb-host-boot")
        with open(self.exe, "w") as fh:
            fh.write("#!/bin/sh\n")
        os.chmod(self.exe, 0o755)
        # each route records these (i, uses) into its pipelines folder
        self.per_route = {"one": [(1, 5), (2, 1)], "two": [(2, 3), (3, 0)]}
        self.calls = []

    def fake_build(self, gen, toolkit, out, env, log, memory="console"):
        self.calls.append(("build", gen, out, memory))
        return self.exe

    def fake_run(self, exe, game, script, work, preset, env, guest_ms=None):
        name = os.path.splitext(os.path.basename(script))[0]
        self.calls.append(("run", name, exe, game, preset, guest_ms))
        d = os.path.join(work, "pipelines", "vk-abc")
        os.makedirs(d)
        p = os.path.join(d, "recipes.bin")
        with open(p, "wb") as fh:
            fh.write(r.encode([req(i) + struct.pack("<I", u) for i, u in self.per_route[name]]))
        return rr.RouteRun(name=name, returncode=0, lists=[p], guest_ms=21000, end="time-limit")

    def record(self, out=None, **kw):
        kw.setdefault("build_fn", self.fake_build)
        kw.setdefault("run_fn", self.fake_run)
        kw.setdefault("min_free_gb", 0)
        return rr.record(out or os.path.join(self.tmp, "out", "shader-recipes.bin"), self.routes, self.stages,
                         self.cache, {}, say=lambda m: None, **kw)

    def test_merge_dedupe_and_format(self):
        res = self.record()
        recs = r.read(res.out)                 # NGBR header, crc, record framing: what the renderer reads
        self.assertEqual(r.check(res.out), 3)
        self.assertEqual([x[:r.REQ_BYTES] for x in recs], [r.at_1x(req(i)) for i in (1, 2, 3)])
        self.assertEqual([uses(x) for x in recs], [5, 4, 0])
        self.assertEqual((res.stats["files"], res.stats["records"], res.stats["unique"]), (2, 4, 3))
        runs = [c for c in self.calls if c[0] == "run"]
        self.assertEqual([c[1] for c in runs], ["one", "two"])
        self.assertTrue(all(c[3] == self.game and c[4] == rr.DEFAULT_PRESET for c in runs))
        self.assertEqual(self.calls[0][2], smoke.harness_dir(self.cache, smoke.tree_sha256(self.gen), "console"))
        self.assertEqual(os.listdir(os.path.join(self.cache, "recipes-run")), [])   # run folders removed

    def test_merge_with_lists_first_and_dedupe_against_them(self):
        extra = os.path.join(self.tmp, "console.bin")
        with open(extra, "wb") as fh:
            fh.write(r.encode([req(9) + struct.pack("<I", 7), req(1) + struct.pack("<I", 1)]))
        res = self.record(merge_with=[extra])
        recs = r.read(res.out)
        self.assertEqual([x[:r.REQ_BYTES] for x in recs], [r.at_1x(req(i)) for i in (9, 1, 2, 3)])
        self.assertEqual([uses(x) for x in recs], [7, 6, 4, 0])

    def test_bad_merge_list_refused_before_any_run(self):
        bad = os.path.join(self.tmp, "bad.bin")
        with open(bad, "wb") as fh:
            fh.write(b"not a list")
        with self.assertRaises(r.RecipeError):
            self.record(merge_with=[bad])
        self.assertEqual(self.calls, [])

    def test_missing_harness(self):
        def no_harness(*a, **k):
            raise smoke.SmokeError("tools/host-boot/build.sh is missing")
        with self.assertRaisesRegex(rr.RecordError, "no host harness"):
            self.record(build_fn=no_harness)
        with self.assertRaisesRegex(rr.RecordError, "not an executable"):
            self.record(harness=os.path.join(self.tmp, "nope"))
        self.assertFalse([c for c in self.calls if c[0] == "run"])

    def test_given_harness_skips_the_build(self):
        self.record(harness=self.exe, guest_ms=5000)
        self.assertFalse([c for c in self.calls if c[0] == "build"])
        self.assertTrue(all(c[2] == self.exe and c[5] == 5000 for c in self.calls))

    def test_no_lists_recorded(self):
        self.per_route = {"one": [], "two": []}

        def run_none(exe, game, script, work, preset, env, guest_ms=None):
            return rr.RouteRun(name="x", returncode=1)
        with self.assertRaisesRegex(rr.RecordError, "no route recorded"):
            self.record(run_fn=run_none)

    def test_no_lift_or_game(self):
        self.stages = {"extract": {"outputs": {"game_files": self.game}}}
        with self.assertRaisesRegex(rr.RecordError, "no lift"):
            self.record()
        self.stages = {"apply-annotations": {"outputs": {"gen": self.gen}}}
        with self.assertRaisesRegex(rr.RecordError, "game files"):
            self.record()

    def test_low_disk_refused(self):
        with self.assertRaisesRegex(rr.RecordError, "GB free"):
            self.record(min_free_gb=1e9)

    def test_output_inside_repo_refused(self):
        with self.assertRaises(r.RecipeError):
            self.record(out=os.path.join(paths.REPO_ROOT, "shader-recipes.bin"))

    def test_lift_hash_from_state_when_it_names_the_same_lift(self):
        self.stages["switch-build"] = {"outputs": {"gen": self.gen, "gen_sha256": "ab" * 32}}
        self.record()
        self.assertEqual(self.calls[0][2], smoke.harness_dir(self.cache, "ab" * 32, "console"))

    def test_lock_held_per_run_with_owner_file(self):
        lockdir = os.path.join(self.tmp, ".heavy.lock")
        seen, sleeps = [], []

        def run_locked(exe, game, script, work, preset, env, guest_ms=None):
            with open(os.path.join(lockdir, "owner")) as fh:
                seen.append(fh.read().split()[0])
            return self.fake_run(exe, game, script, work, preset, env, guest_ms)
        lock = rr.HeavyLock(lockdir, "ngb-recipes-record", sleep=sleeps.append, say=lambda m: None)
        self.record(run_fn=run_locked, lock=lock)
        self.assertEqual(seen, ["ngb-recipes-record", "ngb-recipes-record"])
        self.assertFalse(os.path.exists(lockdir))
        self.assertEqual(len(sleeps), 1)          # the 30 s gap before the second hold
        self.assertGreater(sleeps[0], 25)

    def test_reserved_lock_waits(self):
        lockdir = os.path.join(self.tmp, ".heavy.lock")
        res = os.path.join(self.tmp, ".lock-reserved")
        with open(res, "w") as fh:
            fh.write("other-agent\n")
        sleeps = []

        def sleep(s):
            sleeps.append(s)
            os.unlink(res)
        with rr.HeavyLock(lockdir, "me", sleep=sleep, say=lambda m: None):
            self.assertTrue(os.path.isdir(lockdir))
        self.assertEqual(sleeps, [30])


class PackageUpdate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb pkg ")
        self.addCleanup(shutil.rmtree, self.tmp)
        self.pkg = os.path.join(self.tmp, "pkg")
        app = os.path.join(self.pkg, *rr.APP_REL.split("/"))
        os.makedirs(os.path.join(app, "cache"))
        with open(os.path.join(app, "ngb-switch.nro"), "wb") as fh:
            fh.write(b"nro")
        files = ["%s/ngb-switch.nro" % rr.APP_REL]
        self.manifest = {"kind": package.CONSOLE_KIND, "file_list": package.file_entries(self.pkg, files),
                         "sd_files": 1, "sd_bytes": 3, "shader_recipes": 0}
        with open(os.path.join(self.pkg, "MANIFEST.json"), "w") as fh:
            json.dump(self.manifest, fh)

    def manifest_now(self):
        with open(os.path.join(self.pkg, "MANIFEST.json")) as fh:
            return json.load(fh)

    def test_adds_then_replaces_the_list_and_keeps_the_manifest_true(self):
        d1 = r.encode([req(1) + struct.pack("<I", 1)])
        dst = rr.update_package(self.pkg, d1, 1)
        m = self.manifest_now()
        self.assertEqual((m["shader_recipes"], m["sd_files"], m["sd_bytes"]), (1, 2, 3 + len(d1)))
        d2 = r.encode([req(1) + struct.pack("<I", 1), req(2) + struct.pack("<I", 1)])
        rr.update_package(self.pkg, d2, 2)
        m = self.manifest_now()
        self.assertEqual((m["shader_recipes"], m["sd_files"], m["sd_bytes"]), (2, 2, 3 + len(d2)))
        entry = [e for e in m["file_list"] if e["path"].endswith(r.SHIPPED_NAME)]
        self.assertEqual(entry, package.file_entries(self.pkg, [entry[0]["path"]]))
        self.assertEqual(r.check(dst), 2)

    def test_record_merges_the_shipped_list(self):
        shipped = r.encode([req(7) + struct.pack("<I", 2)])
        rr.update_package(self.pkg, shipped, 1)
        t = Record("test_merge_dedupe_and_format")
        t.setUp()
        self.addCleanup(t.doCleanups)
        res = t.record(package_dir=self.pkg)
        self.assertTrue(res.package_updated)
        app_list = os.path.join(self.pkg, *rr.APP_REL.split("/"), "cache", r.SHIPPED_NAME)
        self.assertEqual([x[:r.REQ_BYTES] for x in r.read(app_list)], [r.at_1x(req(i)) for i in (7, 1, 2, 3)])
        self.assertEqual(self.manifest_now()["shader_recipes"], 4)
        with open(app_list, "rb") as a, open(res.out, "rb") as b:
            self.assertEqual(a.read(), b.read())

    def test_not_a_package(self):
        with open(os.path.join(self.pkg, "MANIFEST.json"), "w") as fh:
            json.dump({"kind": "other"}, fh)
        with self.assertRaises(rr.RecordError):
            rr.update_package(self.pkg, b"", 0)


class Cli(unittest.TestCase):
    def test_install_default_unchanged(self):
        a = cli.build_parser().parse_args(["install", "--input", "x.iso", "--package-dir", "/tmp/p"])
        self.assertIsNone(a.record_recipes)
        with unittest.mock.patch.object(install, "run", return_value=0) as run:
            cli.cmd_install(a)
        self.assertIsNone(run.call_args.kwargs["record_routes"])

    def test_install_record_merges_with_given_lists(self):
        opts = unittest.mock.Mock(dry_run=False, env={}, out="/o", nro=None, offline=True, cache=None)
        with unittest.mock.patch.object(install.build, "run", return_value=0), \
                unittest.mock.patch.object(install.paths, "require_outside_repo"), \
                unittest.mock.patch.object(install, "record_recipes", return_value="/c/rec.bin") as rec, \
                unittest.mock.patch.object(install, "write_package", return_value=0) as wp:
            code = install.run(opts, "/p", True, out=io.StringIO(), smoke_seconds=0, recipes=["/a.bin"],
                               record_routes="/routes", record_args=None)
        self.assertEqual(code, 0)
        rec.assert_called_once()
        self.assertEqual(wp.call_args.kwargs["recipes"], ["/a.bin", "/c/rec.bin"])

    def test_install_record_failure_stops_before_packaging(self):
        opts = unittest.mock.Mock(dry_run=False, env={}, out="/o", nro=None, offline=True, cache=None)
        with unittest.mock.patch.object(install.build, "run", return_value=0), \
                unittest.mock.patch.object(install.paths, "require_outside_repo"), \
                unittest.mock.patch.object(install, "record_recipes", return_value=None), \
                unittest.mock.patch.object(install, "write_package") as wp:
            code = install.run(opts, "/p", True, out=io.StringIO(), smoke_seconds=0, record_routes="/routes")
        self.assertEqual(code, install.build.EXIT_FAILED)
        wp.assert_not_called()

    def test_record_cli_missing_routes_is_usage(self):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = cli.main(["recipes", "record", "--input", "x.iso", "--routes", "/nonexistent-routes",
                             "--out", os.path.join(tempfile.gettempdir(), "r.bin")])
        self.assertEqual(code, 2)
        self.assertIn("no routes folder", buf.getvalue())

    def test_record_cli_out_inside_repo_refused(self):
        d = tempfile.mkdtemp(prefix="ngb routes ")
        self.addCleanup(shutil.rmtree, d)
        open(os.path.join(d, "a.txt"), "w").close()
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = cli.main(["recipes", "record", "--input", "x.iso", "--routes", d,
                             "--out", os.path.join(paths.REPO_ROOT, "x.bin")])
        self.assertEqual(code, 5)

    def test_diff_subcommand(self):
        d = tempfile.mkdtemp(prefix="ngb diff ")
        self.addCleanup(shutil.rmtree, d)
        a, b = os.path.join(d, "a.bin"), os.path.join(d, "b.bin")
        with open(a, "wb") as fh:
            fh.write(r.encode([req(1), req(2)]))
        with open(b, "wb") as fh:
            fh.write(r.encode([req(2), req(3)]))
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(cli.main(["recipes", "diff", a, b]), 0)
        self.assertIn("common 1, only in base 1, only in other 1", buf.getvalue())


if __name__ == "__main__":
    unittest.main()
