"""`ngb profile --order` (tools/ngbtool/profile.py) on synthetic sample sets: no game data, no real harness."""
import io
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, paths, profile  # noqa: E402

# Shaped like macOS `sample` output; function names and counts are made up.
FAKE_SAMPLE = """Analysis of sampling ngb-host-boot (pid 4242) every 1 millisecond
Call graph:
    2000 Thread_1   DispatchQueue_1: com.apple.main-thread  (serial)
    + 2000 start  (in dyld) + 6076  [0x18f1e2b98]
    +   1500 sub_00010000  (in ngb-host-boot) + 40  [0x1000]

Total number in stack (recursive counted multiple times):
        900 sub_00010000  (in ngb-host-boot)

Sort by top of stack, same collapsed (when >= 5):
        sub_00011000  (in ngb-host-boot)        600
        sub_00010000  (in ngb-host-boot)        300
        __psynch_cvwait  (in libsystem_kernel.dylib)        250
        ngb::kshim::Kernel::call(unsigned int)  (in ngb-host-boot)        50
        recomp_lookup_manual  (in ngb-host-boot)        40
        sub_00012000  (in ngb-host-boot)        40
        sub_00013000  (in ngb-host-boot)        20

Binary Images:
       0x100000000 -        0x101000000 +ngb-host-boot (0) <00000000-0000-0000-0000-000000000000> /x/ngb-host-boot
"""

FAKE_COUNTS = """# entry counts, synthetic
500 sub_00013000
10 sub_00011000
7 foo::bar
"""


class Parse(unittest.TestCase):
    def test_sample_top_of_stack(self):
        c = profile.parse_sample_text(FAKE_SAMPLE, "ngb-host-boot")
        self.assertEqual(c.by_name, {"sub_00011000": 600, "sub_00010000": 300, "recomp_lookup_manual": 40,
                                     "sub_00012000": 40, "sub_00013000": 20})
        self.assertEqual(c.other_binaries, 250)
        self.assertEqual(c.skipped_names, 50)  # demangled C++: no Switch section name to map it to

    def test_not_a_sample_file(self):
        with self.assertRaises(profile.ProfileError):
            profile.parse_sample_text("hello\n", "ngb-host-boot")

    def test_counts_and_merge(self):
        with tempfile.TemporaryDirectory() as d:
            a, b = os.path.join(d, "a.txt"), os.path.join(d, "b.txt")
            with open(a, "w") as fh:
                fh.write(FAKE_SAMPLE)
            with open(b, "w") as fh:
                fh.write(FAKE_COUNTS)
            c = profile.load([a, b])
        self.assertEqual(c.by_name["sub_00013000"], 520)
        self.assertEqual(c.by_name["sub_00011000"], 610)
        self.assertEqual(c.skipped_names, 57)

    def test_cxx_names_map_back_to_mangled(self):
        # sample prints C++ demangled; --symbols maps it to the Itanium name the Switch sections carry.
        demangled = {"_ZN3ngb5kshim6Kernel4callEj": "ngb::kshim::Kernel::call(unsigned int)",
                     "_ZN1AC1Ev": "A::A()", "_ZN1AC2Ev": "A::A()"}
        syms = profile.demangle_map(["sub_1", "_ZN3ngb5kshim6Kernel4callEj", "_ZN1AC1Ev", "_ZN1AC2Ev"],
                                    lambda ms: [demangled[m] for m in ms])
        self.assertEqual(syms, {"ngb::kshim::Kernel::call(unsigned int)": ["_ZN3ngb5kshim6Kernel4callEj"],
                                "A::A()": ["_ZN1AC1Ev", "_ZN1AC2Ev"]})
        c = profile.parse_sample_text(FAKE_SAMPLE, "ngb-host-boot", symbols=syms)
        self.assertEqual(c.by_name["_ZN3ngb5kshim6Kernel4callEj"], 50)
        self.assertEqual(c.skipped_names, 0)
        self.assertEqual(profile.ld64_order([("_ZN3ngb5kshim6Kernel4callEj", 50)]), "__ZN3ngb5kshim6Kernel4callEj\n")

    def test_bad_counts_line(self):
        with self.assertRaises(profile.ProfileError):
            profile.parse_counts_text("sub_1 12\n")


