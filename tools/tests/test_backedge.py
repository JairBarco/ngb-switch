"""Loop back-edge barriers (tools/ngbtool/backedge.py, ADR 0041 R2) on synthetic lifted-style C only."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest

from ngbtool import backedge as be

SRC = """/* chunk */
void sub_00010000(void)
{
    RECOMP_ENTRY(0x00010000u);
    uint32_t n = 0;

loc_00010000: ;
    n++;
    if (n < 3u) goto loc_00010010; /* forward */
    goto loc_00010020;

loc_00010010: ;
    if (MEM32(0x1000u) == 0) { RECOMP_SPIN(0x00010010u); goto loc_00010010; } /* spin */
    if (n < 5u) goto loc_00010000; /* jl: back */
    else goto loc_00010020;

loc_00010020: ;
    return;
}

void sub_00010100(void)
{
    RECOMP_ENTRY(0x00010100u);
    goto loc_00010000; /* a label of another function: never "earlier" here */
loc_00010000: ;
    return;
}
"""


class BackEdgeText(unittest.TestCase):
    def test_marks_only_backward_gotos(self):
        out, n = be.apply_text(SRC)
        self.assertEqual(n, 2)
        self.assertIn("{ RECOMP_SPIN(0x00010010u); { NGB_BACK_EDGE(); goto loc_00010010; } }", out)
        self.assertIn("if (n < 5u) { NGB_BACK_EDGE(); goto loc_00010000; } /* jl: back */", out)
        self.assertIn("if (n < 3u) goto loc_00010010; /* forward */", out)
        self.assertIn("    goto loc_00010020;\n", out)
        self.assertIn("    else goto loc_00010020;\n", out)
        # Labels are per function: the second function's goto is forward.
        self.assertIn("    goto loc_00010000; /* a label of another function", out)

    def test_idempotent(self):
        once, n1 = be.apply_text(SRC)
        twice, n2 = be.apply_text(once)
        self.assertEqual((twice, n2), (once, 0))
        self.assertGreater(n1, 0)

    def test_only_gotos_change(self):
        out, _ = be.apply_text(SRC)
        self.assertEqual(re.sub(r"\{ NGB_BACK_EDGE\(\); (goto \w+;) \}", r"\1", out), SRC)

    def test_dir_copy_keeps_input(self):
        with tempfile.TemporaryDirectory() as d:
            gen, out = os.path.join(d, "gen"), os.path.join(d, "out")
            os.makedirs(gen)
            with open(os.path.join(gen, "recomp_0000.c"), "w") as fh:
                fh.write(SRC)
            with open(os.path.join(gen, "recomp_types.h"), "w") as fh:
                fh.write("/* header */\n")
            r = be.apply_dir(gen, out)
            self.assertEqual(r, {"back_edges": 2, "files": 1})
            with open(os.path.join(gen, "recomp_0000.c")) as fh:
                self.assertEqual(fh.read(), SRC)
            self.assertTrue(os.path.exists(os.path.join(out, "recomp_types.h")))
            self.assertEqual(be.apply_dir(out, out), {"back_edges": 0, "files": 1})


@unittest.skipUnless(shutil.which(os.environ.get("CC", "cc")), "no C compiler")
class BackEdgeCompiles(unittest.TestCase):
    def test_marked_code_runs_the_same(self):
        harness = """#include <stdint.h>
#include <stdio.h>
static uint32_t mem[2048];
static int spins;
#define MEM32(a) (*(uint32_t *)&mem[(a) / 4u])
#define RECOMP_ENTRY(va) (void)(va)
#define RECOMP_SPIN(va) do { if (++spins == 4) mem[0x1000u / 4u] = 1; } while (0)
#ifndef NGB_BACK_EDGE
#define NGB_BACK_EDGE() __asm__ __volatile__("" ::: "memory")
#endif
%s
int main(void) { sub_00010000(); printf("%%d\\n", spins); return 0; }
"""
        out, _ = be.apply_text(SRC)
        results = []
        with tempfile.TemporaryDirectory() as d:
            for i, text in enumerate((SRC, out)):
                c, exe = os.path.join(d, "t%d.c" % i), os.path.join(d, "t%d" % i)
                with open(c, "w") as fh:
                    fh.write(harness % text)
                subprocess.run([os.environ.get("CC", "cc"), "-O2", "-w", c, "-o", exe], check=True)
                results.append(subprocess.run([exe], check=True, capture_output=True, text=True).stdout)
        self.assertEqual(results[0], results[1])
        self.assertEqual(results[1].strip(), "4")


if __name__ == "__main__":
    unittest.main()
