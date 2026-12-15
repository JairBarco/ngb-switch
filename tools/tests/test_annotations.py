import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import annotations as an, cli  # noqa: E402

# Invented addresses and names: the synthetic XBE's layout, not the game's.
GOOD = {
    "target.json": {"region": "NTSC-U", "version": "v1", "sha256_row": "TODO", "title_id": "4E470001"},
    "functions.json": [{"va": "0x00011000", "size": 5, "name": "syn_entry", "cc": "cdecl", "params": 0,
                        "source": "manual", "note": "the synthetic entry point"}],
    "icall_targets.json": [{"start": "0x00011000", "flags": 1, "seen": 3, "source": "feedback"}],
    "manual_functions.json": [{"va": "0x00011000", "replaced_by": "src/game/frame.c:ngb_frame_tick",
                               "reason": "replaced with our own frame pacing"}],
    "hooks.json": [{"va": "0x00011000", "symbol": "D3DDevice_Present", "hook": "ngb_present", "fallback": True}],
    "patches.json": [{"va": "0x00011000", "op": "call-hook-at-entry", "hook": "ngb_present"},
                     {"va": "0x00011004", "op": "replace-call", "target": "0x00011000", "hook": "ngb_other"}],
    "data.json": [{"va": "0x00012000", "type": "u32", "name": "g_frame_rate_flag", "note": "30/60 switch"}],
}


def problems(name, doc):
    return [p.message for p in an.check_document(name, doc)]


class Schemas(unittest.TestCase):
    def test_good_documents(self):
        for name, doc in GOOD.items():
            self.assertEqual(problems(name, doc), [], name)

    def test_unknown_keys_rejected(self):
        doc = [dict(GOOD["functions.json"][0], bytes="5589e55dc3")]
        self.assertTrue(any("unknown key 'bytes'" in m for m in problems("functions.json", doc)))
        doc = dict(GOOD["target.json"], blob="x")
        self.assertTrue(any("unknown key" in m for m in problems("target.json", doc)))

    def test_address_format(self):
        for bad in (69632, "11000", "0x", "0x123456789", "0xGG", None):
            doc = [{"va": bad, "source": "manual"}]
            self.assertTrue(any("address must be" in m for m in problems("functions.json", doc)), bad)

    def test_text_cannot_carry_bytes(self):
        hexrun = "55 89 E5 5D C3 90 90 90 55 89 E5 5D C3 90 90 90 55"
        for note in (hexrun, "5589e55dc3909090" * 3, "QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVphYmNkZWZnaGlqa2xtbm9w",
                     "two\nlines", "x" * 400):
            doc = [dict(GOOD["functions.json"][0], note=note)]
            self.assertTrue(problems("functions.json", doc), note)

    def test_enums_and_ranges(self):
        f = GOOD["functions.json"][0]
        self.assertTrue(problems("functions.json", [dict(f, cc="pascal")]))
        self.assertTrue(problems("functions.json", [dict(f, params=99)]))
        self.assertTrue(problems("functions.json", [dict(f, size=0)]))
        self.assertTrue(problems("functions.json", [dict(f, size=True)]))
        self.assertTrue(problems("functions.json", [dict(f, source="guess")]))
        self.assertTrue(problems("functions.json", [dict(f, name="not an ident")]))
        self.assertTrue(problems("target.json", dict(GOOD["target.json"], region="MARS")))
        self.assertTrue(problems("target.json", dict(GOOD["target.json"], sha256_row="abc")))
        self.assertTrue(problems("data.json", [dict(GOOD["data.json"][0], type="float80")]))

    def test_duplicates(self):
        f = GOOD["functions.json"][0]
        self.assertTrue(any("duplicate" in m for m in problems("functions.json", [f, dict(f)])))
        h = GOOD["hooks.json"][0]
        self.assertTrue(any("duplicate" in m for m in problems("hooks.json", [h, dict(h, hook="b")])))

    def test_dense_listing_is_a_disassembly(self):
        dense = [{"va": "0x%08X" % (0x11000 + 2 * i), "source": "static-analysis"} for i in range(64)]
        self.assertTrue(any("per-instruction" in m for m in problems("functions.json", dense)))
        sparse = [{"va": "0x%08X" % (0x11000 + 0x40 * i), "source": "static-analysis"} for i in range(64)]
        self.assertEqual(problems("functions.json", sparse), [])

    def test_manual_and_patch_rules(self):
        m = GOOD["manual_functions.json"][0]
        self.assertTrue(problems("manual_functions.json", [dict(m, replaced_by="gen/recomp_0001.c:sub_1")]))
        self.assertTrue(problems("manual_functions.json", [{"va": "0x1", "replaced_by": m["replaced_by"]}]))
        self.assertTrue(problems("patches.json", [{"va": "0x1", "op": "replace-call", "hook": "h"}]))
        self.assertTrue(problems("patches.json", [{"va": "0x1", "op": "call-hook-at-entry", "target": "0x2",
                                                   "hook": "h"}]))
        self.assertTrue(problems("patches.json", [{"va": "0x1", "op": "write-bytes", "hook": "h"}]))
        self.assertEqual(problems("patches.json", [{"va": "0x1", "op": "skip-function"}]), [])

    def test_top_level_shape(self):
        self.assertTrue(problems("functions.json", {"va": "0x1"}))
        self.assertTrue(problems("target.json", []))


