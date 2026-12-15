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

from ngbtool import cli, known_hashes as kh, xbe  # noqa: E402
from tests import synthetic_xbe as syn  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HEADER = ("| Region | Title ID | Version | Disc | File | Size (bytes) | SHA-256 | Sections SHA-256 | Source | Notes |\n"
          "|---|---|---|---|---|---|---|---|---|---|\n")


def row(region="NTSC-U", tid="TODO: founder to supply", sha="TODO: founder to supply",
        sec="TODO: founder to supply", size="TODO"):
    return "| %s | %s | v1 | 1 | default.xbe | %s | %s | %s | test | - |\n" % (region, tid, size, sha, sec)


class Table(unittest.TestCase):
    def test_todo_rows_are_unpopulated(self):
        entries = kh.parse_table("# Known\n\n" + HEADER + row() + row("PAL") + "\ntext after\n")
        self.assertEqual([e.region for e in entries], ["NTSC-U", "PAL"])
        self.assertFalse(any(e.populated for e in entries))

    def test_populated_row(self):
        sha = "ab" * 32
        e = kh.parse_table(HEADER + row(tid="4e470001", sha="`%s`" % sha.upper(), size="1,234"))[0]
        self.assertEqual(e.sha256, sha)
        self.assertEqual(e.title_id, "4E470001")
        self.assertEqual(e.size, 1234)
        self.assertTrue(e.populated)

    def test_no_table(self):
        with self.assertRaises(ValueError):
            kh.parse_table("| a | b |\n|---|---|\n| 1 | 2 |\n")

    def test_shipped_list_parses_and_holds_no_invented_hashes(self):
        entries = kh.load(os.path.join(REPO, "docs", "known-hashes.md"))
        self.assertEqual({e.region for e in entries} >= {"NTSC-U", "PAL", "NTSC-J"}, True)
        # Only rows the founder hashed from their own disc may carry a hash (NTSC-U, 2026-12-15).
        populated = [e for e in entries if e.populated]
        self.assertEqual([e.region for e in populated], ["NTSC-U"])
        self.assertEqual(populated[0].title_id, "5443000D")


class Verify(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-verify-")
        self.data = syn.build()
        self.path = os.path.join(self.tmp, "default.xbe")
        with open(self.path, "wb") as fh:
            fh.write(self.data)
        self.sha = hashlib.sha256(self.data).hexdigest()
        self.sec = xbe.sections_sha256(xbe.parse(self.data), self.data)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def entries(self, *rows):
        return kh.parse_table(HEADER + "".join(rows))

    def test_match_file_and_folder(self):
        es = self.entries(row(sha=self.sha, sec=self.sec, tid="4E470001"))
        for p in (self.path, self.tmp):
            r = kh.verify(p, es)
            self.assertEqual(r.code, kh.MATCH)
            self.assertEqual(r.matched.region, "NTSC-U")
            self.assertEqual(r.title_id, "4E470001")

    def test_unverifiable_when_list_empty(self):
        r = kh.verify(self.path, self.entries(row(), row("PAL")))
        self.assertEqual(r.code, kh.UNVERIFIABLE)
        self.assertEqual(r.sha256, self.sha)

    def test_mismatch_same_title(self):
        r = kh.verify(self.path, self.entries(row(sha="0" * 64, sec="1" * 64, tid="4E470001")))
        self.assertEqual(r.code, kh.MISMATCH)
        self.assertTrue(any("same title ID" in m for m in r.messages))

    def test_sections_only_match(self):
        other = syn.build(header_padding=b"\xEE" * 8)
        with open(self.path, "wb") as fh:
            fh.write(other)
        r = kh.verify(self.path, self.entries(row(sha=self.sha, sec=self.sec)))
        self.assertEqual(r.code, kh.SECTIONS_MATCH)

    def test_not_an_xbe(self):
        p = os.path.join(self.tmp, "image.iso")
        with open(p, "wb") as fh:
            fh.write(b"\x00" * 4096)
        r = kh.verify(p, self.entries(row(sha="0" * 64)))
        self.assertEqual(r.code, kh.MISMATCH)
        self.assertIsNone(r.title_id)
        self.assertTrue(any("not an Xbox executable" in m for m in r.messages))

    def test_missing_inputs(self):
        with self.assertRaises(FileNotFoundError):
            kh.verify(os.path.join(self.tmp, "nope.xbe"), [])
        empty = tempfile.mkdtemp(dir=self.tmp)
        with self.assertRaises(FileNotFoundError):
            kh.verify(empty, [])

    def test_warns_inside_git_worktree(self):
        os.mkdir(os.path.join(self.tmp, ".git"))
        r = kh.verify(self.path, [])
        self.assertTrue(any("git work tree" in m for m in r.messages))

    def test_cli_exit_codes_and_json(self):
        hashes = os.path.join(self.tmp, "hashes.md")
        with open(hashes, "w") as fh:
            fh.write(HEADER + row(sha=self.sha))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = cli.main(["verify-input", self.path, "--hashes", hashes, "--json"])
        self.assertEqual(code, kh.MATCH)
        self.assertEqual(json.loads(out.getvalue())["verdict"], "MATCH")
        with open(hashes, "w") as fh:
            fh.write(HEADER + row())
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["verify-input", self.path, "--hashes", hashes]), kh.UNVERIFIABLE)
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cli.main(["verify-input", "/nonexistent/x", "--hashes", hashes]), kh.ERROR)
            self.assertEqual(cli.main(["verify-input", self.path, "--hashes", "/nonexistent.md"]), kh.ERROR)

    def test_cli_xbe_info(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["xbe-info", self.path, "--json"]), 0)
        self.assertEqual(json.loads(out.getvalue())["kernel_imports"], [1, 49, 187])
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["xbe-info", self.tmp]), 0)
        bad = os.path.join(self.tmp, "bad.bin")
        with open(bad, "wb") as fh:
            fh.write(b"nope")
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cli.main(["xbe-info", bad]), 2)


if __name__ == "__main__":
    unittest.main()
