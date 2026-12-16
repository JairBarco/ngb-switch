"""Devirtualisation pass (tools/ngbtool/devirt.py, ADR 0030 item d) on synthetic lifted-style C only.

Unit tests check the rewrite of hand-written call and tail-jump sites (the arms, the policy on arity, kernel thunks,
non-code and unknown targets, hooks, idempotence, the target-set format). The differential test generates
lifted-style callers (indirect calls through a guest table and indirect tail jumps of the three shapes the lifter
emits), then: records target sets by running the stage's hook-only output (tests/fixtures/devirt/dv_driver.c,
`record`), devirtualises with that table, and runs the original, the devirtualised and the devirtualised then
register-promoted builds on random targets that include unseen translated functions, kernel thunks, an untranslated
address in the code range and non-code addresses. The outputs must be identical and the devirtualised build must
make fewer generic dispatches. Needs a C compiler (CC, default cc); skipped without one.
"""
from __future__ import annotations

import os
import random
import re
import shutil
import subprocess
import tempfile
import unittest

from ngbtool import devirt as dv
from ngbtool import regpromote as rp

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FIX = os.path.join(ROOT, "tests", "fixtures", "devirt")
RP_FIX = os.path.join(ROOT, "tests", "fixtures", "regpromote")
RT = os.path.join(ROOT, "src", "recomp_rt")

CALLEES = [0x00010000 + 0x10 * i for i in range(12)]
SYMS = {va: "sub_%08X" % va for va in CALLEES}
FN = "sub_%08X"


def sites_of(rows):
    text = dv.HEADER + "\n" + "\n".join("%08x %d %08x %d %d" % r for r in rows) + "\n"
    return dv.parse_sites(text)


CALL_LINE = ("    { uint32_t _icall_target = MEM32(ecx * 4 + 0x6000u); PUSH32(esp, 0x00020010u); "
             "RECOMP_ICALL_SAFE_AT(_icall_target, _icall_esp, 0x0002000Bu); } /* indirect call */")


def rewrite(lines, rows, **kw):
    st = dv.Stats()
    out = dv.rewrite_lines(lines, sites_of(rows), SYMS, dv.Options(**kw), st)
    return out, st


