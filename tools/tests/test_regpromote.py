"""Register promotion pass (tools/ngbtool/regpromote.py, ADR 0030 item 5) on synthetic lifted-style C only.

Unit tests check the transformation of small hand-written functions (sync points, publish and reload placement,
the shapes that leave a function unchanged, the header purity scan). The differential test generates random
lifted-style functions (regpromote_fuzz.py), runs the pass, compiles the original and the promoted file each with
tests/fixtures/regpromote/rp_driver.c and the real prelude, runs both on random registers and memory, and requires
identical output; the same test with the publish or the reload deliberately dropped must differ, which shows the
driver detects a missed sync point. Needs a C compiler (CC, default cc); skipped without one.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest

from ngbtool import regpromote as rp
from tests import regpromote_fuzz

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FIX = os.path.join(ROOT, "tests", "fixtures", "regpromote")
RT = os.path.join(ROOT, "src", "recomp_rt")

with open(os.path.join(FIX, "rp_types.h"), encoding="utf-8") as _fh:
    HEADER = _fh.read()
PURE, LVALUES = rp.pure_calls([HEADER])


def transform(body: str, **kw) -> rp.FuncResult:
    lines = ["    RECOMP_ENTRY(0x1000u);"] + body.strip("\n").split("\n")
    kw.setdefault("x87", True)
    return rp.transform_function("f", lines, PURE, LVALUES, rp.Options(min_ratio=0, **kw))


class PurityScan(unittest.TestCase):
    def test_calls_and_register_macros_are_sync_points(self):
        for name in ("RECOMP_ABI_CALL", "RECOMP_ICALL_SAFE_AT", "RECOMP_ITAIL", "RECOMP_UNIMPL", "RECOMP_SPIN"):
            self.assertNotIn(name, PURE, name)
        for name in ("MEM32", "PUSH32", "POP32", "SET_LO8", "CMP_EQ", "RECOMP_FP_PC", "RECOMP_FCMP", "XMM_MEM",
                     "XMM_ADD", "XMM_LOAD_LOW", "recomp_fist32", "memmove"):
            self.assertIn(name, PURE, name)
        self.assertEqual(LVALUES["PUSH32"], frozenset((0,)))
        self.assertEqual(LVALUES["POP32"], frozenset((0, 1)))
        self.assertIn(0, LVALUES["XMM_LOAD_LOW"])

    def test_cast_is_not_a_call_but_an_expression_call_is(self):
        self.assertFalse(rp.calls_through_expression("eax = (uint32_t)(int32_t)(ecx);"))
        self.assertTrue(rp.calls_through_expression("(fn)();"))
        self.assertTrue(rp.calls_through_expression("x = fn(a);", ["fn"]))

    def test_macro_generated_helpers_and_intrinsics_are_pure(self):
        # The toolkit defines most MMX helpers through a macro invocation per name, and their x86-64 variant calls
        # SSE2 intrinsics: both must be known, or every MMX statement is a sync point.
        hdr = """
#define DEF2(NAME, OP) \\
    static inline T NAME(T a, T b) { return FROM(OP(A(a), A(b))); }
#define DEFL(NAME, N, EXPR) \\
    static inline T NAME(T a, T b) { T r; int i; \\
        for (i = 0; i < (N); i++) r.w[i] = (EXPR); return r; }
#define FROM(x) (x)
#define A(x) (x)
#if X86
DEF2(H_ADD, _mm_add_epi16)
#else
DEFL(H_ADD, 4, (int16_t)(a.w[i] + b.w[i]))
#endif
DEFL(H_SAT, 4,
     sat((int32_t)a.w[i] + b.w[i]))
DEFL(H_REG, 4, (int16_t)(a.w[i] + g_eax))
static inline int sat(int v) { return v; }
static inline int H_PICK(int v) {
#if defined(X86) || defined(__x86_64__)
    return _mm_cvtsi128_si32(_mm_set1_epi32(v));
#else
    return v;
#endif
}
"""
        pure, _ = rp.pure_calls([hdr])
        for name in ("H_ADD", "H_SAT", "H_PICK", "_mm_add_epi16"):
            self.assertIn(name, pure, name)
        self.assertNotIn("H_REG", pure, "a generated helper that names a register stays a sync point")
        self.assertIn("MMX_PADDW", PURE)
        self.assertIn("MMX_PSRAW", PURE)

    def test_direct_mmio_is_a_sync_point_guarded_is_not(self):
        self.assertNotIn("ngb_mst32", PURE)
        self.assertIn("ngb_gst32", PURE)


class Transform(unittest.TestCase):
    def test_call_is_wrapped_in_publish_and_reload(self):
        r = transform("""
