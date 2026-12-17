import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, cli, paths  # noqa: E402
from tests import synthetic_toolkit as tk, synthetic_xbe as sxbe, synthetic_xiso as sx  # noqa: E402
from tests.test_package import fake_nro  # noqa: E402

HEADER = ("| Region | Title ID | Version | Disc | File | Size (bytes) | SHA-256 | Sections SHA-256 | Source | Notes |\n"
          "|---|---|---|---|---|---|---|---|---|---|\n")
EMPTY_ROW = "| NTSC-U | TODO | v1 | 1 | default.xbe | TODO | TODO | TODO | - | - |\n"


class Driver(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-build-")
        self.xbe = sxbe.build()
        self.iso = os.path.join(self.tmp, "mydisc.iso")
        with open(self.iso, "wb") as fh:
            fh.write(sx.build(sx.sample_tree(self.xbe)))
        self.hashes = os.path.join(self.tmp, "hashes.md")
        with open(self.hashes, "w") as fh:
            fh.write(HEADER + EMPTY_ROW)
        archive = os.path.join(self.tmp, tk.archive_name())
        sha = tk.build_tarball(archive, extra=tk.fake_toolkit_members())
        self.lock = tk.write_lock(os.path.join(self.tmp, "recompiler.lock"), tk.lock_doc(archive, sha))
        self.out = os.path.join(self.tmp, "work")
        self.ann = os.path.join(self.tmp, "annotations")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def opts(self, **kw):
        base = dict(input=self.iso, out=self.out, hashes=self.hashes, lock=self.lock,
                    cache=os.path.join(self.tmp, "cache"), annotations_root=self.ann, allow_no_annotations=True, accept_unknown=True,
                    env={"NGB_LOCAL": os.path.join(self.tmp, "local"),
                         "NGB_TOOLKIT_PYTHON": sys.executable, "NGB_SWITCH_TOOLCHAIN": "wrapper", "PATH": os.environ.get("PATH", "")})
        base.update(kw)
        return build.Options(**base)

    def run_build(self, **kw):
        out = io.StringIO()
        code = build.run(self.opts(**kw), out=out)
        return code, out.getvalue()

    def state(self):
        with open(os.path.join(self.out, build.STATE_FILE)) as fh:
            return json.load(fh)

    def test_runs_real_stages_then_stops_at_switch_build(self):
        code, text = self.run_build()
        self.assertEqual(code, build.EXIT_TOOLCHAIN, text)
        st = self.state()["stages"]
        for s in ("doctor", "verify", "extract", "fetch-recompiler", "lint-annotations", "parse", "discover", "lift"):
            self.assertEqual(st[s]["status"], "done", s)
        self.assertEqual(st["apply-annotations"]["status"], "done")
        self.assertEqual(st["switch-build"]["status"], "no-toolchain")
        self.assertIn("NGB_SWITCH_BUILD_WRAPPER", st["switch-build"]["message"])
        self.assertNotIn("package", st)
        self.assertTrue(os.path.isfile(os.path.join(self.out, "game_files", "default.xbe")))
        self.assertTrue(os.path.isfile(os.path.join(self.out, "analysis", "xbe_summary.json")))
        with open(os.path.join(self.out, "SOURCE.txt")) as fh:
            self.assertIn(tk.COMMIT, fh.read())
        self.assertTrue(st["verify"]["outputs"]["accepted_unknown"])
        logs = sorted(os.listdir(os.path.join(self.out, "logs")))
        self.assertEqual(len([f for f in logs if f.startswith("build-")]), 1, logs)
        self.assertIn("discover-toolkit.log", logs)
        self.assertFalse(os.path.exists(os.path.join(self.out, build.LOCK_FILE)))

    def test_resume_skips_done_stages(self):
        self.run_build()
        code, text = self.run_build()
        self.assertEqual(code, build.EXIT_TOOLCHAIN)
        for s in ("verify", "extract", "fetch-recompiler", "parse"):
            self.assertIn("%s: up to date, skipped" % s, text)
        # --from re-runs from that stage on
        code, text = self.run_build(from_stage="parse")
        self.assertIn("extract: up to date, skipped", text)
        self.assertNotIn("parse: up to date", text)

    def test_changed_input_invalidates_later_stages(self):
        self.run_build()
        with open(self.iso, "wb") as fh:
            fh.write(sx.build(sx.sample_tree(sxbe.build(version=2))))
        os.utime(self.iso, (1, 1))
        code, text = self.run_build()
        self.assertNotIn("verify: up to date", text)
        self.assertNotIn("extract: up to date", text)
        self.assertNotIn("parse: up to date", text)

    def test_unknown_input_refused_without_flag(self):
        code, text = self.run_build(accept_unknown=False)
        self.assertEqual(code, build.EXIT_REFUSED)
        self.assertIn("--accept-unknown", text)
        self.assertEqual(self.state()["stages"]["verify"]["status"], "refused")
        self.assertNotIn("extract", self.state()["stages"])

    def test_not_an_xbox_input_fails(self):
        junk = os.path.join(self.tmp, "junk.iso")
        with open(junk, "wb") as fh:
            fh.write(b"\0" * 4096)
        code, text = self.run_build(input=junk)
        self.assertEqual(code, build.EXIT_FAILED)
        self.assertIn("neither an Xbox executable nor an Xbox disc image", text)

    def test_folder_input_is_used_in_place(self):
        folder = os.path.join(self.tmp, "extracted")
        os.mkdir(folder)
        with open(os.path.join(folder, "default.xbe"), "wb") as fh:
            fh.write(self.xbe)
        code, text = self.run_build(input=folder)
        self.assertEqual(code, build.EXIT_TOOLCHAIN)
        self.assertEqual(self.state()["stages"]["extract"]["outputs"]["game_files"], folder)
        self.assertFalse(os.path.exists(os.path.join(self.out, "game_files")))

    def test_dry_run_writes_nothing(self):
        code, text = self.run_build(dry_run=True)
        self.assertEqual(code, 0)
        self.assertFalse(os.path.exists(self.out))
        for s in build.STAGE_NAMES:
            self.assertIn(s, text)
        self.assertIn("would run", text)
        self.run_build()
        code, text = self.run_build(dry_run=True)
        self.assertIn("done earlier", text)

    def test_out_inside_repo_refused(self):
        for bad in (paths.REPO_ROOT, os.path.join(paths.REPO_ROOT, "build-out")):
            code, text = self.run_build(out=bad)
            self.assertEqual(code, build.EXIT_REFUSED)
            self.assertIn("inside the ngb-switch repository", text)
        self.assertFalse(os.path.exists(os.path.join(paths.REPO_ROOT, "build-out")))
        code, text = self.run_build(out=os.path.join(paths.REPO_ROOT, "x"), dry_run=True)
        self.assertEqual(code, build.EXIT_REFUSED)
        other = os.path.join(self.tmp, "repo")
        os.makedirs(os.path.join(other, ".git"))
        code, text = self.run_build(out=os.path.join(other, "out"))
        self.assertEqual(code, build.EXIT_REFUSED)
        self.assertIn("git work tree", text)

    def test_until_and_unknown_stage(self):
        code, text = self.run_build(until="extract")
        self.assertEqual(code, 0)
        self.assertIn("all 3 stage(s) done", text)
        code, text = self.run_build(until="nope")
        self.assertEqual(code, build.EXIT_REFUSED)

    def test_only_package(self):
        self.run_build()
        nro = fake_nro(os.path.join(self.tmp, "dev", "ngb-switch.nro"))
        code, text = self.run_build(only="package", nro=nro)
        self.assertEqual(code, 0, text)
        app = os.path.join(self.out, "dist", "sd", "switch", "ngb-switch")
        self.assertTrue(os.path.isfile(os.path.join(app, "game", "media", "intro.txt")))
        with open(os.path.join(self.out, "dist", "MANIFEST.json")) as fh:
            self.assertIn(tk.COMMIT, json.dumps(json.load(fh)["provenance"]))

    def test_offline_without_cache_fails_clearly(self):
        code, text = self.run_build(offline=True)
        self.assertEqual(code, build.EXIT_FAILED)
        self.assertIn("offline mode", text)
        self.assertEqual(self.state()["stages"]["fetch-recompiler"]["status"], "failed")
        # resuming online picks up at the failed stage
        code, text = self.run_build()
        self.assertIn("extract: up to date, skipped", text)
        self.assertEqual(code, build.EXIT_TOOLCHAIN)

    def test_annotation_set_is_linted(self):
        tid_row = "| NTSC-U | 4E470001 | 1 | 1 | default.xbe | TODO | TODO | TODO | - | - |\n"
        with open(self.hashes, "w") as fh:
            fh.write(HEADER + tid_row)
        os.makedirs(os.path.join(self.ann, "ntsc-u-1"))
        with open(os.path.join(self.ann, "ntsc-u-1", "functions.json"), "w") as fh:
            json.dump([{"va": "nope", "source": "manual"}], fh)
        code, text = self.run_build()
        self.assertEqual(code, build.EXIT_FAILED)
        self.assertIn("annotation set", text)

    def test_stale_lock_is_cleared_and_live_lock_refuses(self):
        os.makedirs(self.out)
        with open(os.path.join(self.out, build.LOCK_FILE), "w") as fh:
            fh.write("999999")      # no such process
        code, _ = self.run_build(until="verify")
        self.assertEqual(code, 0)
        with open(os.path.join(self.out, build.LOCK_FILE), "w") as fh:
            fh.write(str(os.getpid()))
        code, text = self.run_build(until="verify")
        self.assertEqual(code, build.EXIT_REFUSED)
        self.assertIn("another `ngb build`", text)
        os.remove(os.path.join(self.out, build.LOCK_FILE))

    def test_empty_or_zero_pid_lock_is_stale(self):
        # A lock file with no pid (crash between create and write) used to read as pid 0; os.kill(0, 0) signals
        # the caller's own process group and succeeds, so every later build was refused.
        os.makedirs(self.out)
        for content in ("", "0", "-1"):
            with open(os.path.join(self.out, build.LOCK_FILE), "w") as fh:
                fh.write(content)
            code, text = self.run_build(until="verify")
            self.assertEqual(code, 0, (content, text))

    def test_cli_entry(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            code = cli.main(["build", "--input", self.iso, "--out", self.out, "--dry-run"])
        self.assertEqual(code, 0)
        self.assertIn("would run", out.getvalue())
        with contextlib.redirect_stdout(io.StringIO()) as out:
            code = cli.main(["build", "--input", self.iso, "--out", paths.REPO_ROOT, "--dry-run"])
        self.assertEqual(code, build.EXIT_REFUSED)


if __name__ == "__main__":
    unittest.main()
