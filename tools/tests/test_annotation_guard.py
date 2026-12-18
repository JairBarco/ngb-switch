"""PKG-6: no game NRO or console package without an annotation set, and the package smoke run's judgement.
Synthetic data only; the host harness itself is never built here (local only)."""
import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest
import unittest.mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import annotations, build, cli, install, smoke  # noqa: E402
from tests import test_build, test_install  # noqa: E402


def own_tests_only(cls):
    """Reuse a fixture class without re-running its inherited tests."""
    for base in cls.__mro__[1:]:
        for name in dir(base):
            if name.startswith("test") and name not in cls.__dict__:
                setattr(cls, name, None)
    return cls


def make_set(root, name="ntsc-u-1", files=("target.json", "functions.json")):
    d = os.path.join(root, name)
    os.makedirs(d, exist_ok=True)
    docs = {"target.json": '{"region": "NTSC-U", "version": "v1", "sha256_row": "TODO"}',
            "functions.json": '[{"va": "0x00011000", "source": "manual"}]'}
    for f in files:
        with open(os.path.join(d, f), "w") as fh:
            fh.write(docs[f])
    return d


class Describe(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-ag-")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_missing(self):
        for d in (None, os.path.join(self.tmp, "nope")):
            with self.assertRaises(annotations.AnnotationsRequired) as cm:
                annotations.describe(d)
            self.assertIn("NGB_ANNOTATIONS_ROOT", str(cm.exception))
            self.assertIn("FINAL_BUILD.md section 4", str(cm.exception))

    def test_empty(self):
        d = os.path.join(self.tmp, "ntsc-u-1")
        os.makedirs(d)
        with open(os.path.join(d, "README.md"), "w") as fh:
            fh.write("not an annotation file")
        with self.assertRaises(annotations.AnnotationsRequired) as cm:
            annotations.describe(d)
        self.assertIn("empty", str(cm.exception))

    def test_present_records_name_and_hash_not_contents(self):
        d = make_set(self.tmp)
        r = annotations.describe(d)
        self.assertEqual(r["name"], "ntsc-u-1")
        self.assertEqual(r["files"], ["functions.json", "target.json"])
        self.assertRegex(r["sha256"], "^[0-9a-f]{64}$")
        self.assertNotIn("0x00011000", json.dumps(r))
        with open(os.path.join(d, "functions.json"), "w") as fh:
            fh.write("[]")
        self.assertNotEqual(annotations.describe(d)["sha256"], r["sha256"])


@own_tests_only
class BuildGuard(test_build.Driver):
    def opts(self, **kw):
        kw.setdefault("allow_no_annotations", False)
        kw.setdefault("annotation_set", "ntsc-u-1")
        return super().opts(**kw)

    def test_refused_before_discover_without_a_set(self):
        code, text = self.run_build()
        self.assertEqual(code, build.EXIT_REFUSED, text)
        self.assertIn("NGB_ANNOTATIONS_ROOT", text)
        self.assertIn("FINAL_BUILD.md section 4", text)
        self.assertNotIn("discover:", text)

    def test_refused_for_an_empty_set(self):
        os.makedirs(os.path.join(self.ann, "ntsc-u-1"))
        code, text = self.run_build()
        self.assertEqual(code, build.EXIT_REFUSED, text)
        self.assertIn("empty", text)

    def test_until_lift_does_not_need_a_set(self):
        code, text = self.run_build(until="lift")
        self.assertEqual(code, build.EXIT_OK, text)

    def test_set_present_is_recorded_in_the_state(self):
        make_set(self.ann)
        code, text = self.run_build()
        self.assertNotEqual(code, build.EXIT_REFUSED, text)
        lint = self.state()["stages"]["lint-annotations"]["outputs"]
        self.assertEqual(lint["annotation_name"], "ntsc-u-1")
        self.assertRegex(lint["annotation_sha256"], "^[0-9a-f]{64}$")

    def test_escape_flag_lets_a_developer_build_go_on(self):
        code, text = self.run_build(allow_no_annotations=True)
        self.assertNotEqual(code, build.EXIT_REFUSED, text)
        self.assertIn("--allow-no-annotations", text)

    def test_switch_build_alone_refuses_too(self):
        self.run_build(allow_no_annotations=True)
        code, text = self.run_build(only="switch-build")
        self.assertEqual(code, build.EXIT_REFUSED, text)


@own_tests_only
class PackageGuard(test_install.Install):
    def test_package_provenance_has_set_and_lift(self):
        code, text = self.run_install()
        self.assertEqual(code, 0, text)
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            prov = json.load(fh)["provenance"]
        self.assertEqual(prov["annotation_set"]["name"], "synthetic-1")
        self.assertRegex(prov["annotation_set"]["sha256"], "^[0-9a-f]{64}$")
        self.assertRegex(prov["lift"]["sha256"], "^[0-9a-f]{64}$")
        st = build._load_state(os.path.join(self.tmp, "work", build.STATE_FILE))["stages"]
        self.assertEqual(st["switch-build"]["outputs"]["gen_sha256"], prov["lift"]["sha256"])
        self.assertEqual(st["switch-build"]["outputs"]["annotations"]["sha256"], prov["annotation_set"]["sha256"])

    def test_install_refuses_without_a_set_and_the_escape_does_not_help(self):
        for kw in ({"annotation_set": "missing-set"}, {"annotation_set": "missing-set", "allow_no_annotations": True}):
            code, text = self.run_install(**kw)
            self.assertNotEqual(code, 0, text)
            self.assertFalse(os.path.exists(os.path.join(self.pdir, "MANIFEST.json")), text)

    def test_package_from_an_old_state_without_a_set_is_refused(self):
        code, _ = self.run_install()
        self.assertEqual(code, 0)
        shutil.rmtree(self.pdir)
        p = os.path.join(self.tmp, "work", build.STATE_FILE)
        st = build._load_state(p)
        st["stages"]["lint-annotations"]["outputs"] = {"set": None}
        with open(p, "w") as fh:
            json.dump(st, fh)
        out = io.StringIO()
        code = install.write_package(os.path.join(self.tmp, "work"), self.pdir, False, say=lambda m: out.write(m + "\n"),
                                     cache=os.path.join(self.tmp, "cache"))
        self.assertEqual(code, build.EXIT_REFUSED)
        self.assertIn("NGB_ANNOTATIONS_ROOT", out.getvalue())
        self.assertFalse(os.path.exists(self.pdir))

    def test_annotation_set_changed_after_the_build_is_refused(self):
        code, _ = self.run_install()
        self.assertEqual(code, 0)
        shutil.rmtree(self.pdir)
        with open(os.path.join(self.ann, "synthetic-1", "functions.json"), "w") as fh:
            fh.write("[]")
        out = io.StringIO()
        code = install.write_package(os.path.join(self.tmp, "work"), self.pdir, False, say=lambda m: out.write(m + "\n"),
                                     cache=os.path.join(self.tmp, "cache"))
        self.assertEqual(code, build.EXIT_REFUSED, out.getvalue())

    def test_cli_has_no_escape_on_install_and_smoke_flags(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err), self.assertRaises(SystemExit):
            cli.main(["install", "--input", "x", "--allow-no-annotations"])


REPORT = ("stage=stopped end=time-limit first_unimplemented=- guest_space=1 bound_slots=1 kernel_calls=9 distinct_exports=3 "
          "threads=2/1 exited files_opened=%(files)d nv2a_kicks=5 mmio_faults=3 mmio_direct=0 usb_accesses=1 "
          "icall_misses=%(miss)d untranslated=0 debug_prints=0 guest_ms=%(ms)d\n"
          "nv2a: words=1 methods=2 kelvin=3 distinct=1 jumps=0 calls=0 returns=0 errors=0 stalls=0 sw_methods=0 "
          "ctx_switches=0 ref_writes=0 sem_releases=0 flips=%(flips)d vblanks=%(vblanks)d idle=0 get_eq_put=0 unmodelled=0\n"
          "exports reached: A B\n")


def report(**kw):
    d = dict(files=12, miss=0, ms=120000, flips=3600, vblanks=7200)
    d.update(kw)
    return REPORT % d


ON = "[boot] " + smoke.GAME_SPEED_ON   # ADR 0040: the line a lift with the game-speed names prints


class SmokeJudgement(unittest.TestCase):
    def test_parse(self):
        r = smoke.parse_report(report())
        self.assertEqual((r["end"], r["guest_ms"], r["flips"], r["vblanks"], r["files_opened"], r["icall_misses"]),
                         ("time-limit", 120000, 3600, 7200, 12, 0))

    def test_pass(self):
        res = smoke.evaluate(report(), ON, 0, 120)
        self.assertTrue(res.ok, res.problems)
        self.assertEqual((res.faults, res.flips, res.vblanks), (0, 3600, 7200))
        self.assertIn("faults=0", res.evidence())
        self.assertIn("guest_s=120.0", res.evidence())

    def test_sigbus_is_a_failure(self):
        res = smoke.evaluate("", "Bus error: 10", -10, 120)
        self.assertFalse(res.ok)
        self.assertGreaterEqual(res.faults, 1)

    def test_strict_icall_abort(self):
        res = smoke.evaluate(report(), "NGB_ICALL_STRICT: missed indirect call 0x00012345; aborting", -6, 120)
        self.assertFalse(res.ok)

    def test_icall_miss_counted(self):
        res = smoke.evaluate(report(miss=2), ON, 0, 120)
        self.assertFalse(res.ok)
        self.assertEqual(res.faults, 2)

    def test_thresholds(self):
        self.assertFalse(smoke.evaluate(report(ms=60000), ON, 0, 120).ok)                  # ended early
        self.assertFalse(smoke.evaluate(report(vblanks=3000), ON, 0, 120).ok)              # clock stalled
        self.assertFalse(smoke.evaluate(report(flips=1000), ON, 0, 120).ok)                 # not presenting
        self.assertFalse(smoke.evaluate(report(files=0), ON, 0, 120).ok)
        self.assertFalse(smoke.evaluate(report().replace("end=time-limit", "end=deadlock"), ON, 0, 120).ok)
        self.assertTrue(smoke.evaluate(report(vblanks=6500, flips=2400), ON, 0, 120).ok)    # at the limits
        self.assertTrue(smoke.evaluate(report(ms=60000, vblanks=3600, flips=1200), ON, 0, 60).ok)

    def test_console_stray_access_is_a_failure(self):
        line = report().replace("guest_ms=120000", "guest_ms=120000 console_alias=5 console_stray=3")
        res = smoke.evaluate(line, ON, 0, 120)
        self.assertFalse(res.ok)
        self.assertTrue(any("outside the window" in p for p in res.problems))
        self.assertTrue(smoke.evaluate(line.replace("console_stray=3", "console_stray=0"), ON, 0, 120).ok)

    def test_game_speed_off_is_a_failure(self):
        # ADR 0040: a lift without the annotation set's game-speed names would run in slow motion on the console.
        res = smoke.evaluate(report(), "", 0, 120)
        self.assertFalse(res.ok)
        self.assertEqual(res.game_speed, "off")
        self.assertTrue(any("game-speed controller" in p for p in res.problems))
        res = smoke.evaluate(report(), "[boot] " + smoke.GAME_SPEED_OFF + ", the annotation set does not name them", 0, 120)
        self.assertFalse(res.ok)
        self.assertTrue(any("says it is off" in p for p in res.problems))
        res = smoke.evaluate(report(), ON, 0, 120)
        self.assertTrue(res.ok and res.game_speed == "on" and res.to_json()["game_speed"] == "on")

    def test_no_report(self):
        res = smoke.evaluate("", ON, 0, 120)
        self.assertFalse(res.ok)


@own_tests_only
class SmokeRun(test_install.Install):
    """Provenance and the MANIFEST `smoke` record, with the harness build and run replaced."""

    def setUp(self):
        super().setUp()
        code, text = self.run_install()
        self.assertEqual(code, 0, text)
        self.work = os.path.join(self.tmp, "work")

    def run_smoke(self, stdout, rc=0, stderr=ON, env=None, memory="console"):
        built = []
        say = io.StringIO()

        def fake_build(gen, toolkit, out, env, log, memory="console"):
            built.append(gen)
            self.assertEqual(memory, want)
            self.assertEqual(out.endswith("-console"), memory == "console")
            return "/fake/ngb-host-boot"

        def fake_run(exe, app, seconds, env, scratch_dir=None, memory="console"):
            self.assertTrue(os.path.isfile(os.path.join(app, "game", "default.xbe")))
            self.assertEqual(memory, want)
            return stdout, stderr, rc
        want = memory
        code = smoke.run_smoke(self.pdir, self.work, 120, cache_dir=os.path.join(self.tmp, "cache"), env=env or {},
                               say=lambda m: say.write(m + "\n"), build_fn=fake_build, run_fn=fake_run)
        return code, say.getvalue(), built

    def test_console_memory_layout_is_the_default_and_host_is_opt_in(self):
        code, text, _ = self.run_smoke(report())
        self.assertEqual(code, 0, text)
        self.assertEqual(self.manifest()["smoke"]["memory"], "console")
        code, text, _ = self.run_smoke(report(), env={"NGB_SMOKE_MEMORY": "host"}, memory="host")
        self.assertEqual(code, 0, text)
        self.assertEqual(self.manifest()["smoke"]["memory"], "host")
        code, text, _ = self.run_smoke(report(), env={"NGB_SMOKE_MEMORY": "mac"})
        self.assertEqual(code, 2, text)

    def manifest(self):
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            return json.load(fh)

    def test_pass_is_recorded_and_harness_is_built_from_the_nro_lift(self):
        code, text, built = self.run_smoke(report())
        self.assertEqual(code, 0, text)
        self.assertEqual(built, [build.lift_dir(build._load_state(os.path.join(self.work, build.STATE_FILE))["stages"])])
        m = self.manifest()["smoke"]
        self.assertTrue(m["ok"])
        self.assertEqual(m["faults"], 0)
        self.assertIn("smoke PASS", text)
        self.assertEqual(self.manifest()["provenance"]["game_speed"], "on")   # ADR 0040, read by deliver-package
        code, text, _ = self.run_smoke(report(), stderr="")                    # a lift without the names
        self.assertEqual(code, 1, text)
        self.assertEqual(self.manifest()["provenance"]["game_speed"], "off")

    def snapshot(self):
        import hashlib
        snap = {}
        for d, _, files in os.walk(self.pdir):
            for f in files:
                p = os.path.join(d, f)
                if f == "MANIFEST.json":
                    continue            # gains the `smoke` record
                with open(p, "rb") as fh:
                    snap[os.path.relpath(p, self.pdir)] = hashlib.sha256(fh.read()).hexdigest()
        dirs = sorted(os.path.relpath(os.path.join(d, x), self.pdir) for d, ds, _f in os.walk(self.pdir) for x in ds)
        return snap, dirs

    def test_real_harness_root_is_isolated_and_package_is_untouched(self):
        import subprocess
        before = self.snapshot()
        seen = {}

        def fake_exec(cmd, **kw):
            root = cmd[cmd.index("--root") + 1]
            seen["root"] = root
            seen["console"] = "--console-memory" in cmd
            self.assertFalse(root.startswith(self.pdir))
            self.assertTrue(os.path.isfile(os.path.join(root, "game", "default.xbe")))
            for d in ("saves", "cache", "logs"):         # what the game does: writes saves, caches, logs
                with open(os.path.join(root, d, "x.bin"), "wb") as fh:
                    fh.write(b"w")
            os.makedirs(os.path.join(root, "saves", "UDATA", "5443000D"))
            return subprocess.CompletedProcess(cmd, 0, report(), "")
        scratch = os.path.join(self.tmp, "cache", "smoke-run")
        out, err, rc = smoke.run_harness("/fake/exe", os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch"),
                                         120, {}, run=fake_exec, scratch_dir=scratch)
        self.assertEqual(rc, 0)
        self.assertTrue(seen["console"])
        self.assertEqual(self.snapshot(), before)
        self.assertFalse(os.path.exists(seen["root"]))      # the throwaway root is deleted
        self.assertEqual(os.listdir(scratch), [])
        from ngbtool import pkgverify
        self.assertEqual(pkgverify.verify(self.pdir), [])

    def test_verify_fails_loudly_on_a_dirty_saves_folder(self):
        from ngbtool import pkgverify
        app = os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch")
        for d in ("saves", "cache", "logs"):
            with open(os.path.join(app, d, "stray.xbx"), "w") as fh:
                fh.write("x")
        text = "\n".join(pkgverify.verify(self.pdir))
        for d in ("saves", "cache", "logs"):
            self.assertIn("ngb-switch/%s is not empty" % d, text)

    def test_failure_is_recorded(self):
        code, text, _ = self.run_smoke("", rc=-10, stderr="Bus error")
        self.assertEqual(code, 1)
        self.assertFalse(self.manifest()["smoke"]["ok"])

    def test_lift_changed_after_packaging_cannot_run(self):
        gen = build.lift_dir(build._load_state(os.path.join(self.work, build.STATE_FILE))["stages"])
        with open(os.path.join(gen, "extra.c"), "w") as fh:
            fh.write("int x;\n")
        code, text, built = self.run_smoke(report())
        self.assertEqual(code, 2)
        self.assertIn("lift hash", text)
        self.assertEqual(built, [])

    def test_manifest_without_provenance_cannot_run(self):
        p = os.path.join(self.pdir, "MANIFEST.json")
        m = self.manifest()
        m["provenance"].pop("annotation_set")
        with open(p, "w") as fh:
            json.dump(m, fh)
        code, text, _ = self.run_smoke(report())
        self.assertEqual(code, 2)
        self.assertIn("annotation set", text)

    def test_install_runs_the_smoke_by_default(self):
        shutil.rmtree(self.pdir)
        seen = []
        real = smoke.run_smoke
        with unittest.mock.patch.object(smoke, "run_smoke", side_effect=lambda *a, **k: seen.append(a) or 0):
            out = io.StringIO()
            code = install.run(self.opts(), self.pdir, compress=False, out=out)
        self.assertEqual(code, 0, out.getvalue())
        self.assertEqual(len(seen), 1)
        self.assertEqual(seen[0][2], smoke.DEFAULT_SECONDS)
        with unittest.mock.patch.object(smoke, "run_smoke", return_value=1):
            code = install.run(self.opts(), self.pdir, compress=False, out=io.StringIO())
        self.assertEqual(code, build.EXIT_FAILED)
        del real


if __name__ == "__main__":
    unittest.main()