loc_1: ;
    eax = ecx + 1;
    PUSH32(esp, eax);
    PUSH32(esp, 0x10u); RECOMP_ABI_CALL(0x20u, cb_0); /* call */
    ecx = eax;
""")
        self.assertTrue(r.promoted)
        text = "\n".join(r.text)
        call = [i for i, l in enumerate(r.text) if "RECOMP_ABI_CALL" in l][0]
        self.assertIn("PUSH32(esp, 0x10u)", r.text[call], "a sync statement keeps the block's names")
        self.assertIn("g_eax = ngb_r_eax;", r.text[call - 1])
        self.assertIn("g_esp = ngb_r_esp;", r.text[call - 1])
        self.assertIn("ngb_r_eax = g_eax;", r.text[call + 1])
        self.assertIn("ngb_r_eax = ngb_r_ecx + 1;", text)
        self.assertIn("ngb_r_ecx = ngb_r_eax;", text)

    def test_goto_in_a_sync_statement_reloads_first(self):
        r = transform("""
    { uint32_t _jt = eax & 1u;
    if (_jt == 0u) goto loc_2;
    if (_jt == 1u) { RECOMP_SPIN(1u); goto loc_2; }
    eax = eax + 1;
    g_seh_ebp = ebp; RECOMP_ITAIL(_jt); return; }
loc_2: ;
    ecx = eax;
""")
        self.assertTrue(r.promoted, r.reason)
        plain, spin = [l for l in r.text if "goto loc_2" in l]
        self.assertNotIn("g_eax", plain, "no call before it: the locals are current")
        self.assertIn("{ ngb_r_eax = g_eax; goto loc_2; }", spin)
        tail = [i for i, l in enumerate(r.text) if "RECOMP_ITAIL" in l][0]
        self.assertIn("g_eax = ngb_r_eax;", r.text[tail - 1], "the publish goes inside the block")

    def test_return_publishes(self):
        r = transform("""
    eax = 5;
    if (CMP_EQ(ecx, 0u)) return;
    ecx = 2;
""")
        ret = [l for l in r.text if "return" in l][0]
        self.assertIn("{ g_eax = ngb_r_eax; return; }", ret, "only what was written is published")
        self.assertIn("g_eax = ngb_r_eax; g_ecx = ngb_r_ecx;", r.text[-1], "falling off the end publishes")

    def test_dead_register_is_not_reloaded_and_never_published_stale(self):
        r = transform("""
    eax = 1;
    RECOMP_SPIN(1u);
    if (CMP_EQ(ecx, 0u)) goto loc_3;
    eax = 2;
loc_3: ;
    ecx = 3;
""")
        spin = [i for i, l in enumerate(r.text) if "RECOMP_SPIN" in l][0]
        # eax is live after the call along the path that skips `eax = 2` (the exit publishes it), so it is reloaded
        self.assertIn("ngb_r_eax = g_eax;", r.text[spin + 1])
        r = transform("""
    eax = 1;
    RECOMP_SPIN(1u);
    eax = 2;
""")
        spin = [i for i, l in enumerate(r.text) if "RECOMP_SPIN" in l][0]
        self.assertNotIn("= g_eax", r.text[spin + 1], "overwritten before any read: no reload")

    def test_read_only_register_is_not_published(self):
        r = transform("""
    eax = MEM32(esi + 4);
    RECOMP_SPIN(0x10u);
""")
        pub = [l for l in r.text if "RECOMP_SPIN" in l]
        before = r.text[r.text.index(pub[0]) - 1]
        self.assertIn("g_eax = ngb_r_eax;", before)
        self.assertNotIn("g_esi =", before)

    def test_xmm_becomes_vector_locals(self):
        r = transform("""
    xmm1 = XMM_MUL(xmm1, XMM_MEM(eax)); /* mulps */
    xmm1.f[0] = xmm1.f[0] + xmm2.f[0];