class Rewrite(unittest.TestCase):
    def test_monomorphic_call_gets_one_arm_and_keeps_the_generic_path(self):
        out, st = rewrite(["void sub_00020000(void)", "{", CALL_LINE, "}"], [(0x2000B, 0, 0x10010, 900, 1)])
        line = out[2]
        self.assertIn("NGB_ICALL_SITE(0x0002000Bu, 0u, _icall_target); "
                      "NGB_DV_ARM(_icall_target, 0x00010010u, sub_00010010) "
                      "RECOMP_ICALL_SAFE_AT(_icall_target, _icall_esp, 0x0002000Bu);", line)
        self.assertTrue(line.startswith("    { uint32_t _icall_target = MEM32(ecx * 4 + 0x6000u); PUSH32(esp, "))
        self.assertTrue(line.endswith("} /* indirect call */"))
        self.assertEqual((st.call_sites, st.call_sites_armed, st.arms), (1, 1, 1))
        self.assertEqual(st.armed_calls, 900)

    def test_arms_are_hottest_first_and_kernel_and_non_code_targets_stay_generic(self):
        out, st = rewrite([CALL_LINE], [(0x2000B, 0, 0x10000, 5, 1), (0x2000B, 0, 0x10020, 50, 1),
                                        (0x2000B, 0, 0xFE000010, 70, 1), (0x2000B, 0, 0x10030, 9, 0)])
        arms = re.findall(r"NGB_DV_ARM\(_icall_target, 0x([0-9A-F]{8})u", out[0])
        self.assertEqual(arms, ["00010020", "00010000"])
        self.assertEqual(st.armed_calls, 55)
        self.assertEqual(st.recorded_calls, 134)

    def test_more_than_max_arity_targets_stay_generic(self):
        rows = [(0x2000B, 0, va, 10, 1) for va in CALLEES[:5]]
        out, st = rewrite([CALL_LINE], rows)
        self.assertNotIn("NGB_DV_ARM", out[0])
        self.assertIn("NGB_ICALL_SITE(", out[0], "the recording hook is always there")
        self.assertEqual(st.poly, 1)
        out, st = rewrite([CALL_LINE], rows, max_arity=5)
        self.assertEqual(out[0].count("NGB_DV_ARM("), 5)

    def test_poly_top_arms_the_hottest_targets_when_they_dominate(self):
        rows = [(0x2000B, 0, CALLEES[0], 100, 1), (0x2000B, 0, CALLEES[1], 80, 1)] + \
               [(0x2000B, 0, va, 1, 1) for va in CALLEES[2:7]]
        out, st = rewrite([CALL_LINE], rows, poly_top=True, max_arity=2)
        self.assertEqual(re.findall(r"NGB_DV_ARM\(_icall_target, 0x([0-9A-F]{8})u", out[0]), ["00010000", "00010010"])
        self.assertEqual((st.poly, st.poly_armed), (0, 1))
        flat = [(0x2000B, 0, va, 10, 1) for va in CALLEES[:8]]
        out, st = rewrite([CALL_LINE], flat, poly_top=True, max_arity=2)
        self.assertNotIn("NGB_DV_ARM", out[0], "2 of 8 equal targets is under half the calls")
        self.assertEqual(st.poly, 1)

    def test_unknown_target_and_unseen_site(self):
        out, st = rewrite([CALL_LINE], [(0x2000B, 0, 0x10004, 10, 1)])
        self.assertNotIn("NGB_DV_ARM", out[0])
        self.assertEqual(st.no_translated, 1)
        out, st = rewrite([CALL_LINE], [])
        self.assertEqual(st.unseen, 1)

    def test_tail_jumps_keyed_by_function_and_ordinal(self):
        lines = ["void sub_00020000(void)", "{",
                 "    g_seh_ebp = ebp; RECOMP_ITAIL(MEM32(edx + 0x10u)); return; /* indirect tail jmp */",
                 "    { uint32_t _jt = eax & 1u;",
                 "    g_seh_ebp = ebp; RECOMP_ITAIL(_jt); return; }",
                 "}", "void sub_00020100(void)", "{",
                 "    g_seh_ebp = ebp; RECOMP_ITAIL(eax); return; /* indirect tail jmp */", "}"]
        out, st = rewrite(lines, [(0x20000, 2, 0x10030, 4, 1), (0x20100, 1, 0x10040, 4, 1)])
        self.assertEqual(out[2], "    g_seh_ebp = ebp; { uint32_t _dv_t = (uint32_t)(MEM32(edx + 0x10u)); "
                                 "NGB_ICALL_SITE(0x00020000u, 1u, _dv_t); NGB_DV_ITAIL(_dv_t); } return; "
                                 "/* indirect tail jmp */")
        self.assertEqual(out[4], "    g_seh_ebp = ebp; { NGB_ICALL_SITE(0x00020000u, 2u, _jt); "
                                 "NGB_DV_TARM(_jt, 0x00010030u, sub_00010030) NGB_DV_ITAIL(_jt); } return; }")
        self.assertIn("NGB_ICALL_SITE(0x00020100u, 1u, eax); NGB_DV_TARM(eax, 0x00010040u, sub_00010040) ", out[8])
        self.assertEqual((st.tail_sites, st.tail_sites_armed), (3, 2))

    def test_idempotent(self):
        lines = ["void sub_00020000(void)", "{", CALL_LINE,
                 "    g_seh_ebp = ebp; RECOMP_ITAIL(eax); return; /* indirect tail jmp */", "}"]
        rows = [(0x2000B, 0, 0x10010, 1, 1), (0x20000, 1, 0x10020, 1, 1)]
        once, _ = rewrite(lines, rows)
        twice, st = rewrite(once, rows)
        self.assertEqual(once, twice)
        self.assertEqual(st.already, 2)

    def test_hook_table_symbol_wins(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "recomp_dispatch.c"), "w") as fh:
                fh.write("static const recomp_entry_t g_recomp_table[] = {\n"
                         "    { 0x00010000u, (recomp_func_t)sub_00010000 },\n"
                         "    { 0x00010010u, (recomp_func_t)sub_00010010 },\n};\n")
            with open(os.path.join(d, "hooks_table.c"), "w") as fh:
                fh.write('const ngb_hook_entry ngb_hook_table[] = {\n    { 0x00010010u, "Thing", hook_wrapper },\n'
                         '    { 0u, 0, 0 }\n};\n')
            self.assertEqual(dv.symbol_map(d), {0x10000: "sub_00010000", 0x10010: "hook_wrapper"})


