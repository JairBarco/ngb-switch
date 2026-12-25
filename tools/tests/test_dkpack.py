"""The deko3d combiner pack in `ngb install` (ngbtool/dkpack.py, package.assemble_console, pkgverify): built with a uam
stand-in on the host (the real scripts/gen-combiner-dksh-pack.py, a synthetic template and recipe list), through the
Docker toolchain (command only), skipped softly without uam or recipes, placed in cache/ and verified. Synthetic data
only: no game, no real uam (CI's devkitA64 job runs the real one in test_combiner_dksh_pack.sh)."""
import os
import shutil
import stat
import struct
import sys
import tempfile
import types
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, dkpack, install, package, paths, pkgverify, recipes  # noqa: E402
from tests.test_pkgverify import Base  # noqa: E402

N = 3 + 8 * 16 + 7


def req(first):
    consts = [0] * N
    consts[0] = first
    return struct.pack("<6IQ3I", 1, 0, 1, 0, 0x8006, 0x01010101, 0, 0, 1, 0) + struct.pack("<%di" % N, *consts)


def template_dir(root):
    """A dksh folder as gen-pgraph-dksh.sh leaves it, with a small template that has the 138 constant ids."""
    d = os.path.join(root, "dksh")
    os.makedirs(d)
    lines = ["#version 450"] + ["layout(constant_id = %d) const int kNgbSc%d = 0;" % (i, i) for i in range(N)] + ["void main() {}"]
    with open(os.path.join(d, dkpack.TEMPLATE), "w") as fh:
        fh.write("\n".join(lines) + "\n")
    return d


def fake_uam(root):
    """uam -s <stage> -o <out> <src>: writes a DKSH-headed file."""
    p = os.path.join(root, "uam")
    with open(p, "w") as fh:
        fh.write('#!/bin/sh\nprintf "DKSH%%0124d" 0 > "$4"\n')
    os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
    return p


