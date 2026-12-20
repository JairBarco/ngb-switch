"""Guarded accesses split into register and displacement (tools/ngbtool/rangebase.py, ADR 0041 R3b); synthetic C."""
from __future__ import annotations

import os
import tempfile
import unittest

from ngbtool import rangebase as rb


class RangeBase(unittest.TestCase):
    def check(self, src, want, n):
        self.assertEqual(rb.apply_text(src), (want, n))

    def test_register_plus_literal(self):
        self.check("x = ngb_gld32(ngb_r_esi + 0x10);", "x = ngb_gld32o(ngb_r_esi, 0x10);", 1)
        self.check("x = ngb_gld16(ngb_r_eax + 65535u);", "x = ngb_gld16o(ngb_r_eax, 0xFFFF);", 1)
        self.check("ngb_gst8(ngb_r_ebx, (uint8_t)(v));", "ngb_gst8o(ngb_r_ebx, 0, (uint8_t)(v));", 1)
        self.check("ngb_gst64(g_esi + 8, q);", "ngb_gst64o(g_esi, 0x8, q);", 1)

    def test_negative_displacement(self):
        self.check("x = ngb_gld32(ngb_r_ebp + -16);", "x = ngb_gld32m(ngb_r_ebp, 0x10);", 1)
        self.check("ngb_gst8(ngb_r_ebp + -0x4, (uint8_t)(v));", "ngb_gst8m(ngb_r_ebp, 0x4, (uint8_t)(v));", 1)
        self.check("x = ngb_gld16(ngb_r_eax + - 65536u);", "x = ngb_gld16m(ngb_r_eax, 0x10000);", 1)
        self.check("x = ngb_gld16(ngb_r_eax + -0);", "x = ngb_gld16o(ngb_r_eax, 0);", 1)

    def test_nested(self):
        self.check("ngb_gst32(ngb_r_eax + 0x8u, ngb_gld32(ngb_r_ecx + 4));",
                   "ngb_gst32o(ngb_r_eax, 0x8, ngb_gld32o(ngb_r_ecx, 0x4));", 2)

    def test_left_alone(self):
        for s in ("ngb_gld16(ngb_r_eax + 65536)", "ngb_gld32(ngb_r_eax + -65537)", "ngb_gld32(ngb_r_eax + ngb_r_ecx*4)",
                  "ngb_gld32(f(x))", "ngb_gld32((uint32_t)(ngb_r_eax))", "ngb_gld32(ngb_r_eax + 4 * 2)",
                  "ngb_mld32(0xFD000000u)", "MEM32(ngb_r_eax + 4)", "ngb_gld32o(ngb_r_esi, 0x10)"):
            self.check(s, s, 0)

    def test_dir_in_place_idempotent(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "recomp_0000.c")
            with open(p, "w") as fh:
                fh.write("void sub_1(void)\n{\n    ngb_r_eax = ngb_gld32(ngb_r_esi + 4);\n}\n")
            self.assertEqual(rb.apply_dir(d), {"range_base_sites": 1})
            self.assertEqual(rb.apply_dir(d), {"range_base_sites": 0})
            with open(p) as fh:
                self.assertIn("ngb_gld32o(ngb_r_esi, 0x4)", fh.read())


if __name__ == "__main__":
    unittest.main()