""")
        text = "\n".join(r.text)
        self.assertIn("ngb_x_1 = NGB_V_MUL(ngb_x_1, NGB_V_MEM(ngb_r_eax)); /* mulps */", text)
        self.assertIn("ngb_x_1[0] = ngb_x_1[0] + ngb_x_2[0];", text)
        self.assertIn("ngb_v4f ngb_x_2 = NGB_V_FROM_REG(g_xmm2);", text)
        self.assertIn("g_xmm1 = NGB_V_TO_REG(ngb_x_1);", text)
        self.assertNotIn("g_xmm2 = ", text, "xmm2 is only read")

    def test_mmx_becomes_locals(self):
        r = transform("""
    mm1 = MMX_PADDW(mm1, MMX_MEM(eax + 8)); /* paddw */
    mm2 = MMX_PACKUSWB(mm1, mm1); /* packuswb */
    MEM32(ecx) = (uint32_t)(mm2.ud[0]); /* movd */
    eax = MMX_PEXTRW(mm3, 0u); /* pextrw */
""")
        self.assertTrue(r.classes[3])
        self.assertEqual(r.sync_units, 0, "MMX helpers are not sync points")
        text = "\n".join(r.text)
        self.assertIn("ngb_m_1 = MMX_PADDW(ngb_m_1, MMX_MEM(ngb_r_eax + 8)); /* paddw */", text)
        self.assertIn("MEM32(ngb_r_ecx) = (uint32_t)(ngb_m_2.ud[0]);", text)
        self.assertIn("RecompMmx ngb_m_3 = g_mm3;", text)
        self.assertIn("g_mm1 = ngb_m_1;", text)
        self.assertNotIn("g_mm3 = ", text, "mm3 is only read")
        r = transform("    mm0.uw[2] = (uint16_t)eax;\n    eax = ecx;\n")
        self.assertIn("g_mm0 = ngb_m_0;", "\n".join(r.text), "a lane write publishes")
        self.assertFalse(transform("    mm0 = MMX_PADDW(mm0, mm1);\n", mmx=False).classes[3])

    def test_x87_needs_the_canonical_macros(self):
        body = regpromote_fuzz.X87_DEFINES + """
    fp_push((double)MEMF(eax));
    fp_top() = RECOMP_FP_PC(fp_top() * fp_st1());
    g_fp_cmp = RECOMP_FCMP(fp_top(), fp_st1()); fp_pop();
"""
        r = transform(body)
        self.assertTrue(r.classes[2])
        text = "\n".join(r.text)
        self.assertIn("NGB_FP_PUSH((double)MEMF(ngb_r_eax));", text)
        self.assertIn("ngb_f_cmp = RECOMP_FCMP(NGB_FP_TOP(), NGB_FP_ST1()); NGB_FP_POP();", text)
        r = transform(body.replace("& 7u; \\", "& 7; \\", 1))
        self.assertFalse(r.classes[2], "a different fp_push leaves the x87 stack in the block")

    def test_unhandled_shapes_leave_the_function_unchanged(self):
        cases = {
            "address of a register": "    p = &eax;\n    eax = 1;\n",
            "label inside a sync statement": "    if (eax) { RECOMP_SPIN(1u); }\n    else\nloc_9: eax = 1;\n",
            "break/continue/case in a sync statement": "    for (;;) { RECOMP_SPIN(1u); break; }\n    eax = 1;\n",
            "sync statement closes an outer block": "    { eax = 1;\n    RECOMP_SPIN(1u); } eax = 2;\n",
        }
        for why, body in cases.items():
            r = transform(body)
            self.assertFalse(r.promoted, why)
            self.assertIn(why, r.reason)
        self.assertFalse(transform("    eax = 1;\n    p = &(xmm0);\n").promoted)
        self.assertTrue(transform("    eax = ecx & edx;\n    eax = eax && ecx;\n").promoted, "binary & is fine")

    def test_lane_view_other_than_f_keeps_xmm_in_the_block(self):
        r = transform("    xmm0.u[1] = eax;\n    eax = ecx;\n")
        self.assertTrue(r.promoted)
        self.assertFalse(r.classes[1])
        self.assertIn("xmm0.u[1] = ngb_r_eax;", "\n".join(r.text))

    def test_skipped_block_with_a_call_still_publishes(self):
        r = transform("""
    eax = ecx + 1;
    if (CMP_EQ(edx, 0u)) {
    PUSH32(esp, 0x10u); RECOMP_ABI_CALL(0x20u, cb_0); /* call */
    }
    ebx = eax;
    return;
""")
        ret = [l for l in r.text if "return" in l][0]
        self.assertIn("g_eax = ngb_r_eax;", ret, "the path that skips the call still has eax dirty")
        r = transform("""
    RECOMP_SPIN(1u);
    if (CMP_EQ(edx, 0u)) {
    eax = 5;
    }
    RECOMP_SPIN(2u);