class Rank(unittest.TestCase):
    def setUp(self):
        self.c = profile.parse_sample_text(FAKE_SAMPLE, "ngb-host-boot")

    def test_hottest_first_ties_by_name(self):
        r = profile.rank(self.c)
        self.assertEqual([k for k, _ in r], ["sub_00011000", "sub_00010000", "recomp_lookup_manual", "sub_00012000",
                                             "sub_00013000"])

    def test_coverage_and_caps(self):
        self.assertEqual(len(profile.rank(self.c, coverage=0.5)), 1)      # 600 of 1000
        self.assertEqual(len(profile.rank(self.c, coverage=0.9)), 2)      # 900 of 1000
        self.assertEqual(len(profile.rank(self.c, min_samples=40)), 4)
        self.assertEqual(len(profile.rank(self.c, max_functions=3)), 3)

    def test_outputs(self):
        r = profile.rank(self.c, coverage=0.9)
        ld = profile.gnu_ld_order(r)
        self.assertTrue(ld.splitlines()[2] == ".text : {" and ld.rstrip().endswith("}"))
        self.assertIn("  *(.text.sub_00011000 .text.sub_00011000.* .text.hot.sub_00011000)\n", ld)
        self.assertLess(ld.index("sub_00011000"), ld.index("sub_00010000"))
        self.assertNotIn("crt0", ld.split("*/", 1)[1])  # the Makefile pins crt0 itself
        self.assertEqual(profile.ld64_order(r), "_sub_00011000\n_sub_00010000\n")
        t = profile.tsv(r, 1000).splitlines()
        self.assertEqual(t[1], "1\t600\t0.6000\tsub_00011000")
        self.assertEqual(t[2], "2\t300\t0.9000\tsub_00010000")


class Fixture(unittest.TestCase):
    def test_ci_fixture_is_generator_output(self):
        # CI links tests/fixtures/func_order.ld (recomp-rt.yml): it must be the generator's syntax, byte for byte.
        c = profile.parse_counts_text("9 ngb_fiber_entry_c\n3 ngb_rt_entry_slow\n")
        body = profile.gnu_ld_order(profile.rank(c)).split("*/\n", 1)[1]
        with open(os.path.join(paths.REPO_ROOT, "tests", "fixtures", "func_order.ld")) as fh:
            self.assertEqual(fh.read().split("*/\n", 1)[1], body)


class FakeProc:
    def __init__(self, pid):
        self.pid = pid
        self.terminated = False

    def poll(self):
        return None

    def wait(self):
        return 0

    def terminate(self):
        self.terminated = True


class Harness(unittest.TestCase):
    TABLE = [(100, 1, "/bin/sh"), (101, 100, "/usr/bin/time"), (102, 101, "b-base/ngb-host-boot"),
             (200, 1, "/somebody/else/ngb-host-boot")]

    def test_find_descendant_only_under_the_harness(self):
        self.assertEqual(profile.find_descendant(100, "ngb-host-boot", self.TABLE), 102)
        self.assertIsNone(profile.find_descendant(101, "other", self.TABLE))

    def test_sample_harness_samples_the_child(self):
        calls = []

        def run(argv, **kw):
            calls.append(argv)
            with open(argv[-1], "w") as fh:
                fh.write(FAKE_SAMPLE)

            class R:
                returncode = 0
                stderr = ""
            return R()

        r = profile.Runner(popen=lambda cmd: FakeProc(100), table=lambda: self.TABLE, run=run,
                           sleep=lambda s: None, which=lambda n: "/usr/bin/sample")
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "s.txt")
            rc = profile.sample_harness(["run.sh"], out, "ngb-host-boot", 1, 5, 1, runner=r, log=lambda m: None)
            self.assertEqual(rc, 0)
            self.assertEqual(calls[0][:4], ["/usr/bin/sample", "102", "5", "1"])

    def test_no_sampler(self):
        r = profile.Runner(which=lambda n: None)
        with self.assertRaises(profile.ProfileError):
            profile.sample_harness(["x"], "/nonexistent", "ngb-host-boot", 0, 1, 1, runner=r)


class Cli(unittest.TestCase):
    def _run(self, argv):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            rc = cli.main(argv)
        return rc, out.getvalue(), err.getvalue()

    def test_writes_locally(self):
        with tempfile.TemporaryDirectory() as d:
            s = os.path.join(d, "s.txt")
            with open(s, "w") as fh:
                fh.write(FAKE_SAMPLE)
            o = os.path.join(d, "order")
            rc, out, _ = self._run(["profile", "--order", "--samples", s, "--out-dir", o])
            self.assertEqual(rc, 0)
            self.assertIn("5 function(s) ordered", out)
            for f in ("func_order.ld", "func_order.ld64", "func_order.tsv"):
                self.assertTrue(os.path.isfile(os.path.join(o, f)))

    def test_refuses_inside_the_repo(self):
        with tempfile.TemporaryDirectory() as d:
            s = os.path.join(d, "s.txt")
            with open(s, "w") as fh:
                fh.write(FAKE_SAMPLE)
            target = os.path.join(paths.REPO_ROOT, "vault", "order-test")
            rc, _, err = self._run(["profile", "--order", "--samples", s, "--out-dir", target])
            self.assertEqual(rc, profile.EXIT_REFUSED)
            self.assertIn("refusing", err)
            self.assertFalse(os.path.exists(target))

    def test_usage(self):
        self.assertEqual(self._run(["profile", "--samples", "x"])[0], profile.EXIT_USAGE)
        self.assertEqual(self._run(["profile", "--order"])[0], profile.EXIT_USAGE)


if __name__ == "__main__":
    unittest.main()
