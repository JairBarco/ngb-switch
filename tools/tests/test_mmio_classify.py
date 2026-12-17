"""Post-lift MMIO classification (tools/ngbtool/mmioclassify.py, mmiosites.py; ADR 0021 PERF-11).

Synthetic lifted-style C only: made-up addresses and bodies in the toolkit's chunk layout (see
test_apply_and_switch_build.py). The C side (accessors and runtime) is tested in tests/recomp_rt/test_rt.cpp on
tests/fixtures/synthetic_lift/fixture_mmio.c, whose quoted plain forms are checked against the rewriter here.
"""
import json
import os
import re
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, hooksplit, mmioclassify as mc, mmiosites  # noqa: E402
from tests.test_apply_and_switch_build import BANNER, func, write_set  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# The generated header's access macros, in the toolkit's shape (made-up file, same text as fixture_types.h).
TYPES_H = "#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)\n" + "".join(
    "#define %s(addr) (*(volatile %s *)XBOX_PTR(addr))\n" % kv for kv in sorted(mc._MACRO_TYPE.items()))


def rw(text, guard_all=False):
    c = mc.Counts()
    return mc.rewrite(text, guard_all, c), c


class RewriteTest(unittest.TestCase):
    def test_constant_device_address_store_and_load(self):
        out, c = rw("    MEM32(0xFD000100u) = eax;\n    eax = MEM32(0xFE80200Cu) & 1u;\n")
        self.assertEqual(out, "    ngb_mst32(0xFD000100u, (uint32_t)(eax));\n    eax = ngb_mld32(0xFE80200Cu) & 1u;\n")
        self.assertEqual((c.direct, c.guarded, c.skipped), (2, 0, 0))

    def test_negative_decimal_constant(self):
        out, c = rw("    MEM32(-25034736) = 1u;\n")  # 2**32 - 25034736 = 0xFE8204F0... inside the device range
        self.assertIn("ngb_mst32(-25034736, ", out)
        self.assertEqual(c.direct, 1)

    def test_ram_and_kernel_constants_untouched(self):
        src = "    MEM32(0x80010000u) = eax;\n    eax = MEM32(0x00012000u);\n    ecx = MEM32(0xFF000000u);\n"
        out, c = rw(src)
        self.assertEqual(out, src)
        self.assertEqual(c.direct + c.guarded + c.skipped, 0)

    def test_constant_base_plus_register_is_guarded(self):
        out, c = rw("    if (x) MEM32(0xFD400000u + ecx) = 5u;\n")
        self.assertEqual(out, "    if (x) ngb_gst32(0xFD400000u + ecx, (uint32_t)(5u));\n")
        self.assertEqual(c.guarded, 1)

    def test_compound_assignment(self):
        out, _ = rw("    MEM32(0xFE800000u) |= 4u;\n    MEM8(0xFD000001u) += eax;\n")
        self.assertIn("ngb_mst32(0xFE800000u, (uint32_t)(ngb_mld32(0xFE800000u) | (4u)));", out)
        self.assertIn("ngb_mst8(0xFD000001u, (uint8_t)(ngb_mld8(0xFD000001u) + (eax)));", out)

    def test_signed_float_double(self):
        out, _ = rw("    edx = SMEM16(0xFD000002u);\n    MEMF(0xFD000010u) = f;\n    d = MEMD(0xFD000018u);\n")
        self.assertIn("edx = ((int16_t)ngb_mld16(0xFD000002u));", out)
        self.assertIn("ngb_mst32(0xFD000010u, ngb_f2u((float)(f)));", out)
        self.assertIn("d = ngb_u2d(ngb_mld64(0xFD000018u));", out)

    def test_unsafe_shapes_left_to_the_fault_path(self):
        src = ("    p = &MEM32(0xFD000000u);\n    MEM32(0xFD000000u)++;\n    y = MEM32(0xFD000000u) = 3;\n"
               "    MEMF(0xFD000000u) += f;\n")
        out, c = rw(src)
        self.assertEqual(out, src)
        self.assertEqual((c.direct, c.skipped), (0, 4))

    def test_binary_and_is_a_load_not_address_of(self):
        out, c = rw("    eax = eax & MEM32(0xFD000000u + ecx);\n    SET_LO8(eax, LO8(eax) & MEM8(ebx + 0x84));\n"
                    "    p = (&MEM32(eax));\n    q = x && &MEM8(ebx);\n", guard_all=True)
        self.assertEqual(out, "    eax = eax & ngb_gld32(0xFD000000u + ecx);\n"
                              "    SET_LO8(eax, LO8(eax) & ngb_gld8(ebx + 0x84));\n"
                              "    p = (&MEM32(eax));\n    q = x && &MEM8(ebx);\n")
        self.assertEqual((c.guarded, c.skipped), (2, 2))

    def test_block_string_operations(self):
        body = ("void sub_00011000(void)\n{\n"
                "    if (!g_df) { uint8_t *_d = (uint8_t*)XBOX_PTR(edi), *_s = (uint8_t*)XBOX_PTR(esi); uint32_t _n = ecx * 4;\n"
                "      if (_d + _n <= _s || _s + _n <= _d) memcpy(_d, _s, _n);\n"
                "      else { uint32_t _i; for (_i = 0; _i < ecx; _i++) MEM32(edi + _i*4) = MEM32(esi + _i*4); }\n"
                "      esi += ecx * 4; edi += ecx * 4; }\n"
                "    if (!g_df) { memset((void*)XBOX_PTR(edi), (uint8_t)eax, ecx); edi += ecx; }\n"
                "    { uint32_t _old = RECOMP_ATOMIC_ADD32(XBOX_PTR(ecx), eax); }\n}\n")
        c = mc.Counts()
        out = mc.rewrite_function(body, 0x11000, mc.Options(mode="all"), c)
        self.assertIn("if (NGB_BLOCK_PLAIN(_d, _s, _n) && (_d + _n <= _s || _s + _n <= _d)) memcpy(_d, _s, _n);", out)
        self.assertIn("ngb_memset8(edi, (uint8_t)eax, ecx); edi += ecx;", out)
        self.assertIn("uint8_t *_d = (uint8_t*)NGB_BLOCK_PTR(edi), *_s = (uint8_t*)NGB_BLOCK_PTR(esi);", out)
        self.assertIn("ngb_gst32(edi + _i*4, (uint32_t)(ngb_gld32(esi + _i*4)));", out)
        self.assertEqual((c.blocks, c.skipped), (2, 0))
        # an unknown raw use is counted as left to the fault path; const mode leaves blocks alone
        c = mc.Counts()
        mc.rewrite_function(body + "    x = *(uint32_t*)XBOX_PTR(ebx);\n", 0x11000, mc.Options(mode="all"), c)
        self.assertEqual(c.skipped, 1)
        c = mc.Counts()
        self.assertNotIn("NGB_BLOCK_PLAIN", mc.rewrite_function(body.replace("MEM32", "MEM32"), 0x11000,
                                                                 mc.Options(mode="const"), c))

    def test_comments_and_strings_untouched(self):
        src = '    /* test MEM32(eax), 0xFD000100u: MEM32(0xFD000100u) */ s = "MEM32(0xFD000000u)";\n'
        self.assertEqual(rw(src)[0], src)

    def test_store_after_comment_and_nested(self):
        out, c = rw("/* a */ MEM8(0xFED00004u) = MEM8(0xFED00008u); x = a ? MEM32(0xFD000000u) : 0;\n")
        self.assertEqual(out, "/* a */ ngb_mst8(0xFED00004u, (uint8_t)(ngb_mld8(0xFED00008u))); "
                              "x = a ? ngb_mld32(0xFD000000u) : 0;\n")
        self.assertEqual(c.direct, 3)

    def test_guard_all_skips_stack(self):
        out, c = rw("    MEM32(esp + 4) = MEM32(eax);\n    ecx = MEM32(esi + 8u);\n", guard_all=True)
        self.assertEqual(out, "    NGB_STK_MEM32(esp + 4) = ngb_gld32(eax);\n    ecx = ngb_gld32(esi + 8u);\n")
        self.assertEqual((c.guarded, c.stack), (2, 1))
        out, c = rw("    MEM32(esp + 4) = 1;\n")  # const mode: stack accesses keep the generated macro
        self.assertEqual((out, c.stack), ("    MEM32(esp + 4) = 1;\n", 0))

    def test_fixture_matches_rewriter(self):
        """Every call in fixture_mmio.c is what the rewriter emits for the plain form quoted next to it."""
        path = os.path.join(REPO, "tests", "fixtures", "synthetic_lift", "fixture_mmio.c")
        with open(path) as fh:
            text = fh.read()
        n = 0
        for fn, body in re.findall(r"void (fx_mmio_\w+)\(void\)\n\{\n(.*?)\n\}", text, re.S):
            for line in body.splitlines():
                code, plain = re.match(r"\s*(.*?;)\s*/\* (.*) \*/$", line).groups()
                self.assertEqual(rw(plain, guard_all=fn == "fx_mmio_guarded")[0], code, line)
                n += 1
        self.assertEqual(n, 8)

    def test_const_value(self):
        self.assertEqual(mc.const_value("0xFD000000u + 0x10u"), 0xFD000010)
        self.assertEqual(mc.const_value("(uint32_t)-25034736"), (1 << 32) - 25034736)
        self.assertIsNone(mc.const_value("eax + 4"))


class ApplyTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.gen = os.path.join(self.tmp, "gen")
        os.makedirs(self.gen)
        mm = "    MEM32(0xFD100100u) = g_x;\n    g_x = MEM32(0xFE800010u);\n"
        reg = "    MEM32(esi + 0x100u) = g_x;\n"
        self.chunks = {
            "recomp_0000.c": BANNER % 0 + func(0x10000, body=mm) + func(0x10040) + func(0x10080, body=reg),
            "recomp_0001.c": BANNER % 1 + func(0x10100) + func(0x10140, body=mm),
        }
        for n, t in self.chunks.items():
            with open(os.path.join(self.gen, n), "w") as fh:
                fh.write(t)
        with open(os.path.join(self.gen, mc.TYPES_HEADER), "w") as fh:
            fh.write(TYPES_H)
        self.ann = os.path.join(self.tmp, "ann")
        write_set(self.ann, hooks=[{"va": "0x00010140", "symbol": "Synth_Hooked", "hook": "ngb_hook_synth"}])
        self.state = os.path.join(self.tmp, "state")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def read(self, name):
        with open(os.path.join(self.gen, name)) as fh:
            return fh.read()

    def test_const_mode_with_hook_and_rerun(self):
        c = hooksplit.apply(self.gen, self.ann, self.state)
        self.assertEqual((c["mmio_direct"], c["mmio_guarded"]), (4, 0))  # two in a chunk, two in hooks_orig.c
        self.assertIn("ngb_mst32(0xFD100100u, (uint32_t)(g_x));", self.read("recomp_0000.c"))
        self.assertIn("MEM32(esi + 0x100u) = g_x;", self.read("recomp_0000.c"))
        self.assertIn("ngb_mld32(0xFE800010u)", self.read(hooksplit.ORIG_FILE))
        self.assertNotIn("MEM32(0xFE800010u)", self.read(hooksplit.ORIG_FILE))
        first = {n: self.read(n) for n in self.chunks}
        c2 = hooksplit.apply(self.gen, self.ann, self.state)  # re-run: restores, then the same result
        self.assertEqual({n: self.read(n) for n in self.chunks}, first)
        self.assertEqual(c2["mmio_direct"], 4)
        hooksplit.apply(self.gen, self.ann, self.state, mmio=mc.Options(mode="off"))
        self.assertEqual(self.read("recomp_0000.c"), self.chunks["recomp_0000.c"])  # off restores the plain lift

    def test_site_list_guards_whole_function(self):
        c = hooksplit.apply(self.gen, self.ann, self.state, mmio=mc.Options(site_vas=frozenset({0x10080, 0x10140})))
        self.assertEqual((c["mmio_guarded"], c["mmio_site_functions"], c["mmio_site_list"]), (1, 2, 2))
        self.assertIn("ngb_gst32(esi + 0x100u, (uint32_t)(g_x));", self.read("recomp_0000.c"))

    def test_stale_site_list_stops_before_writing(self):
        with self.assertRaisesRegex(hooksplit.HookSplitError, "another lift"):
            hooksplit.apply(self.gen, self.ann, self.state, mmio=mc.Options(site_vas=frozenset({0x10080, 0x99999})))
        self.assertEqual(self.read("recomp_0000.c"), self.chunks["recomp_0000.c"])

    def test_unexpected_header_stops_before_writing(self):
        for bad in (TYPES_H.replace("volatile uint16_t", "uint16_t"),             # not volatile
                    TYPES_H.replace("(uint32_t)(addr)", "(addr)"),                 # XBOX_PTR not truncating
                    TYPES_H.replace("#define SMEM64", "#define SMEM64_OLD")):      # macro missing
            with open(os.path.join(self.gen, mc.TYPES_HEADER), "w") as fh:
                fh.write(bad)
            with self.assertRaisesRegex(hooksplit.HookSplitError, "header changed"):
                hooksplit.apply(self.gen, self.ann, self.state)
            self.assertEqual(self.read("recomp_0000.c"), self.chunks["recomp_0000.c"])
        os.unlink(os.path.join(self.gen, mc.TYPES_HEADER))
        with self.assertRaisesRegex(hooksplit.HookSplitError, "needs"):
            hooksplit.apply(self.gen, self.ann, self.state)
        c = hooksplit.apply(self.gen, self.ann, self.state, mmio=mc.Options(mode="off"))  # off needs no header
        self.assertEqual(c["mmio_direct"], 0)

    def test_bad_mode(self):
        with self.assertRaises(hooksplit.HookSplitError):
            hooksplit.apply(self.gen, self.ann, self.state, mmio=mc.Options(mode="fast"))