class Format(unittest.TestCase):
    def test_parse_merge_and_format_round_trip(self):
        a = sites_of([(0x2000B, 0, 0x10010, 3, 1), (0x20000, 1, 0xFE000010, 2, 1)])
        b = sites_of([(0x2000B, 0, 0x10010, 4, 0)])
        m = dv.merge_sites(a, b)
        self.assertEqual(m[(0x2000B, 0)][0x10010].count, 7)
        self.assertFalse(m[(0x2000B, 0)][0x10010].code, "the code flag must hold in every run")
        self.assertEqual(dv.parse_sites(dv.format_sites(m)).keys(), m.keys())
        s = dv.summarise(m)
        self.assertEqual((s.sites, s.calls, s.mono_sites, s.kernel_calls), (2, 9, 2, 2))

    def test_rejects_other_files(self):
        with self.assertRaises(dv.DevirtError):
            dv.parse_sites("0002000b 0 00010010 1 1\n")
        with self.assertRaises(dv.DevirtError):
            dv.parse_sites(dv.HEADER + "\nnot a row\n")


class IcallSitesCommand(unittest.TestCase):
    """`ngb icall-sites` (tools/ngbtool/icallsites.py) with a stand-in harness."""

    @staticmethod
    def fake_run(rows):
        def run(cmd, env):
            with open(env["NGB_ICALL_SITES_OUT"], "w") as fh:
                fh.write(dv.HEADER + "\n" + "".join("%08x %d %08x %d %d\n" % r for r in rows))
            return subprocess.CompletedProcess(cmd, 0)
        return run

    def test_records_and_merges_outside_the_repo(self):
        from ngbtool import icallsites
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "icall", "icall_sites.txt")
            s = icallsites.record(["harness"], out, run=self.fake_run([(0x2000B, 0, 0x10010, 3, 1)]), log=lambda m: None)
            self.assertEqual((s.sites, s.calls), (1, 3))
            s = icallsites.record(["harness"], out, merge=True, log=lambda m: None,
                                  run=self.fake_run([(0x2000B, 0, 0x10010, 2, 1), (0x2000B, 0, 0xFE000010, 5, 1)]))
            self.assertEqual((s.sites, s.calls, s.kernel_calls, s.low_arity_sites), (1, 10, 5, 1))
            self.assertFalse(os.path.exists(out + ".run"))
            self.assertIn("monomorphic 0 sites", icallsites.describe(s))

    def test_refuses_a_path_in_the_repository(self):
        from ngbtool import icallsites, paths
        with self.assertRaises(paths.OutsideRepoError):
            icallsites.record(["harness"], os.path.join(ROOT, "icall_sites.txt"), run=self.fake_run([]))

    def test_a_harness_without_the_hook_is_an_error(self):
        from ngbtool import icallsites
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(dv.DevirtError):
                icallsites.record(["harness"], os.path.join(d, "s.txt"), log=lambda m: None,
                                  run=lambda cmd, env: subprocess.CompletedProcess(cmd, 0))


# ---- differential --------------------------------------------------------------------------------------------

