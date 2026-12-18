"""Callee-saved reloads after direct calls (tools/ngbtool/csreload.py, ADR 0041 R5) on synthetic lifted-style C."""
from __future__ import annotations

import os
import tempfile
import unittest

from ngbtool import csreload as cs

CALLEES = """void sub_00020000(void)
{
    RECOMP_ENTRY(0x00020000u);
    PUSH32(ngb_r_esp, ngb_r_esi);
    ngb_r_esi = ngb_r_ecx;
    POP32(ngb_r_esp, ngb_r_esi);
}

void sub_00030000(void)
{
    RECOMP_ENTRY(0x00030000u);
    POP32(ngb_r_esp, ngb_r_edi);
    POP32(ngb_r_esp, ngb_r_esi);
    POP32(ngb_r_esp, ngb_r_ebx);
}

void sub_00040000(void)
{
    RECOMP_ENTRY(0x00040000u);
    ngb_r_ebx = 0;
    g_ebx = ngb_r_ebx;
}
"""

CALLER = """void sub_00010000(void)
{
    RECOMP_ENTRY(0x00010000u);
    PUSH32(esp, 0x00010005u); RECOMP_ABI_CALL(0x00020000u, sub_00020000); /* call */
    ngb_r_eax = g_eax; ngb_r_ebx = g_ebx; ngb_r_esp = g_esp; ngb_r_esi = g_esi; ngb_r_edi = g_edi;
    PUSH32(esp, 0x0001000Au); RECOMP_ABI_CALL(0x00030000u, sub_00030000); /* SEH-epilogue shape */
    ngb_r_ebx = g_ebx; ngb_r_esi = g_esi; ngb_r_edi = g_edi;
    PUSH32(esp, 0x0001000Fu); RECOMP_ABI_CALL(0x00040000u, sub_00040000); /* writes ebx, never saves it */
    ngb_r_ebx = g_ebx; ngb_r_esi = g_esi;
    if (c) { g_eax = ngb_r_eax; RECOMP_ABI_CALL(0x00020000u, sub_00020000); ngb_r_esi = g_esi; goto loc_1; }
    PUSH32(esp, 0x00010014u); RECOMP_ABI_CALL(0x00050000u, sub_00050000); /* hook wrapper: not a chunk function */
    ngb_r_esi = g_esi;
    RECOMP_ITAIL(ngb_r_eax);
    ngb_r_esi = g_esi;
}
"""


class CsReload(unittest.TestCase):
    def setUp(self):
        self.keeps = cs.scan_callees({"recomp_0001.c": CALLEES})

    def test_static_rule(self):
        self.assertEqual(self.keeps["sub_00020000"], {"ebx", "esi", "edi"})
        self.assertEqual(self.keeps["sub_00030000"], set())
        self.assertEqual(self.keeps["sub_00040000"], {"esi", "edi"})

    def test_rewrite(self):
        out, n = cs.apply_text(CALLER, self.keeps)
        lines = out.split("\n")
        self.assertEqual(n, 3 + 1 + 1)
        self.assertIn("ngb_r_eax = g_eax; NGB_CS_RELOAD(ngb_r_ebx, g_ebx); ngb_r_esp = g_esp; "
                      "NGB_CS_RELOAD(ngb_r_esi, g_esi); NGB_CS_RELOAD(ngb_r_edi, g_edi);", lines[4])
        self.assertEqual(lines[6], "    ngb_r_ebx = g_ebx; ngb_r_esi = g_esi; ngb_r_edi = g_edi;")
        self.assertEqual(lines[8], "    ngb_r_ebx = g_ebx; NGB_CS_RELOAD(ngb_r_esi, g_esi);")
        self.assertIn("sub_00020000); NGB_CS_RELOAD(ngb_r_esi, g_esi); goto loc_1; }", lines[9])
        self.assertEqual(lines[11], "    ngb_r_esi = g_esi;")
        self.assertEqual(lines[13], "    ngb_r_esi = g_esi;")

    def test_dir_idempotent(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "recomp_0000.c"), "w") as fh:
                fh.write(CALLER + "\n" + CALLEES)
            self.assertEqual(cs.apply_dir(d), {"cs_reloads": 5})
            self.assertEqual(cs.apply_dir(d), {"cs_reloads": 0})


if __name__ == "__main__":
    unittest.main()
