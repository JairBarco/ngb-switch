"""Tests for `ngb bind-imports` (tools/ngbtool/bind_imports.py). Synthetic XBEs only (tests/synthetic_xbe.py)."""
import contextlib
import io
import json
import os
import re
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import bind_imports, cli, paths  # noqa: E402
from tests import synthetic_xbe as syn  # noqa: E402


def run(argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = cli.main(argv)
    return code, out.getvalue(), err.getvalue()


class ExportTable(unittest.TestCase):
    def test_real_table_is_complete_and_unique(self):
        t = bind_imports.load_exports()
        self.assertEqual(len(t), 366)
        self.assertEqual(sorted(t), list(range(1, 367)))
        self.assertEqual(len({e.name for e in t.values()}), 366)
        self.assertEqual(t[190].name, "NtCreateFile")
        self.assertEqual(t[190].argbytes, 36)
        self.assertEqual(t[156].kind, "DATA")
        self.assertTrue(t[187].callable)
        self.assertFalse(t[312].callable)  # RtlUnwind: TRACE
        self.assertFalse(t[156].callable)

    def _table(self, rows):
        d = tempfile.mkdtemp(prefix="ngb-def-")
        self.addCleanup(shutil.rmtree, d)
        p = os.path.join(d, "exports.def")
        with open(p, "w", encoding="utf-8") as fh:
            fh.write("// comment\n" + "".join(rows))
        return p

    def _rows(self, n=366):
        return ["KX(%3d, Exp%d, FN, STD, 4, RTL, RARE, IMPL)\n" % (o, o) for o in range(1, n + 1)]

    def test_rejects_gaps_duplicates_and_garbage(self):
        bind_imports.load_exports(self._table(self._rows()))
        with self.assertRaisesRegex(bind_imports.ExportTableError, "missing"):
            bind_imports.load_exports(self._table(self._rows(365)))
        rows = self._rows()
        rows.append("KX(  1, Other, FN, STD, 4, RTL, RARE, IMPL)\n")
        with self.assertRaisesRegex(bind_imports.ExportTableError, "duplicate ordinal"):
            bind_imports.load_exports(self._table(rows))
        rows = self._rows()
        rows[5] = "KX(  6, Exp1, FN, STD, 4, RTL, RARE, IMPL)\n"
        with self.assertRaisesRegex(bind_imports.ExportTableError, "duplicate name"):
            bind_imports.load_exports(self._table(rows))
        rows = self._rows()
        rows[0] = "KX(  1, Exp1, FN, WEIRD, 4, RTL, RARE, IMPL)\n"
        with self.assertRaisesRegex(bind_imports.ExportTableError, "malformed"):
            bind_imports.load_exports(self._table(rows))

    def test_token_base_matches_the_cpp_binder(self):
        hdr = os.path.join(paths.REPO_ROOT, "src", "kshim", "binding.hpp")
        with open(hdr, encoding="utf-8") as fh:
            m = re.search(r"kFnTokenBase = (0x[0-9A-Fa-f]+)u", fh.read())
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group(1), 16), bind_imports.FN_TOKEN_BASE)


class Bind(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-bind-")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def xbe(self, ordinals, name="default.xbe"):
        p = os.path.join(self.tmp, name)
        with open(p, "wb") as fh:
            fh.write(syn.build(ordinals=ordinals))
        return p

    def test_binding_table_offline(self):
        t = bind_imports.bind([187, 156, 312, 400, 187], 0x12000, bind_imports.load_exports())
        self.assertFalse(t["ok"])
        self.assertEqual(t["counts"], {"functions": 3, "data": 1, "unimplemented": 1, "unknown": 1, "duplicates": 1})
        e = t["entries"]
        self.assertEqual(e[0]["value"], "0x%08X" % (0xE000 + 4 * 187))
        self.assertEqual(e[0]["slot_va"], "0x00012000")
        self.assertEqual(e[1]["value"], "kernel-data")
        self.assertFalse(e[2]["callable"])
        self.assertIsNone(e[3]["name"])
        self.assertEqual(e[4]["slot_va"], "0x00012010")
        self.assertEqual(len(t["problems"]), 3)

    def test_cli_text_and_json(self):
        p = self.xbe((1, 49, 156, 187))
        code, out, _ = run(["bind-imports", p])
        self.assertEqual(code, 0)
        self.assertIn("thunk table 0x%08X, 4 kernel import(s)" % syn.RDATA_VA, out)
        self.assertIn("NtClose", out)
        self.assertIn("KeTickCount", out)
        self.assertIn("3 function(s), 1 data export(s); 0 not implemented", out)
        code, out, _ = run(["bind-imports", self.tmp, "--json"])  # folder input
        self.assertEqual(code, 0)
        t = json.loads(out)
        self.assertTrue(t["ok"])
        self.assertEqual([r["ordinal"] for r in t["entries"]], [1, 49, 156, 187])
        self.assertEqual(t["entries"][1]["name"], "HalReturnToFirmware")
        self.assertEqual(t["by_status"], {"DATA": 1, "IMPL": 2, "STUB": 1})

    def test_strict_and_errors(self):
        p = self.xbe((187, 312))
        self.assertEqual(run(["bind-imports", p])[0], 0)
        code, out, _ = run(["bind-imports", p, "--strict"])
        self.assertEqual(code, 1)
        self.assertIn("RtlUnwind (ordinal 312, CORE) is not implemented", out)
        self.assertEqual(run(["bind-imports", self.xbe((187, 400), "bad.xbe")])[0], 2)
        self.assertEqual(run(["bind-imports", self.xbe((14, 14), "dup.xbe")])[0], 2)
        code, _, err = run(["bind-imports", os.path.join(self.tmp, "missing.xbe")])
        self.assertEqual(code, 2)
        self.assertIn("error:", err)
        junk = os.path.join(self.tmp, "junk.xbe")
        with open(junk, "wb") as fh:
            fh.write(b"not an xbe at all")
        self.assertEqual(run(["bind-imports", junk])[0], 2)

    def test_out_file_outside_repo_only(self):
        p = self.xbe((1, 187))
        out = os.path.join(self.tmp, "binding.json")
        self.assertEqual(run(["bind-imports", p, "--out", out])[0], 0)
        with open(out, encoding="utf-8") as fh:
            self.assertEqual(json.load(fh)["imports"], 2)
        inside = os.path.join(paths.REPO_ROOT, "binding-test-output.json")
        code, _, err = run(["bind-imports", p, "--out", inside])
        self.assertEqual(code, 2)
        self.assertIn("refused", err)
        self.assertFalse(os.path.exists(inside))


if __name__ == "__main__":
    unittest.main()