def generate(seed: int, nfuncs: int) -> str:
    """Lifted-style callers: two indirect calls through a guest table (arity by mask: 1, 2, 4 or 8 slots), then one
    indirect tail jump in one of the lifter's three shapes. Addresses stay inside the driver's buffer."""
    r = random.Random(seed)
    out = ['#include "dv_funcs.h"', ""]
    for i in range(nfuncs):
        va = 0x00020000 + 0x100 * i
        out += ["/* caller %d */" % i, "void sub_%08X(void)" % va, "{", "    RECOMP_ENTRY(0x%08Xu);" % va]
        for c in range(2):
            mask = r.choice((0, 1, 3, 7))
            table = 0x6000 + 0x20 * r.randrange(4)
            reg = r.choice(("ecx", "esi", "ebx"))
            site, ret = va + 0x10 + 0x20 * c, va + 0x18 + 0x20 * c
            out += ["    eax = eax + 0x%Xu;" % r.getrandbits(8),
                    "    { uint32_t _icall_esp = g_esp;",
                    "    PUSH32(esp, edi);",
                    "    { uint32_t _icall_target = MEM32(((%s & %du) << 2) + 0x%Xu); PUSH32(esp, 0x%08Xu); "
                    "RECOMP_ICALL_SAFE_AT(_icall_target, _icall_esp, 0x%08Xu); } /* indirect call */"
                    % (reg, mask, table, ret, site),
                    "    }", "", "loc_%08X: ;" % ret,
                    "    esp = esp + 4u;", "    ecx = ecx ^ eax;",
                    "    if (CMP_EQ(edx & 3u, 0u)) goto loc_%08X;" % (va + 0xF0)]
        mask = r.choice((0, 1, 3, 7))
        table = 0x6000 + 0x20 * r.randrange(4)
        shape = r.randrange(3)
        if shape == 0:
            out.append("    RECOMP_ITAIL(MEM32(((edx & %du) << 2) + 0x%Xu)); return; /* indirect tail jmp */"
                       % (mask, table))
        elif shape == 1:
            out += ["    eax = MEM32(((ebx & %du) << 2) + 0x%Xu);" % (mask, table),
                    "    RECOMP_ITAIL(eax); return; /* indirect tail jmp */"]
        else:
            out += ["    { uint32_t _jt = MEM32(((esi & %du) << 2) + 0x%Xu);" % (mask, table),
                    "    if (_jt == 0x00010000u) goto loc_%08X;" % (va + 0xF0),
                    "    RECOMP_ITAIL(_jt); return; }"]
        out += ["", "loc_%08X: ;" % (va + 0xF0), "    eax = eax + 1u;", "    edi = edi ^ ecx;", "}", ""]
    return "\n".join(out)


def write_lift(gen: str, seed: int, nfuncs: int) -> None:
    os.makedirs(gen)
    shutil.copy(os.path.join(RP_FIX, "rp_types.h"), gen)
    shutil.copy(os.path.join(FIX, "dv_types.h"), gen)
    callers = [0x00020000 + 0x100 * i for i in range(nfuncs)]
    with open(os.path.join(gen, "dv_funcs.h"), "w") as fh:
        fh.write("".join("void %s(void);\n" % (FN % v) for v in CALLEES + callers))
    with open(os.path.join(gen, "recomp_dispatch.c"), "w") as fh:
        fh.write('#include "dv_funcs.h"\n#include <stddef.h>\n'
                 "typedef struct { uint32_t xbox_va; recomp_func_t func; } recomp_entry_t;\n"
                 "static const recomp_entry_t g_recomp_table[] = {\n")
        for v in sorted(CALLEES + callers):
            fh.write("    { 0x%08Xu, (recomp_func_t)%s },\n" % (v, FN % v))
        fh.write("};\nrecomp_func_t recomp_lookup(uint32_t va)\n{\n"
                 "    size_t lo = 0, hi = sizeof g_recomp_table / sizeof g_recomp_table[0];\n"
                 "    while (lo < hi) { size_t mid = lo + (hi - lo) / 2;\n"
                 "        if (g_recomp_table[mid].xbox_va < va) lo = mid + 1;\n"
                 "        else if (g_recomp_table[mid].xbox_va > va) hi = mid;\n"
                 "        else return g_recomp_table[mid].func; }\n    return NULL;\n}\n"
                 "recomp_func_t dv_funcs[] = {%s};\nconst unsigned dv_nfuncs = %d;\n"
                 % (", ".join(FN % v for v in callers), nfuncs))
    with open(os.path.join(gen, "recomp_0000.c"), "w") as fh:
        fh.write(generate(seed, nfuncs))


