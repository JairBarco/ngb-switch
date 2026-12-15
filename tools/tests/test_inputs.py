import contextlib
import hashlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, inputs, known_hashes as kh  # noqa: E402
from tests import synthetic_xbe as sxbe, synthetic_xiso as sx  # noqa: E402

HEADER = ("| Region | Title ID | Version | Disc | File | Size (bytes) | SHA-256 | Sections SHA-256 | Region flags "
          "| XBE timestamp | Source | Notes |\n|---|---|---|---|---|---|---|---|---|---|---|---|\n")


def row(region="NTSC-U", tid="TODO", version="TODO", sha="TODO", flags="TODO", ts="TODO"):
    return "| %s | %s | %s | 1 | default.xbe | TODO | %s | TODO | %s | %s | test | - |\n" % (
        region, tid, version, sha, flags, ts)


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-inputs-")
        self.xbe = sxbe.build()
        self.iso_bytes = sx.build(sx.sample_tree(self.xbe))

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def write(self, rel, data):
        p = os.path.join(self.tmp, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb" if isinstance(data, bytes) else "w") as fh:
            fh.write(data)
        return p


class Classify(Base):
    def test_folder_xbe_and_image(self):
        self.write("disc/default.xbe", self.xbe)
        i = inputs.classify(os.path.join(self.tmp, "disc"))
        self.assertEqual((i.kind, i.read_xbe()), ("folder", self.xbe))
        i = inputs.classify(os.path.join(self.tmp, "disc", "default.xbe"))
        self.assertEqual(i.kind, "xbe")
        p = self.write("game.iso", self.iso_bytes)
        i = inputs.classify(p)
        self.assertEqual((i.kind, i.read_xbe()), ("image", self.xbe))

    def test_image_detected_by_content_not_name(self):
        p = self.write("whatever.dat", self.iso_bytes)
        self.assertEqual(inputs.classify(p).kind, "image")

    def test_folder_with_one_image(self):
        self.write("dl/game.xiso", self.iso_bytes)
        i = inputs.classify(os.path.join(self.tmp, "dl"))
        self.assertEqual(i.kind, "image")
        self.write("dl/other.iso", self.iso_bytes)
        with self.assertRaisesRegex(inputs.InputError, "several disc images"):
            inputs.classify(os.path.join(self.tmp, "dl"))

    def test_case_insensitive_default_xbe(self):
        self.write("disc/DEFAULT.XBE", self.xbe)
        if os.path.isfile(os.path.join(self.tmp, "disc", "default.xbe")):
            self.skipTest("case-insensitive filesystem: covered by the plain folder test")
        self.assertEqual(inputs.classify(os.path.join(self.tmp, "disc")).kind, "folder")

    def test_single_track_cue(self):
        self.write("rd/game.bin", self.iso_bytes)
        cue = self.write("rd/game.cue", 'FILE "game.bin" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n')
        i = inputs.classify(cue)
        self.assertEqual((i.kind, i.read_xbe()), ("image", self.xbe))
        self.assertEqual(inputs.classify(os.path.join(self.tmp, "rd")).kind, "image")   # folder: .cue wins

    def test_unsupported_cue(self):
        self.write("rd/game.bin", self.iso_bytes)
        cue = self.write("rd/raw.cue", 'FILE "game.bin" BINARY\n  TRACK 01 MODE1/2352\n')
        with self.assertRaisesRegex(inputs.InputError, "MODE1/2048"):
            inputs.classify(cue)
        cue = self.write("rd/multi.cue", 'FILE "a.bin" BINARY\n TRACK 01 MODE1/2048\nFILE "b.bin" BINARY\n'
                                         ' TRACK 02 AUDIO\n')
        with self.assertRaisesRegex(inputs.InputError, "single-track"):
            inputs.classify(cue)
        cue = self.write("rd/missing.cue", 'FILE "nope.bin" BINARY\n TRACK 01 MODE1/2048\n')
        with self.assertRaisesRegex(inputs.InputError, "does not exist"):
            inputs.classify(cue)

    def test_errors(self):
        with self.assertRaisesRegex(inputs.InputError, "does not exist"):
            inputs.classify(os.path.join(self.tmp, "nothing"))
        with self.assertRaisesRegex(inputs.InputError, "archive"):
            inputs.classify(self.write("game.7z", b"7z"))
        with self.assertRaisesRegex(inputs.InputError, "neither"):
            inputs.classify(self.write("junk.iso", b"\0" * 1000))
        os.mkdir(os.path.join(self.tmp, "emptydir"))
        with self.assertRaisesRegex(inputs.InputError, "no default.xbe"):
            inputs.classify(os.path.join(self.tmp, "emptydir"))

    def test_image_without_xbe(self):
        p = self.write("noxbe.iso", sx.build({"readme.txt": b"hi"}))
        with self.assertRaisesRegex(inputs.InputError, "no default.xbe"):
            inputs.classify(p).read_xbe()


class VerifyUpgrade(Base):
    def entries(self, *rows):
        return kh.parse_table(HEADER + "".join(rows))

    def test_optional_columns_parse(self):
        e = self.entries(row(tid="4E470001", version="1", flags="0x1", ts="0x40000000"))[0]
        self.assertEqual((e.version_num, e.region_flags, e.timestamp), (1, 1, 0x40000000))
        self.assertFalse(e.populated)

    def test_header_facts_and_identify(self):
        p = self.write("game.iso", self.iso_bytes)
        es = self.entries(row(tid="4E470001", version="1", flags="1", ts="0x40000000"),
                          row(region="PAL", tid="4E470001", version="1", flags="4"))
        r = kh.verify(p, es)
        self.assertEqual(r.source, "image")
        self.assertEqual(r.header["region_flags"], 1)
        self.assertEqual(r.header["cert_timestamp"], 0x40000000)
        self.assertEqual(r.identified.region, "NTSC-U")
        self.assertEqual(r.code, kh.UNVERIFIABLE)
        self.assertEqual(r.sha256, hashlib.sha256(self.xbe).hexdigest())
        # a PAL-flagged image identifies as the PAL row
        pal = self.write("pal.xbe", sxbe.build(region=0x4))
        self.assertEqual(kh.verify(pal, es).identified.region, "PAL")
        # different version: no row
        v2 = self.write("v2.xbe", sxbe.build(version=2))
        self.assertIsNone(kh.verify(v2, es).identified)

    def test_match_through_image(self):
        p = self.write("game.iso", self.iso_bytes)
        r = kh.verify(p, self.entries(row(sha=hashlib.sha256(self.xbe).hexdigest())))
        self.assertEqual(r.code, kh.MATCH)

    def test_accept_unknown_rules(self):
        self.assertTrue(kh.accepted(kh.MATCH, False, True))
        self.assertTrue(kh.accepted(kh.SECTIONS_MATCH, False, True))
        self.assertFalse(kh.accepted(kh.MISMATCH, False, True))
        self.assertTrue(kh.accepted(kh.MISMATCH, True, True))
        self.assertTrue(kh.accepted(kh.UNVERIFIABLE, True, True))
        self.assertFalse(kh.accepted(kh.MISMATCH, True, False))   # not an XBE: never
        self.assertIn("--accept-unknown", kh.unknown_advice(kh.MISMATCH, True))
        self.assertNotIn("re-run", kh.unknown_advice(kh.MISMATCH, False))

    def test_cli_accept_unknown(self):
        p = self.write("default.xbe", self.xbe)
        hashes = self.write("h.md", HEADER + row(sha="0" * 64, tid="4E470001"))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["verify-input", p, "--hashes", hashes]), kh.MISMATCH)
        self.assertIn("not in docs/known-hashes.md", out.getvalue())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["verify-input", p, "--hashes", hashes, "--accept-unknown"]), 0)
        self.assertIn("own risk", out.getvalue())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["verify-input", p, "--hashes", hashes, "--accept-unknown", "--json"]), 0)
        doc = json.loads(out.getvalue())
        self.assertTrue(doc["accepted"])
        self.assertEqual(doc["header"]["version"], 1)
        junk = self.write("junk.bin", b"\0" * 64)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["verify-input", junk, "--hashes", hashes, "--accept-unknown"]), kh.MISMATCH)

    def test_shipped_list_keeps_new_columns_optional(self):
        from ngbtool import paths
        entries = kh.load(os.path.join(paths.REPO_ROOT, "docs", "known-hashes.md"))
        # Only the founder-supplied NTSC-U row may carry values (2026-12-15).
        self.assertEqual([e.region for e in entries if e.populated], ["NTSC-U"])
        self.assertFalse(any(e.timestamp for e in entries))   # never invented


if __name__ == "__main__":
    unittest.main()
