"""PGO profile handling (tools/ngbtool/pgo.py, ADR 0042) on synthetic folders: no game data, no compiler."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import pgo, switchbuild  # noqa: E402


class PgoProfileTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        t = self.tmp.name
        self.gen = os.path.join(t, "gen")
        self.src = os.path.join(t, "repo")
        self.prof = os.path.join(t, "prof")
        os.makedirs(self.gen)
        os.makedirs(os.path.join(self.src, "src", "recomp_rt"))
        os.makedirs(self.prof)
        with open(os.path.join(self.gen, "recomp_0000.c"), "w") as fh:
            fh.write("void sub_00010000(void) {}\n")
        for h in pgo.PRELUDE_HEADERS:
            with open(os.path.join(self.src, "src", "recomp_rt", h), "w") as fh:
                fh.write("/* %s */\n" % h)
        with open(os.path.join(self.prof, "recomp_0000.gcda"), "wb") as fh:
            fh.write(b"adcg")
        pgo.write_manifest(self.prof, self.gen, self.src, "abc123", window="test")

    def tearDown(self):
        self.tmp.cleanup()

    def test_matching_profile_resolves(self):
        self.assertEqual(pgo.problems(self.prof, self.gen, self.src, "abc123"), [])
        self.assertEqual(pgo.resolve(self.prof, self.gen, self.src, "abc123", {}), self.prof)

    def test_off_by_default_and_with_no_pgo(self):
        self.assertIsNone(pgo.resolve(None, self.gen, self.src, "abc123", {}))
        self.assertIsNone(pgo.resolve("off", self.gen, self.src, "abc123", {pgo.ENV: self.prof}))
        self.assertEqual(pgo.resolve(None, self.gen, self.src, "abc123", {pgo.ENV: self.prof}), self.prof)

    def test_default_uses_a_matching_out_pgo(self):
        self.assertEqual(pgo.resolve(None, self.gen, self.src, "abc123", {}, auto_dir=self.prof), self.prof)
        self.assertIsNone(pgo.resolve("off", self.gen, self.src, "abc123", {}, auto_dir=self.prof))
        self.assertIsNone(pgo.resolve(None, self.gen, self.src, "abc123", {pgo.ENV: "off"}, auto_dir=self.prof))
        self.assertIsNone(pgo.resolve(None, self.gen, self.src, "abc123", {},
                                      auto_dir=os.path.join(self.tmp.name, "none")))

    def test_default_leaves_out_a_stale_out_pgo_with_a_log_line(self):
        with open(os.path.join(self.gen, "recomp_0000.c"), "a") as fh:
            fh.write("void sub_00010010(void) {}\n")
        said = []
        self.assertIsNone(pgo.resolve(None, self.gen, self.src, "abc123", {}, auto_dir=self.prof, log=said.append))
        self.assertTrue(said and "PGO off" in said[0])
        with self.assertRaises(pgo.PgoError):   # asked for explicitly: still an error
            pgo.resolve(self.prof, self.gen, self.src, "abc123", {}, auto_dir=self.prof)

    def test_changed_lift_is_refused(self):
        with open(os.path.join(self.gen, "recomp_0000.c"), "a") as fh:
            fh.write("void sub_00010010(void) {}\n")
        with self.assertRaises(pgo.PgoError) as cm:
            pgo.resolve(self.prof, self.gen, self.src, "abc123", {})
        self.assertIn("different lift", str(cm.exception))

    def test_changed_prelude_and_toolkit_are_refused(self):
        with open(os.path.join(self.src, "src", "recomp_rt", "ngb_gen_sse.h"), "a") as fh:
            fh.write("#define X 1\n")
        why = pgo.problems(self.prof, self.gen, self.src, "def456")
        self.assertTrue(any("prelude" in w for w in why))
        self.assertTrue(any("toolkit" in w for w in why))

    def test_other_gcc_is_refused(self):
        pgo.write_manifest(self.prof, self.gen, self.src, "abc123", gcc="14.2.0")
        self.assertTrue(any("GCC 14.2.0" in w for w in pgo.problems(self.prof, self.gen, self.src, "abc123")))

    def test_missing_folder_or_manifest(self):
        with self.assertRaises(pgo.PgoError):
            pgo.resolve(os.path.join(self.tmp.name, "nope"), self.gen, self.src, None, {})
        os.remove(os.path.join(self.prof, pgo.MANIFEST))
        self.assertTrue(pgo.problems(self.prof, self.gen, self.src, None))

    def test_order_file_rides_with_the_profile(self):
        self.assertIsNone(pgo.order_file(self.prof))
        with open(os.path.join(self.prof, pgo.ORDER_FILE), "w") as fh:
            fh.write(".text : { *(.text.sub_00010000) }\n")
        self.assertEqual(pgo.order_file(self.prof), os.path.join(self.prof, pgo.ORDER_FILE))

    def test_make_args(self):
        a = switchbuild.make_args("/gen", "/toolkit", 4, pgo="/pgo", order="/pgo/func_order.ld")
        self.assertIn("NGB_PGO_USE=/pgo", a)
        self.assertIn("NGB_FUNC_ORDER=/pgo/func_order.ld", a)
        self.assertFalse(any(x.startswith("NGB_PGO_USE") for x in switchbuild.make_args("/gen", "/toolkit", 4)))

    def test_docker_command_mounts_the_profile_read_only(self):
        tc = switchbuild.Toolchain(kind="docker", detail="", argv_prefix=["docker", "run", "--rm"], env={},
                                   in_container=False)
        cmd = switchbuild.command(tc, "/t", "/g", "/k", 2, {}, None, None, self.prof,
                                  os.path.join(self.prof, pgo.ORDER_FILE))
        self.assertIn("type=bind,src=%s,dst=/pgo,readonly" % self.prof, cmd)
        self.assertIn("NGB_PGO_USE=/pgo", cmd)
        self.assertIn("NGB_FUNC_ORDER=/pgo/func_order.ld", cmd)


if __name__ == "__main__":
    unittest.main()