class BuildOptionsTest(unittest.TestCase):
    """NGB_MMIO_CLASSIFY / NGB_MMIO_SITES as `ngb build` reads them (auto = the PERF-11 policy)."""

    def opts(self, env):
        class O:
            pass
        ctx = O()
        ctx.o = O()
        ctx.o.env = env
        ctx.log = lambda m: None
        return build._mmio_options(ctx)

    def test_site_files_inside_the_repo_are_refused(self):
        inside = os.path.join(REPO, "tools", "tests", "sites.json")  # never created: refused before any read
        with self.assertRaises(build.Refused):
            self.opts({"NGB_MMIO_SITES": inside})
        d = tempfile.mkdtemp()
        try:
            p = os.path.join(d, "sites.txt")
            with open(p, "w") as fh:
                fh.write("1010 5 fd000010 1\n")
            with self.assertRaises(build.Refused):
                self.opts({"NGB_MMIO_SITES": p, "NGB_MMIO_SITES_BINARY": os.path.join(REPO, "README.md")})
        finally:
            shutil.rmtree(d)
        with self.assertRaises(build.StageFailed):
            self.opts({"NGB_MMIO_SITES_BINARY": "/nonexistent/binary"})

    def test_harness_file_and_binary(self):
        d = tempfile.mkdtemp()
        try:
            sites = os.path.join(d, "s.txt")
            with open(sites, "w") as fh:
                fh.write("# ngb mmio fault sites v1\n1010 5 fd000010 1\n2004 7 fd000000 0\n")
            binary = os.path.join(d, "-not-an-option")  # a name nm must never read as an option
            with open(binary, "w") as fh:
                fh.write("synthetic")
            fake = os.path.join(d, "bin")
            os.makedirs(fake)
            with open(os.path.join(fake, "nm"), "w") as fh:
                fh.write("#!/bin/sh\n[ \"$1 $2\" = \"-n --\" ] || exit 9\ncat <<'EOF'\n%sEOF\n" % SitesTest.NM)
            os.chmod(os.path.join(fake, "nm"), 0o755)
            old = os.environ["PATH"]
            os.environ["PATH"] = fake + os.pathsep + old
            try:
                o = self.opts({"NGB_MMIO_SITES": sites, "NGB_MMIO_SITES_BINARY": binary})
                self.assertEqual((o.mode, o.site_vas), ("const", frozenset({0x10000})))
                with open(sites, "w") as fh:
                    fh.write("zz\n")
                with self.assertRaises(build.StageFailed):
                    self.opts({"NGB_MMIO_SITES": sites, "NGB_MMIO_SITES_BINARY": binary})
                with self.assertRaises(build.StageFailed):
                    self.opts({"NGB_MMIO_SITES": sites, "NGB_MMIO_SITES_BINARY": os.path.join(d, "missing")})
            finally:
                os.environ["PATH"] = old
        finally:
            shutil.rmtree(d)

    def test_auto(self):
        self.assertEqual(self.opts({}).mode, "all")
        d = tempfile.mkdtemp()
        try:
            p = os.path.join(d, "sites.json")
            with open(p, "w") as fh:
                json.dump(["0x00010080"], fh)
            o = self.opts({"NGB_MMIO_SITES": p})
            self.assertEqual((o.mode, o.site_vas), ("const", frozenset({0x10080})))
            self.assertEqual(self.opts({"NGB_MMIO_SITES": p, "NGB_MMIO_CLASSIFY": "off"}).mode, "off")
            with open(p, "w") as fh:
                fh.write("{")
            with self.assertRaises(build.StageFailed):
                self.opts({"NGB_MMIO_SITES": p})
        finally:
            shutil.rmtree(d)
        with self.assertRaises(build.StageFailed):
            self.opts({"NGB_MMIO_CLASSIFY": "fast"})