class Lint(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-ann-")
        self.root = os.path.join(self.tmp, "annotations")
        self.set = os.path.join(self.root, "ntsc-u-v1")
        os.makedirs(self.set)
        for name, doc in GOOD.items():
            with open(os.path.join(self.set, name), "w") as fh:
                json.dump(doc, fh)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_good_set(self):
        self.assertEqual(an.lint([self.root]), (1, 7, []))
        self.assertEqual(an.lint([self.set])[2], [])
        self.assertEqual(an.lint([os.path.join(self.set, "hooks.json")])[2], [])

    def test_bad_files(self):
        with open(os.path.join(self.set, "notes.txt"), "w") as fh:
            fh.write("x")
        with open(os.path.join(self.set, "hooks.json"), "w") as fh:
            fh.write("{not json")
        os.mkdir(os.path.join(self.set, "sub"))
        os.remove(os.path.join(self.set, "target.json"))
        msgs = [str(p) for p in an.lint([self.root])[2]]
        self.assertTrue(any("unexpected file" in m for m in msgs))
        self.assertTrue(any("not valid UTF-8 JSON" in m for m in msgs))
        self.assertTrue(any("no subfolders" in m for m in msgs))
        self.assertTrue(any("missing target.json" in m for m in msgs))

    def test_set_name(self):
        bad = os.path.join(self.root, "NTSC_U")
        shutil.copytree(self.set, bad)
        self.assertTrue(any("set names" in str(p) for p in an.lint([bad])[2]))

    def test_cli(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["lint-annotations", self.root]), 0)
        self.assertIn("1 annotation set(s), 7 file(s), 0 problem(s)", out.getvalue())
        with open(os.path.join(self.set, "data.json"), "w") as fh:
            json.dump([{"va": 1}], fh)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["lint-annotations", self.root]), 1)
            self.assertEqual(cli.main(["lint-annotations", os.path.join(self.tmp, "missing")]), 1)

    def test_repo_default_is_ci_safe(self):
        # No annotation sets exist before the disc arrives; the default run must still pass.
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["lint-annotations"]), 0)

    def test_digest_changes_with_content(self):
        a = an.digest(self.set)
        with open(os.path.join(self.set, "data.json"), "w") as fh:
            json.dump([], fh)
        self.assertNotEqual(a, an.digest(self.set))
        self.assertEqual(an.digest(None), an.digest(os.path.join(self.tmp, "none")))


if __name__ == "__main__":
    unittest.main()