class Build(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-dkpack-")
        self.work = os.path.join(self.tmp, "work")
        self.data = recipes.encode([req(1), req(2), req(1), req(0)])

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_host_uam_builds_a_pack_of_distinct_sets(self):
        env = dict(os.environ, UAM=fake_uam(self.tmp))
        logs = []
        r = dkpack.build(paths.REPO_ROOT, template_dir(self.tmp), self.data, self.work, env, log=logs.append)
        self.assertEqual(r.why, [])
        self.assertEqual(r.programs, 2)   # constants {1} and {2}; the all-zero request has none
        self.assertTrue(os.path.isfile(r.path) and dkpack.pack_programs(r.path) == 2)
        self.assertFalse(os.path.exists(os.path.join(self.work, "recipes.bin")))   # the list does not linger
        self.assertTrue(any("2 programs" in m for m in logs))

    def test_soft_skips(self):
        env = {"PATH": "/nonexistent", "NGB_SWITCH_TOOLCHAIN": "native"}
        r = dkpack.build(paths.REPO_ROOT, None, self.data, self.work, env)
        self.assertIsNone(r.path)
        self.assertIn("without the deko3d backend", r.why[0])
        r = dkpack.build(paths.REPO_ROOT, template_dir(self.tmp), b"", self.work, env)
        self.assertIn("no shader recipes", r.why[0])
        r = dkpack.build(paths.REPO_ROOT, os.path.join(self.tmp, "dksh"), self.data, self.work, env, which=lambda *a, **k: None)
        self.assertIsNone(r.path)
        self.assertIn("uam not found", r.why[0])

    def test_failing_uam_is_reported(self):
        bad = os.path.join(self.tmp, "uam-bad")
        with open(bad, "w") as fh:
            fh.write("#!/bin/sh\necho 'error: shader rejected' >&2\nexit 1\n")
        os.chmod(bad, 0o755)
        r = dkpack.build(paths.REPO_ROOT, template_dir(self.tmp), self.data, self.work, dict(os.environ, UAM=bad))
        self.assertIsNone(r.path)
        self.assertIn("exit", r.why[0])

    def test_docker_toolchain_command(self):
        seen = []

        def run(cmd, **kw):
            seen.append(cmd)
            if cmd[1:2] == ["info"]:
                return types.SimpleNamespace(returncode=0, stdout="", stderr="")
            mount = next(a for a in cmd if a.startswith("type=bind,") and a.endswith("dst=/work"))
            stage = mount.split("src=", 1)[1].split(",dst=", 1)[0]
            # The container sees the staged script, its imports, the template and the list, and writes the pack there.
            for rel in ("scripts/gen-combiner-dksh-pack.py", "scripts/glsl_vk_to_dk.py", "tools/ngbtool/recipes.py",
                        "dksh/" + dkpack.TEMPLATE, "recipes.bin"):
                self.assertTrue(os.path.isfile(os.path.join(stage, rel)), rel)
            with open(os.path.join(stage, dkpack.PACK_NAME), "wb") as fh:
                fh.write(b"NGBD" + struct.pack("<IQII", 1, 7, 3, 0))
            return types.SimpleNamespace(returncode=0, stdout="", stderr="")

        which = lambda name, path=None: "/usr/bin/docker" if name == "docker" else None
        stage_root = os.path.join(self.tmp, "home", ".cache", "ngb", "dkpack")
        env = {"PATH": "/usr/bin", "NGB_SWITCH_TOOLCHAIN": "docker", "NGB_DKPACK_STAGE": stage_root,
               "NGB_DOCKER_MOUNT_ROOTS": os.path.join(self.tmp, "home")}
        r = dkpack.build(paths.REPO_ROOT, template_dir(self.tmp), self.data, self.work, env, which=which, run=run)
        self.assertEqual((r.programs, r.why), (3, []))
        cmd = seen[-1]
        self.assertIn("/work/scripts/gen-combiner-dksh-pack.py", cmd)
        mounts = [a for a in cmd if a.startswith("type=bind,")]
        self.assertEqual(len(mounts), 1)   # only the stage: never the checkout or the build tree (temp folders)
        self.assertEqual(os.listdir(stage_root), [])   # the stage is removed after the run

    def test_docker_stage_must_be_mountable(self):
        calls = []

        def run(cmd, **kw):
            calls.append(cmd)
            return types.SimpleNamespace(returncode=0, stdout="", stderr="")

        which = lambda name, path=None: "/usr/bin/docker" if name == "docker" else None
        env = {"PATH": "/usr/bin", "NGB_SWITCH_TOOLCHAIN": "docker", "HOME": "/private/tmp/somebody",
               "NGB_DKPACK_STAGE": "/private/tmp/somebody/.cache/ngb/dkpack"}
        r = dkpack.build(paths.REPO_ROOT, template_dir(self.tmp), self.data, self.work, env, which=which, run=run)
        self.assertIsNone(r.path)
        self.assertIn("cannot stage the pack's inputs for Docker", r.why[0])
        self.assertIn("/private/tmp", r.why[0])
        self.assertEqual([c for c in calls if c[1:2] != ["info"]], [])   # docker run never called
        self.assertIsNone(dkpack.docker_mountable("/Users/x/.cache/ngb/dkpack", {"HOME": "/Users/x"}))
        self.assertIsNotNone(dkpack.docker_mountable("/var/folders/ab/T/x", {"HOME": "/Users/x"}))
        self.assertIsNotNone(dkpack.docker_mountable("/opt/elsewhere", {"HOME": "/Users/x"}))
        self.assertIsNone(dkpack.docker_mountable("/private/tmp/shared/x", {"NGB_DOCKER_MOUNT_ROOTS": "/private/tmp/shared"}))

    def test_build_for_package_merges_lists(self):
        lst = os.path.join(self.tmp, "a.bin")
        with open(lst, "wb") as fh:
            fh.write(self.data)
        r = dkpack.build_for_package(paths.REPO_ROOT, template_dir(self.tmp), [lst], dict(os.environ, UAM=fake_uam(self.tmp)),
                                     work_root=os.path.join(self.tmp, "cache"))
        self.assertEqual(r.programs, 2)
        r = dkpack.build_for_package(paths.REPO_ROOT, os.path.join(self.tmp, "dksh"), [os.path.join(self.tmp, "missing.bin")],
                                     {}, work_root=os.path.join(self.tmp, "cache"))
        self.assertIsNone(r.path)


class Placed(Base):
    def test_pack_goes_to_cache_and_verifies(self):
        pack = os.path.join(self.tmp, "pack.bin")
        with open(pack, "wb") as fh:
            fh.write(b"NGBD" + struct.pack("<IQII", 1, 7, 2, 0) + b"\0" * 64)
        rep = self.make(combiner_pack=pack)
        self.assertEqual(rep.combiner_programs, 2)
        self.assertTrue(os.path.isfile(self.app("cache", dkpack.PACK_NAME)))
        self.assertEqual(self.manifest()["combiner_programs"], 2)
        self.assertEqual(pkgverify.verify(self.pdir), [])
        with open(self.app("cache", dkpack.PACK_NAME), "r+b") as fh:   # damaged after packaging
            fh.write(b"JUNK")
        self.assertTrue(any("combiner pack" in p or "hash" in p for p in pkgverify.verify(self.pdir)))
        with open(pack, "wb") as fh:
            fh.write(b"NGBR" + b"\0" * 40)
        with self.assertRaises(package.PackageError):
            self.make(combiner_pack=pack)


class InstallStep(Base):
    """install.write_package: a deko3d build gets the pack from the package's recipes; a build without it, or no uam, only
    a skip line (the package is written either way)."""

    def run_install(self, deko3d, env_extra):
        import contextlib
        import io
        import json
        work = os.path.join(self.tmp, "work")
        ann = os.path.join(self.tmp, "ann", "synthetic-1")
        os.makedirs(ann, exist_ok=True)
        with open(os.path.join(ann, "functions.json"), "w") as fh:
            fh.write("[]")
        dksh = template_dir(os.path.join(self.tmp, "tree-%d" % len(os.listdir(self.tmp))))
        with open(os.path.join(work, "state.json"), "w") as fh:
            json.dump({"schema": build.STATE_SCHEMA, "stages": {"lint-annotations": {"outputs": {"set": ann}},
                       "switch-build": {"outputs": {"deko3d": deko3d, "dksh_dir": dksh}}}}, fh)
        lst = os.path.join(self.tmp, "recipes.bin")
        with open(lst, "wb") as fh:
            fh.write(recipes.encode([req(1), req(3)]))
        env = dict(os.environ, NGB_SHADER_RECIPES=lst, **env_extra)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = install.write_package(work, self.pdir, compress=False, cache=self.cache, env=env, say=print)
        return code, out.getvalue()

    def test_pack_built_and_placed(self):
        code, text = self.run_install(True, {"UAM": fake_uam(self.tmp)})
        self.assertEqual(code, build.EXIT_OK, text)
        self.assertIn("2 deko3d combiner programs", text)
        self.assertTrue(os.path.isfile(self.app("cache", dkpack.PACK_NAME)))
        self.assertEqual(pkgverify.verify(self.pdir), [])
        self.assertFalse(any(n.startswith("dkpack-") for n in os.listdir(self.cache)))   # the work copy is gone

    def test_skip_without_uam_or_backend(self):
        code, text = self.run_install(True, {"UAM": "", "PATH": "/nonexistent", "NGB_SWITCH_TOOLCHAIN": "native", "DEVKITPRO": ""})
        self.assertEqual(code, build.EXIT_OK, text)
        self.assertIn("deko3d combiner pack skipped (uam not found", text)
        self.assertFalse(os.path.exists(self.app("cache", dkpack.PACK_NAME)))
        code, text = self.run_install(False, {})
        self.assertNotIn("combiner pack", text)


if __name__ == "__main__":
    unittest.main()