class SitesTest(unittest.TestCase):
    NM = ("0000000100000000 T __mh_execute_header\n0000000100001000 T _sub_00010000\n"
          "0000000100001400 T _ngb_orig_00010140\n0000000100002000 T _main\n0000000100002800 t _helper\n")

    def test_resolve(self):
        sites = mmiosites.parse_sites("# header\n1010 5 fd000010 1\n1404 3 fe800000 0\n2004 7 fd000000 0\n"
                                      "1020 1 fd000014 0\n")
        base, syms = mmiosites.parse_nm(self.NM)
        self.assertEqual(base, 0x100000000)
        r = mmiosites.resolve(sites, base, syms)
        self.assertEqual(r["functions"], [0x10000, 0x10140])
        self.assertEqual((r["faults_in_lifted"], r["faults_elsewhere"]), (9, 7))

    def test_linux_pie_base_zero(self):
        base, syms = mmiosites.parse_nm("0000000000401000 T sub_00010000\n0000000000402000 T main\n")
        self.assertEqual(base, 0)
        self.assertEqual(mmiosites.resolve([(0x401010, 2)], base, syms)["functions"], [0x10000])

    def test_no_command_line(self):
        # MMIO-CLI (standing policy): reached only through `ngb build`, which validates the paths first.
        self.assertFalse(hasattr(mmiosites, "main"))
        with self.assertRaises(ValueError):
            mmiosites.read_symbols("relative/binary")
        with self.assertRaises(ValueError):
            mmiosites.parse_sites("1010\n")

if __name__ == "__main__":
    unittest.main()


class ConsoleGuardTest(unittest.TestCase):
    """switch-build refuses a lift that leaves any access to the fault path (the Switch has no fault handler)."""

    def ctx(self, outputs, env=None):
        class O:
            pass
        c = O()
        c.o = O()
        c.o.env = env or {}
        c.outputs = lambda name: outputs if name == "apply-annotations" else {}
        return c

    def test_guard(self):
        ok = {"mmio_skipped": 0, "mmio_guarded": 10, "mmio_direct": 1}
        build._guard_console_mmio(self.ctx(ok))
        with self.assertRaisesRegex(build.StageFailed, "2 access.*fault path"):
            build._guard_console_mmio(self.ctx(dict(ok, mmio_skipped=2)))
        with self.assertRaisesRegex(build.StageFailed, "resolves to 'const'"):
            build._guard_console_mmio(self.ctx(ok, {"NGB_MMIO_CLASSIFY": "const"}))
        with self.assertRaisesRegex(build.StageFailed, "no MMIO counts"):
            build._guard_console_mmio(self.ctx({}))
