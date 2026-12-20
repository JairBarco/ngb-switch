"""x87 precision-control test hoisted (tools/ngbtool/fphoist.py, ADR 0041 R6) on synthetic lifted-style C only."""
from __future__ import annotations

import unittest

from ngbtool import fphoist as fh

SRC = """void sub_00010000(void)
{
    RECOMP_ENTRY(0x00010000u);
    uint32_t ngb_r_eax = g_eax;
loc_00010000: ;
    fp_top() = RECOMP_FP_PC(fp_top() + ngb_u2f(ngb_gld32o(ngb_r_eax, 0x4))); /* fadd */
    { g_eax = ngb_r_eax; RECOMP_ABI_CALL(0x00020000u, sub_00020000); ngb_r_eax = g_eax; }
    g_fp_control_word = NGB_STK_MEM16(ngb_r_esp); /* fldcw */
    fp_top() = RECOMP_FP_PC(sqrt(fp_top())); /* fsqrt */
    if (CMP_NE(_fa, _fb)) goto loc_00010000;
}
"""


class FpHoist(unittest.TestCase):
    def test_rewrite(self):
        out, n = fh.apply_text(SRC)
        self.assertEqual(n, 1)
        self.assertIn("RECOMP_ENTRY(0x00010000u);\n    " + fh.DECL + "\n", out)
        self.assertNotIn("RECOMP_FP_PC(", out)
        self.assertEqual(out.count("NGB_FP_PC("), 2)
        self.assertIn("loc_00010000: ;" + fh.REFRESH + "\n", out)
        self.assertIn("sub_00020000);" + fh.REFRESH + " ngb_r_eax = g_eax; }", out)
        self.assertIn("NGB_STK_MEM16(ngb_r_esp);" + fh.REFRESH + " /* fldcw */", out)
        self.assertNotIn("sqrt(fp_top()));" + fh.REFRESH, out)  # pure helpers do not refresh

    def test_register_minus_displacement_accessors_are_pure(self):
        src = SRC.replace("/* fsqrt */", "/* fsqrt */\n    ngb_gst32m(ngb_r_eax, 0x8, ngb_gld32m(ngb_r_eax, 0x4));")
        out, _ = fh.apply_text(src)
        self.assertIn("ngb_gld32m(ngb_r_eax, 0x4));\n", out)  # no control-word refresh after them

    def test_idempotent(self):
        once, _ = fh.apply_text(SRC)
        self.assertEqual(fh.apply_text(once), (once, 0))

    def test_functions_without_rounding_untouched(self):
        src = "void sub_1(void)\n{\n    RECOMP_ENTRY(1);\n    sub_2();\n}\n"
        self.assertEqual(fh.apply_text(src), (src, 0))

    def test_unsafe_placement_leaves_function(self):
        for stmt in ("if (c) sub_2(); else x = 1;", "RECOMP_ABI_CALL(0x2u,"):
            src = "void sub_1(void)\n{\n    RECOMP_ENTRY(1);\n    %s\n    fp_top() = RECOMP_FP_PC(1.0);\n}\n" % stmt
            self.assertEqual(fh.apply_text(src), (src, 0))


if __name__ == "__main__":
    unittest.main()