""")
        spin = [i for i, l in enumerate(r.text) if "RECOMP_SPIN(1u)" in l][0]
        self.assertIn("ngb_r_eax = g_eax;", r.text[spin + 1], "eax is published on the path that skips the write")
        self.assertFalse(transform("    switch (eax) { case 0: ecx = 1; break; }\n    eax = 2;\n").promoted)

    def test_apply_refuses_to_write_over_the_lift(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(rp.RegPromoteError):
                rp.apply(d, d)


def _cc():
    cc = os.environ.get("CC") or "cc"
    return shutil.which(cc)


@unittest.skipUnless(_cc(), "no C compiler")
class Differential(unittest.TestCase):
    """Original against promoted on random inputs; a dropped publish or reload must show."""

    def run_pair(self, seed: int, nfuncs: int, opt: str, **kw) -> tuple:
        cc = _cc()
        with tempfile.TemporaryDirectory() as d:
            gen, out = os.path.join(d, "gen"), os.path.join(d, "out")
            os.makedirs(gen)
            shutil.copy(os.path.join(FIX, "rp_types.h"), gen)
            with open(os.path.join(gen, "recomp_0000.c"), "w", encoding="utf-8") as fh:
                fh.write(regpromote_fuzz.generate(seed, nfuncs))
            kw.setdefault("x87", True)
            stats = rp.apply(gen, out, rp.Options(min_ratio=0, **kw))
            drv = os.path.join(d, "drv.o")
            subprocess.run([cc, "-std=gnu11", "-O1", "-w", "-I" + RT, "-I" + FIX, "-c",
                            os.path.join(FIX, "rp_driver.c"), "-o", drv], check=True)
            results = []
            for v in (gen, out):
                obj, exe = v + ".o", v + ".bin"
                subprocess.run([cc, "-std=gnu11", opt, "-w", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv",
                                "-I" + RT, "-I" + gen, '-DNGB_GEN_TYPES_H="rp_types.h"', "-include",
                                os.path.join(RT, "ngb_gen_prelude.h"), "-c", os.path.join(v, "recomp_0000.c"), "-o",
                                obj], check=True)
                subprocess.run([cc, obj, drv, "-lm", "-o", exe], check=True, stderr=subprocess.DEVNULL)
                results.append(subprocess.run([exe, "16"], check=True, stdout=subprocess.PIPE).stdout)
            return results[0], results[1], stats

    def test_promoted_equals_original(self):
        for seed, opt in ((11, "-O0"), (12, "-O2"), (13, "-O1")):
            a, b, stats = self.run_pair(seed, 30, opt)
            self.assertEqual(stats["promoted"], 30)
            self.assertGreater(stats["xmm"], 0)
            self.assertGreater(stats["mmx"], 0)
            self.assertGreater(stats["x87"], 0)
            self.assertEqual(a.count(b"\n"), 30 * 16)
            self.assertEqual(a, b, "seed %d %s: promoted run differs from the original" % (seed, opt))

    def test_dropped_publish_or_reload_is_detected(self):
        for kw in ({"fault_drop_publish": True}, {"fault_drop_reload": True}):
            a, b, _ = self.run_pair(21, 20, "-O1", **kw)
            diff = sum(1 for x, y in zip(a.split(b"\n"), b.split(b"\n")) if x != y)
            self.assertGreater(diff, 20 * 16 // 4, kw)

    def test_one_register_dropped_is_detected(self):
        # Finer than dropping every publish or reload: a single register class member, one at a time.
        for kw in ({"fault_drop_publish": True, "fault_only": "eax"}, {"fault_drop_reload": True, "fault_only": "esi"},
                   {"fault_drop_publish": True, "fault_only": "xmm1"}, {"fault_drop_reload": True, "fault_only": "esp"},
                   {"fault_drop_publish": True, "fault_only": "mm2"}, {"fault_drop_reload": True, "fault_only": "mm6"}):
            a, b, _ = self.run_pair(22, 20, "-O1", **kw)
            self.assertNotEqual(a, b, kw)

    def test_blocks_are_skipped_looped_and_left(self):
        # Multi-line braced blocks around plain writes and calls (if, if/else, while with break): the statement
        # graph must include the paths that skip, repeat or leave them.
        for seed in (31, 32, 33):
            a, b, _ = self.run_pair(seed, 30, "-O1")
            self.assertEqual(a, b, "seed %d" % seed)


if __name__ == "__main__":
    unittest.main()