def _cc():
    return shutil.which(os.environ.get("CC") or "cc")


@unittest.skipUnless(_cc(), "no C compiler")
class Differential(unittest.TestCase):
    def build(self, d: str, gen: str, name: str, opt: str) -> str:
        cc = _cc()
        flags = ["-std=gnu11", opt, "-w", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv", "-I" + RT,
                 "-I" + gen, "-I" + RP_FIX, '-DNGB_GEN_TYPES_H="dv_types.h"']
        objs = []
        for src in ("recomp_0000.c", "recomp_dispatch.c"):
            o = os.path.join(d, "%s-%s.o" % (name, src))
            subprocess.run([cc] + flags + ["-include", os.path.join(RT, "ngb_gen_prelude.h"), "-c",
                                           os.path.join(gen, src), "-o", o], check=True)
            objs.append(o)
        drv = os.path.join(d, "%s-drv.o" % name)
        subprocess.run([cc, "-std=gnu11", "-O1", "-w", "-I" + gen, "-I" + RP_FIX, "-I" + RT, "-c",
                        os.path.join(FIX, "dv_driver.c"), "-o", drv], check=True)
        exe = os.path.join(d, name + ".bin")
        subprocess.run([cc] + objs + [drv, "-lm", "-o", exe], check=True, stderr=subprocess.DEVNULL)
        return exe

    @staticmethod
    def run_exe(exe: str, *args) -> tuple:
        p = subprocess.run([exe] + list(args), check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        return p.stdout, int(re.search(rb"generic (\d+)", p.stderr).group(1))

    def test_record_devirtualise_and_compare(self):
        for seed, nfuncs, opt in ((1, 24, "-O1"), (2, 24, "-O2"), (3, 16, "-O0")):
            with tempfile.TemporaryDirectory() as d:
                gen = os.path.join(d, "gen")
                write_lift(gen, seed, nfuncs)
                # 1. the stage without a target set: recording hooks only
                rec = os.path.join(d, "rec")
                st0 = dv.apply(gen, rec, None)
                self.assertEqual((st0["call_sites"], st0["tail_sites"], st0["arms"]), (2 * nfuncs, nfuncs, 0))
                table = os.path.join(d, "sites.txt")
                self.run_exe(self.build(d, rec, "rec", opt), "8", "record", table)
                sites = dv.load_sites(table)
                self.assertGreater(len(sites), nfuncs)
                # 2. with it: guarded arms
                dvd = os.path.join(d, "dv")
                opts = dv.Options(poly_top=(seed == 2))
                st = dv.apply(gen, dvd, sites, opts)
                self.assertGreater(st["call_sites_armed"], 0)
                self.assertGreater(st["tail_sites_armed"], 0)
                if seed != 2:
                    self.assertGreater(st["poly"], 0, "the 8-slot sites stay generic")
                self.assertEqual(st["unmatched_sites"], 0)
                # idempotent: once more on its own output, and again from the lift
                again = os.path.join(d, "dv2")
                dv.apply(dvd, again, sites, opts)
                dv.apply(gen, os.path.join(d, "dv3"), sites, opts)
                for other in (again, os.path.join(d, "dv3")):
                    with open(os.path.join(dvd, "recomp_0000.c")) as a, open(os.path.join(other, "recomp_0000.c")) as b:
                        self.assertEqual(a.read(), b.read())
                # 3. composed with register promotion
                prom = os.path.join(d, "prom")
                pst = rp.apply(dvd, prom, rp.Options(min_ratio=0))
                self.assertEqual(pst["promoted"], nfuncs)
                base, n_base = self.run_exe(self.build(d, gen, "orig", opt), "24", "test")
                for name, tree in (("dv", dvd), ("prom", prom)):
                    out, n = self.run_exe(self.build(d, tree, name, opt), "24", "test")
                    self.assertEqual(out.count(b"\n"), nfuncs * 24)
                    self.assertEqual(base, out, "seed %d %s %s: devirtualised run differs" % (seed, opt, name))
                    self.assertLess(n, n_base, "%s: the arms should take calls off the generic path" % name)

    def test_a_wrong_arm_is_detected(self):
        # The driver must notice an arm that calls the wrong function: point an arm's symbol at another callee.
        with tempfile.TemporaryDirectory() as d:
            gen = os.path.join(d, "gen")
            write_lift(gen, 5, 12)
            rec = os.path.join(d, "rec")
            dv.apply(gen, rec, None)
            table = os.path.join(d, "sites.txt")
            self.run_exe(self.build(d, rec, "rec", "-O1"), "4", "record", table)
            dvd = os.path.join(d, "dv")
            dv.apply(gen, dvd, dv.load_sites(table))
            path = os.path.join(dvd, "recomp_0000.c")
            with open(path) as fh:
                text = fh.read()
            bad = text.replace("0x00010010u, sub_00010010)", "0x00010010u, sub_00010020)")
            self.assertNotEqual(bad, text)
            with open(path, "w") as fh:
                fh.write(bad)
            base, _ = self.run_exe(self.build(d, gen, "orig", "-O1"), "16", "test")
            out, _ = self.run_exe(self.build(d, dvd, "bad", "-O1"), "16", "test")
            self.assertNotEqual(base, out)

    def test_tail_arm_is_a_direct_jump(self):
        # A taken tail arm is the lifter's `call; return;`, which the compiler emits as a direct branch at -O2.
        with tempfile.TemporaryDirectory() as d:
            gen = os.path.join(d, "gen")
            os.makedirs(gen)
            shutil.copy(os.path.join(RP_FIX, "rp_types.h"), gen)
            shutil.copy(os.path.join(FIX, "dv_types.h"), gen)
            with open(os.path.join(gen, "recomp_dispatch.c"), "w") as fh:
                fh.write("{ 0x00010030u, (recomp_func_t)sub_00010030 },\n")
            with open(os.path.join(gen, "recomp_0000.c"), "w") as fh:
                fh.write("void sub_00010030(void);\nvoid sub_00020000(void)\n{\n    RECOMP_ENTRY(0x00020000u);\n"
                         "    eax = MEM32(0x6000u);\n    RECOMP_ITAIL(eax); return; /* indirect tail jmp */\n}\n")
            dvd = os.path.join(d, "dv")
            dv.apply(gen, dvd, sites_of([(0x20000, 1, 0x10030, 10, 1)]))
            asm = os.path.join(d, "a.s")
            subprocess.run([_cc(), "-std=gnu11", "-O2", "-w", "-fno-strict-aliasing", "-fwrapv", "-I" + RT, "-I" + dvd,
                            "-I" + RP_FIX, '-DNGB_GEN_TYPES_H="dv_types.h"', "-include",
                            os.path.join(RT, "ngb_gen_prelude.h"), "-S", os.path.join(dvd, "recomp_0000.c"), "-o",
                            asm], check=True)
            with open(asm) as fh:
                text = fh.read()
            self.assertRegex(text, r"\b(?:b|jmp)\s+_?sub_00010030\b", "the tail arm should be a sibling call")


if __name__ == "__main__":
    unittest.main()
